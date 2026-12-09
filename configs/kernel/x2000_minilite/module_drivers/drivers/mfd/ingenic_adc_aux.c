/**
 * drivers/mfd/ingenic_adc_aux.c
 *
 * aux0..aux5 channels voltage sample interface for Ingenic SoC
 *
 * Copyright(C)2012 Ingenic Semiconductor Co., LTD.
 * http://www.ingenic.cn
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License.
 */

#include <linux/err.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/cdev.h>
#include <linux/spinlock.h>
#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/capability.h>
#include <linux/proc_fs.h>
#include <linux/mfd/core.h>
#include <linux/vmalloc.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/mfd/ingenic_adc.h>

#include <irq.h>

#ifdef CONFIG_SADC_AUX_VERF_3V3
static unsigned int VREF_ADC = 3300;
#else
static unsigned int VREF_ADC = 1800;
#endif

#ifdef CONFIG_SADC_AUX_12BIT
#define AUXCONST	4096
#define AUX_VOLT_LOW	0xfffU
#define AUX_VOLT_HIGH	0xfff0000U
#else
#define AUXCONST	1024
#define AUX_VOLT_LOW	0x3ffU
#define AUX_VOLT_HIGH	0x3ff0000U
#endif

#define INGENIC_SADC_MAX_AUX	6

#define ADC_MAGIC_NUMBER	'A'
#define ADC_ENABLE		_IO(ADC_MAGIC_NUMBER, 11)
#define ADC_DISABLE		_IO(ADC_MAGIC_NUMBER, 22)
#define ADC_SET_VREF		_IOW(ADC_MAGIC_NUMBER, 33, unsigned int)

#ifndef BITS_H2L
#define BITS_H2L(msb, lsb)  ((0xFFFFFFFF >> (32-((msb)-(lsb)+1))) << (lsb))
#endif

struct ingenic_adc_aux {
	struct platform_device *pdev;

	struct resource *mem;
	void __iomem *base;

	int irq;
	int channel;

	const struct mfd_cell *cell;

	unsigned int voltage;

	struct mutex lock;
	struct completion read_completion;

	char name[24];
	struct miscdevice mdev;
};

struct ingenic_adc_aux_file {
	struct ingenic_adc_aux *adc_aux;
	unsigned int enable_count;
	struct mutex lock;
};

enum aux_ch {
	SADC_AUX0,
	SADC_AUX1,
	SADC_AUX2,
	SADC_AUX3,
	SADC_AUX4,
	SADC_AUX5,
};

static struct ingenic_adc_aux *g_sadc_aux_devs[INGENIC_SADC_MAX_AUX];
static DEFINE_MUTEX(g_sadc_devs_lock);

static irqreturn_t ingenic_adc_aux_irq_handler(int irq, void *devid)
{
	struct ingenic_adc_aux *aux = (struct ingenic_adc_aux *)devid;

	complete(&aux->read_completion);

	return IRQ_HANDLED;
}

static int ingenic_adc_aux_suspend(struct platform_device *pdev, pm_message_t state)
{
	return 0;
}

static int ingenic_adc_aux_resume(struct platform_device *pdev)
{
	return 0;
}

static int ingenic_adc_aux_sample_raw(struct ingenic_adc_aux *aux,
				      unsigned int *raw_out,
				      unsigned int *mv_out)
{
	unsigned long tmp;
	unsigned int raw = 0;
	unsigned int mv = 0;
	int ch;
	int ret = 0;

	if (!aux)
		return -EINVAL;

	ch = aux->channel;

	mutex_lock(&aux->lock);

	reinit_completion(&aux->read_completion);

	aux->cell->enable(aux->pdev);
	enable_irq(aux->irq);

	tmp = wait_for_completion_timeout(&aux->read_completion,
					  msecs_to_jiffies(200));
	if (tmp > 0) {
		/*
		 * ADATA0/1/2 pack even channels (0,2,4) in bits [9:0] (or [11:0])
		 * and odd channels (1,3,5) in bits [25:16] (or [27:16]).
		 * Masking with AUX_VOLT_LOW guarantees BIT(15) and upper bits are 0.
		 */
		if ((ch & 1) == 0)
			raw = readl(aux->base) & AUX_VOLT_LOW;
		else
			raw = (readl(aux->base - 2) & AUX_VOLT_HIGH) >> 16;
		raw &= AUX_VOLT_LOW;
		mv = (raw * READ_ONCE(VREF_ADC)) / AUXCONST;
		aux->voltage = mv;
	} else {
		ret = -ETIMEDOUT;
	}

	disable_irq(aux->irq);
	aux->cell->disable(aux->pdev);

	mutex_unlock(&aux->lock);

	if (ret < 0)
		return ret;

	if (raw_out)
		*raw_out = raw;
	if (mv_out)
		*mv_out = mv;

	return 0;
}

