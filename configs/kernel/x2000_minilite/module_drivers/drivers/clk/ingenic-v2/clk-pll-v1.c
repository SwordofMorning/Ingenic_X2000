#include <linux/err.h>
#include <linux/hrtimer.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/clkdev.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include "clk.h"
#include "clk-pll-v1.h"

#define PLL_TIMEOUT_MS		10

struct ingenic_clk_pll {
	struct clk_hw		hw;
	void __iomem		*lock_reg;
	void __iomem		*con_reg;
	unsigned int		rate_count;

	struct ingenic_pll_hwdesc *hwdesc;
	struct ingenic_pll_rate_table *rate_table;

};

#define to_clk_pll(_hw) container_of(_hw, struct ingenic_clk_pll, hw)

static const struct ingenic_pll_rate_table *
ingenic_pll_get_rate_params(const struct ingenic_clk_pll *pll,
			    unsigned long drate)
{
	const struct ingenic_pll_rate_table *rate_table = pll->rate_table;
	const struct ingenic_pll_rate_table *best = NULL;
	unsigned long best_diff = ULONG_MAX;
	unsigned int i;

	if (!rate_table || !pll->rate_count)
		return NULL;

	for (i = 0; i < pll->rate_count; i++) {
		unsigned long r = rate_table[i].rate;
		unsigned long diff;

		if (!r)
			continue;

		diff = (drate > r) ? (drate - r) : (r - drate);
		if (diff == 0)
			return &rate_table[i];
		if (diff < best_diff) {
			best_diff = diff;
			best = &rate_table[i];
		}
	}

	return best;
}

static unsigned long ingenic_v1_pll_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct ingenic_clk_pll *pll = to_clk_pll(hw);
	unsigned int val;
	unsigned int fd, rd, od;
	unsigned int nf, nr, no;
	unsigned long fout;

	val = readl(pll->con_reg);
	if (!(val & BIT(pll->hwdesc->en_bit)))
		return 0;

	fd = (val >> pll->hwdesc->fd_sft) & ((1 << pll->hwdesc->fd_width) - 1);
	rd = (val >> pll->hwdesc->rd_sft) & ((1 << pll->hwdesc->rd_width) - 1);
	od = (val >> pll->hwdesc->od_sft) & ((1 << pll->hwdesc->od_width) - 1);

	if (od >= ARRAY_SIZE(pll_od_encode) || pll_od_encode[od] <= 0)
		return 0;

	nf = 1 + fd;
	nr = 1 + rd;
	no = pll_od_encode[od];

	fout = div_u64((u64)parent_rate * 2ULL * nf, (u32)(nr * no));

	return fout;
}

static long ingenic_pll_round_rate(struct clk_hw *hw, unsigned long drate, unsigned long *prate)
{
	struct ingenic_clk_pll *pll = to_clk_pll(hw);
	const struct ingenic_pll_rate_table *entry;

	entry = ingenic_pll_get_rate_params(pll, drate);
	if (!entry)
		return ingenic_v1_pll_recalc_rate(hw, *prate);

	return entry->rate;
}

static int wait_pll_stable(void __iomem *reg, u32 shift)
{
	unsigned int timeout = 0xffff;

	while ((!((readl(reg) >> shift) & 1)) && --timeout);
	if (!timeout) {
		printk("WARNING : why cannot wait pll stable ???\n");
		return -ETIMEDOUT;
	} else {
		return 0;
	}
}

/*
the PLL filter range
000: bypass 100: 30-50M
001: 7-11M 101: 50-80M
010: 11-18M 110: 80M-130M
011: 18-30M 111: 130M-200M
Note: the PLL filter is FIN/ (PLLRD+1)

FIN is fixed to 24M.
*/
const static char pll_rd_vs_rg_table[8] = {3, 2, 1, 0, 0, 0, 0, 0};

