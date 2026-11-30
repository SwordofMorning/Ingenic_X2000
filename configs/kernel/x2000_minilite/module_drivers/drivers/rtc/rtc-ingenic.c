/* drivers/rtc/rtc-ingenic.c
 *
 * Real Time Clock interface for Ingenic SoC (X2000 Mini-Lite).
 * Includes battery-backed 0xA5+CRC8 NVRAM persistence in RTC_HSPR,
 * RTC_RTCGR crystal ppm calibration, HWFCR 1000ms wakeup filter, and
 * full /sys/devices/platform/hisi_rtc/ compatibility for rtc_test.
 *
 * Copyright (C) 2015 Ingenic Semiconductor Co., Ltd.
 *	http://www.ingenic.com
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/rtc.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/clk.h>
#include <linux/capability.h>
#include <linux/bitops.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>

#include "rtc-ingenic.h"

#define HISI_RTC_PLAT_NAME	"hisi_rtc"
#define HISI_RTC_CLASS_NAME	"rtc_manager"
#define HISI_RTC_NVRAM_MAGIC	0xA5U

/* 2026-01-01 00:00:00 UTC fallback floor so VFAT/TLS/rtc_test never see 1970 */
#define HISI_RTC_FALLBACK_SEC	1767225600LL
#define HISI_RTC_MIN_SET_SEC	946684800LL	/* 2000-01-01 00:00:00 UTC */
#define HISI_RTC_MAX_SEC	4294967295LL	/* U32_MAX: 2106-02-07 06:28:15 UTC */

#define TZ_OFFSET_MIN		(-720)
#define TZ_OFFSET_MAX		840
#define TZ_OFFSET_BIAS		720

#define XTAL_PPM_MIN		(-150)
#define XTAL_PPM_MAX		150

/* Compatibility constants for RTC_PLL_GET/SET and status card */
#define SDM_COEF_DEFAULT	0x081B
#define FREQ_MIN_VAL		3276000U
#define FREQ_MAX_VAL		3277000U

/*
 * 32-bit battery-backed NVRAM format stored in RTC_HSPR (offset 0x34):
 *   nv[0] (bits  7:0)  : magic = 0xA5
 *   nv[1] (bits 15:8)  : tz_enc[7:0]   where tz_enc = tz_offset_min + 720 (0..1560)
 *   nv[2] (bits 19:16) : tz_enc[11:8]
 *   nv[2] bit 4 (b20)  : time_valid
 *   nv[2] bit 5 (b21)  : temp_comp_en
 *   nv[2] bit 6 (b22)  : auto_calibrate
 *   nv[2] bit 7 (b23)  : calib_valid (RTC_RTCGR contains calibrated trim)
 *   nv[3] (bits 31:24) : CRC8 (poly 0x07, init 0x5A) over nv[0..2]
 */
#define NV_FLAG_TIME_VALID	BIT(4)
#define NV_FLAG_TEMP_COMP_EN	BIT(5)
#define NV_FLAG_AUTO_CAL	BIT(6)
#define NV_FLAG_CALIB_VALID	BIT(7)

static struct ingenic_rtc *g_hisi_rtc;

static inline int rtc_periodic_alarm(struct rtc_time *tm)
{
	return  (tm->tm_year == -1) ||
		((unsigned int)tm->tm_mon >= 12) ||
		((unsigned int)(tm->tm_mday - 1) >= 31) ||
		((unsigned int)tm->tm_hour > 23) ||
		((unsigned int)tm->tm_min > 59) ||
		((unsigned int)tm->tm_sec > 59);
}

static unsigned int ingenic_rtc_readl(struct ingenic_rtc *dev, int offset)
{
	unsigned int data;
	int timeout = 0x100000;

	do {
		data = readl(dev->iomem + offset);
	} while (readl(dev->iomem + offset) != data && --timeout > 0);
	if (timeout <= 0)
		pr_warn_ratelimited("ingenic_rtc: rtc_read_reg(0x%x) timeout!\n", offset);
	return data;
}

static inline void wait_write_ready(struct ingenic_rtc *dev)
{
	int timeout = 0x100000;

	while (!(ingenic_rtc_readl(dev, RTC_RTCCR) & RTCCR_WRDY) && --timeout > 0)
		cpu_relax();
	if (timeout <= 0)
		pr_warn_ratelimited("ingenic_rtc: %s timeout!\n", __func__);
}

static void ingenic_rtc_writel(struct ingenic_rtc *dev, int offset, unsigned int value)
{
	int timeout = 0x100000;

	mutex_lock(&dev->mutex_wr_lock);
	wait_write_ready(dev);
	writel(WENR_WENPAT_WRITABLE, dev->iomem + RTC_WENR);
	wait_write_ready(dev);
	while (!(ingenic_rtc_readl(dev, RTC_WENR) & WENR_WEN) && --timeout > 0)
		cpu_relax();
	if (timeout <= 0)
		pr_warn_ratelimited("ingenic_rtc: wait_writable timeout!\n");
	wait_write_ready(dev);
	writel(value, dev->iomem + offset);
	wait_write_ready(dev);
	mutex_unlock(&dev->mutex_wr_lock);
}

static inline void ingenic_rtc_clrl(struct ingenic_rtc *dev, int offset, unsigned int value)
{
	ingenic_rtc_writel(dev, offset, ingenic_rtc_readl(dev, offset) & ~(value));
}

static inline void ingenic_rtc_setl(struct ingenic_rtc *dev, int offset, unsigned int value)
{
	ingenic_rtc_writel(dev, offset, ingenic_rtc_readl(dev, offset) | (value));
}

#define IS_RTC_IRQ(x, y)  (((x) & (y)) == (y))

static u8 ingenic_rtc_crc8(const u8 *data, size_t len)
{
	u8 crc = 0x5A;
	size_t i, b;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 0x80) ? (u8)((crc << 1) ^ 0x07) : (u8)(crc << 1);
	}
	return crc;
}

/* Must hold rtc->mutexlock */
static void ingenic_rtc_write_ppm_locked(struct ingenic_rtc *rtc, int ppm)
{
	s64 delta_cycles, total_cycles;
	u32 nc1hz, adjc, rtcgr;

	ppm = clamp(ppm, XTAL_PPM_MIN, XTAL_PPM_MAX);

	/*
	 * X2000 RTCGR divides 32.768 kHz over 1024-second intervals:
	 *   total_cycles = 1024 * (NC1HZ + 1) + ADJC
	 * Nominal: 1024 * 32768 = 33,554,432 cycles.
	 * Positive ppm increases divider to slow a fast crystal.
	 */
	delta_cycles = div64_s64((s64)ppm * (32768LL << 10), 1000000LL);
	total_cycles = (32768LL << 10) + delta_cycles;
	nc1hz = (u32)(total_cycles >> 10) - 1U;
	adjc = (u32)(total_cycles & 0x3ffU);

	rtcgr = ((adjc << RTCGR_ADJC_LSB) & RTCGR_ADJC_MASK) |
		(nc1hz & RTCGR_NC1HZ_MASK);

	if (!(ingenic_rtc_readl(rtc, RTC_RTCGR) & RTCGR_LOCK))
		ingenic_rtc_writel(rtc, RTC_RTCGR, rtcgr);

	rtc->xtal_ppm = ppm;
}