int ingenic_adc_aux_sample_volt(enum aux_ch channels,
				struct ingenic_adc_aux *ingenic_adc_aux)
{
	unsigned int mv = 0;
	int ret;

	(void)channels;
	ret = ingenic_adc_aux_sample_raw(ingenic_adc_aux, NULL, &mv);
	if (ret < 0)
		return ret;

	return (int)mv;
}
EXPORT_SYMBOL_GPL(ingenic_adc_aux_sample_volt);

int ingenic_sadc_read_raw(int ch, unsigned int *raw_out, unsigned int *mv_out)
{
	struct ingenic_adc_aux *aux;
	int ret;

	if (ch < 0 || ch >= INGENIC_SADC_MAX_AUX)
		return -EINVAL;

	mutex_lock(&g_sadc_devs_lock);
	aux = READ_ONCE(g_sadc_aux_devs[ch]);
	if (!aux) {
		mutex_unlock(&g_sadc_devs_lock);
		return -ENODEV;
	}
	ret = ingenic_adc_aux_sample_raw(aux, raw_out, mv_out);
	mutex_unlock(&g_sadc_devs_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(ingenic_sadc_read_raw);

int ingenic_sadc_read_mv(int ch)
{
	unsigned int mv = 0;
	int ret;

	ret = ingenic_sadc_read_raw(ch, NULL, &mv);
	if (ret < 0)
		return ret;

	return (int)mv;
}
EXPORT_SYMBOL_GPL(ingenic_sadc_read_mv);

int ingenic_adc_aux_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *mdev = filp->private_data;
	struct ingenic_adc_aux *aux;
	struct ingenic_adc_aux_file *af;

	if (!mdev)
		return -ENODEV;
	aux = container_of(mdev, struct ingenic_adc_aux, mdev);

	af = kzalloc(sizeof(*af), GFP_KERNEL);
	if (!af)
		return -ENOMEM;

	af->adc_aux = aux;
	af->enable_count = 0;
	mutex_init(&af->lock);
	filp->private_data = af;
	return 0;
}

int ingenic_adc_aux_release(struct inode *inode, struct file *filp)
{
	struct ingenic_adc_aux_file *af = filp->private_data;
	struct ingenic_adc_aux *adc_aux;

	if (!af)
		return 0;

	mutex_lock(&af->lock);
	adc_aux = af->adc_aux;
	while (af->enable_count > 0) {
		if (adc_aux && adc_aux->cell && adc_aux->cell->disable) {
			mutex_lock(&adc_aux->lock);
			adc_aux->cell->disable(adc_aux->pdev);
			mutex_unlock(&adc_aux->lock);
		}
		af->enable_count--;
	}
	mutex_unlock(&af->lock);

	filp->private_data = NULL;
	kfree(af);
	return 0;
}

ssize_t ingenic_adc_aux_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{
	struct ingenic_adc_aux_file *af = filp->private_data;
	struct ingenic_adc_aux *aux = af ? af->adc_aux : NULL;
	unsigned int mv = 0;
	int ret;

	if (!aux)
		return -ENODEV;
	if (len < sizeof(int))
		return -EINVAL;

	ret = ingenic_adc_aux_sample_raw(aux, NULL, &mv);
	if (ret < 0) {
		dev_err(&aux->pdev->dev, "ingenic_adc_aux read error: %d\n", ret);
		return ret;
	}

	if (copy_to_user(buf, &mv, sizeof(int)))
		return -EFAULT;

	return sizeof(int);
}

static long ingenic_adc_aux_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	int ret = 0;
	unsigned int vref;
	struct ingenic_adc_aux_file *af = filp->private_data;
	struct ingenic_adc_aux *adc_aux = af ? af->adc_aux : NULL;

	if (!adc_aux)
		return -ENODEV;

	if (_IOC_TYPE(cmd) == ADC_MAGIC_NUMBER) {
		switch (cmd) {
		case ADC_ENABLE:
			if (!capable(CAP_SYS_ADMIN))
				return -EPERM;
			mutex_lock(&af->lock);
			if (af->enable_count == UINT_MAX) {
				mutex_unlock(&af->lock);
				return -EOVERFLOW;
			}
			mutex_lock(&adc_aux->lock);
			ret = adc_aux->cell->enable(adc_aux->pdev);
			mutex_unlock(&adc_aux->lock);
			if (!ret)
				af->enable_count++;
			mutex_unlock(&af->lock);
			break;
		case ADC_DISABLE:
			if (!capable(CAP_SYS_ADMIN))
				return -EPERM;
			mutex_lock(&af->lock);
			if (af->enable_count == 0) {
				mutex_unlock(&af->lock);
				return -EINVAL;
			}
			mutex_lock(&adc_aux->lock);
			ret = adc_aux->cell->disable(adc_aux->pdev);
			mutex_unlock(&adc_aux->lock);
			if (!ret)
				af->enable_count--;
			mutex_unlock(&af->lock);
			break;
		case ADC_SET_VREF:
			if (!capable(CAP_SYS_ADMIN))
				return -EPERM;
			if (copy_from_user(&vref, (void __user *)arg, sizeof(vref)))
				return -EFAULT;
			if (vref == 0 || vref > 5000)
				return -EINVAL;
			WRITE_ONCE(VREF_ADC, vref);
			dev_info(&adc_aux->pdev->dev, "VREF_ADC=%u\n", vref);
			break;
		default:
			ret = -ENOTTY;
			dev_warn(&adc_aux->pdev->dev, "%s: unsupported ioctl cmd 0x%x\n",
				 __func__, cmd);
			break;
		}
	} else {
		ret = -ENOTTY;
	}

	return ret;
}

