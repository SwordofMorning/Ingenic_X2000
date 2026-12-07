#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/gpio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_address.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>

#include <linux/mmc/host.h>
#include <linux/mmc/card.h>
#include <linux/mmc/mmc.h>
#include <soc/cpm.h>
#include <linux/mmc/core.h>
#include <linux/mmc/slot-gpio.h>
#include "sdhci.h"
#include "../core/core.h"
#include "sdhci-ingenic.h"

#define CLK_CTRL
/* Software redefinition caps */
#define CAPABILITIES1_SW	0x276dc898
#define CAPABILITIES2_SW	0

static LIST_HEAD(manual_list);
static DEFINE_MUTEX(manual_list_lock);
static struct clk *g_msc_exck_clk;

/* Driver-internal state bits stored in sdhci_ing->flags (bits 0..2 in header) */
#define INGENIC_MMC_EXCK_ENABLED	3
#define INGENIC_MMC_MANUAL_REMOVAL	4
#define INGENIC_MMC_CLK_ENABLED		5
#define INGENIC_MMC_CGU_ENABLED		6
#define INGENIC_MMC_RX_PHASE_SET	7
#define INGENIC_MMC_RX_PHASE_SHIFT	8
#define INGENIC_MMC_RX_PHASE_BITS	(0x7UL << INGENIC_MMC_RX_PHASE_SHIFT)
#define INGENIC_MMC_TX_PHASE_SET	11
#define INGENIC_MMC_TX_PHASE_SHIFT	12
#define INGENIC_MMC_TX_PHASE_BITS	(0x3UL << INGENIC_MMC_TX_PHASE_SHIFT)

/* CPM_MSCnCDR bit definitions (X2000_PM_20230711) */
#define INGENIC_MSCCDR_BUSY		BIT(28)
#define INGENIC_MSCCDR_STOP		BIT(27)
#define INGENIC_MSCCDR_TUNING_DIS	BIT(20)
#define INGENIC_MSCCDR_RX_PHASE_MASK	(0x7U << 17)
#define INGENIC_MSCCDR_TX_PHASE_MASK	(0x3U << 15)

#ifdef CONFIG_FPGA_TEST
#ifdef CONFIG_SOC_X2500
#define CPM_MSC0_CLK_R		(0xB0000068)
#define CPM_MSC1_CLK_R		(0xB000006c)
#else
#define CPM_MSC0_CLK_R		(0xB0000068)
#define CPM_MSC1_CLK_R		(0xB00000a4)
#define CPM_MSC2_CLK_R		(0xB00000a8)
#endif
#define MSC_CLK_H_FREQ		(0x1 << 20)

static void sdhci_ingenic_fpga_clk(unsigned int clock)
{
#define CPM_MSC_CLK_R CPM_MSC0_CLK_R
	unsigned int val;

	if (500000 <= clock) {
		val = readl((const volatile void *)CPM_MSC_CLK_R);
		val |= MSC_CLK_H_FREQ;
		writel(val, (void *)CPM_MSC_CLK_R);
	} else {
		val = readl((const volatile void *)CPM_MSC_CLK_R);
		val &= ~MSC_CLK_H_FREQ;
		writel(val, (void *)CPM_MSC_CLK_R);
	}
	printk("\tclk=%d, CPM_MSC0_CLK_R: %08x\n\n", clock,
	       readl((const volatile void *)CPM_MSC0_CLK_R));
}
#endif

static void sdhci_ingenic_init_exck_gate_locked(void)
{
	struct clk *clk_mux0;
	struct clk_hw *hw;
	struct clk_mux *mux0;
	struct clk *gate;

	if (!IS_ERR_OR_NULL(g_msc_exck_clk))
		return;

	clk_mux0 = clk_get(NULL, "mux_msc0");
	if (IS_ERR_OR_NULL(clk_mux0))
		return;

	hw = __clk_get_hw(clk_mux0);
	if (!hw) {
		clk_put(clk_mux0);
		return;
	}

	mux0 = to_clk_mux(hw);
	if (!mux0 || !mux0->reg) {
		clk_put(clk_mux0);
		return;
	}

	/*
	 * Register CPM_MSC0CDR[21] (MSC_EXCK_E) as a CCF gate clock sharing
	 * the exact CPM ctx->lock spinlock so <=400kHz EXCLK source gating
	 * across MSC0/MSC1/MSC2 never performs unlocked raw MMIO RMWs.
	 */
	gate = clk_register_gate(NULL, "gate_msc_exck", "ext", 0,
				 mux0->reg, 21, 0, mux0->lock);
	clk_put(clk_mux0);
	if (IS_ERR_OR_NULL(gate))
		return;

	if (clk_prepare(gate) == 0)
		g_msc_exck_clk = gate;
}

static void sdhci_ingenic_cpm_rmw(struct sdhci_ingenic *sdhci_ing,
				  u32 clr_mask, u32 set_mask)
{
	struct clk_hw *hw;
	struct clk_mux *mux;
	unsigned long flags = 0;
	u32 val;

	if (!sdhci_ing || IS_ERR_OR_NULL(sdhci_ing->clk_mux))
		return;

	hw = __clk_get_hw(sdhci_ing->clk_mux);
	if (!hw)
		return;

	mux = to_clk_mux(hw);
	if (!mux || !mux->reg)
		return;

	if (mux->lock)
		spin_lock_irqsave(mux->lock, flags);

	val = readl(mux->reg);
	val = (val & ~clr_mask) | set_mask;
	writel(val, mux->reg);

	if (mux->lock)
		spin_unlock_irqrestore(mux->lock, flags);
}

static u32 sdhci_ingenic_cpm_read(struct sdhci_ingenic *sdhci_ing)
{
	struct clk_hw *hw;
	struct clk_mux *mux;

	if (!sdhci_ing || IS_ERR_OR_NULL(sdhci_ing->clk_mux))
		return 0;

	hw = __clk_get_hw(sdhci_ing->clk_mux);
	if (!hw)
		return 0;

	mux = to_clk_mux(hw);
	if (!mux || !mux->reg)
		return 0;

	return readl(mux->reg);
}

static bool sdhci_ingenic_is_hw_tuning_timing(unsigned char timing)
{
	return timing == MMC_TIMING_UHS_SDR50 ||
	       timing == MMC_TIMING_UHS_SDR104 ||
	       timing == MMC_TIMING_MMC_HS200 ||
	       timing == MMC_TIMING_MMC_HS400;
}

