/*
 *  Copyright (C) 2017, bo.liu <bo.liu@ingenic.com>
 *  ingenic Watchdog driver
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under  the terms of the GNU General  Public License as published by the
 *  Free Software Foundation;  either version 2 of the License, or (at your
 *  option) any later version.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  675 Mass Ave, Cambridge, MA 02139, USA.
 *
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/watchdog.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/io.h>
#include <linux/device.h>
#include <linux/clk.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include "ingenic_wdt.h"

#define IRQ_SWITCH	0
//#define WDT_DEBUG

static void wdt_set_half_and_full(struct ingenic_wdt_drvdata *drvdata,
				  unsigned int value, char ch);

static bool nowayout = WATCHDOG_NOWAYOUT;
module_param(nowayout, bool, 0);
MODULE_PARM_DESC(nowayout,
		 "Watchdog cannot be stopped once started (default="
		 __MODULE_STRING(WATCHDOG_NOWAYOUT) ")");

static unsigned int heartbeat = DEFAULT_HEARTBEAT;
module_param(heartbeat, uint, 0);
MODULE_PARM_DESC(heartbeat,
		"Watchdog heartbeat period in seconds from 1 to "
		__MODULE_STRING(MAX_HEARTBEAT) ", default "
		__MODULE_STRING(DEFAULT_HEARTBEAT));

static int ingenic_restart_handler(struct notifier_block *this, unsigned long mode,
		void *cmd)
{
	struct ingenic_wdt_drvdata *drvdata = container_of(this,
			struct ingenic_wdt_drvdata, restart_handler);

	writeb(0x0, drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE);
	writel(INGENIC_WDT_TIMER_MASK, drvdata->base + INGENIC_REG_WDT_TIMER_MASK_SET);
	writel(INGENIC_WDT_TIMER_STOP, drvdata->base + INGENIC_REG_WDT_TIMER_STOP_CLR);
	writel(INGENIC_WDT_TIMER_FLAG, drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);
	writew(0, drvdata->base + INGENIC_REG_WDT_TIMER_COUNTER);
	writew(INGENIC_WDT_CLOCK_RTC | INGENIC_WDT_CLOCK_CLRZ,
	       drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
	wdt_set_half_and_full(drvdata, 0xa0, 'F');
	writeb(0x1, drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE);

	return NOTIFY_DONE;
}

#ifdef WDT_DEBUG
static void ingenic_wdt_pr_debug(struct ingenic_wdt_drvdata *drvdata)
{
	printk("\n*********************************************\n");
	printk("half-full addr %08x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_TIMER_DATA),
	       readl(drvdata->base + INGENIC_REG_WDT_TIMER_DATA));
	printk("enable    addr %x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE),
	       readl(drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE));
	printk("counter   addr %x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_TIMER_COUNTER),
	       readl(drvdata->base + INGENIC_REG_WDT_TIMER_COUNTER));
	printk("control   addr %x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL),
	       readl(drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL));
	printk("flag      addr %x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_RD),
	       readl(drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_RD));
	printk("mask      addr %x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_TIMER_MASK_RD),
	       readl(drvdata->base + INGENIC_REG_WDT_TIMER_MASK_RD));
	printk("stop      addr %x value is %08x\n",
	       (unsigned int)(drvdata->base + INGENIC_REG_WDT_TIMER_STOP_RD),
	       readl(drvdata->base + INGENIC_REG_WDT_TIMER_STOP_RD));
	printk("\n*********************************************\n");
}
#endif

#if IRQ_SWITCH
static irqreturn_t ingenic_wdt_interrupt(int irq, void *dev_id)
{
	struct ingenic_wdt_drvdata *drvdata = (struct ingenic_wdt_drvdata *)(dev_id);

	if (readl(drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_RD) & INGENIC_WDT_TIMER_FLAG) {
		u16 tcsr;

		writel(INGENIC_WDT_TIMER_FLAG,
		       drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);
		tcsr = readw(drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
		writew(tcsr | INGENIC_WDT_CLOCK_CLRZ,
		       drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
	}
	return IRQ_HANDLED;
}
#endif

static unsigned int ingenic_wdt_clk_rate(struct ingenic_wdt_drvdata *drvdata)
{
	unsigned long rate = clk_get_rate(drvdata->wdt_clk);

	return rate ? (unsigned int)rate : 32768U;
}

static int ingenic_wdt_ping(struct watchdog_device *wdt_dev)
{
	struct ingenic_wdt_drvdata *drvdata = watchdog_get_drvdata(wdt_dev);
	u16 tcsr;

	tcsr = readw(drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
	writew(tcsr | INGENIC_WDT_CLOCK_CLRZ,
	       drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
	return 0;
}

static void wdt_set_half_and_full(struct ingenic_wdt_drvdata *drvdata,
				  unsigned int value, char ch)
{
	u32 tmp;

	if (value > INGENIC_WDT_FULL_MAX)
		value = INGENIC_WDT_FULL_MAX;
	tmp = readl(drvdata->base + INGENIC_REG_WDT_TIMER_DATA);
	if (ch == 'H') {
		tmp &= ~(INGENIC_WDT_FULL_MAX << INGENIC_WDT_OFFSET_16);
		tmp |= value << INGENIC_WDT_OFFSET_16;
	}
	if (ch == 'F') {
		tmp &= ~(INGENIC_WDT_FULL_MAX);
		tmp |= value;
	}
	writel(tmp, drvdata->base + INGENIC_REG_WDT_TIMER_DATA);
}

static void ingenic_wdt_config_hw(struct ingenic_wdt_drvdata *drvdata,
				  unsigned int timeout, bool enable)
{
	unsigned int rtc_clk_rate = ingenic_wdt_clk_rate(drvdata);
	unsigned int timeout_value;
	u16 clock_div = INGENIC_WDT_CLOCK_DIV_1024;
	u64 ticks;

	/* Stop counter before updating prescaler or TDR */
	writeb(0x0, drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE);

	/* Prescaler /1024: exact >> 10 avoids 64-bit libgcc division on MIPS32 */
	ticks = ((u64)rtc_clk_rate * (u64)timeout) >> 10;
	if (ticks == 0)
		timeout_value = 1;
	else if (ticks > INGENIC_WDT_FULL_MAX)
		timeout_value = INGENIC_WDT_FULL_MAX;
	else
		timeout_value = (unsigned int)ticks;

