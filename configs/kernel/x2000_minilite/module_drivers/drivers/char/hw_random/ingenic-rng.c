// SPDX-License-Identifier: GPL-2.0
/*
 * dtrng driver of Ingenic's SoC X2000
 *
 * Copyright (C) 2020 Ingenic Semiconductor Co., Ltd.
 *      http://www.ingenic.com
 * Author:      wenshuo.song <wenshuo.song@ingenic.com>
 *
 * Overlay fixes for Ingenic X2000H Mini-Lite (P1-SYS-1):
 *   - Keep TRNG_CFG_GEN_EN enabled while the RNG is active (init..cleanup),
 *     removing the post-register disable and per-read disable that stalled
 *     /dev/hwrng consumers.
 *   - Poll TRNG_STATUS & TRNG_STATUS_RANDOM_RDY via readl_poll_timeout() when
 *     wait=true (returning immediate byte count when wait=false).
 *   - Return raw hardware TRNG words without XORing uninitialized CRNG output,
 *     and pulse TRNG_CFG_RDY_CLR (1 -> 0) after each TRNG_RANDOMNUM read.
 *   - Set rng.quality = 512 so Linux khwrngd credits hardware entropy at boot
 *     and completes 'random: crng init done' in < 0.5s.
 */

#include <linux/clk.h>
#include <linux/err.h>
#include <linux/hw_random.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#define TRNG_CFG		0x00
#define TRNG_RANDOMNUM		0x04
#define TRNG_STATUS		0x08

#define TRNG_CFG_RDY_CLR	BIT(12)
#define TRNG_CFG_INT_MASK	BIT(11)
#define TRNG_CFG_GEN_EN		BIT(0)

#define TRNG_STATUS_RANDOM_RDY	BIT(0)

#define TRNG_POLL_DELAY_US	10
#define TRNG_POLL_TIMEOUT_US	2000
#define TRNG_QUALITY		512

struct ingenic_trng {
	int irq;
	struct clk *clk_gate;
	void __iomem *base;
	struct hwrng rng;
	bool enabled;
};

static void ingenic_trng_hw_enable(struct ingenic_trng *trng)
{
	u32 cfg;

	cfg = readl(trng->base + TRNG_CFG);
	cfg |= TRNG_CFG_GEN_EN | TRNG_CFG_INT_MASK;
	cfg &= ~TRNG_CFG_RDY_CLR;
	writel(cfg, trng->base + TRNG_CFG);
}

static void ingenic_trng_hw_disable(struct ingenic_trng *trng)
{
	u32 cfg;

	cfg = readl(trng->base + TRNG_CFG);
	cfg &= ~(TRNG_CFG_GEN_EN | TRNG_CFG_RDY_CLR);
	cfg |= TRNG_CFG_INT_MASK;
	writel(cfg, trng->base + TRNG_CFG);
}

static int ingenic_trng_init(struct hwrng *rng)
{
	struct ingenic_trng *trng = container_of(rng, struct ingenic_trng, rng);

	trng->enabled = true;
	ingenic_trng_hw_enable(trng);

	return 0;
}

static void ingenic_trng_cleanup(struct hwrng *rng)
{
	struct ingenic_trng *trng = container_of(rng, struct ingenic_trng, rng);

	trng->enabled = false;
	ingenic_trng_hw_disable(trng);
}