static bool sdhci_ingenic_is_hs_timing(unsigned char timing)
{
	return timing == MMC_TIMING_SD_HS ||
	       timing == MMC_TIMING_MMC_HS ||
	       timing == MMC_TIMING_UHS_SDR25 ||
	       timing == MMC_TIMING_UHS_DDR50 ||
	       timing == MMC_TIMING_MMC_DDR52 ||
	       sdhci_ingenic_is_hw_tuning_timing(timing);
}

/**
 * sdhci_ingenic_en_msc_tuning - Enable MSC controller RX phase hardware tuning
 *
 * Only enable hardware RX tuning (TUNING_DIS=0) in modes that actually run
 * CMD19/CMD21 tuning (SDR50/SDR104/HS200/HS400); non-tuning modes such as
 * MMC_TIMING_SD_HS must keep TUNING_DIS=1 so an uncalibrated HW tap never
 * defaults to RX_SEL=0.
 */
static void sdhci_ingenic_en_msc_tuning(struct sdhci_host *host,
					struct sdhci_ingenic *sdhci_ing)
{
	if (sdhci_ingenic_is_hw_tuning_timing(host->mmc->ios.timing))
		sdhci_ingenic_cpm_rmw(sdhci_ing, INGENIC_MSCCDR_TUNING_DIS, 0);
	else
		sdhci_ingenic_cpm_rmw(sdhci_ing, 0, INGENIC_MSCCDR_TUNING_DIS);
}

static void sdhci_ingenic_sel_rx_phase(struct sdhci_ingenic *sdhci_ing,
				       u32 rx_phase)
{
	/* TUNING_DIS (bit 20): software RX phase (rx_phase * 45 deg) */
	sdhci_ingenic_cpm_rmw(sdhci_ing, INGENIC_MSCCDR_RX_PHASE_MASK,
			      INGENIC_MSCCDR_TUNING_DIS |
			      ((rx_phase & 0x7U) << 17));
}

static void sdhci_ingenic_sel_tx_phase(struct sdhci_ingenic *sdhci_ing,
				       u32 tx_phase)
{
	sdhci_ingenic_cpm_rmw(sdhci_ing, INGENIC_MSCCDR_TX_PHASE_MASK,
			      ((tx_phase & 0x3U) << 15));
}

static bool sdhci_ingenic_wait_int_clk(struct sdhci_host *host,
				       u16 *clk_out, const char *what)
{
	ktime_t timeout = ktime_add_ms(ktime_get(), 150);
	u16 clk;

	while (1) {
		bool timedout = ktime_after(ktime_get(), timeout);

		clk = sdhci_readw(host, SDHCI_CLOCK_CONTROL);
		if (clk & SDHCI_CLOCK_INT_STABLE) {
			if (clk_out)
				*clk_out = clk;
			return true;
		}
		if (timedout) {
			pr_err("%s: %s clock never stabilised.\n",
			       mmc_hostname(host->mmc), what);
			sdhci_dumpregs(host);
			return false;
		}
		udelay(10);
	}
}

static bool sdhci_ingenic_enable_internal_clk(struct sdhci_host *host,
					      u16 clk, u16 *clk_out)
{
	clk &= ~SDHCI_CLOCK_CARD_EN;
	clk |= SDHCI_CLOCK_INT_EN;
	sdhci_writew(host, clk, SDHCI_CLOCK_CONTROL);

	if (!sdhci_ingenic_wait_int_clk(host, &clk, "Internal"))
		return false;

	if (host->version >= SDHCI_SPEC_410 && host->v4_mode) {
		clk |= SDHCI_CLOCK_PLL_EN;
		clk &= ~(SDHCI_CLOCK_INT_STABLE | SDHCI_CLOCK_CARD_EN);
		sdhci_writew(host, clk, SDHCI_CLOCK_CONTROL);

		if (!sdhci_ingenic_wait_int_clk(host, &clk, "PLL"))
			return false;
	}

	if (clk_out)
		*clk_out = clk;
	return true;
}

/**
 * sdhci_ingenic_set_clock - callback on clock change
 * @host: The SDHCI host being changed
 * @clock: The clock rate being requested.
 *
 * When the card's clock is going to be changed, look at the new frequency
 * and find the best clock source to go with it.
 */