/* Must hold rtc->mutexlock */
static int ingenic_rtc_read_ppm_locked(struct ingenic_rtc *rtc)
{
	u32 rtcgr = ingenic_rtc_readl(rtc, RTC_RTCGR);
	u32 nc1hz = rtcgr & RTCGR_NC1HZ_MASK;
	u32 adjc = (rtcgr & RTCGR_ADJC_MASK) >> RTCGR_ADJC_LSB;
	s64 total_cycles, delta_cycles, num;

	if (nc1hz < 32750U || nc1hz > 32785U)
		return 0;

	total_cycles = ((s64)(nc1hz + 1U) << 10) + (s64)adjc;
	delta_cycles = total_cycles - (32768LL << 10);
	num = delta_cycles * 1000000LL;
	num += (num >= 0) ? (1LL << 24) : -(1LL << 24);
	return clamp((int)div64_s64(num, 1LL << 25), XTAL_PPM_MIN, XTAL_PPM_MAX);
}

/* Must hold rtc->mutexlock */
static void ingenic_rtc_nvram_save_locked(struct ingenic_rtc *rtc)
{
	u32 tz_enc = (u32)(clamp((int)rtc->tz_offset_min, TZ_OFFSET_MIN, TZ_OFFSET_MAX) +
			   TZ_OFFSET_BIAS);
	u8 nv[4];
	u32 word;

	nv[0] = HISI_RTC_NVRAM_MAGIC;
	nv[1] = (u8)(tz_enc & 0xffU);
	nv[2] = (u8)(((tz_enc >> 8) & 0x0fU) |
		     (rtc->time_valid     ? NV_FLAG_TIME_VALID   : 0) |
		     (rtc->temp_comp_en   ? NV_FLAG_TEMP_COMP_EN : 0) |
		     (rtc->auto_calibrate ? NV_FLAG_AUTO_CAL     : 0) |
		     NV_FLAG_CALIB_VALID);
	nv[3] = ingenic_rtc_crc8(nv, 3);

	word = (u32)nv[0] | ((u32)nv[1] << 8) | ((u32)nv[2] << 16) | ((u32)nv[3] << 24);
	ingenic_rtc_writel(rtc, RTC_HSPR, word);
}

/* Must hold rtc->mutexlock */
static bool ingenic_rtc_nvram_load_locked(struct ingenic_rtc *rtc)
{
	u32 word = ingenic_rtc_readl(rtc, RTC_HSPR);
	u8 nv[4];
	u32 tz_enc;
	s16 tz;
	u32 nc1hz;

	nv[0] = (u8)(word & 0xffU);
	nv[1] = (u8)((word >> 8) & 0xffU);
	nv[2] = (u8)((word >> 16) & 0xffU);
	nv[3] = (u8)((word >> 24) & 0xffU);

	if (nv[0] != HISI_RTC_NVRAM_MAGIC || ingenic_rtc_crc8(nv, 3) != nv[3])
		return false;

	tz_enc = (u32)nv[1] | (((u32)(nv[2] & 0x0fU)) << 8);
	if (tz_enc > (u32)(TZ_OFFSET_MAX + TZ_OFFSET_BIAS))
		return false;

	nc1hz = ingenic_rtc_readl(rtc, RTC_RTCGR) & RTCGR_NC1HZ_MASK;
	if (nc1hz < 32750U || nc1hz > 32785U)
		return false;

	tz = (s16)((int)tz_enc - TZ_OFFSET_BIAS);
	rtc->tz_offset_min  = tz;
	rtc->time_valid     = !!(nv[2] & NV_FLAG_TIME_VALID);
	rtc->temp_comp_en   = !!(nv[2] & NV_FLAG_TEMP_COMP_EN);
	rtc->auto_calibrate = !!(nv[2] & NV_FLAG_AUTO_CAL);
	rtc->xtal_ppm       = (nv[2] & NV_FLAG_CALIB_VALID) ?
			      ingenic_rtc_read_ppm_locked(rtc) : 0;
	return true;
}

/* Must hold rtc->mutexlock */
static int ingenic_rtc_read_epoch_locked(struct ingenic_rtc *rtc,
					 time64_t *sec_out, u32 *ms_part_out)
{
	u32 raw_sec = ingenic_rtc_readl(rtc, RTC_RTCSR);
	time64_t sec = (time64_t)raw_sec;

	if (sec_out)
		*sec_out = sec;

	if (ms_part_out) {
		struct timespec64 ts;
		s64 diff;

		ktime_get_real_ts64(&ts);
		diff = (s64)ts.tv_sec - (s64)sec;
		if (diff >= -1 && diff <= 1) {
			u32 ms = (u32)(ts.tv_nsec / NSEC_PER_MSEC);

			*ms_part_out = (ms < 1000U) ? ms : 0U;
		} else {
			*ms_part_out = 0U;
		}
	}

	return 0;
}

/* Must hold rtc->mutexlock */
static int ingenic_rtc_set_epoch_locked(struct ingenic_rtc *rtc, time64_t seconds)
{
	if (seconds < 0 || seconds > HISI_RTC_MAX_SEC)
		return -ERANGE;

	ingenic_rtc_writel(rtc, RTC_RTCSR, (u32)seconds);
	return 0;
}

#ifndef RTC_DBUG_DUMP
static void ingenic_rtc_dump(struct ingenic_rtc *dev)
{
	printk("******************************ingenic_rtc_dump**********************\n");
	printk("RTC_RTCCR     : 0x%08x\n", ingenic_rtc_readl(dev, RTC_RTCCR));
	printk("RTC_RTCSR     : 0x%08x\n", ingenic_rtc_readl(dev, RTC_RTCSR));
	printk("RTC_RTCSAR    : 0x%08x\n", ingenic_rtc_readl(dev, RTC_RTCSAR));
	printk("RTC_RTCGR     : 0x%08x\n", ingenic_rtc_readl(dev, RTC_RTCGR));
	printk("RTC_HCR       : 0x%08x\n", ingenic_rtc_readl(dev, RTC_HCR));
	printk("RTC_HWFCR     : 0x%08x\n", ingenic_rtc_readl(dev, RTC_HWFCR));
	printk("RTC_HRCR      : 0x%08x\n", ingenic_rtc_readl(dev, RTC_HRCR));
	printk("RTC_HWCR      : 0x%08x\n", ingenic_rtc_readl(dev, RTC_HWCR));
	printk("RTC_HWRSR     : 0x%08x\n", ingenic_rtc_readl(dev, RTC_HWRSR));
	printk("RTC_HSPR      : 0x%08x\n", ingenic_rtc_readl(dev, RTC_HSPR));
	printk("RTC_WENR      : 0x%08x\n", ingenic_rtc_readl(dev, RTC_WENR));
	printk("RTC_WKUPPINCR : 0x%08x\n", ingenic_rtc_readl(dev, RTC_WKUPPINCR));
	printk("***************************ingenic_rtc_dump*************************\n");
}
#endif

