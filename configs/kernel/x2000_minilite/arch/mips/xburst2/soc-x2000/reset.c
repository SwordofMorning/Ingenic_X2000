/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */
#include <linux/kernel.h>
#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/hardirq.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irq.h>
#include <linux/smp.h>
#include <linux/tty.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include <linux/kthread.h>
#include <linux/syscore_ops.h>
#include <linux/platform_device.h>
#include <linux/sched/rt.h>
#include <linux/slab.h>
#include <linux/seq_file.h>
#include <linux/module.h>
#include <linux/uaccess.h>

#include <soc/base.h>
#include <soc/cpm.h>
#include <soc/extal.h>

#include <asm/processor.h>
#include <asm/reboot.h>

#include <ingenic_proc.h>

#define RTC_RTCCR		(0x00)	/* rw, 32, 0x00000081 */
#define RTC_RTCSR		(0x04)	/* rw, 32, 0x???????? */
#define RTC_RTCSAR		(0x08)	/* rw, 32, 0x???????? */
#define RTC_RTCGR		(0x0c)	/* rw, 32, 0x0??????? */
#define RTC_HCR			(0x20)  /* rw, 32, 0x00000000 */
#define RTC_HWFCR		(0x24)  /* rw, 32, 0x0000???0 */
#define RTC_HRCR		(0x28)  /* rw, 32, 0x00000??0 */
#define RTC_HWCR		(0x2c)  /* rw, 32, 0x00000008 */
#define RTC_HWRSR		(0x30)  /* rw, 32, 0x00000000 */
#define RTC_HSPR		(0x34)  /* rw, 32, 0x???????? */
#define RTC_WENR		(0x3c)  /* rw, 32, 0x00000000 */
#define RTC_CKPCR		(0x40)  /* rw, 32, 0x00000010 */
#define RTC_OWIPCR		(0x44)  /* rw, 32, 0x00000010 */
#define RTC_PWRONCR		(0x48)  /* rw, 32, 0x???????? */

#define WDT_TCSR		(0x0c)  /* rw, 32, 0x???????? */
#define WDT_TCER		(0x04)  /* rw, 32, 0x???????? */
#define WDT_TDR			(0x00)  /* rw, 32, 0x???????? */
#define WDT_TCNT		(0x08)  /* rw, 32, 0x???????? */

#define TCU_TSSR		(0x2C)  /* Timer Stop Set Register */
#define TCU_TSCR		(0x3C)  /* Timer Stop Clear Register */

#define RTCCR_WRDY		BIT(7)
#define WENR_WEN		BIT(31)

#define RECOVERY_SIGNATURE	(0x001a1a)
#define REBOOT_SIGNATURE	(0x003535)
#define UNMSAK_SIGNATURE	(0x7c0000) /* do not use these bits */

/*
 * PE31 / WKUP_N (SW4 POWER button) is active-low when pressed and pulled up
 * to 1.8V VDDIORTC when released. Poll before entering hibernate so holding
 * the power button through long-press shutdown does not trigger immediate
 * wake-bounce after PWRON drops.
 */
#define GPIO_PE_PIN			(GPIO_IOBASE + 4 * 0x100 + 0x00)
#define POWER_KEY_BIT			BIT(31)
#define POWER_KEY_POLL_STEP_MS		10
#define POWER_KEY_RELEASE_DEBOUNCE_MS	50
#define POWER_KEY_RELEASE_TIMEOUT_MS	15000

static void wait_power_key_release(void)
{
	unsigned int elapsed_ms = 0;
	unsigned int stable_high_ms = 0;
	bool logged = false;

	while (elapsed_ms < POWER_KEY_RELEASE_TIMEOUT_MS) {
		if (inl(GPIO_PE_PIN) & POWER_KEY_BIT) {
			stable_high_ms += POWER_KEY_POLL_STEP_MS;
			if (stable_high_ms >= POWER_KEY_RELEASE_DEBOUNCE_MS)
				return;
		} else {
			if (!logged) {
				pr_info("jz_hibernate: waiting for PE31 power key release...\n");
				logged = true;
			}
			stable_high_ms = 0;
		}
		mdelay(POWER_KEY_POLL_STEP_MS);
		elapsed_ms += POWER_KEY_POLL_STEP_MS;
	}

	pr_warn("jz_hibernate: PE31 still low after %u ms, proceeding to hibernate\n",
		POWER_KEY_RELEASE_TIMEOUT_MS);
}

#define RTC_WAIT_TIMEOUT_US		20000
#define RECOVERY_SIG_MAX_RETRIES	100