static void sdhci_ingenic_set_clock(struct sdhci_host *host, unsigned int clock)
{
#ifndef CONFIG_FPGA_TEST
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);
	unsigned char timing = host->mmc->ios.timing;
	unsigned long cgu_rate;
	char clkname[16];
	u16 clk;

	if (clock == 0) {
		sdhci_set_clock(host, 0);
		return;
	}

	/*
	 * Gate SDCLK output to the card first (external CLK pad held LOW),
	 * then enable MSC internal/PLL clock so X2000 CPM MSCnCDR BUSY
	 * handshakes complete immediately while the card sees zero glitches
	 * across non-glitch-free EXCLK <-> MPLL mux & divider updates.
	 */
	host->mmc->actual_clock = 0;
	sdhci_writew(host, 0, SDHCI_CLOCK_CONTROL);

	clk = sdhci_calc_clk(host, clock, &host->mmc->actual_clock);
	if (!sdhci_ingenic_enable_internal_clk(host, clk, &clk))
		return;

	if (!sdhci_ing->clk_mux) {
		snprintf(clkname, sizeof(clkname), "mux_msc%d", sdhci_ing->pdev->id);
		sdhci_ing->clk_mux = clk_get(NULL, clkname);
	}

	if (!IS_ERR_OR_NULL(sdhci_ing->clk_mux)) {
		if (clock > 400000) {
			if (!IS_ERR_OR_NULL(sdhci_ing->clk_mpll))
				clk_set_parent(sdhci_ing->clk_mux, sdhci_ing->clk_mpll);
			clk_set_rate(sdhci_ing->clk_cgu, clock);
			if (test_and_clear_bit(INGENIC_MMC_EXCK_ENABLED, &sdhci_ing->flags) &&
			    !IS_ERR_OR_NULL(g_msc_exck_clk))
				clk_disable(g_msc_exck_clk);
		} else {
			if (!IS_ERR_OR_NULL(g_msc_exck_clk) &&
			    !test_and_set_bit(INGENIC_MMC_EXCK_ENABLED, &sdhci_ing->flags))
				clk_enable(g_msc_exck_clk);
			if (!IS_ERR_OR_NULL(sdhci_ing->clk_ext))
				clk_set_parent(sdhci_ing->clk_mux, sdhci_ing->clk_ext);
			clk_set_rate(sdhci_ing->clk_cgu, clock);
		}
	} else {
		clk_set_rate(sdhci_ing->clk_cgu, clock);
	}

	cgu_rate = clk_get_rate(sdhci_ing->clk_cgu);
	if (cgu_rate)
		host->mmc->actual_clock = cgu_rate;

	if (clock > 400000 && sdhci_ingenic_is_hs_timing(timing)) {
		/* RX phase select / hardware tuning */
		if (test_bit(INGENIC_MMC_RX_PHASE_SET, &sdhci_ing->flags)) {
			u32 rx_phase = (sdhci_ing->flags & INGENIC_MMC_RX_PHASE_BITS) >>
				       INGENIC_MMC_RX_PHASE_SHIFT;
			sdhci_ingenic_sel_rx_phase(sdhci_ing, rx_phase);
		} else if (sdhci_ing->pdata->enable_cpm_rx_tuning == 1) {
			sdhci_ingenic_sel_rx_phase(sdhci_ing, 7);
		} else {
			sdhci_ingenic_en_msc_tuning(host, sdhci_ing);
		}
		/* TX phase select */
		if (test_bit(INGENIC_MMC_TX_PHASE_SET, &sdhci_ing->flags)) {
			u32 tx_phase = (sdhci_ing->flags & INGENIC_MMC_TX_PHASE_BITS) >>
				       INGENIC_MMC_TX_PHASE_SHIFT;
			sdhci_ingenic_sel_tx_phase(sdhci_ing, tx_phase);
		} else if (sdhci_ing->pdata->enable_cpm_tx_tuning == 1) {
			sdhci_ingenic_sel_tx_phase(sdhci_ing, 3);
		}
	} else {
		/* Legacy <=400kHz / Default Speed: disable HS RX tuning */
		sdhci_ingenic_cpm_rmw(sdhci_ing, INGENIC_MSCCDR_RX_PHASE_MASK,
				      INGENIC_MSCCDR_TUNING_DIS);
	}

	if (!sdhci_ingenic_wait_int_clk(host, &clk, "Internal"))
		return;

	clk |= SDHCI_CLOCK_CARD_EN;
	sdhci_writew(host, clk, SDHCI_CLOCK_CONTROL);
#else //CONFIG_FPGA_TEST
	sdhci_ingenic_fpga_clk(clock);
#endif
}


/* I/O Driver Strength Types */
#define INGENIC_TYPE_0  0x0		//30
#define INGENIC_TYPE_1  0x1		//50
#define INGENIC_TYPE_2  0x2		//66
#define INGENIC_TYPE_3  0x3		//100


#if (!defined(CONFIG_SOC_X2500))
void sdhci_ingenic_voltage_switch(struct sdhci_host *host, int voltage)
{
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);
	struct sdhci_ingenic_pdata *pdata = sdhci_ing->pdata;
	unsigned int val;

	if (pdata->sdr_v18 < 0)
		return;

	switch (voltage) {
		case MMC_SIGNAL_VOLTAGE_330:
			val = cpm_inl(CPM_EXCLK_DS) & ~(1 << 31);
			cpm_outl(val, CPM_EXCLK_DS);
			/* Set up hardware circuit 3V */
			gpio_direction_output(sdhci_ing->pdata->sdr_v18, 0);
			break;
		case MMC_SIGNAL_VOLTAGE_180:
			/* controlled SD voltage to 1.8V */
			val = cpm_inl(CPM_EXCLK_DS) | (1 << 31);
			cpm_outl(val, CPM_EXCLK_DS);
			/* Set up hardware circuit 1.8V */
			gpio_direction_output(pdata->sdr_v18, 1);
			break;
		default:
			return;
	}
}
#endif

void sdhci_ingenic_power_set(struct sdhci_host *host, int onoff)
{
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);
	struct sdhci_ingenic_pdata *pdata = sdhci_ing->pdata;

	if (pdata->gpio->pwr.num >= 0) {
		if (onoff)
			gpio_direction_output(pdata->gpio->pwr.num, pdata->gpio->pwr.enable_level);
		else
			gpio_direction_output(pdata->gpio->pwr.num, !pdata->gpio->pwr.enable_level);
	} else {
		return;
	}
}

void ingenic_sdhci_hwreset(struct sdhci_host *host)
{
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);
	struct sdhci_ingenic_pdata *pdata = sdhci_ing->pdata;

	if (pdata->gpio->rst.num >= 0) {
		gpio_direction_output(pdata->gpio->rst.num, pdata->gpio->rst.enable_level);
		udelay(10);
		gpio_direction_output(pdata->gpio->rst.num, !pdata->gpio->rst.enable_level);
		usleep_range(300, 500);
	} else {
		return;
	}
}


#define BOUNDARY_OK(addr, len) \
	((addr | (SZ_128M - 1)) == ((addr + len - 1) | (SZ_128M - 1)))


/*
 * If DMA addr spans 128MB boundary, we split the DMA transfer into two
 * so that each DMA transfer doesn't exceed the boundary.
 */
static void ingenic_sdhci_adma_write_desc(struct sdhci_host *host, void **desc,
				    dma_addr_t addr, int len, unsigned int cmd)
{
	int tmplen, offset;

	if (likely(!len || BOUNDARY_OK(addr, len))) {
		sdhci_adma_write_desc(host, desc, addr, len, cmd);
		return;
	}

	offset = addr & (SZ_128M - 1);
	tmplen = SZ_128M - offset;
	sdhci_adma_write_desc(host, desc, addr, tmplen, cmd);

	addr += tmplen;
	len -= tmplen;
	sdhci_adma_write_desc(host, desc, addr, len, cmd);
}

static struct sdhci_ops sdhci_ingenic_ops = {
	.set_clock			= sdhci_ingenic_set_clock,
	.set_bus_width			= sdhci_set_bus_width,
	.reset				= sdhci_reset,
	.set_uhs_signaling		= sdhci_set_uhs_signaling,
	.power_set			= sdhci_ingenic_power_set,
	.hw_reset			= ingenic_sdhci_hwreset,
	.adma_write_desc		= ingenic_sdhci_adma_write_desc,
#if (!defined(CONFIG_SOC_X2500) && !defined(CONFIG_SOC_X2600) && !defined(CONFIG_SOC_AD100))
	.voltage_switch			= sdhci_ingenic_voltage_switch,
#endif
};