static void ingenic_rtc_irq_work(struct work_struct *work)
{
	unsigned int rtsr, save_rtsr;
	unsigned long events = 0;
	struct ingenic_rtc *rtc = container_of(work, struct ingenic_rtc, work);

	mutex_lock(&rtc->mutexlock);
	rtsr = ingenic_rtc_readl(rtc, RTC_RTCCR);
	save_rtsr = rtsr;

	if (IS_RTC_IRQ(rtsr, RTCCR_AF)) {
		events |= RTC_AF | RTC_IRQF;
		rtsr &= ~RTCCR_AF;

		if (rtc_periodic_alarm(&rtc->rtc_alarm) == 0)
			rtsr &= ~(RTCCR_AIE | RTCCR_AE);
	}

	if (IS_RTC_IRQ(rtsr, RTCCR_1HZ)) {
		rtsr &= ~(RTCCR_1HZ | RTCCR_1HZIE);
		events |= RTC_UF | RTC_IRQF;
	}

	if (rtsr != save_rtsr)
		ingenic_rtc_writel(rtc, RTC_RTCCR, rtsr);
	mutex_unlock(&rtc->mutexlock);

	if (events != 0)
		rtc_update_irq(rtc->rtc, 1, events);

	enable_irq(rtc->irq);
}

static irqreturn_t ingenic_rtc_interrupt(int irq, void *dev_id)
{
	struct ingenic_rtc *rtc = (struct ingenic_rtc *)dev_id;

	disable_irq_nosync(rtc->irq);
	schedule_work(&rtc->work);
	return IRQ_HANDLED;
}

static void enter_hib_mode(struct ingenic_rtc *rtc)
{
	ingenic_rtc_setl(rtc, RTC_RTCCR, RTCCR_AE);
	ingenic_rtc_setl(rtc, RTC_HWCR, HWCR_EALM);
	ingenic_rtc_setl(rtc, RTC_HCR, HCR_PD);
}

static void wkuppincr_on(struct ingenic_rtc *rtc)
{
	ingenic_rtc_setl(rtc, RTC_WKUPPINCR, WKUPPINCR_BUFFEREN | WKUPPINCR_FASTBOOT
			| WKUPPINCR_RAMSLEEP | WKUPPINCR_RAMSHUT);
}

static void wkuppincr_off(struct ingenic_rtc *rtc)
{
	ingenic_rtc_clrl(rtc, RTC_WKUPPINCR, WKUPPINCR_BUFFEREN | WKUPPINCR_FASTBOOT
			| WKUPPINCR_RAMSLEEP | WKUPPINCR_RAMSHUT);
}

static void set_1hzie_on(struct ingenic_rtc *rtc)
{
	ingenic_rtc_setl(rtc, RTC_RTCCR, RTCCR_1HZIE);
}

static void set_1hzie_off(struct ingenic_rtc *rtc)
{
	ingenic_rtc_clrl(rtc, RTC_RTCCR, RTCCR_1HZIE);
}

static void set_extend_press_reset_en(struct ingenic_rtc *rtc)
{
	ingenic_rtc_clrl(rtc, RTC_WKUPPINCR, WKUPPINCR_P_RST_CLEAR);
	ingenic_rtc_setl(rtc, RTC_WKUPPINCR, WKUPPINCR_P_RST_EN);
}

static void set_extend_press_reset_off(struct ingenic_rtc *rtc)
{
	ingenic_rtc_setl(rtc, RTC_WKUPPINCR, WKUPPINCR_P_RST_EN_DEF);
}