static void wdt_start_count(int msecs)
{
	int wdt_clk_hz = JZ_EXTAL / 512;
	int time;

	/*
	 * Ungate TCU APB clock and select EXTAL/512 (24MHz/512 = 46875Hz) on
	 * CPM_OPCR.ERCS so WDT hardware reset always fires even if OSC32K fails.
	 */
	cpm_clear_bit(18, CPM_CLKGR);
	cpm_clear_bit(2, CPM_OPCR);

	time = (wdt_clk_hz / 64) * msecs / 1000;
	if (time <= 0)
		time = 1;
	if (time > 65535)
		time = 65535;

	/* Clear TCU WDT stop bit, then stop WDT_TCER BEFORE changing WDT_TCSR (PM §25.3.6) */
	outl(1 << 16, TCU_IOBASE + TCU_TSCR);
	outl(0, WDT_IOBASE + WDT_TCER);

	outl(0, WDT_IOBASE + WDT_TCNT);		/* counter */
	outl(time, WDT_IOBASE + WDT_TDR);	/* data */
	outl((3 << 3 | 2 << 0 | 1 << 10), WDT_IOBASE + WDT_TCSR);
	outl(1, WDT_IOBASE + WDT_TCER);
}

static void __attribute__((unused)) wdt_stop_count(void)
{
	outl(1 << 16, TCU_IOBASE + TCU_TSCR);
	outl(0, WDT_IOBASE + WDT_TCER);
	outl(0, WDT_IOBASE + WDT_TCNT);		/* counter */
	outl(65535, WDT_IOBASE + WDT_TDR);	/* data */
	outl(1 << 16, TCU_IOBASE + TCU_TSSR);
}

static inline int rtc_wait_wrdy(void)
{
	int timeout = RTC_WAIT_TIMEOUT_US;

	while (!(inl(RTC_IOBASE + RTC_RTCCR) & RTCCR_WRDY)) {
		if (--timeout <= 0)
			return -ETIMEDOUT;
		udelay(1);
	}
	return 0;
}

static inline int rtc_read_reg(int reg, uint32_t *val)
{
	if (rtc_wait_wrdy() < 0) {
		pr_err("reset: RTC read reg 0x%02x WRDY timeout (OSC32K dead?)\n", reg);
		return -ETIMEDOUT;
	}
	*val = inl(RTC_IOBASE + reg);
	return 0;
}

static inline int rtc_write_reg(int reg, uint32_t value)
{
	int timeout;

	if (rtc_wait_wrdy() < 0)
		goto err_timeout;

	outl(0xa55a, (RTC_IOBASE + RTC_WENR));
	if (rtc_wait_wrdy() < 0)
		goto err_timeout;

	timeout = RTC_WAIT_TIMEOUT_US;
	while (!(inl(RTC_IOBASE + RTC_WENR) & WENR_WEN)) {
		if (--timeout <= 0)
			goto err_timeout;
		udelay(1);
	}

	if (rtc_wait_wrdy() < 0)
		goto err_timeout;

	outl(value, (RTC_IOBASE + reg));
	if (rtc_wait_wrdy() < 0)
		goto err_timeout;

	return 0;

err_timeout:
	pr_err("reset: RTC write reg 0x%02x=0x%08x timed out (OSC32K dead?)\n",
	       reg, value);
	return -ETIMEDOUT;
}

/*
 * Function: Keep power for CPU core when reset.
 * So that EPC, tcsm and so on can maintain its status after reset-key pressed.
 */
static inline int reset_keep_power(void)
{
	uint32_t pwroncr = 0;

	if (rtc_read_reg(RTC_PWRONCR, &pwroncr) < 0)
		return -ETIMEDOUT;
	return rtc_write_reg(RTC_PWRONCR, pwroncr & ~(1U << 0));
}

/*
 * RTC_HWFCR[15:5] is an 11-bit field (max 0x7ff = 2047 * 32 / 32768 ~= 1999ms).
 * Clamp x to [0, 2000] ms and cap the 11-bit field to 0x7ff so >2000ms never
 * overflows bit 15 or wraps the wakeup glitch filter.
 */
#define HWFCR_CLAMP_MS(x)	((x) < 0 ? 0U : ((x) > 2000 ? 2000U : (unsigned int)(x)))
#define HWFCR_TICKS(x)		((HWFCR_CLAMP_MS(x) * 1024U) / 1000U)
#define HWFCR_WAIT_TIME(x)	(((HWFCR_TICKS(x) > 0x7ffU ? 0x7ffU : HWFCR_TICKS(x))) << 5)
#define HRCR_WAIT_TIME(x)	(((((x) < 0 ? 0 : ((x) > 1875 ? 1875 : (x))) / 125) & 0xf) << 11)

void jz_wdt_restart(char *command);

static atomic_t hibernate_entered = ATOMIC_INIT(0);