#if IRQ_SWITCH
	writel(INGENIC_WDT_TIMER_MASK, drvdata->base + INGENIC_REG_WDT_TIMER_MASK_CLR);
#else
	writel(INGENIC_WDT_TIMER_MASK, drvdata->base + INGENIC_REG_WDT_TIMER_MASK_SET);
#endif
	writel(INGENIC_WDT_TIMER_FLAG, drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);
	writel(INGENIC_WDT_TIMER_STOP, drvdata->base + INGENIC_REG_WDT_TIMER_STOP_CLR);

	/* Full threshold triggers SoC reset; half threshold sets warning flag */
	wdt_set_half_and_full(drvdata, timeout_value, 'F');
	wdt_set_half_and_full(drvdata, (timeout_value * 2) / 3, 'H');

	/* Reset counter and apply prescaler + RTC clock + CLRZ */
	writew(0, drvdata->base + INGENIC_REG_WDT_TIMER_COUNTER);
	writew(clock_div | INGENIC_WDT_CLOCK_RTC | INGENIC_WDT_CLOCK_CLRZ,
	       drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);

	if (enable)
		writeb(0x1, drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE);
}

static int ingenic_wdt_set_timeout(struct watchdog_device *wdt_dev,
		unsigned int new_timeout)
{
	struct ingenic_wdt_drvdata *drvdata = watchdog_get_drvdata(wdt_dev);

	if (drvdata->timeout != new_timeout) {
		ingenic_wdt_config_hw(drvdata, new_timeout,
				      watchdog_active(wdt_dev));
		drvdata->timeout = new_timeout;
	}
	wdt_dev->timeout = new_timeout;

	return 0;
}