static int ingenic_rtc_ioctl(struct device *dev, unsigned int cmd,
		unsigned long arg)
{
	struct ingenic_rtc *rtc = dev_get_drvdata(dev);

	switch (cmd) {
	case SET_PD_STEP:
		if (!capable(CAP_SYS_BOOT))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		enter_hib_mode(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case SET_DDRBUFER_EN:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		wkuppincr_on(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case SET_DDRBUFER_DISEN:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		wkuppincr_off(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case SET_RTCCR_1HZIE_ON:
		if (!capable(CAP_SYS_TIME))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		set_1hzie_on(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case SET_RTCCR_1HZIE_OFF:
		if (!capable(CAP_SYS_TIME))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		set_1hzie_off(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case SET_WKUPPINCR_P_RST_EN:
		if (!capable(CAP_SYS_BOOT))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		set_extend_press_reset_en(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case SET_WKUPPINCR_P_RST_OFF:
		if (!capable(CAP_SYS_BOOT))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		set_extend_press_reset_off(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case PRINT_INFO:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		mutex_lock(&rtc->mutexlock);
		ingenic_rtc_dump(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	case RTC_PLL_SET: {
		struct rtc_pll_info pll_info = {0};
		int coef, ppm;

		if (!capable(CAP_SYS_TIME))
			return -EPERM;
		if (copy_from_user(&pll_info, (void __user *)arg, sizeof(pll_info)))
			return -EFAULT;
		if (pll_info.pll_value > FREQ_MAX_VAL || pll_info.pll_value < FREQ_MIN_VAL)
			return -EINVAL;

		coef = (int)(((pll_info.pll_value - 3270000) * 3052) / 10000);
		ppm = clamp(coef - SDM_COEF_DEFAULT, XTAL_PPM_MIN, XTAL_PPM_MAX);

		mutex_lock(&rtc->mutexlock);
		ingenic_rtc_write_ppm_locked(rtc, ppm);
		ingenic_rtc_nvram_save_locked(rtc);
		mutex_unlock(&rtc->mutexlock);
		return 0;
	}
	case RTC_PLL_GET: {
		struct rtc_pll_info pll_info = {0};
		int coef;

		if ((void __user *)arg == NULL)
			return -EINVAL;

		mutex_lock(&rtc->mutexlock);
		coef = SDM_COEF_DEFAULT + rtc->xtal_ppm;
		mutex_unlock(&rtc->mutexlock);

		pll_info.pll_value = 3270000 + ((unsigned int)coef * 10000U) / 3052U;
		pll_info.pll_max = FREQ_MAX_VAL;
		pll_info.pll_min = FREQ_MIN_VAL;
		if (copy_to_user((void __user *)arg, &pll_info, sizeof(pll_info)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOIOCTLCMD;
	}
}

static int ingenic_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct ingenic_rtc *rtc;
	time64_t seconds;
	int ret;

	if (!dev)
		return -ENODEV;
	rtc = dev_get_drvdata(dev);
	seconds = rtc_tm_to_time64(tm);

	mutex_lock(&rtc->mutexlock);
	ret = ingenic_rtc_set_epoch_locked(rtc, seconds);
	if (!ret && seconds >= HISI_RTC_FALLBACK_SEC) {
		rtc->time_valid = true;
		rtc->lv_detected = false;
		strlcpy(rtc->last_sync_source, "rtc-ioctl",
			sizeof(rtc->last_sync_source));
		ingenic_rtc_nvram_save_locked(rtc);
	}
	mutex_unlock(&rtc->mutexlock);

	return ret;
}

static int ingenic_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct ingenic_rtc *rtc = dev_get_drvdata(dev);
	time64_t seconds = 0;

	mutex_lock(&rtc->mutexlock);
	ingenic_rtc_read_epoch_locked(rtc, &seconds, NULL);
	mutex_unlock(&rtc->mutexlock);

	rtc_time64_to_tm(seconds, tm);
	return rtc_valid_tm(tm);
}

static int ingenic_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	unsigned int rtc_rcr, tmp;
	struct ingenic_rtc *rtc = dev_get_drvdata(dev);

	mutex_lock(&rtc->mutexlock);
	tmp = ingenic_rtc_readl(rtc, RTC_RTCSAR);
	rtc_time64_to_tm((time64_t)tmp, &rtc->rtc_alarm);
	memcpy(&alrm->time, &rtc->rtc_alarm, sizeof(struct rtc_time));
	rtc_rcr = ingenic_rtc_readl(rtc, RTC_RTCCR);
	alrm->enabled = (rtc_rcr & RTCCR_AIE) ? 1 : 0;
	alrm->pending = (rtc_rcr & RTCCR_AF) ? 1 : 0;
	mutex_unlock(&rtc->mutexlock);
	return 0;
}

/* Must hold rtc->mutexlock */
static int ingenic_rtc_set_alarm_locked(struct ingenic_rtc *rtc,
					time64_t seconds, bool enable,
					bool wake_hibernate)
{
	unsigned int tmp;

	if (enable && (seconds < 0 || seconds > HISI_RTC_MAX_SEC))
		return -ERANGE;

	if (enable) {
		rtc_time64_to_tm(seconds, &rtc->rtc_alarm);
		ingenic_rtc_writel(rtc, RTC_RTCSAR, (u32)seconds);
		tmp = ingenic_rtc_readl(rtc, RTC_RTCCR);
		tmp &= ~RTCCR_AF;
		tmp |= RTCCR_AIE | RTCCR_AE;
		ingenic_rtc_writel(rtc, RTC_RTCCR, tmp);
		if (wake_hibernate) {
			ingenic_rtc_clrl(rtc, RTC_HWRSR, HWRSR_ALM);
			ingenic_rtc_setl(rtc, RTC_HWCR, HWCR_EALM);
		}
	} else {
		ingenic_rtc_clrl(rtc, RTC_RTCCR, RTCCR_AIE | RTCCR_AE | RTCCR_AF);
		ingenic_rtc_clrl(rtc, RTC_HWCR, HWCR_EALM);
	}

	return 0;
}

static int ingenic_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct ingenic_rtc *rtc = dev_get_drvdata(dev);
	time64_t seconds = rtc_tm_to_time64(&alrm->time);
	bool enabled = !!alrm->enabled;
	int ret;

	mutex_lock(&rtc->mutexlock);
	ret = ingenic_rtc_set_alarm_locked(rtc, seconds, enabled, enabled);
	mutex_unlock(&rtc->mutexlock);
	return ret;
}

static int ingenic_rtc_proc(struct device *dev, struct seq_file *seq)
{
	struct ingenic_rtc *rtc = dev_get_drvdata(dev);

	seq_printf(seq, "RTC regulator\t: 0x%08x\n",
			ingenic_rtc_readl(rtc, RTC_RTCGR));
	seq_printf(seq, "update_IRQ\t: %s\n",
			(ingenic_rtc_readl(rtc, RTC_RTCCR) & RTCCR_1HZIE) ? "yes" : "no");

	return 0;
}

static int ingenic_rtc_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
	struct ingenic_rtc *rtc = dev_get_drvdata(dev);
	unsigned int tmp;

	mutex_lock(&rtc->mutexlock);
	if (enabled) {
		ingenic_rtc_clrl(rtc, RTC_RTCCR, RTCCR_AIE | RTCCR_AE | RTCCR_AF);
		tmp = ingenic_rtc_readl(rtc, RTC_RTCCR);
		tmp &= ~RTCCR_AF;
		tmp |= RTCCR_AIE | RTCCR_AE;
		ingenic_rtc_writel(rtc, RTC_RTCCR, tmp);
		ingenic_rtc_clrl(rtc, RTC_HWRSR, HWRSR_ALM);
		ingenic_rtc_setl(rtc, RTC_HWCR, HWCR_EALM);
	} else {
		tmp = ingenic_rtc_readl(rtc, RTC_RTCCR);
		tmp &= ~(RTCCR_AF | RTCCR_AE | RTCCR_AIE);
		ingenic_rtc_writel(rtc, RTC_RTCCR, tmp);
		ingenic_rtc_clrl(rtc, RTC_HWCR, HWCR_EALM);
	}
	mutex_unlock(&rtc->mutexlock);
	return 0;
}

static const struct rtc_class_ops ingenic_rtc_ops = {
	.ioctl            = ingenic_rtc_ioctl,
	.read_time        = ingenic_rtc_read_time,
	.set_time         = ingenic_rtc_set_time,
	.read_alarm       = ingenic_rtc_read_alarm,
	.set_alarm        = ingenic_rtc_set_alarm,
	.proc             = ingenic_rtc_proc,
	.alarm_irq_enable = ingenic_rtc_alarm_irq_enable,
};

/* =========================================================================
 * Mini-Lite /sys/devices/platform/hisi_rtc/ compatibility interface
 * (100% compatible with Hi3559V200 rtc-hibvt.c and rtc_test.c)
 * ========================================================================= */

static int ingenic_apply_epoch_both(struct ingenic_rtc *rtc, time64_t new_sec,
				    bool is_auto_sync, const char *src_tag)
{
	struct timespec64 tv64;
	time64_t cur_rtc_sec = 0;
	int ret;

	if (new_sec < HISI_RTC_MIN_SET_SEC || new_sec > HISI_RTC_MAX_SEC)
		return -ERANGE;
#if BITS_PER_LONG == 32
	if (new_sec > INT_MAX)
		return -ERANGE;
#endif

	mutex_lock(&rtc->mutexlock);
	if (is_auto_sync && !rtc->auto_calibrate) {
		mutex_unlock(&rtc->mutexlock);
		return -EPERM;
	}

	/* Online 2-point crystal ppm learning when auto-syncing after >= 30 min */
	if (is_auto_sync && rtc->has_sync_anchor &&
	    ingenic_rtc_read_epoch_locked(rtc, &cur_rtc_sec, NULL) == 0) {
		s64 dt_ref = (s64)new_sec - (s64)rtc->last_sync_ref_sec;
		s64 dt_rtc = (s64)cur_rtc_sec - (s64)rtc->last_sync_rtc_sec;
		s64 err_sec = dt_rtc - dt_ref;

		if (dt_ref >= 1800 && abs(err_sec) <= div_s64(dt_ref, 500)) {
			int err_ppm = (int)div64_s64(err_sec * 1000000LL, dt_ref);
			int step = clamp(err_ppm / 2, -20, 20);

			if (step != 0)
				ingenic_rtc_write_ppm_locked(rtc, rtc->xtal_ppm + step);
		}
	}

	ret = ingenic_rtc_set_epoch_locked(rtc, new_sec);
	if (!ret) {
		rtc->time_valid = true;
		rtc->lv_detected = false;
		rtc->has_sync_anchor = true;
		rtc->last_sync_ref_sec = new_sec;
		rtc->last_sync_rtc_sec = new_sec;
		strlcpy(rtc->last_sync_source,
			(src_tag && src_tag[0]) ? src_tag :
			(is_auto_sync ? "auto-sync" : "manual"),
			sizeof(rtc->last_sync_source));
		ingenic_rtc_nvram_save_locked(rtc);
	}
	mutex_unlock(&rtc->mutexlock);

	if (ret)
		return ret;

	tv64.tv_sec = new_sec;
	tv64.tv_nsec = 0;
	do_settimeofday64(&tv64);
	return 0;
}

static ssize_t epoch_sec_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	time64_t sec = 0;
	int ret;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	ret = ingenic_rtc_read_epoch_locked(g_hisi_rtc, &sec, NULL);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%lld\n", (long long)sec);
}

static ssize_t epoch_sec_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	long long val = 0;
	int ret;

	if (!g_hisi_rtc)
		return -ENODEV;
	if (kstrtoll(buf, 0, &val))
		return -EINVAL;
	ret = ingenic_apply_epoch_both(g_hisi_rtc, (time64_t)val, false, "manual");
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(epoch_sec);

static ssize_t epoch_ms_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	time64_t sec = 0;
	u32 ms_part = 0;
	int ret;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	ret = ingenic_rtc_read_epoch_locked(g_hisi_rtc, &sec, &ms_part);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	if (ret)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%lld\n",
			 (long long)sec * 1000LL + (long long)ms_part);
}
static DEVICE_ATTR_RO(epoch_ms);

static ssize_t sync_epoch_sec_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	char tmp[64], tag[24] = {0};
	char *p, *endp = NULL;
	long long val;
	size_t i = 0;
	int ret;

	if (!g_hisi_rtc)
		return -ENODEV;
	strlcpy(tmp, buf, sizeof(tmp));
	p = skip_spaces(tmp);
	val = simple_strtoll(p, &endp, 0);
	if (endp == p || val <= 0)
		return -EINVAL;
	if (endp) {
		endp = skip_spaces(endp);
		while (endp[i] && !isspace((unsigned char)endp[i]) &&
		       i + 1 < sizeof(tag)) {
			tag[i] = endp[i];
			i++;
		}
		tag[i] = '\0';
	}
	ret = ingenic_apply_epoch_both(g_hisi_rtc, (time64_t)val, true,
				       tag[0] ? tag : "auto-sync");
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(sync_epoch_sec);

static ssize_t iso8601_utc_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct rtc_time tm;
	time64_t sec = 0;
	int ret;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	ret = ingenic_rtc_read_epoch_locked(g_hisi_rtc, &sec, NULL);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	if (ret)
		return ret;
	rtc_time64_to_tm(sec, &tm);
	return scnprintf(buf, PAGE_SIZE, "%04d-%02d-%02dT%02d:%02d:%02dZ\n",
			 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			 tm.tm_hour, tm.tm_min, tm.tm_sec);
}
static DEVICE_ATTR_RO(iso8601_utc);

static ssize_t local_time_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct rtc_time tm;
	time64_t sec = 0, lsec;
	int tz_min, abs_tz, ret;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	ret = ingenic_rtc_read_epoch_locked(g_hisi_rtc, &sec, NULL);
	tz_min = g_hisi_rtc->tz_offset_min;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	if (ret)
		return ret;
	lsec = sec + (time64_t)tz_min * 60LL;
	rtc_time64_to_tm(lsec, &tm);
	abs_tz = abs(tz_min);
	return scnprintf(buf, PAGE_SIZE,
			 "%04d-%02d-%02d %02d:%02d:%02d %c%02d:%02d\n",
			 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			 tm.tm_hour, tm.tm_min, tm.tm_sec,
			 (tz_min >= 0) ? '+' : '-',
			 abs_tz / 60, abs_tz % 60);
}
static DEVICE_ATTR_RO(local_time);

static ssize_t posix_tz_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	int tz_min, abs_tz;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	tz_min = g_hisi_rtc->tz_offset_min;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	if (tz_min == 0)
		return scnprintf(buf, PAGE_SIZE, "UTC0\n");
	abs_tz = abs(tz_min);
	/* POSIX TZ sign is West-positive: UTC+8 (+480 min) -> UTC-08:00 */
	return scnprintf(buf, PAGE_SIZE, "UTC%c%02d:%02d\n",
			 (tz_min > 0) ? '-' : '+',
			 abs_tz / 60, abs_tz % 60);
}
static DEVICE_ATTR_RO(posix_tz);