#ifdef CONFIG_OF
static void ingenic_mmc_get_gpio(struct device_node *np, struct ingenic_mmc_pin *pin, char *gpioname)
{
	int gpio;
	enum of_gpio_flags flags;

	pin->num = -EBUSY;
	gpio = of_get_named_gpio_flags(np, gpioname, 0, &flags);
	if (gpio_is_valid(gpio)) {
		pin->num = gpio;
		pin->enable_level = (flags == OF_GPIO_ACTIVE_LOW ? LOW_ENABLE : HIGH_ENABLE);
	}
	printk("mmc gpio %s num:%d en-level: %d\n", gpioname, pin->num, pin->enable_level);
}

static void ingenic_mmc_clk_onoff(struct sdhci_ingenic *ingenic_ing, unsigned int on)
{
	struct sdhci_host *host = ingenic_ing->host;
	struct clk_hw *gate_hw;
	bool need_mpll_park;
	u32 cdr;

	if (on) {
		if (!test_and_set_bit(INGENIC_MMC_CGU_ENABLED, &ingenic_ing->flags)) {
			cdr = sdhci_ingenic_cpm_read(ingenic_ing);
			need_mpll_park =
				(cdr & (INGENIC_MSCCDR_STOP | INGENIC_MSCCDR_BUSY)) ||
				(!IS_ERR_OR_NULL(ingenic_ing->clk_mux) &&
				 !IS_ERR_OR_NULL(ingenic_ing->clk_mpll) &&
				 clk_get_parent(ingenic_ing->clk_mux) != ingenic_ing->clk_mpll);

			/*
			 * Self-heal across warm resets if an earlier boot left
			 * MSCnCDR stopped or on gated EXCLK with MSCn_BUSY=1.
			 */
			if (need_mpll_park) {
				if (!IS_ERR_OR_NULL(g_msc_exck_clk))
					clk_enable(g_msc_exck_clk);
				gate_hw = __clk_get_hw(ingenic_ing->clk_gate);
				if (gate_hw)
					clk_gate_ops.enable(gate_hw);
				if (host && host->ioaddr &&
				    (cdr & (INGENIC_MSCCDR_STOP | INGENIC_MSCCDR_BUSY)))
					sdhci_writew(host, SDHCI_CLOCK_INT_EN,
						     SDHCI_CLOCK_CONTROL);
				if (!IS_ERR_OR_NULL(ingenic_ing->clk_mux) &&
				    !IS_ERR_OR_NULL(ingenic_ing->clk_mpll))
					clk_set_parent(ingenic_ing->clk_mux,
						       ingenic_ing->clk_mpll);
			}

			clk_prepare_enable(ingenic_ing->clk_cgu);

			if (need_mpll_park && !IS_ERR_OR_NULL(g_msc_exck_clk))
				clk_disable(g_msc_exck_clk);
		}
		if (!test_and_set_bit(INGENIC_MMC_CLK_ENABLED, &ingenic_ing->flags))
			clk_prepare_enable(ingenic_ing->clk_gate);
	} else {
		if (test_and_clear_bit(INGENIC_MMC_CLK_ENABLED, &ingenic_ing->flags)) {
			need_mpll_park =
				test_bit(INGENIC_MMC_EXCK_ENABLED, &ingenic_ing->flags) ||
				(!IS_ERR_OR_NULL(ingenic_ing->clk_mux) &&
				 !IS_ERR_OR_NULL(ingenic_ing->clk_mpll) &&
				 clk_get_parent(ingenic_ing->clk_mux) != ingenic_ing->clk_mpll);

			/*
			 * Reparent mux_mscN back to live MPLL while clk_gate
			 * and MSC internal clock are still active BEFORE
			 * disabling shared MSC_EXCK_E (CPM_MSC0CDR[21]);
			 * otherwise MSCn_BUSY wedges on a 0 Hz EXCLK parent.
			 */
			if (need_mpll_park &&
			    !IS_ERR_OR_NULL(ingenic_ing->clk_mux) &&
			    !IS_ERR_OR_NULL(ingenic_ing->clk_mpll)) {
				if (host && host->ioaddr)
					sdhci_ingenic_enable_internal_clk(host, 0, NULL);
				clk_set_parent(ingenic_ing->clk_mux, ingenic_ing->clk_mpll);
				clk_set_rate(ingenic_ing->clk_cgu, 25000000);
			}

			if (test_and_clear_bit(INGENIC_MMC_EXCK_ENABLED, &ingenic_ing->flags) &&
			    !IS_ERR_OR_NULL(g_msc_exck_clk))
				clk_disable(g_msc_exck_clk);

			if (host && host->ioaddr)
				sdhci_writew(host, 0, SDHCI_CLOCK_CONTROL);

			/*
			 * Gate the controller root clock in CPM_CLKGR while
			 * keeping div_mscN unstopped on MPLL (matching MSC2
			 * idle state 0x40108000), avoiding X2000's gated-MSC
			 * MSCn_STOP -> MSCn_BUSY timeout on re-enable.
			 */
			clk_disable_unprepare(ingenic_ing->clk_gate);
		} else if (test_and_clear_bit(INGENIC_MMC_EXCK_ENABLED, &ingenic_ing->flags) &&
			   !IS_ERR_OR_NULL(g_msc_exck_clk)) {
			clk_disable(g_msc_exck_clk);
		}
	}
}

static void sdhci_ingenic_select_pinctrl(struct sdhci_ingenic *sdhci_ing,
					 const char *state_name)
{
	struct pinctrl *p;
	struct pinctrl_state *state;

	if (!sdhci_ing || !sdhci_ing->dev)
		return;

	p = pinctrl_get(sdhci_ing->dev);
	if (IS_ERR_OR_NULL(p))
		return;

	state = pinctrl_lookup_state(p, state_name);
	if (!IS_ERR_OR_NULL(state))
		pinctrl_select_state(p, state);

	pinctrl_put(p);
}

/**
 *	ingenic_mmc_manual_detect - insert or remove card manually
 *	@index: host->index, namely the index of the controller.
 *	@on: 1 means insert card, 0 means remove card.
 *
 *	This functions will be called by manually card-detect driver such as
 *	wifi. To enable this mode you can set value pdata.removal = MANUAL.
 */