static int ingenic_wdt_start(struct watchdog_device *wdt_dev)
{
	struct ingenic_wdt_drvdata *drvdata = watchdog_get_drvdata(wdt_dev);

	ingenic_wdt_config_hw(drvdata, wdt_dev->timeout, true);
	drvdata->timeout = wdt_dev->timeout;

	return 0;
}

static int ingenic_wdt_stop(struct watchdog_device *wdt_dev)
{
	struct ingenic_wdt_drvdata *drvdata = watchdog_get_drvdata(wdt_dev);

	/*
	 * Disable WDT counter without setting TCU_STOP_SET so machine restart
	 * handlers (reset.c) can always trigger WDT reboot cleanly.
	 */
	writeb(0x0, drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE);
	writel(INGENIC_WDT_TIMER_FLAG, drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);

	return 0;
}

static unsigned int ingenic_wdt_get_timeleft(struct watchdog_device *wdt_dev)
{
	struct ingenic_wdt_drvdata *drvdata = watchdog_get_drvdata(wdt_dev);
	unsigned int rtc_clk_rate = ingenic_wdt_clk_rate(drvdata);
	unsigned int prescale_idx, shift;
	u16 full, cnt, tcsr;

	full = readw(drvdata->base + INGENIC_REG_WDT_TIMER_DATA);
	cnt = readw(drvdata->base + INGENIC_REG_WDT_TIMER_COUNTER);
	if (cnt >= full)
		return 0;

	tcsr = readw(drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
	prescale_idx = (tcsr >> INGENIC_WDT_CLOCK_DIV_SHIFT) &
		       INGENIC_WDT_CLOCK_DIV_MAX;
	shift = (prescale_idx <= 5U) ? (prescale_idx * 2U) : 10U;

	return (unsigned int)div_u64((u64)(full - cnt) << shift, rtc_clk_rate);
}

static const struct watchdog_info ingenic_wdt_info = {
	.options = WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE,
	.identity = "ingenic Watchdog",
};

static const struct watchdog_ops ingenic_wdt_ops = {
	.owner = THIS_MODULE,
	.start = ingenic_wdt_start,
	.stop = ingenic_wdt_stop,
	.ping = ingenic_wdt_ping,
	.set_timeout = ingenic_wdt_set_timeout,
	.get_timeleft = ingenic_wdt_get_timeleft,
};


static const struct of_device_id ingenic_wdt_of_matches[] = {
	{ .compatible = "ingenic,watchdog", .data = NULL },
	{},
};
MODULE_DEVICE_TABLE(of, ingenic_wdt_of_matches);

#ifdef CONFIG_PM_SLEEP
static int ingenic_wdt_suspend(struct device *dev)
{
	struct ingenic_wdt_drvdata *drvdata = dev_get_drvdata(dev);

	if (watchdog_active(&drvdata->wdt))
		ingenic_wdt_stop(&drvdata->wdt);
	return 0;
}

static int ingenic_wdt_resume(struct device *dev)
{
	struct ingenic_wdt_drvdata *drvdata = dev_get_drvdata(dev);

	if (watchdog_active(&drvdata->wdt))
		ingenic_wdt_start(&drvdata->wdt);
	return 0;
}

static SIMPLE_DEV_PM_OPS(ingenic_wdt_pm_ops, ingenic_wdt_suspend, ingenic_wdt_resume);
#endif	// CONFIG_PM_SLEEP

static int ingenic_wdt_probe(struct platform_device *pdev)
{
	struct ingenic_wdt_drvdata *drvdata;
	struct watchdog_device *ingenic_wdt;
	struct resource	*res;
	unsigned int rtc_clk_rate, max_timeout;
	int ret;

	drvdata = devm_kzalloc(&pdev->dev, sizeof(struct ingenic_wdt_drvdata),
			GFP_KERNEL);
	if (!drvdata) {
		dev_err(&pdev->dev, "Unable to allocate watchdog device\n");
		return -ENOMEM;
	}

	drvdata->irq = platform_get_irq(pdev, 0);
	if (drvdata->irq < 0) {
		dev_err(&pdev->dev, "no irq for watchdog tick\n");
		return drvdata->irq;
	}

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	drvdata->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(drvdata->base))
		return PTR_ERR(drvdata->base);

	drvdata->wdt_clk = devm_clk_get(&pdev->dev, "mux_wdt");
	if (IS_ERR(drvdata->wdt_clk)) {
		dev_err(&pdev->dev, "cannot find WDT clock\n");
		return PTR_ERR(drvdata->wdt_clk);
	}

#if ((defined CONFIG_SOC_X2600) || (defined CONFIG_SOC_AD100))
	drvdata->tcu_clk = devm_clk_get(&pdev->dev, "gate_tcu0");
#else
	drvdata->tcu_clk = devm_clk_get(&pdev->dev, "gate_tcu");
#endif
	if (IS_ERR(drvdata->tcu_clk)) {
		dev_err(&pdev->dev, "cannot find TCU clock\n");
		return PTR_ERR(drvdata->tcu_clk);
	}

	ret = clk_prepare_enable(drvdata->wdt_clk);
	if (ret)
		return ret;
	ret = clk_prepare_enable(drvdata->tcu_clk);
	if (ret)
		goto err_disable_wdt_clk;

	rtc_clk_rate = ingenic_wdt_clk_rate(drvdata);
	max_timeout = (unsigned int)div_u64((u64)INGENIC_WDT_FULL_MAX << 10, rtc_clk_rate);
	if (max_timeout == 0 || max_timeout > MAX_HEARTBEAT)
		max_timeout = MAX_HEARTBEAT;

	if (heartbeat < 1 || heartbeat > max_timeout)
		heartbeat = DEFAULT_HEARTBEAT;

	ingenic_wdt = &drvdata->wdt;
	ingenic_wdt->info = &ingenic_wdt_info;
	ingenic_wdt->ops = &ingenic_wdt_ops;
	ingenic_wdt->parent = &pdev->dev;
	ingenic_wdt->timeout = heartbeat;
	ingenic_wdt->min_timeout = 1;
	ingenic_wdt->max_timeout = max_timeout;
	watchdog_init_timeout(ingenic_wdt, heartbeat, &pdev->dev);
	watchdog_set_nowayout(ingenic_wdt, nowayout);
	watchdog_stop_on_unregister(ingenic_wdt);
	watchdog_set_drvdata(ingenic_wdt, drvdata);

	drvdata->timeout = 0;

	/* Mask half-timeout IRQ and clear pending flag before registering /dev/watchdog */
	writel(INGENIC_WDT_TIMER_MASK, drvdata->base + INGENIC_REG_WDT_TIMER_MASK_SET);
	writel(INGENIC_WDT_TIMER_FLAG, drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);

	/*
	 * Adopt hardware WDT already armed by U-Boot (ab_boot) so watchdog_core
	 * (CONFIG_WATCHDOG_HANDLE_BOOT_ENABLED=y) feeds it across kernel boot
	 * and slow S20mount e2fsck/mkfs until userspace opens /dev/watchdog.
	 */
	if ((readb(drvdata->base + INGENIC_REG_WDT_COUNTER_ENABLE) &
	     INGENIC_WDT_CLOCK_ENABLE) &&
	    !(readl(drvdata->base + INGENIC_REG_WDT_TIMER_STOP_RD) &
	      INGENIC_WDT_TIMER_STOP)) {
		u16 full = readw(drvdata->base + INGENIC_REG_WDT_TIMER_DATA);
		u16 tcsr = readw(drvdata->base + INGENIC_REG_WDT_TIMER_CONTROL);
		unsigned int prescale_idx =
			(tcsr >> INGENIC_WDT_CLOCK_DIV_SHIFT) &
			INGENIC_WDT_CLOCK_DIV_MAX;
		unsigned int hw_timeout = 0;

		if (full > 0 && prescale_idx <= 5U) {
			hw_timeout = (unsigned int)div_u64(
				((u64)full << (prescale_idx * 2U)) +
				(rtc_clk_rate / 2U),
				rtc_clk_rate);
		}
		if (hw_timeout == 0)
			hw_timeout = DEFAULT_HEARTBEAT;
		hw_timeout = clamp_val(hw_timeout, 1U, ingenic_wdt->max_timeout);

		if (prescale_idx != 5U || hw_timeout < 5U) {
			hw_timeout = clamp_val((unsigned int)DEFAULT_HEARTBEAT,
					       1U, ingenic_wdt->max_timeout);
			ingenic_wdt_config_hw(drvdata, hw_timeout, true);
		} else {
			ingenic_wdt_ping(ingenic_wdt);
		}

		ingenic_wdt->timeout = hw_timeout;
		drvdata->timeout = hw_timeout;
		set_bit(WDOG_HW_RUNNING, &ingenic_wdt->status);
		dev_info(&pdev->dev,
			 "adopted boot-enabled hardware WDT (timeout=%us)\n",
			 hw_timeout);
	}

	ret = watchdog_register_device(&drvdata->wdt);
	if (ret < 0)
		goto err_disable_tcu_clk;

	drvdata->restart_handler.notifier_call = ingenic_restart_handler;
	drvdata->restart_handler.priority = 128;
	ret = register_restart_handler(&drvdata->restart_handler);
	if (ret)
		dev_err(&pdev->dev, "cannot register restart handler\n");

#if IRQ_SWITCH
	ret = request_irq(drvdata->irq, ingenic_wdt_interrupt,
			IRQF_SHARED | IRQF_TRIGGER_LOW, "watchdog-int", drvdata);
	if (ret) {
		dev_err(&pdev->dev, "request_irq error: irq = %d\n", drvdata->irq);
		goto err_unreg_wdt;
	}
	writel(INGENIC_WDT_TIMER_FLAG, drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);
	writel(INGENIC_WDT_TIMER_MASK, drvdata->base + INGENIC_REG_WDT_TIMER_MASK_CLR);
#endif
	platform_set_drvdata(pdev, drvdata);

	dev_info(&pdev->dev, "ingenic watchdog ready (clk=%uHz, max=%us, default=%us)\n",
		 rtc_clk_rate, max_timeout, ingenic_wdt->timeout);
	return 0;

#if IRQ_SWITCH
err_unreg_wdt:
	unregister_restart_handler(&drvdata->restart_handler);
	watchdog_unregister_device(&drvdata->wdt);
#endif
err_disable_tcu_clk:
	clk_disable_unprepare(drvdata->tcu_clk);
err_disable_wdt_clk:
	clk_disable_unprepare(drvdata->wdt_clk);
	return ret;
}