static ssize_t auto_calibrate_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	int en;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	en = g_hisi_rtc->auto_calibrate ? 1 : 0;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", en);
}

static ssize_t auto_calibrate_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	unsigned long val;

	if (!g_hisi_rtc)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&g_hisi_rtc->mutexlock);
	g_hisi_rtc->auto_calibrate = (val == 1);
	ingenic_rtc_nvram_save_locked(g_hisi_rtc);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return count;
}
static DEVICE_ATTR_RW(auto_calibrate);

static ssize_t time_valid_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	int v;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	v = g_hisi_rtc->time_valid ? 1 : 0;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", v);
}
static DEVICE_ATTR_RO(time_valid);

static ssize_t tz_offset_min_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	int tz;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	tz = g_hisi_rtc->tz_offset_min;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", tz);
}

static ssize_t tz_offset_min_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	long val;

	if (!g_hisi_rtc)
		return -ENODEV;
	if (kstrtol(buf, 0, &val) || val < TZ_OFFSET_MIN || val > TZ_OFFSET_MAX)
		return -EINVAL;
	mutex_lock(&g_hisi_rtc->mutexlock);
	g_hisi_rtc->tz_offset_min = (s16)val;
	ingenic_rtc_nvram_save_locked(g_hisi_rtc);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return count;
}
static DEVICE_ATTR_RW(tz_offset_min);

static ssize_t xtal_ppm_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	int ppm;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	ppm = g_hisi_rtc->xtal_ppm;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", ppm);
}

static ssize_t xtal_ppm_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	long val;

	if (!g_hisi_rtc)
		return -ENODEV;
	if (kstrtol(buf, 0, &val) || val < XTAL_PPM_MIN || val > XTAL_PPM_MAX)
		return -EINVAL;
	mutex_lock(&g_hisi_rtc->mutexlock);
	ingenic_rtc_write_ppm_locked(g_hisi_rtc, (int)val);
	ingenic_rtc_nvram_save_locked(g_hisi_rtc);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return count;
}
static DEVICE_ATTR_RW(xtal_ppm);

static ssize_t temp_comp_en_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	int en;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	en = g_hisi_rtc->temp_comp_en ? 1 : 0;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", en);
}

static ssize_t temp_comp_en_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned long val;

	if (!g_hisi_rtc)
		return -ENODEV;
	if (kstrtoul(buf, 0, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&g_hisi_rtc->mutexlock);
	g_hisi_rtc->temp_comp_en = (val == 1);
	ingenic_rtc_nvram_save_locked(g_hisi_rtc);
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return count;
}
static DEVICE_ATTR_RW(temp_comp_en);

static ssize_t soc_temp_degc_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	int t_c;

	if (!g_hisi_rtc)
		return -ENODEV;
	/* X2000 has no built-in SoC die temperature sensor; report nominal 25C */
	mutex_lock(&g_hisi_rtc->mutexlock);
	t_c = g_hisi_rtc->last_temp_degc;
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%d\n", t_c);
}
static DEVICE_ATTR_RO(soc_temp_degc);

