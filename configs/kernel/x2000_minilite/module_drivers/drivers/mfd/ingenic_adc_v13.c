/* drivers/mfd/ingenic_adc_v13.c
 *
 * Copyright (C) 2012 Ingenic Semiconductor Co., Ltd.
 *      http://www.ingenic.com
 *      Sun Jiwei<jwsun@ingenic.cn>
 * ingenic4780 / X2000 SOC ADC device core
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This driver is designed to control the usage of the ADC block between
 * the touchscreen and any other drivers that may need to use it, such as
 * the hwmon / charger driver.
 */

#include <linux/err.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/io.h>

#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/mfd/core.h>

#include <linux/mfd/ingenic_adc.h>
#include <irq.h>
#include <linux/of_irq.h>

#define INGENIC_REG_ADC_ENABLE       0x00
#define INGENIC_REG_ADC_CONFIG	     0x04
#define INGENIC_REG_ADC_CTRL         0x08
#define INGENIC_REG_ADC_STATUS       0x0c

#define INGENIC_REG_ADC_AUX_BASE     0x10
#define INGENIC_REG_ADC_AUX_DATA1    0x14
#define INGENIC_REG_ADC_AUX_DATA2    0x18
#define INGENIC_REG_ADC_CLKDIV	     0x20
#define INGENIC_REG_ADC_STABLE	     0x24
#define INGENIC_REG_ADC_RETM	     0x28

#define INGENIC_ADENA_POWER_DOWN     BIT(15)
#define INGENIC_ADCFG_RST_RELEASE    BIT(0)

#define CLKDIV		120
#define CLKDIV_US       2
#define CLKDIV_MS       200

#define INGENIC_ADC_IRQ_NUM	8

static const struct of_device_id sadc_match[];

struct ingenic_adc_priv {
	unsigned int aux_channels;
};

struct ingenic_adc {
	struct resource *mem;
	void __iomem *base;

	int irq;
	int irq_base;
	struct irq_domain *irq_domain;
	struct device_node *np;
	struct resource *aux_res_ptr;
	struct mfd_cell *adc_cells;

	struct clk *clk;
	struct mutex power_lock;
	int power_ref;

	spinlock_t lock;
	const struct ingenic_adc_priv *priv; /* soc data */
};