static const struct file_operations ingenic_adc_aux_fops = {
	.owner		= THIS_MODULE,
	.open		= ingenic_adc_aux_open,
	.release	= ingenic_adc_aux_release,
	.read		= ingenic_adc_aux_read,
	.unlocked_ioctl	= ingenic_adc_aux_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= ingenic_adc_aux_ioctl,
#endif
};

#ifdef CONFIG_ADC_BASED_KEY_FUN
extern int key_fun_init(struct ingenic_adc_aux *ingenic_adc_aux);
#endif

static int ingenic_adc_aux_probe(struct platform_device *pdev)
{
	int ret = 0;
	struct resource *mem;
	struct ingenic_adc_aux *aux;

	if (pdev->id < 0 || pdev->id >= INGENIC_SADC_MAX_AUX) {
		dev_err(&pdev->dev, "Invalid SADC aux channel id: %d\n", pdev->id);
		return -EINVAL;
	}

	aux = kzalloc(sizeof(*aux), GFP_KERNEL);
	if (!aux) {
		dev_err(&pdev->dev, "Failed to allocate driver structure\n");
		return -ENOMEM;
	}

	aux->pdev = pdev;
	aux->channel = pdev->id;
	mutex_init(&aux->lock);
	init_completion(&aux->read_completion);

	aux->cell = mfd_get_cell(pdev);
	if (!aux->cell) {
		ret = -ENOENT;
		dev_err(&pdev->dev, "Failed to get mfd cell for ingenic_adc_aux!\n");
		goto err_free;
	}

	aux->irq = platform_get_irq(pdev, 0);
	if (aux->irq < 0) {
		ret = aux->irq;
		dev_err(&pdev->dev, "Failed to get platform irq: %d\n", ret);
		goto err_free;
	}

	mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!mem) {
		ret = -ENOENT;
		dev_err(&pdev->dev, "Failed to get platform mmio resource\n");
		goto err_free;
	}

	aux->mem = request_mem_region(mem->start, resource_size(mem), pdev->name);
	if (!aux->mem) {
		ret = -EBUSY;
		dev_err(&pdev->dev, "Failed to request mmio memory region\n");
		goto err_free;
	}

	aux->base = ioremap(aux->mem->start, resource_size(aux->mem));
	if (!aux->base) {
		ret = -ENOMEM;
		dev_err(&pdev->dev, "Failed to ioremap mmio memory\n");
		goto err_release_mem;
	}

	platform_set_drvdata(pdev, aux);

	ret = request_irq(aux->irq, ingenic_adc_aux_irq_handler, 0, pdev->name, aux);
	if (ret) {
		dev_err(&pdev->dev, "Failed to request irq %d: %d\n", aux->irq, ret);
		goto err_iounmap;
	}
	disable_irq(aux->irq);

	/* Persistent name stored inside struct (never a stack dangling pointer) */
	snprintf(aux->name, sizeof(aux->name), "ingenic_adc_aux_%d", pdev->id);
	aux->mdev.minor = MISC_DYNAMIC_MINOR;
	aux->mdev.name = aux->name;
	aux->mdev.fops = &ingenic_adc_aux_fops;

	ret = misc_register(&aux->mdev);
	if (ret < 0) {
		dev_err(&pdev->dev, "misc_register %s failed: %d\n", aux->name, ret);
		goto err_free_irq;
	}

	mutex_lock(&g_sadc_devs_lock);
	WRITE_ONCE(g_sadc_aux_devs[aux->channel], aux);
	mutex_unlock(&g_sadc_devs_lock);