static ssize_t wake_alarm_sec_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	unsigned int rtsr;
	time64_t now_s = 0, alrm_s;
	long long rem = 0;

	if (!g_hisi_rtc)
		return -ENODEV;
	mutex_lock(&g_hisi_rtc->mutexlock);
	rtsr = ingenic_rtc_readl(g_hisi_rtc, RTC_RTCCR);
	if ((rtsr & (RTCCR_AE | RTCCR_AIE)) &&
	    ingenic_rtc_read_epoch_locked(g_hisi_rtc, &now_s, NULL) == 0) {
		alrm_s = (time64_t)ingenic_rtc_readl(g_hisi_rtc, RTC_RTCSAR);
		if (alrm_s > now_s)
			rem = (long long)(alrm_s - now_s);
	}
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return scnprintf(buf, PAGE_SIZE, "%lld\n", rem);
}

static ssize_t wake_alarm_sec_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	unsigned long delta_s;
	time64_t now_s = 0;
	int ret = 0;

	if (!g_hisi_rtc)
		return -ENODEV;
	if (kstrtoul(buf, 0, &delta_s) || delta_s > 2592000UL)
		return -EINVAL;

	mutex_lock(&g_hisi_rtc->mutexlock);
	if (delta_s == 0) {
		ret = ingenic_rtc_set_alarm_locked(g_hisi_rtc, 0, false, false);
	} else {
		ret = ingenic_rtc_read_epoch_locked(g_hisi_rtc, &now_s, NULL);
		if (!ret)
			ret = ingenic_rtc_set_alarm_locked(g_hisi_rtc,
							   now_s + (time64_t)delta_s,
							   true, true);
	}
	mutex_unlock(&g_hisi_rtc->mutexlock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(wake_alarm_sec);

static ssize_t status_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct rtc_time tm_utc, tm_loc;
	time64_t sec = 0;
	u32 ms_part = 0, rtcgr, hwfcr;
	int tz_min, abs_tz, t_c, ppm, ret;
	bool auto_cal, valid, tcomp, lv_det;
	char src_buf[24];

	if (!g_hisi_rtc)
		return -ENODEV;

	mutex_lock(&g_hisi_rtc->mutexlock);
	ret = ingenic_rtc_read_epoch_locked(g_hisi_rtc, &sec, &ms_part);
	rtcgr    = ingenic_rtc_readl(g_hisi_rtc, RTC_RTCGR);
	hwfcr    = ingenic_rtc_readl(g_hisi_rtc, RTC_HWFCR);
	t_c      = g_hisi_rtc->last_temp_degc;
	tz_min   = g_hisi_rtc->tz_offset_min;
	auto_cal = g_hisi_rtc->auto_calibrate;
	valid    = g_hisi_rtc->time_valid;
	tcomp    = g_hisi_rtc->temp_comp_en;
	lv_det   = g_hisi_rtc->lv_detected;
	ppm      = g_hisi_rtc->xtal_ppm;
	strlcpy(src_buf, g_hisi_rtc->last_sync_source, sizeof(src_buf));
	mutex_unlock(&g_hisi_rtc->mutexlock);
	if (ret)
		return ret;

	rtc_time64_to_tm(sec, &tm_utc);
	rtc_time64_to_tm(sec + (time64_t)tz_min * 60LL, &tm_loc);
	abs_tz = abs(tz_min);

	return scnprintf(buf, PAGE_SIZE,
		"utc=%04d-%02d-%02dT%02d:%02d:%02d.%02uZ "
		"local=%04d-%02d-%02d_%02d:%02d:%02d%c%02d:%02d\n"
		"epoch_sec=%lld epoch_ms=%lld time_valid=%d auto_calibrate=%d tz_offset_min=%d\n"
		"xtal_ppm=%d temp_comp_en=%d soc_temp_c=%d rtcgr=0x%08X hwfcr=0x%04X\n"
		"last_sync_src=%s lv_detected=%d\n",
		tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
		tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ms_part / 10U,
		tm_loc.tm_year + 1900, tm_loc.tm_mon + 1, tm_loc.tm_mday,
		tm_loc.tm_hour, tm_loc.tm_min, tm_loc.tm_sec,
		(tz_min >= 0) ? '+' : '-', abs_tz / 60, abs_tz % 60,
		(long long)sec, (long long)sec * 1000LL + (long long)ms_part,
		valid ? 1 : 0, auto_cal ? 1 : 0, tz_min,
		ppm, tcomp ? 1 : 0, t_c, rtcgr, hwfcr,
		src_buf[0] ? src_buf : "none", lv_det ? 1 : 0);
}
static DEVICE_ATTR_RO(status);

static struct attribute *hisi_rtc_attrs[] = {
	&dev_attr_epoch_sec.attr,
	&dev_attr_epoch_ms.attr,
	&dev_attr_sync_epoch_sec.attr,
	&dev_attr_iso8601_utc.attr,
	&dev_attr_local_time.attr,
	&dev_attr_posix_tz.attr,
	&dev_attr_auto_calibrate.attr,
	&dev_attr_time_valid.attr,
	&dev_attr_tz_offset_min.attr,
	&dev_attr_xtal_ppm.attr,
	&dev_attr_temp_comp_en.attr,
	&dev_attr_soc_temp_degc.attr,
	&dev_attr_wake_alarm_sec.attr,
	&dev_attr_status.attr,
	NULL,
};

static const struct attribute_group hisi_rtc_attr_group = {
	.attrs = hisi_rtc_attrs,
};

static const struct attribute_group *hisi_rtc_attr_groups[] = {
	&hisi_rtc_attr_group,
	NULL,
};