static int ingenic_trng_read(struct hwrng *rng, void *buf, size_t max,
			     bool wait)
{
	struct ingenic_trng *trng = container_of(rng, struct ingenic_trng, rng);
	size_t count = 0;
	u32 cfg, status, val = 0;
	int ret;

	cfg = readl(trng->base + TRNG_CFG);
	if (!(cfg & TRNG_CFG_GEN_EN)) {
		cfg = (cfg | TRNG_CFG_GEN_EN | TRNG_CFG_INT_MASK) &
		      ~TRNG_CFG_RDY_CLR;
		writel(cfg, trng->base + TRNG_CFG);
	}

	while (count < max) {
		size_t chunk = min_t(size_t, max - count, sizeof(val));

		status = readl(trng->base + TRNG_STATUS);
		if (!(status & TRNG_STATUS_RANDOM_RDY)) {
			if (!wait)
				break;

			ret = readl_poll_timeout(trng->base + TRNG_STATUS,
						 status,
						 status & TRNG_STATUS_RANDOM_RDY,
						 TRNG_POLL_DELAY_US,
						 TRNG_POLL_TIMEOUT_US);
			if (ret) {
				if (count > 0)
					break;
				return ret;
			}
		}

		val = readl(trng->base + TRNG_RANDOMNUM);

		/* Pulse TRNG_CFG_RDY_CLR (1 -> 0) to clear RANDOM_RDY */
		cfg = readl(trng->base + TRNG_CFG);
		cfg |= TRNG_CFG_RDY_CLR;
		writel(cfg, trng->base + TRNG_CFG);
		cfg &= ~TRNG_CFG_RDY_CLR;
		writel(cfg, trng->base + TRNG_CFG);

		memcpy((u8 *)buf + count, &val, chunk);
		count += chunk;
	}

	memzero_explicit(&val, sizeof(val));
	return (int)count;
}

static int ingenic_trng_probe(struct platform_device *pdev)
{
	struct ingenic_trng *trng;
	struct resource *res;
	int ret;

	trng = devm_kzalloc(&pdev->dev, sizeof(*trng), GFP_KERNEL);
	if (!trng)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	trng->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(trng->base))
		return PTR_ERR(trng->base);

	trng->irq = platform_get_irq_optional(pdev, 0);

	trng->clk_gate = devm_clk_get(&pdev->dev, "gate_dtrng");
	if (IS_ERR(trng->clk_gate))
		return PTR_ERR(trng->clk_gate);

	ret = clk_prepare_enable(trng->clk_gate);
	if (ret)
		return ret;

	ingenic_trng_hw_disable(trng);

	trng->rng.name = pdev->name;
	trng->rng.init = ingenic_trng_init;
	trng->rng.cleanup = ingenic_trng_cleanup;
	trng->rng.read = ingenic_trng_read;
	trng->rng.quality = TRNG_QUALITY;

	platform_set_drvdata(pdev, trng);

	ret = hwrng_register(&trng->rng);
	if (ret)
		goto err_register;

	dev_info(&pdev->dev, "ingenic HW dtrng Probe success (quality=%u)!\n",
		 trng->rng.quality);
	return 0;

err_register:
	ingenic_trng_hw_disable(trng);
	clk_disable_unprepare(trng->clk_gate);
	return ret;
}

static int ingenic_trng_remove(struct platform_device *pdev)
{
	struct ingenic_trng *trng = platform_get_drvdata(pdev);

	hwrng_unregister(&trng->rng);
	ingenic_trng_hw_disable(trng);
	clk_disable_unprepare(trng->clk_gate);

	return 0;
}

#ifdef CONFIG_PM
static int ingenic_trng_suspend(struct device *dev)
{
	struct ingenic_trng *trng = dev_get_drvdata(dev);

	if (trng->enabled)
		ingenic_trng_hw_disable(trng);
	clk_disable_unprepare(trng->clk_gate);

	return 0;
}

static int ingenic_trng_resume(struct device *dev)
{
	struct ingenic_trng *trng = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(trng->clk_gate);
	if (ret)
		return ret;

	if (trng->enabled)
		ingenic_trng_hw_enable(trng);

	return 0;
}

static const struct dev_pm_ops ingenic_trng_pm_ops = {
	.suspend	= ingenic_trng_suspend,
	.resume		= ingenic_trng_resume,
};
#endif /* CONFIG_PM */

static const struct of_device_id ingenic_trng_dt_ids[] = {
	{ .compatible = "ingenic,dtrng" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ingenic_trng_dt_ids);

static struct platform_driver ingenic_trng_driver = {
	.probe		= ingenic_trng_probe,
	.remove		= ingenic_trng_remove,
	.driver		= {
		.name	= "ingenic-trng",
#ifdef CONFIG_PM
		.pm	= &ingenic_trng_pm_ops,
#endif /* CONFIG_PM */
		.of_match_table = ingenic_trng_dt_ids,
	},
};

module_platform_driver(ingenic_trng_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("wenshuo.song <wenshuo.song@ingenic.com>");
MODULE_DESCRIPTION("ingenic true random number generator driver");