int ingenic_mmc_manual_detect(int index, int on)
{
	struct sdhci_ingenic *sdhci_ing = NULL;
	struct sdhci_host *host;
	struct list_head *pos;
	unsigned long irqflags;

	mutex_lock(&manual_list_lock);
	list_for_each(pos, &manual_list) {
		sdhci_ing = list_entry(pos, struct sdhci_ingenic, list);
		if (sdhci_ing->pdev->id == index)
			break;
		sdhci_ing = NULL;
	}

	if (!sdhci_ing) {
		mutex_unlock(&manual_list_lock);
		printk("no manual card detect\n");
		return -1;
	}

	host = sdhci_ing->host;

	if (on) {
		dev_info(&sdhci_ing->pdev->dev, "card insert manually\n");
		set_bit(INGENIC_MMC_CARD_PRESENT, &sdhci_ing->flags);
#ifdef CLK_CTRL
		ingenic_mmc_clk_onoff(sdhci_ing, 1);
#endif
		sdhci_ingenic_select_pinctrl(sdhci_ing, "enable");

		spin_lock_irqsave(&host->lock, irqflags);
		host->flags &= ~SDHCI_DEVICE_DEAD;
		host->quirks |= SDHCI_QUIRK_BROKEN_CARD_DETECTION;
		spin_unlock_irqrestore(&host->lock, irqflags);

		mmc_detect_change(host->mmc, 0);
	} else {
		dev_info(&sdhci_ing->pdev->dev, "card remove manually\n");
		clear_bit(INGENIC_MMC_CARD_PRESENT, &sdhci_ing->flags);

		spin_lock_irqsave(&host->lock, irqflags);
		host->flags |= SDHCI_DEVICE_DEAD;
		host->quirks &= ~SDHCI_QUIRK_BROKEN_CARD_DETECTION;
		spin_unlock_irqrestore(&host->lock, irqflags);

		mmc_detect_change(host->mmc, 0);
		if (current_work() != &host->mmc->detect.work)
			flush_delayed_work(&host->mmc->detect);

		sdhci_ingenic_select_pinctrl(sdhci_ing, "disable");
#ifdef CLK_CTRL
		ingenic_mmc_clk_onoff(sdhci_ing, 0);
#endif
	}
	mutex_unlock(&manual_list_lock);

	return 0;
}
EXPORT_SYMBOL(ingenic_mmc_manual_detect);

/**
 *	ingenic_mmc_clk_ctrl - enable or disable msc clock gate
 *	@index: host->index, namely the index of the controller.
 *	@on: 1-enable msc clock gate, 0-disable msc clock gate.
 */
int ingenic_mmc_clk_ctrl(int index, int on)
{
	struct sdhci_ingenic *sdhci_ing = NULL;
	struct list_head *pos;

#ifdef CLK_CTRL
	mutex_lock(&manual_list_lock);
	list_for_each(pos, &manual_list) {
		sdhci_ing = list_entry(pos, struct sdhci_ingenic, list);
		if (sdhci_ing->pdev->id == index)
			break;
		sdhci_ing = NULL;
	}

	if (!sdhci_ing) {
		mutex_unlock(&manual_list_lock);
		printk("no manual card detect\n");
		return -1;
	}
	ingenic_mmc_clk_onoff(sdhci_ing, on);
	mutex_unlock(&manual_list_lock);
#endif
	return 0;
}
EXPORT_SYMBOL(ingenic_mmc_clk_ctrl);

static int sdhci_ingenic_parse_dt(struct device *dev,
					struct sdhci_host *host,
					struct sdhci_ingenic_pdata *pdata)
{
	struct device_node *np = dev->of_node;
	struct card_gpio *card_gpio;
	unsigned int val;

	card_gpio = devm_kzalloc(dev, sizeof(struct card_gpio), GFP_KERNEL);
	if (!card_gpio)
		return 0;
	pdata->gpio = card_gpio;

	pdata->sdr_v18 = of_get_named_gpio(np, "ingenic,sdr-gpios", 0);
	ingenic_mmc_get_gpio(np, &pdata->gpio->pwr, "ingenic,pwr-gpios");
	ingenic_mmc_get_gpio(np, &pdata->gpio->rst, "ingenic,rst-gpios");

	/* assuming internal card detect that will be configured by pinctrl */
	pdata->cd_type = SDHCI_INGENIC_CD_INTERNAL;

	if (of_property_read_bool(np, "pio-mode")) {
		pdata->pio_mode = 1;
	}
	if (of_property_read_bool(np, "enable_autocmd12")) {
		pdata->enable_autocmd12 = 1;
	}
	if (of_property_read_bool(np, "enable_cpm_rx_tuning")) {
		pdata->enable_cpm_rx_tuning = 1;
	}
	if (of_property_read_bool(np, "enable_cpm_tx_tuning")) {
		pdata->enable_cpm_tx_tuning = 1;
	}

	/* get the card detection method */
	if (of_get_property(np, "broken-cd", NULL)) {
		pdata->cd_type = SDHCI_INGENIC_CD_NONE;
	}

	if (of_property_read_bool(np, "ingenic,removal-manual")) {
		pdata->cd_type = SDHCI_INGENIC_CD_NONE;
	}

	if (of_get_property(np, "non-removable", NULL)) {
		pdata->cd_type = SDHCI_INGENIC_CD_PERMANENT;
	}

	if (of_get_property(np, "cd-inverted", NULL)) {
		pdata->cd_type = SDHCI_INGENIC_CD_GPIO;
	}

	if (!(of_property_read_u32(np, "ingenic,sdio_clk", &val)))
		pdata->sdio_clk = val;

	return 0;
}
#else
static int sdhci_ingenic_parse_dt(struct device *dev,
					struct sdhci_host *host,
					struct sdhci_ingenic_pdata *pdata)
{
	return -EINVAL;
}
#endif