static int ingenic_v1_pll_set_rate(struct clk_hw *hw, unsigned long drate, unsigned long prate)
{
	struct ingenic_clk_pll *pll = to_clk_pll(hw);
	const struct ingenic_pll_rate_table *entry;
	unsigned int fd, rd, od, rg;
	unsigned int val, cur, cfg_mask;

	entry = ingenic_pll_get_rate_params(pll, drate);
	if (!entry)
		return -EINVAL;

	fd = entry->fd;
	rd = entry->rd;
	od = entry->od;
	rg = (rd < ARRAY_SIZE(pll_rd_vs_rg_table)) ?
	     (pll_rd_vs_rg_table[rd] & 0x7) : 0;

	val = (fd << pll->hwdesc->fd_sft) | (rd << pll->hwdesc->rd_sft) |
	      (od << pll->hwdesc->od_sft) | (rg << 5) | BIT(pll->hwdesc->en_bit);

	cfg_mask = (((1U << pll->hwdesc->fd_width) - 1) << pll->hwdesc->fd_sft) |
		   (((1U << pll->hwdesc->rd_width) - 1) << pll->hwdesc->rd_sft) |
		   (((1U << pll->hwdesc->od_width) - 1) << pll->hwdesc->od_sft) |
		   (0x7U << 5) | BIT(pll->hwdesc->en_bit);
	cur = readl(pll->con_reg);
	if ((cur & cfg_mask) == val && (cur & BIT(pll->hwdesc->on_bit)))
		return 0;

	writel(0, pll->con_reg);
	writel(val, pll->con_reg);

	return wait_pll_stable(pll->con_reg, pll->hwdesc->on_bit);
}


static const struct clk_ops ingenic_v1_pll_clk_ops = {
	.recalc_rate = ingenic_v1_pll_recalc_rate,
	.round_rate = ingenic_pll_round_rate,
	.set_rate = ingenic_v1_pll_set_rate,
};

static void __init _ingenic_clk_register_pll(struct ingenic_clk_provider *ctx,
				const struct ingenic_pll_clock *pll_clk,
				void __iomem *base)
{
	struct ingenic_clk_pll *pll;
	struct clk *clk;
	struct clk_init_data init = {};
	int ret, len;

	pll = kzalloc(sizeof(*pll), GFP_KERNEL);
	if (!pll) {
		pr_err("%s: could not allocate pll clk %s\n",
			__func__, pll_clk->dev_name);
		return;
	}

	init.name = pll_clk->dev_name;
	init.flags = pll_clk->flags;
	init.parent_names = &pll_clk->parent_name;
	init.num_parents = 1;
	init.ops = &ingenic_v1_pll_clk_ops;


	pll->hw.init = &init;
	pll->hwdesc = pll_clk->hwdesc;
	pll->con_reg = base + pll_clk->hwdesc->regoff;

	if (pll_clk->rate_table) {
		/* find count of valid non-zero rates terminated by { 0 } sentinel */
		for (len = 0; pll_clk->rate_table[len].rate != 0; )
			len++;

		pll->rate_count = len;
		if (pll->rate_count > 0) {
			pll->rate_table = kmemdup(pll_clk->rate_table,
					pll->rate_count *
					sizeof(struct ingenic_pll_rate_table),
					GFP_KERNEL);
			WARN(!pll->rate_table,
					"%s: could not allocate rate table for %s\n",
					__func__, pll_clk->name);
		}
	}



	clk = clk_register(NULL, &pll->hw);
	if (IS_ERR(clk)) {
		pr_err("%s: failed to register pll clock %s : %ld\n",
			__func__, pll_clk->dev_name, PTR_ERR(clk));
		kfree(pll);
		return;
	}

	ingenic_clk_add_lookup(ctx, clk, pll_clk->id);


	ret = clk_register_clkdev(clk, pll_clk->dev_name, NULL);
	if (ret)
		pr_err("%s: failed to register lookup for %s : %d",
			__func__, pll_clk->dev_name, ret);
}

void __init ingenic_clk_register_pll(struct ingenic_clk_provider *ctx,
			const struct ingenic_pll_clock *pll_list,
			unsigned int nr_pll, void __iomem *base)
{
	int cnt;

	for (cnt = 0; cnt < nr_pll; cnt++)
		_ingenic_clk_register_pll(ctx, &pll_list[cnt], base);
}