static void ingenic_rtc_enable(struct ingenic_rtc *rtc)
{
	unsigned int hspr, hwrsr, rgr_1hz;
	time64_t boot_sec = 0;
	bool nv_ok;

	mutex_lock(&rtc->mutexlock);

	hwrsr = ingenic_rtc_readl(rtc, RTC_HWRSR);
	hspr = ingenic_rtc_readl(rtc, RTC_HSPR);
	rgr_1hz = ingenic_rtc_readl(rtc, RTC_RTCGR) & RTCGR_NC1HZ_MASK;

	nv_ok = ingenic_rtc_nvram_load_locked(rtc);
	if (nv_ok) {
		ingenic_rtc_read_epoch_locked(rtc, &boot_sec, NULL);
		if (boot_sec < HISI_RTC_FALLBACK_SEC) {
			ingenic_rtc_set_epoch_locked(rtc, HISI_RTC_FALLBACK_SEC);
			rtc->time_valid = false;
			strlcpy(rtc->last_sync_source, "fallback-2026",
				sizeof(rtc->last_sync_source));
		} else {
			strlcpy(rtc->last_sync_source,
				rtc->time_valid ? "rtc-retained" : "uncalibrated",
				sizeof(rtc->last_sync_source));
		}
		/* Ensure 1Hz counter is enabled without clearing active alarm bits */
		ingenic_rtc_setl(rtc, RTC_RTCCR, RTCCR_RTCE);
	} else if (hspr == HSPR_RTCV && rgr_1hz == RTC_FREQ_DIVIDER) {
		/* Upgrade legacy 'RTCV' scratch pattern to 0xA5+CRC8 NVRAM */
		rtc->time_valid = false;
		rtc->temp_comp_en = true;
		rtc->auto_calibrate = false;
		rtc->tz_offset_min = 0;
		rtc->xtal_ppm = 0;

		ingenic_rtc_read_epoch_locked(rtc, &boot_sec, NULL);
		if (boot_sec < HISI_RTC_FALLBACK_SEC) {
			ingenic_rtc_set_epoch_locked(rtc, HISI_RTC_FALLBACK_SEC);
			strlcpy(rtc->last_sync_source, "fallback-2026",
				sizeof(rtc->last_sync_source));
		} else {
			strlcpy(rtc->last_sync_source, "uncalibrated",
				sizeof(rtc->last_sync_source));
		}
		ingenic_rtc_setl(rtc, RTC_RTCCR, RTCCR_RTCE);
	} else {
		/* Cold RTC power-on reset (coin cell empty or first boot) */
		pr_info("ingenic_rtc: RTC power-on reset (hspr=0x%08x hwrsr=0x%08x)\n",
			hspr, hwrsr);
		rtc->lv_detected = true;
		rtc->time_valid = false;
		rtc->temp_comp_en = true;
		rtc->auto_calibrate = false;
		rtc->tz_offset_min = 0;
		rtc->xtal_ppm = 0;

		/* Set 32768 Hz divider (NC1HZ=32767, ADJC=0) */
		ingenic_rtc_writel(rtc, RTC_RTCGR, RTC_FREQ_DIVIDER);

		/* Initialize to 2026-01-01 fallback floor */
		ingenic_rtc_set_epoch_locked(rtc, HISI_RTC_FALLBACK_SEC);
		strlcpy(rtc->last_sync_source, "fallback-2026",
			sizeof(rtc->last_sync_source));

		/* Clear alarm register and start RTC */
		ingenic_rtc_writel(rtc, RTC_RTCSAR, 0);
		ingenic_rtc_writel(rtc, RTC_RTCCR, RTCCR_RTCE);
	}

	/*
	 * Always program HWFCR to power_on_press_ms (default 1000ms) so the
	 * WKUP_N/PE31 glitch filter prevents accidental wake-bounce on poweroff.
	 */
	ingenic_rtc_writel(rtc, RTC_HWFCR, HWFCR_WAIT_TIME(rtc->power_on_press_ms));
	ingenic_rtc_writel(rtc, RTC_HRCR, HRCR_WAIT_TIME(125));

	/* Persist validated 0xA5 + CRC8 NVRAM state into RTC_HSPR */
	ingenic_rtc_nvram_save_locked(rtc);

	/* Clear all hibernate wakeup status flags */
	ingenic_rtc_writel(rtc, RTC_HWRSR, 0);

	/* Configure WKUPPINCR default */
	if (!rtc->priv->don_write_wkuppincr) {
		if (rtc->priv->version_num == 2)
			ingenic_rtc_writel(rtc, RTC_WKUPPINCR, WKUPPINCR_DEFAULT_V1);
		else
			ingenic_rtc_writel(rtc, RTC_WKUPPINCR, WKUPPINCR_DEFAULT);
	}

	/* Enable Power detect (preserve EALM bit 0) */
	if (rtc->priv->version_num == 2)
		ingenic_rtc_writel(rtc, RTC_HWCR,
				   ingenic_rtc_readl(rtc, RTC_HWCR) & HWCR_EALM);
	else
		ingenic_rtc_writel(rtc, RTC_HWCR,
				   (ingenic_rtc_readl(rtc, RTC_HWCR) & HWCR_EALM) |
				   (EPDET_DEFAULT << 3));

	mutex_unlock(&rtc->mutexlock);
}

static struct rtc_private priv_data_x1000 = {
	.version_num = 1,
	.don_write_wkuppincr = 1,
};

static struct rtc_private priv_data1 = {
	.version_num = 1,
};

static struct rtc_private priv_data2 = {
	.version_num = 2,
};

static const struct of_device_id ingenic_rtc_of_match[] = {
	{ .compatible = "ingenic,rtc",       .data = &priv_data1, },
	{ .compatible = "ingenic,rtc-x1600", .data = &priv_data2, },
	{ .compatible = "ingenic,rtc-x1000", .data = &priv_data_x1000, },
	{},
};
MODULE_DEVICE_TABLE(of, ingenic_rtc_of_match);