static int sdhci_ingenic_probe(struct platform_device *pdev)
{
	struct sdhci_ingenic_pdata *pdata;
	struct device *dev = &pdev->dev;
	struct sdhci_host *host;
	struct sdhci_ingenic *sdhci_ing;
	char clkname[16];
	int ret, irq;

	if (!pdev->dev.platform_data && !pdev->dev.of_node) {
		dev_err(dev, "no device data specified\n");
		return -ENOENT;
	}

	irq = platform_get_irq(pdev, 0);
	if (irq < 0) {
		dev_err(dev, "no irq specified\n");
		return irq;
	}

	host = sdhci_alloc_host(dev, sizeof(struct sdhci_ingenic));
	if (IS_ERR(host)) {
		dev_err(dev, "sdhci_alloc_host() failed\n");
		return PTR_ERR(host);
	}
	sdhci_ing = sdhci_priv(host);

	pdata = devm_kzalloc(&pdev->dev, sizeof(*pdata), GFP_KERNEL);
	if (!pdata) {
		ret = -ENOMEM;
		return ret;
	}

	if (pdev->dev.of_node) {
		ret = sdhci_ingenic_parse_dt(&pdev->dev, host, pdata);
		if (ret)
			return ret;
	} else {
		memcpy(pdata, pdev->dev.platform_data, sizeof(*pdata));
	}

	pdev->id = of_alias_get_id(pdev->dev.of_node, "mmc");

	sprintf(clkname, "div_msc%d", pdev->id);
	sdhci_ing->clk_cgu = devm_clk_get(&pdev->dev, clkname);
	if (IS_ERR(sdhci_ing->clk_cgu)) {
		dev_err(&pdev->dev, "Failed to Get MSC clk!\n");
		return PTR_ERR(sdhci_ing->clk_cgu);
	}
	sprintf(clkname, "gate_msc%d", pdev->id);
	sdhci_ing->clk_gate = devm_clk_get(&pdev->dev, clkname);
	if (IS_ERR(sdhci_ing->clk_gate)) {
		dev_err(&pdev->dev, "Failed to Get PWC MSC clk!\n");
		return PTR_ERR(sdhci_ing->clk_gate);
	}
	sdhci_ing->clk_ext = clk_get(NULL, "ext");
	sdhci_ing->clk_mpll = clk_get(NULL, "mpll");
	snprintf(clkname, sizeof(clkname), "mux_msc%d", pdev->id);
	sdhci_ing->clk_mux = clk_get(NULL, clkname);

	mutex_lock(&manual_list_lock);
	sdhci_ingenic_init_exck_gate_locked();
	mutex_unlock(&manual_list_lock);

	if (pdev->dev.of_node) {
		u32 phase;

		if (of_property_read_bool(pdev->dev.of_node, "ingenic,removal-manual"))
			set_bit(INGENIC_MMC_MANUAL_REMOVAL, &sdhci_ing->flags);
		if (!of_property_read_u32(pdev->dev.of_node, "ingenic,cpm-rx-phase", &phase) &&
		    phase <= 7U) {
			sdhci_ing->flags &= ~INGENIC_MMC_RX_PHASE_BITS;
			sdhci_ing->flags |= ((unsigned long)phase << INGENIC_MMC_RX_PHASE_SHIFT) |
					    BIT(INGENIC_MMC_RX_PHASE_SET);
		}
		if (!of_property_read_u32(pdev->dev.of_node, "ingenic,cpm-tx-phase", &phase) &&
		    phase <= 3U) {
			sdhci_ing->flags &= ~INGENIC_MMC_TX_PHASE_BITS;
			sdhci_ing->flags |= ((unsigned long)phase << INGENIC_MMC_TX_PHASE_SHIFT) |
					    BIT(INGENIC_MMC_TX_PHASE_SET);
		}
	}

	sdhci_ing->host = host;
	sdhci_ing->dev  = &pdev->dev;
	sdhci_ing->pdev = pdev;
	sdhci_ing->pdata = pdata;

	host->ioaddr = of_iomap(pdev->dev.of_node, 0);
	if (!host->ioaddr) {
		ret = -ENOMEM;
		goto err_put_clks;
	}

	ingenic_mmc_clk_onoff(sdhci_ing, 1);

	platform_set_drvdata(pdev, host);

	/*
	 * Only invoke legacy ingenic_sdio_wlan_init() when a bcmdhd/rtl child
	 * node is present in DT; otherwise wifi_data.wifi_reset stays 0 and
	 * ingenic_sdio_wlan_init() would erroneously claim GPIO_PA(0) (VIC_D0).
	 */
	if (pdata->sdio_clk && of_get_child_count(pdev->dev.of_node) > 0)
		ingenic_sdio_wlan_init(&pdev->dev, pdev->id);

	if (pdata->sdr_v18 > 0 &&
	    devm_gpio_request(dev, pdata->sdr_v18, "sdr-v18")) {
		printk("ERROR: no sdr-v18 pin available !!\n");
	}

	host->hw_name = "ingenic-sdhci";
	host->ops = &sdhci_ingenic_ops;
	host->quirks = 0;
	host->irq = irq;

	/* Software redefinition caps */
	host->quirks |= SDHCI_QUIRK_MISSING_CAPS;
	host->caps  = CAPABILITIES1_SW;
	host->caps1 = CAPABILITIES2_SW;

	/* not check wp */
	host->quirks |= SDHCI_QUIRK_INVERTED_WRITE_PROTECT;

	/* Setup quirks for the controller */
	host->quirks |= SDHCI_QUIRK_NO_ENDATTR_IN_NOPDESC;
	host->quirks |= SDHCI_QUIRK_NO_HISPD_BIT;

	/* Data Timeout Counter Value */
	//host->quirks |= SDHCI_QUIRK_BROKEN_TIMEOUT_VAL;
	host->timeout_clk = 24000; //TMCLK = 24MHz

	/* This host supports the Auto CMD12 */
	if (pdata->enable_autocmd12)
		host->quirks |= SDHCI_QUIRK_MULTIBLOCK_READ_ACMD12;

	/* PIO transfer mode */
	if (pdata->pio_mode) {
		host->quirks |= SDHCI_QUIRK_BROKEN_DMA;
		host->quirks |= SDHCI_QUIRK_BROKEN_ADMA;
	}
	/* TODO:SoCs need BROKEN_ADMA_ZEROLEN_DESC */
/*	host->quirks |= SDHCI_QUIRK_BROKEN_ADMA_ZEROLEN_DESC;*/

	if (test_bit(INGENIC_MMC_MANUAL_REMOVAL, &sdhci_ing->flags)) {
		/*
		 * Manual card-detect (WiFi SDIO): keep MMC_CAP_NEEDS_POLL off
		 * for 0 Hz idle polling and skip prescan powerup while WiFi is
		 * powered off at 0V until ingenic_mmc_manual_detect(id, 1).
		 */
		host->flags |= SDHCI_DEVICE_DEAD;
		host->mmc->caps2 |= MMC_CAP2_NO_PRESCAN_POWERUP;
	} else if (pdata->cd_type == SDHCI_INGENIC_CD_NONE ||
		   pdata->cd_type == SDHCI_INGENIC_CD_PERMANENT) {
		host->quirks |= SDHCI_QUIRK_BROKEN_CARD_DETECTION;
	}

	if (pdata->cd_type == SDHCI_INGENIC_CD_PERMANENT)
		host->mmc->caps = MMC_CAP_NONREMOVABLE;

	if (pdata->pm_caps)
		host->mmc->pm_caps |= pdata->pm_caps;

	host->quirks |= (SDHCI_QUIRK_32BIT_DMA_ADDR |
			 SDHCI_QUIRK_32BIT_DMA_SIZE);

	/* It supports additional host capabilities if needed */
	if (pdata->host_caps)
		host->mmc->caps |= pdata->host_caps;

	if (pdata->host_caps2)
		host->mmc->caps2 |= pdata->host_caps2;

#ifdef CONFIG_PM_RUNTIME
	pm_runtime_enable(&pdev->dev);
	pm_runtime_set_autosuspend_delay(&pdev->dev, 50);
	pm_runtime_use_autosuspend(&pdev->dev);
	pm_suspend_ignore_children(&pdev->dev, 1);
#endif

	ret = mmc_of_parse(host->mmc);
	if (ret) {
		dev_err(dev, "mmc_of_parse() failed\n");
		pm_runtime_forbid(&pdev->dev);
		pm_runtime_get_noresume(&pdev->dev);
		goto err_unmap;
	}

	sdhci_enable_v4_mode(host);
	ret = sdhci_add_host(host);
	if (ret) {
		dev_err(dev, "sdhci_add_host() failed\n");
		pm_runtime_forbid(&pdev->dev);
		pm_runtime_get_noresume(&pdev->dev);
		goto err_unmap;
	}

	/* enable card inserted and unplug wake-up system */
	if (host->mmc->slot.cd_irq > 0)
		enable_irq_wake(host->mmc->slot.cd_irq);

	mutex_lock(&manual_list_lock);
	if (test_bit(INGENIC_MMC_MANUAL_REMOVAL, &sdhci_ing->flags) &&
	    pdata->cd_type == SDHCI_INGENIC_CD_NONE) {
		flush_delayed_work(&host->mmc->detect);
		sdhci_ingenic_select_pinctrl(sdhci_ing, "disable");
		ingenic_mmc_clk_onoff(sdhci_ing, 0);
	}
	if (pdata->sdio_clk)
		list_add(&sdhci_ing->list, &manual_list);
	mutex_unlock(&manual_list_lock);

	return 0;

err_unmap:
#ifdef CONFIG_PM_RUNTIME
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
#endif
	if (pdata->sdio_clk && of_get_child_count(pdev->dev.of_node) > 0)
		ingenic_sdio_wlan_deinit(&pdev->dev);
	iounmap(host->ioaddr);
	host->ioaddr = NULL;
err_put_clks:
	ingenic_mmc_clk_onoff(sdhci_ing, 0);
	if (test_and_clear_bit(INGENIC_MMC_CGU_ENABLED, &sdhci_ing->flags))
		clk_disable_unprepare(sdhci_ing->clk_cgu);
	if (!IS_ERR_OR_NULL(sdhci_ing->clk_mux))
		clk_put(sdhci_ing->clk_mux);
	if (!IS_ERR_OR_NULL(sdhci_ing->clk_mpll))
		clk_put(sdhci_ing->clk_mpll);
	if (!IS_ERR_OR_NULL(sdhci_ing->clk_ext))
		clk_put(sdhci_ing->clk_ext);
	sdhci_free_host(host);
	return ret;
}