static int ingenic_wdt_remove(struct platform_device *pdev)
{
	struct ingenic_wdt_drvdata *drvdata = platform_get_drvdata(pdev);

	ingenic_wdt_stop(&drvdata->wdt);
	writel(INGENIC_WDT_TIMER_MASK, drvdata->base + INGENIC_REG_WDT_TIMER_MASK_SET);
	writel(INGENIC_WDT_TIMER_FLAG, drvdata->base + INGENIC_REG_WDT_TIMER_FLAG_CLR);
	unregister_restart_handler(&drvdata->restart_handler);
#if IRQ_SWITCH
	free_irq(drvdata->irq, drvdata);
#endif
	watchdog_unregister_device(&drvdata->wdt);
	clk_disable_unprepare(drvdata->tcu_clk);
	clk_disable_unprepare(drvdata->wdt_clk);

	return 0;
}

static struct platform_driver ingenic_wdt_driver = {
	.probe = ingenic_wdt_probe,
	.remove = ingenic_wdt_remove,
	.driver = {
		.name = "ingenic-watchdog",
		.of_match_table = of_match_ptr(ingenic_wdt_of_matches),
#ifdef CONFIG_PM_SLEEP
		.pm = &ingenic_wdt_pm_ops,
#endif
	},
};

module_platform_driver(ingenic_wdt_driver);

MODULE_AUTHOR("bo liu <bo.liu@ingenic.com>");
MODULE_DESCRIPTION("ingenic xburst2 Watchdog Driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS_MISCDEV(WATCHDOG_MINOR);
MODULE_ALIAS("platform:ingenic-wdt");