void jz_hibernate(void)
{
	uint32_t rtc_rtccr = 0, rtc_hwcr = 0;

	/*
	 * Prevent concurrent SMP entry into RTC hibernate sequence (MIPS
	 * machine_power_off() calls pm_power_off() before smp_send_stop(),
	 * and a hard fallback timer could otherwise race on another CPU).
	 */
	if (atomic_xchg(&hibernate_entered, 1) != 0) {
		local_irq_disable();
		for (;;)
			cpu_relax();
	}

#ifdef CONFIG_SMP
	if (!irqs_disabled() && !in_interrupt()) {
		preempt_disable();
		smp_send_stop();
	}
#endif
	local_irq_disable();

	/*
	 * Disarm hardware WDT before polling PE31 release (up to 15s) so an
	 * active watchdog cannot trigger a reboot during power-off.
	 */
	cpm_clear_bit(18, CPM_CLKGR);
	outl(1 << 16, TCU_IOBASE + TCU_TSCR);
	outl(0, WDT_IOBASE + WDT_TCER);

	/* Wait until PE31 (POWER key) is released + 50ms stable high debounce */
	wait_power_key_release();

	/* Set minimum wakeup_n pin low-level assertion time for wakeup: 1000ms */
	if (rtc_write_reg(RTC_HWFCR, HWFCR_WAIT_TIME(1000)) < 0)
		goto fallback_wdt;

	/* Set reset pin low-level assertion time after wakeup: must > 60ms */
	if (rtc_write_reg(RTC_HRCR, HRCR_WAIT_TIME(125)) < 0)
		goto fallback_wdt;

	/* Clear wakeup status register */
	if (rtc_write_reg(RTC_HWRSR, 0x0) < 0)
		goto fallback_wdt;

	/* Keep EPDET enabled and preserve EALM if a wake alarm was armed */
	if (rtc_read_reg(RTC_HWCR, &rtc_hwcr) < 0)
		goto fallback_wdt;
	rtc_hwcr &= 0x1U;
	if (rtc_write_reg(RTC_HWCR, (0x5aa5a5aU << 3) | rtc_hwcr) < 0)
		goto fallback_wdt;

	if (rtc_read_reg(RTC_RTCCR, &rtc_rtccr) < 0)
		goto fallback_wdt;
	rtc_rtccr |= 0x1U << 0;
	if (rtc_write_reg(RTC_RTCCR, rtc_rtccr) < 0)
		goto fallback_wdt;

	/* Put CPU to hibernate mode */
	if (rtc_write_reg(RTC_HCR, 0x1) < 0)
		goto fallback_wdt;

	mdelay(200);

fallback_wdt:
	pr_emerg("%s: RTC hibernate did not power off (HCR=0x%08x), triggering WDT reset!\n",
		 __func__, inl(RTC_IOBASE + RTC_HCR));
	jz_wdt_restart(NULL);
}

void jz_wdt_restart(char *command)
{
	int retries = RECOVERY_SIG_MAX_RETRIES;

#ifdef CONFIG_SMP
	if (!irqs_disabled() && !in_interrupt()) {
		preempt_disable();
		smp_send_stop();
	}
#endif
	local_irq_disable();

	printk("Restarting after 4 ms\n");
	if ((command != NULL) && !strcmp(command, "recovery")) {
		while (cpm_inl(CPM_CPPSR) != RECOVERY_SIGNATURE && --retries > 0) {
			cpm_outl(0x5a5a, CPM_CPSPPR);
			cpm_outl(RECOVERY_SIGNATURE, CPM_CPPSR);
			cpm_outl(0x0, CPM_CPSPPR);
			udelay(100);
		}
		if (retries <= 0)
			pr_warn("jz_wdt_restart: timed out setting RECOVERY_SIGNATURE\n");
	} else {
		cpm_outl(0x5a5a, CPM_CPSPPR);
		cpm_outl(REBOOT_SIGNATURE, CPM_CPPSR);
		cpm_outl(0x0, CPM_CPSPPR);
	}

	wdt_start_count(4);
	mdelay(200);
	pr_emerg("jz_wdt_restart: waiting for WDT reset...\n");
	for (;;)
		cpu_relax();
}