static int sdhci_ingenic_remove(struct platform_device *pdev)
{
	struct sdhci_host *host = platform_get_drvdata(pdev);
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);
	struct sdhci_ingenic_pdata *pdata = sdhci_ing->pdata;

	if (pdata->sdio_clk) {
		mutex_lock(&manual_list_lock);
		list_del_init(&sdhci_ing->list);
		mutex_unlock(&manual_list_lock);
	}

	if (sdhci_ing->ext_cd_irq)
		free_irq(sdhci_ing->ext_cd_irq, sdhci_ing);

	ingenic_mmc_clk_onoff(sdhci_ing, 1);
	sdhci_remove_host(host, 1);

	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);

	ingenic_mmc_clk_onoff(sdhci_ing, 0);
	if (test_and_clear_bit(INGENIC_MMC_CGU_ENABLED, &sdhci_ing->flags))
		clk_disable_unprepare(sdhci_ing->clk_cgu);

	if (pdata->sdio_clk && of_get_child_count(pdev->dev.of_node) > 0)
		ingenic_sdio_wlan_deinit(&pdev->dev);

	if (!IS_ERR_OR_NULL(sdhci_ing->clk_mux))
		clk_put(sdhci_ing->clk_mux);
	if (!IS_ERR_OR_NULL(sdhci_ing->clk_mpll))
		clk_put(sdhci_ing->clk_mpll);
	if (!IS_ERR_OR_NULL(sdhci_ing->clk_ext))
		clk_put(sdhci_ing->clk_ext);

	iounmap(host->ioaddr);
	sdhci_free_host(host);
	platform_set_drvdata(pdev, NULL);

	return 0;
}

/*
 * Reset non-removable eMMC (msc0) back to Idle state via CMD0 (GO_IDLE_STATE)
 * on reboot/poweroff so X2000 BootROM always finds eMMC ready after a warm
 * WDT reset without a full VCC power cycle.
 */