static int ingenic_rtc_probe(struct platform_device *pdev)
{
	struct ingenic_rtc *rtc;
	struct clk *rtc_gate;
	const struct of_device_id *dev_match;
	struct resource *res;
	u32 press_ms = 1000;
	int ret;

	rtc = kzalloc(sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;

	dev_match = of_match_node(ingenic_rtc_of_match, pdev->dev.of_node);
	if (!dev_match || !dev_match->data) {
		ret = -ENODEV;
		goto err_free;
	}
	rtc->priv = (struct rtc_private *)dev_match->data;
	rtc->dev = &pdev->dev;
	rtc->last_temp_degc = 25;

	if (pdev->dev.of_node)
		of_property_read_u32(pdev->dev.of_node, "power-on-press-ms", &press_ms);
	rtc->power_on_press_ms = clamp(press_ms, 100U, 2000U);

	/* Initialize locks and workqueue BEFORE accessing RTC registers */
	INIT_WORK(&rtc->work, ingenic_rtc_irq_work);
	mutex_init(&rtc->mutexlock);
	mutex_init(&rtc->mutex_wr_lock);

	rtc_gate = devm_clk_get(&pdev->dev, "gate_rtc");
	if (IS_ERR(rtc_gate)) {
		dev_err(&pdev->dev, "cannot find RTC clock\n");
		ret = PTR_ERR(rtc_gate);
		goto err_free;
	}
	rtc->clk = rtc_gate;

	ret = clk_prepare_enable(rtc->clk);
	if (ret)
		goto err_free;

	rtc->irq = platform_get_irq(pdev, 0);
	if (rtc->irq < 0) {
		dev_err(&pdev->dev, "no irq for rtc tick\n");
		ret = rtc->irq;
		goto err_clk;
	}

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(&pdev->dev, "failed to get memory region resource\n");
		ret = -ENXIO;
		goto err_clk;
	}

	rtc->res = request_mem_region(res->start, resource_size(res), pdev->name);
	if (!rtc->res) {
		dev_err(&pdev->dev, "failed to reserve memory region\n");
		ret = -EBUSY;
		goto err_clk;
	}

	rtc->iomem = ioremap(rtc->res->start, resource_size(rtc->res));
	if (!rtc->iomem) {
		dev_err(&pdev->dev, "failed ioremap()\n");
		ret = -ENOMEM;
		goto err_release_mem;
	}

	platform_set_drvdata(pdev, rtc);
	g_hisi_rtc = rtc;
	device_init_wakeup(&pdev->dev, 1);

	ingenic_rtc_enable(rtc);

	rtc->rtc = devm_rtc_device_register(&pdev->dev, pdev->name,
			&ingenic_rtc_ops, THIS_MODULE);
	if (IS_ERR(rtc->rtc)) {
		ret = PTR_ERR(rtc->rtc);
		dev_err(&pdev->dev, "Failed to register rtc device: %d\n", ret);
		goto err_iounmap;
	}

	ret = request_irq(rtc->irq, ingenic_rtc_interrupt,
			IRQF_TRIGGER_LOW | IRQF_SHARED,
			"rtc 1Hz and alarm", rtc);
	if (ret) {
		dev_err(&pdev->dev, "Failed to request IRQ %d: %d\n", rtc->irq, ret);
		goto err_iounmap;
	}

	/* 1. Register /sys/devices/platform/hisi_rtc/ compatibility platform device */
	rtc->plat_dev = platform_device_register_simple(HISI_RTC_PLAT_NAME,
							-1, NULL, 0);
	if (!IS_ERR(rtc->plat_dev)) {
		if (sysfs_create_group(&rtc->plat_dev->dev.kobj, &hisi_rtc_attr_group))
			dev_warn(&pdev->dev, "failed to create hisi_rtc platform attrs\n");
	} else {
		dev_warn(&pdev->dev, "failed to register %s platform device\n",
			 HISI_RTC_PLAT_NAME);
		rtc->plat_dev = NULL;
	}

	/* 2. Expose attributes on the native RTC platform device as well */
	if (sysfs_create_group(&pdev->dev.kobj, &hisi_rtc_attr_group))
		dev_warn(&pdev->dev, "failed to create dev sysfs attrs\n");

	/* 3. Register /sys/class/rtc_manager/hisi_rtc/ */
	rtc->rtc_class = class_create(THIS_MODULE, HISI_RTC_CLASS_NAME);
	if (!IS_ERR(rtc->rtc_class)) {
		rtc->class_dev = device_create_with_groups(rtc->rtc_class,
							   &pdev->dev, MKDEV(0, 0),
							   rtc, hisi_rtc_attr_groups,
							   HISI_RTC_PLAT_NAME);
		if (IS_ERR(rtc->class_dev))
			rtc->class_dev = NULL;
	} else {
		rtc->rtc_class = NULL;
	}

	dev_info(&pdev->dev,
		 "ingenic RTC ready: /sys/devices/platform/%s (valid=%d auto_cal=%d tz=%d ppm=%d hwfcr=%ums)\n",
		 HISI_RTC_PLAT_NAME, rtc->time_valid ? 1 : 0,
		 rtc->auto_calibrate ? 1 : 0, rtc->tz_offset_min,
		 rtc->xtal_ppm, rtc->power_on_press_ms);
	return 0;

err_iounmap:
	g_hisi_rtc = NULL;
	platform_set_drvdata(pdev, NULL);
	iounmap(rtc->iomem);
err_release_mem:
	release_mem_region(rtc->res->start, resource_size(rtc->res));
err_clk:
	clk_disable_unprepare(rtc->clk);
err_free:
	kfree(rtc);
	return ret;
}

static int ingenic_rtc_remove(struct platform_device *pdev)
{
	struct ingenic_rtc *rtc = platform_get_drvdata(pdev);

	if (!rtc)
		return 0;

	if (rtc->class_dev && rtc->rtc_class)
		device_destroy(rtc->rtc_class, MKDEV(0, 0));
	if (rtc->rtc_class)
		class_destroy(rtc->rtc_class);
	sysfs_remove_group(&pdev->dev.kobj, &hisi_rtc_attr_group);
	if (rtc->plat_dev) {
		sysfs_remove_group(&rtc->plat_dev->dev.kobj, &hisi_rtc_attr_group);
		platform_device_unregister(rtc->plat_dev);
	}

	free_irq(rtc->irq, rtc);
	cancel_work_sync(&rtc->work);
	g_hisi_rtc = NULL;

	clk_disable_unprepare(rtc->clk);
	iounmap(rtc->iomem);
	release_mem_region(rtc->res->start, resource_size(rtc->res));
	platform_set_drvdata(pdev, NULL);
	kfree(rtc);
	return 0;
}

#ifdef CONFIG_PM
static int ingenic_rtc_suspend(struct platform_device *pdev, pm_message_t state)
{
	struct ingenic_rtc *rtc = platform_get_drvdata(pdev);
#ifdef CONFIG_SUSPEND_TEST
	unsigned int val;
	unsigned int test_alarm_time, sr_time;

	val = ingenic_rtc_readl(rtc, RTC_RTCCR);
	if (val & RTCCR_AE) {
		rtc->save_rtccr = val;
		rtc->os_alarm_time = ingenic_rtc_readl(rtc, RTC_RTCSAR);
	}
	val |= RTCCR_AIE | RTCCR_AE;
	ingenic_rtc_writel(rtc, RTC_RTCCR, val);

	sr_time = ingenic_rtc_readl(rtc, RTC_RTCSR);
	test_alarm_time = sr_time + CONFIG_SUSPEND_ALARM_TIME;
	if (rtc->os_alarm_time && rtc->os_alarm_time > sr_time &&
	    rtc->os_alarm_time < test_alarm_time)
		test_alarm_time = rtc->os_alarm_time;
	ingenic_rtc_writel(rtc, RTC_RTCSAR, test_alarm_time);

	printk("-------suspend count = %d\n", rtc->sleep_count++);
#endif
	if (device_may_wakeup(&pdev->dev))
		enable_irq_wake(rtc->irq);

	return 0;
}

static int ingenic_rtc_resume(struct platform_device *pdev)
{
	struct ingenic_rtc *rtc = platform_get_drvdata(pdev);

	if (device_may_wakeup(&pdev->dev))
		disable_irq_wake(rtc->irq);
#ifdef CONFIG_SUSPEND_TEST
	if (rtc->save_rtccr & RTCCR_AE) {
		ingenic_rtc_writel(rtc, RTC_RTCSAR, rtc->os_alarm_time);
		ingenic_rtc_writel(rtc, RTC_RTCCR, rtc->save_rtccr);
		rtc->os_alarm_time = 0;
		rtc->save_rtccr = 0;
	} else {
		unsigned int val;

		val = ingenic_rtc_readl(rtc, RTC_RTCCR);
		val &= ~(RTCCR_AF | RTCCR_AIE | RTCCR_AE);
		ingenic_rtc_writel(rtc, RTC_RTCCR, val);
	}
#endif
	return 0;
}
#else
#define ingenic_rtc_suspend	NULL
#define ingenic_rtc_resume	NULL
#endif

static struct platform_driver ingenic_rtc_driver = {
	.driver	= {
		.name = "rtc-ingenic",
		.of_match_table = ingenic_rtc_of_match,
	},
	.probe		= ingenic_rtc_probe,
	.remove		= ingenic_rtc_remove,
	.suspend	= ingenic_rtc_suspend,
	.resume		= ingenic_rtc_resume,
};
module_platform_driver(ingenic_rtc_driver);

MODULE_AUTHOR("Aaron <hfwang@ingenic.cn>");
MODULE_DESCRIPTION("Ingenic SoC Realtime Clock Driver (RTC)");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:ingenic-rtc");