#ifdef CONFIG_SADC_DUMP
static ssize_t
dump_sadc(struct device *dev, struct device_attribute *attr, char *buf)
{
	char *p = buf;

	p += sprintf(p, "REG_ADENA        :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_ENABLE));
	p += sprintf(p, "REG_ADCFG        :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_CONFIG));
	p += sprintf(p, "REG_ADCTRL       :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_CTRL));
	p += sprintf(p, "REG_ADSTATE      :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_STATUS));
	p += sprintf(p, "REG_ADATA0       :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_AUX_BASE));
	p += sprintf(p, "REG_ADATA1       :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_AUX_DATA1));
	p += sprintf(p, "REG_ADATA2       :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_AUX_DATA2));
	p += sprintf(p, "REG_ADCLK        :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_CLKDIV));
	p += sprintf(p, "REG_ADSTB        :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_STABLE));
	p += sprintf(p, "REG_ADRETM       :0x%08x\n",   adc_read_reg(dev, INGENIC_REG_ADC_RETM));

	return p - buf;
}

static DEVICE_ATTR(dump_sadc, S_IRUGO, dump_sadc, NULL);

static struct attribute *sadc_debug_attrs[] = {
	&dev_attr_dump_sadc.attr,
	NULL,
};

static struct attribute_group sadc_debug_attr_group = {
	.name   = "debug",
	.attrs  = sadc_debug_attrs,
};
#endif

static inline void ingenic_adc_irq_set_masked(struct ingenic_adc *adc, int irq,
		bool masked)
{
	unsigned long flags;
	uint8_t val;

	irq -= adc->irq_base;

	spin_lock_irqsave(&adc->lock, flags);

	val = readb(adc->base + INGENIC_REG_ADC_CTRL);
	if (masked)
		val |= BIT(irq);
	else
		val &= ~BIT(irq);
	writeb(val, adc->base + INGENIC_REG_ADC_CTRL);

	spin_unlock_irqrestore(&adc->lock, flags);
}

static void ingenic_adc_irq_mask(struct irq_data *data)
{
	struct ingenic_adc *adc = irq_data_get_irq_chip_data(data);

	ingenic_adc_irq_set_masked(adc, data->irq, true);
}

static void ingenic_adc_irq_unmask(struct irq_data *data)
{
	struct ingenic_adc *adc = irq_data_get_irq_chip_data(data);

	ingenic_adc_irq_set_masked(adc, data->irq, false);
}

static void ingenic_adc_irq_ack(struct irq_data *data)
{
	struct ingenic_adc *adc = irq_data_get_irq_chip_data(data);
	unsigned int irq = data->irq - adc->irq_base;

	writeb(BIT(irq), adc->base + INGENIC_REG_ADC_STATUS);
}

static struct irq_chip ingenic_adc_irq_chip = {
	.name = "ingenic-adc",
	.irq_mask = ingenic_adc_irq_mask,
	.irq_disable = ingenic_adc_irq_mask,
	.irq_unmask = ingenic_adc_irq_unmask,
	.irq_ack = ingenic_adc_irq_ack,
};

static void ingenic_adc_irq_demux(struct irq_desc *desc)
{
	struct ingenic_adc *adc = irq_desc_get_handler_data(desc);
	uint8_t status;
	unsigned int i;

	status = readb(adc->base + INGENIC_REG_ADC_STATUS);

	for (i = 0; i < adc->priv->aux_channels; i++) {
		if (status & BIT(i))
			generic_handle_irq(irq_find_mapping(adc->irq_domain, i));
	}
}

/*
 * Power on the SADC analog PHY by clearing ADENA.POWER (BIT(15)) and waiting
 * >= 2ms per X2000 PM §27.6.1. Refcounted under power_lock so concurrent
 * multi-channel reads and in-kernel callers (e.g. bq25798_charger) never race.
 */
static void ingenic_adc_enable(struct ingenic_adc *adc)
{
	unsigned long flags;
	uint16_t val;
	int tries = 1000;

	mutex_lock(&adc->power_lock);
	if (adc->power_ref == 0) {
		spin_lock_irqsave(&adc->lock, flags);
		do {
			val = readw(adc->base + INGENIC_REG_ADC_ENABLE);
			val &= ~INGENIC_ADENA_POWER_DOWN;
			writew(val, adc->base + INGENIC_REG_ADC_ENABLE);
			val = readw(adc->base + INGENIC_REG_ADC_ENABLE);
		} while ((val & INGENIC_ADENA_POWER_DOWN) && --tries);
		spin_unlock_irqrestore(&adc->lock, flags);

		/* Required >= 2ms stabilization delay after POWER 1 -> 0 */
		usleep_range(2000, 2500);
	}
	adc->power_ref++;
	mutex_unlock(&adc->power_lock);
}

static void ingenic_adc_disable(struct ingenic_adc *adc)
{
	unsigned long flags;
	uint16_t val;

	mutex_lock(&adc->power_lock);
	if (adc->power_ref > 0) {
		adc->power_ref--;
		if (adc->power_ref == 0) {
			spin_lock_irqsave(&adc->lock, flags);
			val = readw(adc->base + INGENIC_REG_ADC_ENABLE);
			val |= INGENIC_ADENA_POWER_DOWN;
			writew(val, adc->base + INGENIC_REG_ADC_ENABLE);
			spin_unlock_irqrestore(&adc->lock, flags);
		}
	}
	mutex_unlock(&adc->power_lock);
}

static inline void ingenic_adc_set_enabled(struct ingenic_adc *adc, int engine,
		bool enabled)
{
	unsigned long flags;
	uint16_t val;

	spin_lock_irqsave(&adc->lock, flags);

	if (enabled) {
		/* Clear any stale data-ready flag before triggering a conversion */
		writeb(BIT(engine), adc->base + INGENIC_REG_ADC_STATUS);
		val = readw(adc->base + INGENIC_REG_ADC_ENABLE);
		val &= ~INGENIC_ADENA_POWER_DOWN;
		val |= BIT(engine);
		writew(val, adc->base + INGENIC_REG_ADC_ENABLE);
	} else {
		val = readw(adc->base + INGENIC_REG_ADC_ENABLE);
		val &= ~BIT(engine);
		writew(val, adc->base + INGENIC_REG_ADC_ENABLE);
	}

	spin_unlock_irqrestore(&adc->lock, flags);
}

static int ingenic_adc_cell_enable(struct platform_device *pdev)
{
	struct ingenic_adc *adc = dev_get_drvdata(pdev->dev.parent);

	ingenic_adc_enable(adc);
	ingenic_adc_set_enabled(adc, pdev->id, true);

	return 0;
}

static int ingenic_adc_cell_disable(struct platform_device *pdev)
{
	struct ingenic_adc *adc = dev_get_drvdata(pdev->dev.parent);

	ingenic_adc_set_enabled(adc, pdev->id, false);
	ingenic_adc_disable(adc);

	return 0;
}

int adc_write_reg(struct device *dev, uint8_t addr_offset, uint32_t mask, uint32_t val)
{
	struct ingenic_adc *adc = dev_get_drvdata(dev);
	unsigned long flags;
	uint32_t value;

	if (!adc)
		return -ENODEV;
	spin_lock_irqsave(&adc->lock, flags);

	value = readl(adc->base + addr_offset);
	value &= ~mask;
	value |= val;
	writel(value, adc->base + addr_offset);
	spin_unlock_irqrestore(&adc->lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(adc_write_reg);

uint32_t adc_read_reg(struct device *dev, uint8_t addr_offset)
{
	struct ingenic_adc *adc = dev_get_drvdata(dev);
	unsigned long flags;
	uint32_t ret;

	if (!adc)
		return -ENODEV;
	spin_lock_irqsave(&adc->lock, flags);
	ret = readl(adc->base + addr_offset);
	spin_unlock_irqrestore(&adc->lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(adc_read_reg);

static void ingenic_adc_clk_div(struct ingenic_adc *adc, const unsigned char clkdiv,
		const unsigned char clkdiv_us, const unsigned short clkdiv_ms)
{
	unsigned int val;

	val = clkdiv | (clkdiv_us << 8) | (clkdiv_ms << 16);
	writel(val, adc->base + INGENIC_REG_ADC_CLKDIV);
}

static int ingenic_alloc_aux_resources(struct ingenic_adc *adc)
{
	struct resource *r = NULL;
	unsigned int i = 0;

	adc->aux_res_ptr = kzalloc(sizeof(struct resource) * adc->priv->aux_channels * 2, GFP_KERNEL);
	if (!adc->aux_res_ptr)
		return -ENOMEM;

	for (i = 0; i < adc->priv->aux_channels; i++) {
		r = &adc->aux_res_ptr[i * 2];
		r[0].start = i;
		r[0].flags = IORESOURCE_IRQ;
		r[1].start = INGENIC_REG_ADC_AUX_BASE + 2 * i;
		r[1].end   = INGENIC_REG_ADC_AUX_BASE + 2 * i + 1;
		r[1].flags = IORESOURCE_MEM;
	}
	return 0;
}

static int ingenic_alloc_adc_cells(struct ingenic_adc *adc)
{
	unsigned int i;

	adc->adc_cells = kzalloc(sizeof(struct mfd_cell) * adc->priv->aux_channels, GFP_KERNEL);
	if (!adc->adc_cells)
		return -ENOMEM;

	for (i = 0; i < adc->priv->aux_channels; i++) {
		adc->adc_cells[i].id = i;
		adc->adc_cells[i].name = "ingenic-aux";
		adc->adc_cells[i].num_resources = 2;
		adc->adc_cells[i].resources = &adc->aux_res_ptr[i * 2];
		adc->adc_cells[i].enable = ingenic_adc_cell_enable;
		adc->adc_cells[i].disable = ingenic_adc_cell_disable;
	}
	return 0;
}

static int adc_irq_domain_map(struct irq_domain *d, unsigned int virq, irq_hw_number_t hw)
{
	struct ingenic_adc *adc = d->host_data;

	if (hw == 0)
		adc->irq_base = virq;
	irq_set_chip_data(virq, adc);
	irq_set_chip_and_handler(virq, &ingenic_adc_irq_chip, handle_level_irq);
	return 0;
}

static const struct irq_domain_ops ingenic_adc_irq_domain_ops = {
	.map = adc_irq_domain_map,
	.xlate = irq_domain_xlate_onetwocell,
};

static int setup_adc_irq(struct ingenic_adc *adc, struct device_node *np)
{
	int i, ret;

	adc->irq = irq_of_parse_and_map(np, 0);
	if (!adc->irq)
		return -EINVAL;

	adc->irq_domain = irq_domain_add_linear(np, adc->priv->aux_channels,
						&ingenic_adc_irq_domain_ops, (void *)adc);
	if (!adc->irq_domain)
		return -ENOMEM;

	for (i = 0; i < adc->priv->aux_channels; i++) {
		ret = irq_create_mapping(adc->irq_domain, i);
		if (ret < 0)
			return ret;
	}
	irq_set_handler_data(adc->irq, adc);
	irq_set_chained_handler(adc->irq, ingenic_adc_irq_demux);

	return 0;
}

static int ingenic_adc_probe(struct platform_device *pdev)
{
	int ret;
	struct ingenic_adc *adc;
	struct device_node *np;
	struct resource *mem_base;
	const struct of_device_id *match;
	unsigned char clkdiv, clkdiv_us;
	unsigned short clkdiv_ms;

	np = pdev->dev.of_node;

	adc = kzalloc(sizeof(*adc), GFP_KERNEL);
	if (!adc) {
		dev_err(&pdev->dev, "Failed to allocate driver structure\n");
		return -ENOMEM;
	}

	match = of_match_node(sadc_match, pdev->dev.of_node);
	if (!match) {
		ret = -ENODEV;
		goto err_free;
	}

	adc->priv = match->data;

	adc->irq = platform_get_irq(pdev, 0);
	if (adc->irq < 0) {
		ret = adc->irq;
		dev_err(&pdev->dev, "Failed to get platform irq: %d\n", ret);
		goto err_free;
	}

	mem_base = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!mem_base) {
		ret = -ENOENT;
		dev_err(&pdev->dev, "Failed to get platform mmio resource\n");
		goto err_free;
	}

	/*
	 * Reserve control/status registers [0x00..0x0f] without colliding with
	 * aux child resources at [0x10..0x1b], while mapping the full SADC block
	 * so ADCLK (0x20), ADSTB (0x24), and ADRETM (0x28) are mapped safely.
	 */
	adc->mem = request_mem_region(mem_base->start, INGENIC_REG_ADC_AUX_BASE, pdev->name);
	if (!adc->mem) {
		ret = -EBUSY;
		dev_err(&pdev->dev, "Failed to request mmio memory region\n");
		goto err_free;
	}

	adc->base = ioremap(mem_base->start, resource_size(mem_base));
	if (!adc->base) {
		ret = -EBUSY;
		dev_err(&pdev->dev, "Failed to ioremap mmio memory\n");
		goto err_release_mem_region;
	}

	adc->clk = clk_get(&pdev->dev, "gate_sadc");
	if (IS_ERR(adc->clk)) {
		ret = PTR_ERR(adc->clk);
		dev_err(&pdev->dev, "Failed to get clock: %d\n", ret);
		goto err_iounmap;
	}

	spin_lock_init(&adc->lock);
	mutex_init(&adc->power_lock);
	adc->power_ref = 0;

	ret = ingenic_alloc_aux_resources(adc);
	if (ret < 0) {
		dev_err(&pdev->dev, "Failed to allocate aux resources: %d\n", ret);
		goto err_clk_put;
	}

	ret = ingenic_alloc_adc_cells(adc);
	if (ret < 0) {
		dev_err(&pdev->dev, "Failed to allocate adc cells: %d\n", ret);
		goto err_clk_put;
	}

	ret = setup_adc_irq(adc, np);
	if (ret < 0) {
		dev_err(&pdev->dev, "Failed to setup adc irq: %d\n", ret);
		goto err_clk_put;
	}

	platform_set_drvdata(pdev, adc);

	clk_prepare_enable(adc->clk);

	/* Ensure PHY soft-reset is released, mask all IRQs, clear pending flags */
	writel(INGENIC_ADCFG_RST_RELEASE, adc->base + INGENIC_REG_ADC_CONFIG);
	writew(INGENIC_ADENA_POWER_DOWN, adc->base + INGENIC_REG_ADC_ENABLE);
	writeb(0xff, adc->base + INGENIC_REG_ADC_CTRL);
	writeb(0x3f, adc->base + INGENIC_REG_ADC_STATUS);

	clkdiv = CLKDIV - 1;
	clkdiv_us = CLKDIV_US - 1;
	clkdiv_ms = CLKDIV_MS - 1;

	ingenic_adc_clk_div(adc, clkdiv, clkdiv_us, clkdiv_ms);

#ifdef CONFIG_SADC_DUMP
	ret = sysfs_create_group(&pdev->dev.kobj, &sadc_debug_attr_group);
	if (ret)
		dev_warn(&pdev->dev, "device create sysfs group failed: %d\n", ret);
#endif

	ret = mfd_add_devices(&pdev->dev, 0, adc->adc_cells, adc->priv->aux_channels,
			      mem_base, adc->irq_base, NULL);
	if (ret < 0) {
		dev_err(&pdev->dev, "Failed to add mfd devices: %d\n", ret);
		goto err_mfd;
	}

	dev_info(&pdev->dev, "ingenic SADC core ready (%u aux channels)\n",
		 adc->priv->aux_channels);
	return 0;

err_mfd:
#ifdef CONFIG_SADC_DUMP
	sysfs_remove_group(&pdev->dev.kobj, &sadc_debug_attr_group);
#endif
	clk_disable_unprepare(adc->clk);
	irq_set_chained_handler_and_data(adc->irq, NULL, NULL);
	if (adc->irq_domain)
		irq_domain_remove(adc->irq_domain);
err_clk_put:
	clk_put(adc->clk);
err_iounmap:
	platform_set_drvdata(pdev, NULL);
	iounmap(adc->base);
err_release_mem_region:
	release_mem_region(adc->mem->start, resource_size(adc->mem));
err_free:
	kfree(adc->aux_res_ptr);
	kfree(adc->adc_cells);
	kfree(adc);
	return ret;
}

static int ingenic_adc_remove(struct platform_device *pdev)
{
	struct ingenic_adc *adc = platform_get_drvdata(pdev);

	mfd_remove_devices(&pdev->dev);
#ifdef CONFIG_SADC_DUMP
	sysfs_remove_group(&pdev->dev.kobj, &sadc_debug_attr_group);
#endif
	writew(INGENIC_ADENA_POWER_DOWN, adc->base + INGENIC_REG_ADC_ENABLE);
	clk_disable_unprepare(adc->clk);

	irq_set_chained_handler_and_data(adc->irq, NULL, NULL);
	if (adc->irq_domain)
		irq_domain_remove(adc->irq_domain);

	iounmap(adc->base);
	release_mem_region(adc->mem->start, resource_size(adc->mem));

	clk_put(adc->clk);
	platform_set_drvdata(pdev, NULL);

	kfree(adc->aux_res_ptr);
	kfree(adc->adc_cells);
	kfree(adc);

	return 0;
}

static const struct ingenic_adc_priv x1600_adc_priv[] = {
	{ .aux_channels = 4, },
};
static const struct ingenic_adc_priv x2000_adc_priv[] = {
	{ .aux_channels = 6, },
};
static const struct ingenic_adc_priv x2500_adc_priv[] = {
	{ .aux_channels = 4, },
};
static const struct ingenic_adc_priv x2100_adc_priv[] = {
	{ .aux_channels = 6, },
};
static const struct ingenic_adc_priv m300_adc_priv[] = {
	{ .aux_channels = 6, },
};

static const struct of_device_id sadc_match[] = {
	{ .compatible = "ingenic,x2000-sadc", .data = (void *)&x2000_adc_priv },
	{ .compatible = "ingenic,x2500-sadc", .data = (void *)&x2500_adc_priv },
	{ .compatible = "ingenic,x1600-sadc", .data = (void *)&x1600_adc_priv },
	{ .compatible = "ingenic,x2100-sadc", .data = (void *)&x2100_adc_priv },
	{ .compatible = "ingenic,m300-sadc",  .data = (void *)&m300_adc_priv },
	{},
};
MODULE_DEVICE_TABLE(of, sadc_match);

struct platform_driver ingenic_adc_driver = {
	.probe	= ingenic_adc_probe,
	.remove	= ingenic_adc_remove,
	.driver = {
		.name	= "ingenic-adc",
		.owner	= THIS_MODULE,
		.of_match_table = sadc_match,
	},
};

static int __init ingenic_adc_init(void)
{
	return platform_driver_register(&ingenic_adc_driver);
}
#ifdef MODULE
module_init(ingenic_adc_init);
#else
fs_initcall(ingenic_adc_init);
#endif

static void __exit ingenic_adc_exit(void)
{
	platform_driver_unregister(&ingenic_adc_driver);
}
module_exit(ingenic_adc_exit);

MODULE_DESCRIPTION("ingenic SOC ADC driver");
MODULE_AUTHOR("Guo Xu<xu.guo@ingenic.com>");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:T15-adc");