static void sdhci_ingenic_shutdown(struct platform_device *pdev)
{
	struct sdhci_host *host = platform_get_drvdata(pdev);
	struct sdhci_ingenic *sdhci_ing;
	struct sdhci_ingenic_pdata *pdata;
	struct mmc_host *mmc;
	u32 intstat;
	int timeout;

	if (!host)
		return;

	sdhci_ing = sdhci_priv(host);
	pdata = sdhci_ing->pdata;
	mmc = host->mmc;
	if (!pdata || !mmc)
		return;

	/* Never disturb SDIO WiFi hosts during shutdown */
	if (pdata->sdio_clk || (mmc->card && mmc_card_sdio(mmc->card)))
		return;

	/* Only apply eMMC warm-reset CMD0 recovery on non-removable eMMC */
	if (pdata->cd_type != SDHCI_INGENIC_CD_PERMANENT &&
	    !(mmc->caps & MMC_CAP_NONREMOVABLE))
		return;

	mmc_claim_host(mmc);
	ingenic_mmc_clk_onoff(sdhci_ing, 1);

	/*
	 * mmc_bus_shutdown() already ran mmc_power_off(), resetting SDHCI and
	 * gating SDCLK. Bring the bus back to 1-bit Legacy @ 400 kHz so CMD0
	 * is properly clocked out onto the eMMC CMD line.
	 */
	mmc->ios.clock = 400000;
	mmc->ios.bus_width = MMC_BUS_WIDTH_1;
	mmc->ios.timing = MMC_TIMING_LEGACY;
	mmc->ios.power_mode = MMC_POWER_ON;
	mmc->ios.vdd = mmc->ocr_avail ? (fls(mmc->ocr_avail) - 1) : 0;
	mmc->ops->set_ios(mmc, &mmc->ios);
	mdelay(2);

	/* Mask CPU interrupt delivery while polling SDHCI_INT_STATUS directly */
	sdhci_writel(host, 0, SDHCI_SIGNAL_ENABLE);
	synchronize_irq(host->irq);
	sdhci_writel(host, SDHCI_INT_RESPONSE | SDHCI_INT_ERROR_MASK, SDHCI_INT_ENABLE);
	sdhci_writel(host, SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);

	timeout = 1000;
	while ((sdhci_readl(host, SDHCI_PRESENT_STATE) & SDHCI_CMD_INHIBIT) &&
	       --timeout > 0)
		udelay(10);

	if (timeout <= 0) {
		dev_warn(&pdev->dev,
			 "eMMC shutdown CMD_INHIBIT timeout, skipping CMD0\n");
	} else {
		/* Send CMD0 (MMC_GO_IDLE_STATE, arg=0) directly to reset eMMC to Idle */
		sdhci_writel(host, 0, SDHCI_ARGUMENT);
		sdhci_writew(host,
			     SDHCI_MAKE_CMD(MMC_GO_IDLE_STATE, SDHCI_CMD_RESP_NONE),
			     SDHCI_COMMAND);

		timeout = 2000;
		intstat = 0;
		while (--timeout > 0) {
			intstat = sdhci_readl(host, SDHCI_INT_STATUS);
			if (intstat & (SDHCI_INT_RESPONSE | SDHCI_INT_ERROR_MASK))
				break;
			udelay(10);
		}
		sdhci_writel(host, intstat, SDHCI_INT_STATUS);
		if (timeout <= 0 || (intstat & SDHCI_INT_ERROR_MASK))
			dev_warn(&pdev->dev,
				 "eMMC shutdown CMD0 status=0x%08x timeout=%d\n",
				 intstat, timeout);
		mdelay(2);
	}

	/* Also pulse RST_n if a hardware reset GPIO is configured in DT */
	if (pdata->gpio && gpio_is_valid(pdata->gpio->rst.num))
		ingenic_sdhci_hwreset(host);

	sdhci_reset(host, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
	mmc_release_host(mmc);
}

#ifdef CONFIG_PM
static int sdhci_ingenic_suspend(struct device *dev)
{
	struct sdhci_host *host = dev_get_drvdata(dev);
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);
	int ret = 0;

	if (!test_bit(INGENIC_MMC_CLK_ENABLED, &sdhci_ing->flags))
		return 0;

	ret = sdhci_suspend_host(host);

	clk_disable_unprepare(sdhci_ing->clk_gate);
	return ret;
}

static int sdhci_ingenic_resume(struct device *dev)
{
	struct sdhci_host *host = dev_get_drvdata(dev);
	struct sdhci_ingenic *sdhci_ing = sdhci_priv(host);

	if (!test_bit(INGENIC_MMC_CLK_ENABLED, &sdhci_ing->flags))
		return 0;

	clk_prepare_enable(sdhci_ing->clk_gate);
	return sdhci_resume_host(host);
}
#endif

#ifdef CONFIG_PM
static int sdhci_ingenic_runtime_suspend(struct device *dev)
{
	return 0;
}


static int sdhci_ingenic_runtime_resume(struct device *dev)
{
	return 0;
}
#endif

#ifdef CONFIG_PM
static const struct dev_pm_ops sdhci_ingenic_pmops = {
	SET_SYSTEM_SLEEP_PM_OPS(sdhci_ingenic_suspend, sdhci_ingenic_resume)
	SET_RUNTIME_PM_OPS(sdhci_ingenic_runtime_suspend, sdhci_ingenic_runtime_resume,
			   NULL)
};

#define SDHCI_INGENIC_PMOPS (&sdhci_ingenic_pmops)

#else
#define SDHCI_INGENIC_PMOPS NULL
#endif


static struct platform_device_id sdhci_ingenic_driver_ids[] = {
	{
		.name		= "ingenic,sdhci",
		.driver_data	= (kernel_ulong_t)NULL,
	},
	{ }
};
MODULE_DEVICE_TABLE(platform, sdhci_ingenic_driver_ids);

#ifdef CONFIG_OF
static const struct of_device_id sdhci_ingenic_dt_match[] = {
	{.compatible = "ingenic,sdhci",},
	{},
};
MODULE_DEVICE_TABLE(of, sdhci_ingenic_dt_match);
#endif

static struct platform_driver sdhci_ingenic_driver = {
	.probe		= sdhci_ingenic_probe,
	.remove		= sdhci_ingenic_remove,
	.shutdown	= sdhci_ingenic_shutdown,
	.id_table	= sdhci_ingenic_driver_ids,
	.driver		= {
		.owner	= THIS_MODULE,
		.name	= "ingenic,sdhci",
		.pm	= SDHCI_INGENIC_PMOPS,
		.of_match_table = of_match_ptr(sdhci_ingenic_dt_match),
	},
};

module_platform_driver(sdhci_ingenic_driver);


MODULE_DESCRIPTION("Ingenic SDHCI (MSC) driver");
MODULE_AUTHOR("Large Dipper <wangquan.shao@ingenic.cn>");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("20160808");