static void hibernate_restart(void)
{
	uint32_t rtc_rtcsr = 0, rtc_rtccr = 0;

#ifdef CONFIG_SMP
	if (!irqs_disabled() && !in_interrupt()) {
		preempt_disable();
		smp_send_stop();
	}
#endif
	local_irq_disable();

	cpm_clear_bit(18, CPM_CLKGR);
	outl(1 << 16, TCU_IOBASE + TCU_TSCR);
	outl(0, WDT_IOBASE + WDT_TCER);

	if (rtc_read_reg(RTC_RTCSR, &rtc_rtcsr) < 0 ||
	    rtc_read_reg(RTC_RTCCR, &rtc_rtccr) < 0)
		goto fallback_wdt;

	if (rtc_write_reg(RTC_RTCSAR, rtc_rtcsr + 5) < 0)
		goto fallback_wdt;
	rtc_rtccr &= ~(1U << 4 | 1U << 1);
	rtc_rtccr |= 0x3U << 2;
	if (rtc_write_reg(RTC_RTCCR, rtc_rtccr) < 0)
		goto fallback_wdt;

	/* Clear reset status */
	cpm_outl(0, CPM_RSR);

	/* Set minimum wakeup_n pin low-level assertion time for wakeup: 1000ms */
	if (rtc_write_reg(RTC_HWFCR, HWFCR_WAIT_TIME(1000)) < 0)
		goto fallback_wdt;

	/* Set reset pin low-level assertion time after wakeup: must > 60ms */
	if (rtc_write_reg(RTC_HRCR, HRCR_WAIT_TIME(125)) < 0)
		goto fallback_wdt;

	/* Clear wakeup status register */
	if (rtc_write_reg(RTC_HWRSR, 0x0) < 0)
		goto fallback_wdt;

	if (rtc_write_reg(RTC_HWCR, 0x1) < 0)
		goto fallback_wdt;

	if (rtc_read_reg(RTC_RTCCR, &rtc_rtccr) < 0)
		goto fallback_wdt;
	rtc_rtccr |= 0x1U << 0;
	if (rtc_write_reg(RTC_RTCCR, rtc_rtccr) < 0)
		goto fallback_wdt;

	/* Put CPU to hibernate mode */
	if (rtc_write_reg(RTC_HCR, 0x1) < 0)
		goto fallback_wdt;

	mdelay(200);

fallback_wdt:
	pr_emerg("%s: RTC hibernate restart failed (HCR=0x%08x), triggering WDT reset!\n",
		 __func__, inl(RTC_IOBASE + RTC_HCR));
	jz_wdt_restart(NULL);
}

#ifdef CONFIG_HIBERNATE_RESET
void jz_hibernate_restart(char *command)
{
	local_irq_disable();

	if ((command != NULL) && !strcmp(command, "recovery"))
		jz_wdt_restart(command);

	hibernate_restart();
}
#endif

int __init reset_init(void)
{
	pm_power_off = jz_hibernate;
#ifdef CONFIG_HIBERNATE_RESET
	_machine_restart = jz_hibernate_restart;
#else
	_machine_restart = jz_wdt_restart;
#endif
	return 0;
}
arch_initcall(reset_init);

/* ============================reset proc=================================== */
struct wdt_reset {
	unsigned int stop;
	unsigned int msecs;
	unsigned int count;
};

static char *reset_command[] = { "wdt", "hibernate", "recovery", "poweroff" };

static int reset_show(struct seq_file *filq, void *v)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(reset_command); i++)
		seq_printf(filq, "%s\t", reset_command[i]);
	seq_printf(filq, "\n");

	return 0;
}

static int reset_write(struct file *file, const char __user *buffer,
		       size_t usize, loff_t *off)
{
	char kbuf[32];
	size_t len;
	int command_size = ARRAY_SIZE(reset_command);
	int i;

	if (usize == 0)
		return -EINVAL;

	len = min(usize, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buffer, len))
		return -EFAULT;
	kbuf[len] = '\0';

	for (i = 0; i < command_size; i++) {
		if (!strncmp(kbuf, reset_command[i], strlen(reset_command[i])))
			break;
	}
	if (i == command_size)
		return -EINVAL;

	local_irq_disable();
	switch (i) {
	case 0:
		jz_wdt_restart(NULL);
		break;
	case 1:
		hibernate_restart();
		break;
	case 2:
		jz_wdt_restart("recovery");
		break;
	case 3:
		jz_hibernate();
		break;
	default:
		printk("not support command %d\n", i);
		break;
	}

	return usize;
}

static struct jz_single_file_ops reset_proc_fops = {
	.read = reset_show,
	.write = reset_write,
};
/* ============================reset proc end=============================== */

static int __init init_reset(void)
{
	struct wdt_reset *wdt;
	struct proc_dir_entry *p, *res;

	wdt = kmalloc(sizeof(struct wdt_reset), GFP_KERNEL);
	if (!wdt)
		return -ENOMEM;

	wdt->count = 0;
	wdt->msecs = 3000;
	wdt->stop = 1;

	p = jz_proc_mkdir("reset");
	if (!p) {
		pr_warn("create_proc_entry for common reset failed.\n");
		kfree(wdt);
		return -ENODEV;
	}

	res = jz_proc_create_data("reset", 0444, p, &reset_proc_fops, wdt);
	if (!res) {
		kfree(wdt);
		return -ENOMEM;
	}

	return 0;
}
module_init(init_reset);