#ifdef CONFIG_ADC_BASED_KEY_FUN
	if (!strcmp(aux->name, "ingenic_adc_aux_1"))
		key_fun_init(aux);
#endif

	dev_info(&pdev->dev, "ingenic sadc aux%d (/dev/%s) ready\n",
		 pdev->id, aux->name);
	return 0;

err_free_irq:
	free_irq(aux->irq, aux);
err_iounmap:
	platform_set_drvdata(pdev, NULL);
	iounmap(aux->base);
err_release_mem:
	release_mem_region(aux->mem->start, resource_size(aux->mem));
err_free:
	kfree(aux);
	return ret;
}

static int ingenic_adc_aux_remove(struct platform_device *pdev)
{
	struct ingenic_adc_aux *aux = platform_get_drvdata(pdev);

	if (!aux)
		return 0;

	mutex_lock(&g_sadc_devs_lock);
	WRITE_ONCE(g_sadc_aux_devs[aux->channel], NULL);
	mutex_unlock(&g_sadc_devs_lock);
	misc_deregister(&aux->mdev);
	free_irq(aux->irq, aux);
	iounmap(aux->base);
	release_mem_region(aux->mem->start, resource_size(aux->mem));
	platform_set_drvdata(pdev, NULL);
	kfree(aux);

	return 0;
}

static struct platform_driver ingenic_adc_aux_driver = {
	.probe		= ingenic_adc_aux_probe,
	.remove		= ingenic_adc_aux_remove,
	.driver = {
		.name	= "ingenic-aux",
		.owner	= THIS_MODULE,
	},
	.suspend	= ingenic_adc_aux_suspend,
	.resume		= ingenic_adc_aux_resume,
};

static int __init ingenic_adc_aux_init(void)
{
	return platform_driver_register(&ingenic_adc_aux_driver);
}

static void __exit ingenic_adc_aux_exit(void)
{
	platform_driver_unregister(&ingenic_adc_aux_driver);
}

#ifdef MODULE
module_init(ingenic_adc_aux_init);
#else
fs_initcall(ingenic_adc_aux_init);
#endif
module_exit(ingenic_adc_aux_exit);

MODULE_ALIAS("platform:ingenic-aux");
MODULE_AUTHOR("Guo Xu<xu.guo@ingenic.com>");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ingenic adc aux sample driver");
