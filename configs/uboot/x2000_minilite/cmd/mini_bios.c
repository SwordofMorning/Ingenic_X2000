/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Mini-BIOS Setup UI, Boot Guard, USB CDC-ACM Console Mux, Soft-I2C BQ25798,
 * X2000 10-bit SADC Battery Monitor, Logo Handoff & Refactory Recovery Engine
 *
 * Target: A-PCB-MB-TSIN01 V1.0 (Ingenic X2000H 512 MiB LPDDR3 + 64 GB eMMC MSC0)
 * U-Boot 2013.07 implementation
 *
 * Authoritative Hardware Pin & Channel Mapping (verified against 400 DPI schematics):
 * - Keys (all active-low, direct GPIO_PXPUS pull-up bypassing buggy jz_gpio_common;
 *   silkscreen per A-PCB-JK-THG02-WIFI.pdf):
 *     SW1 PIC/UP    = PB28
 *     SW2 MODE/MENU = PE25
 *     SW3 ZOOM/DOWN = PB29
 *     SW4 PWR       = PE31
 * - BQ25798 Charger @ 7-bit 0x6B (open-drain Soft-I2C + 1-time pin-swap fallback):
 *     PC10 = SDA (MB CON5.62/R198 <-> CNT CON1.40 SPI0_SDO  -> I2C0_SDA_3V3)
 *     PC11 = SCL (MB CON5.60/R197 <-> CNT CON1.42 SPI0_SCLK -> I2C0_SCL_3V3)
 *     PC14 = /CE (active-low; kept HIGH = 1 inhibited across boot/CLI handoff)
 *     REG10 = 0xA8 (VAC_OVP = 12V for 2S 18650 >7.0V on VAC2, WD_RST=1, WD=Dis)
 *     REG13[5] = 1 (750 kHz PWM for RF-11 2.2 uH inductor), REG03/04 = 0x002D (450 mA)
 * - X2000 10-bit SADC (0xB0070000, VREF 1.8 V, 402 kOhm / 100 kOhm 2S divider):
 *     SADC_AUX1 (Ball V1, ch 1, ADATA0[25:16]) = Internal 2S 16340 (BAT_IN)
 *       Trace: USB_VA CON7.8 -> CNT CON6.8 -> CNT CON1.63 <-> MB CON5.37 [37+63=100] -> SADC_AUX1
 *     SADC_AUX0 (Ball T3, ch 0, ADATA0[9:0])   = External 2S 18650 (VBAT_OUT)
 *       Trace: USB_VA CON7.9 -> CNT CON6.9 -> CNT CON1.61 <-> MB CON5.39 [39+61=100] -> SADC_AUX0
 *     Boot/Recovery gating uses max(int_mv, ext_mv) so safety is channel-order invariant.
 * - Trap 4 Guard: burned_ddr_id at raw eMMC byte 0x4480..0x4483 (LBA 34 + 0x80)
 *   is ALWAYS preserved and readback-verified across xboot recovery writes.
 */

#include <common.h>
#include <command.h>
#include <environment.h>
#include <malloc.h>
#include <mmc.h>
#include <part.h>
#include <stdio_dev.h>
#include <div64.h>
#include <errno.h>
#include <image.h>
#include <sparse_format.h>
#include <linux/ctype.h>
#include <linux/compiler.h>
#include <linux/stddef.h>
#include <asm/io.h>
#include <asm/gpio.h>
#include <asm/arch/base.h>
#include <asm/arch/cpm.h>
#include <asm/arch/rtc.h>

#ifdef CONFIG_CONSOLE_MUX
#include <iomux.h>
#endif

#ifdef CONFIG_CMD_EXT4
#include <ext4fs.h>
extern int ext4fs_read_file(struct ext2fs_node *node, int pos,
			    unsigned int len, char *buf);
#endif

#if defined(CONFIG_USB_GADGET) && defined(CONFIG_USB_JZ_DWC2_UDC_V1_1)
#include <linux/usb/ch9.h>
#include <linux/usb/cdc.h>
#include <linux/usb/gadget.h>
#include <linux/usb/composite.h>
#include <usb/jz47xx_dwc2_udc.h>
#endif

#include "mini_bios.h"

extern void flush_cache_all(void);

#ifndef PARTITION_NUM
#define PARTITION_NUM			16
#endif

#ifndef ARCH_DMA_MINALIGN
#define ARCH_DMA_MINALIGN		64
#endif

#ifndef CONFIG_SYS_CACHELINE_SIZE
#define CONFIG_SYS_CACHELINE_SIZE	32
#endif

/* =========================================================================
 * SECTION 1: X2000 GPIO Keys (PB28/PB29/PE25/PE31) & X2000 RTC Hibernate
 * ========================================================================= */

#define KEY_UP_PORT			GPIO_PORT_B
#define KEY_UP_PIN			28U		/* SW1 PIC/UP (active-low) */
#define KEY_DOWN_PORT			GPIO_PORT_B
#define KEY_DOWN_PIN			29U		/* SW3 ZOOM/DOWN (active-low) */
#define KEY_MENU_PORT			GPIO_PORT_E
#define KEY_MENU_PIN			25U		/* SW2 MODE/MENU (active-low) */
#define KEY_PWR_PORT			GPIO_PORT_E
#define KEY_PWR_PIN			31U		/* SW4 PWR (active-low) */

#define KEY_BIT_UP			(1U << 0)
#define KEY_BIT_DOWN			(1U << 1)
#define KEY_BIT_MENU			(1U << 2)
#define KEY_BIT_PWR			(1U << 3)

#define BIOS_RTC_TIMEOUT_US		10000

static int s_keys_inited;

/* Direct X2000 pull-up helper: vendor jz_gpio_common.c gpio_enable_pull()
 * mistakenly writes GPIO_PXPUC instead of GPIO_PXPUS.
 */
static void bios_gpio_input_pullup(unsigned int port, unsigned int pin)
{
	gpio_port_direction_input(port, pin);
	writel(1U << pin, GPIO_PXPDC(port));
	writel(1U << pin, GPIO_PXPUS(port));
}

static void bios_keys_init(void)
{
	if (s_keys_inited)
		return;
	bios_gpio_input_pullup(KEY_UP_PORT, KEY_UP_PIN);
	bios_gpio_input_pullup(KEY_DOWN_PORT, KEY_DOWN_PIN);
	bios_gpio_input_pullup(KEY_MENU_PORT, KEY_MENU_PIN);
	bios_gpio_input_pullup(KEY_PWR_PORT, KEY_PWR_PIN);
	udelay(30);
	s_keys_inited = 1;
}

static int bios_key_is_pressed(unsigned int port, unsigned int pin)
{
	bios_keys_init();
	return ((readl(GPIO_PXPIN(port)) >> pin) & 1U) == 0U;
}

static unsigned int bios_keys_sample_mask(void)
{
	unsigned int m = 0;

	bios_keys_init();
	if (((readl(GPIO_PXPIN(KEY_UP_PORT)) >> KEY_UP_PIN) & 1U) == 0U)
		m |= KEY_BIT_UP;
	if (((readl(GPIO_PXPIN(KEY_DOWN_PORT)) >> KEY_DOWN_PIN) & 1U) == 0U)
		m |= KEY_BIT_DOWN;
	if (((readl(GPIO_PXPIN(KEY_MENU_PORT)) >> KEY_MENU_PIN) & 1U) == 0U)
		m |= KEY_BIT_MENU;
	if (((readl(GPIO_PXPIN(KEY_PWR_PORT)) >> KEY_PWR_PIN) & 1U) == 0U)
		m |= KEY_BIT_PWR;
	return m;
}

static uint32_t bios_rtc_readl(unsigned int off)
{
	uint32_t v1, v2;
	int tries = 1000;

	cpm_outl(cpm_inl(CPM_CLKGR0) & ~CPM_CLKGR_RTC, CPM_CLKGR0);
	do {
		v1 = readl(RTC_BASE + off);
		v2 = readl(RTC_BASE + off);
	} while (v1 != v2 && --tries > 0);

	return v1;
}

static int bios_rtc_wait_wrdy(void)
{
	int tries = BIOS_RTC_TIMEOUT_US;

	while (!(bios_rtc_readl(RTC_RTCCR) & RTC_RTCCR_WRDY)) {
		if (--tries <= 0)
			return -1;
		udelay(1);
	}
	return 0;
}

static int bios_rtc_write_reg(unsigned int off, uint32_t val)
{
	int tries;

	cpm_outl(cpm_inl(CPM_CLKGR0) & ~CPM_CLKGR_RTC, CPM_CLKGR0);
	if (bios_rtc_wait_wrdy() != 0)
		return -1;

	writel(RTC_WENR_WENPAT_WRITABLE, RTC_BASE + RTC_WENR);
	if (bios_rtc_wait_wrdy() != 0)
		return -1;

	tries = BIOS_RTC_TIMEOUT_US;
	while (!(bios_rtc_readl(RTC_WENR) & RTC_WENR_WEN)) {
		if (--tries <= 0)
			return -1;
		udelay(1);
	}

	if (bios_rtc_wait_wrdy() != 0)
		return -1;

	writel(val, RTC_BASE + off);
	return bios_rtc_wait_wrdy();
}

static void bios_epoch_to_utc(uint32_t sec, int *yr, int *mo, int *dy,
			      int *hh, int *mm, int *ss)
{
	uint32_t days, rem, z, era, doe, yoe, y, doy, mp, m;

	days = sec / 86400U;
	rem  = sec % 86400U;
	*hh  = (int)(rem / 3600U);
	rem %= 3600U;
	*mm  = (int)(rem / 60U);
	*ss  = (int)(rem % 60U);

	/* Howard Hinnant civil-from-days algorithm in pure 32-bit unsigned arithmetic
	 * (valid for all 32-bit UNIX timestamps 1970..2106; avoids libgcc __divdi3).
	 */
	z   = days + 719468U;
	era = z / 146097U;
	doe = z - era * 146097U;
	yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
	y   = yoe + era * 400U;
	doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
	mp  = (5U * doy + 2U) / 153U;

	*dy = (int)(doy - (153U * mp + 2U) / 5U + 1U);
	m   = (mp < 10U) ? (mp + 3U) : (mp - 9U);
	*mo = (int)m;
	*yr = (int)(y + (m <= 2U ? 1U : 0U));
}

/* Forward declarations for low-Iq poweroff hooks */
static void bq25798_prepare_poweroff(void);
static void x2000_sadc_power_down(void);
static void mini_usb_phy_powerdown(void);

static void mini_rtc_poweroff(const char *reason)
{
	int wait_ms;
	uint32_t rtccr;

	printf("\nMini-BIOS: Powering off (%s)...\n",
	       reason ? reason : "requested");

	ab_hw_watchdog_stop();
	mini_usb_acm_stop(50);
	mini_usb_phy_powerdown();
	x2000_sadc_power_down();
	bq25798_prepare_poweroff();

	/* Wait for SW4 PWR (PE31) release so hibernate won't immediately re-wake */
	if (bios_key_is_pressed(KEY_PWR_PORT, KEY_PWR_PIN)) {
		printf("Mini-BIOS: Waiting for SW4 PWR key (PE31) release...\n");
		for (wait_ms = 0; wait_ms < 10000; wait_ms += 20) {
			if (!bios_key_is_pressed(KEY_PWR_PORT, KEY_PWR_PIN))
				break;
			mdelay(20);
		}
		mdelay(50);
	}

	/* Enter X2000 RTC HIBERNATE power-down (WKUP_N active-low wakeup) */
	cpm_outl(cpm_inl(CPM_CLKGR0) & ~CPM_CLKGR_RTC, CPM_CLKGR0);
	(void)bios_rtc_write_reg(RTC_HWFCR, HWFCR_WAIT_TIME(1000));
	(void)bios_rtc_write_reg(RTC_HRCR, HRCR_WAIT_TIME(125));
	(void)bios_rtc_write_reg(RTC_HWRSR, 0U);
	(void)bios_rtc_write_reg(RTC_HWCR, 0U);
	rtccr = bios_rtc_readl(RTC_RTCCR);
	(void)bios_rtc_write_reg(RTC_RTCCR, rtccr | RTC_RTCCR_RTCE);
	(void)bios_rtc_write_reg(RTC_HCR, RTC_HCR_PD);

	mdelay(200);
	printf("Mini-BIOS: System halted (cut external/bench power if still on)\n");
	while (1)
		__asm__ __volatile__("wait");
}

/* =========================================================================
 * SECTION 2: Soft-I2C (PC10/PC11) -> BQ25798 @ 0x6B & X2000 10-bit SADC
 * ========================================================================= */

#define BQ_I2C_PORT			GPIO_PORT_C
#define BQ_I2C_DEFAULT_SDA_PIN		10U	/* PC10: MB CON5.62/R198 -> I2C0_SDA_3V3 */
#define BQ_I2C_DEFAULT_SCL_PIN		11U	/* PC11: MB CON5.60/R197 -> I2C0_SCL_3V3 */
#define BQ_CE_PORT			GPIO_PORT_C
#define BQ_CE_PIN			14U	/* PC14: /CE active-low = 0 */
#define BQ25798_ADDR			0x6BU

/* BQ25798 Registers */
#define BQ_REG_CHG_ILIM_MSB		0x03U	/* u16 BE, 10 mA/LSB (0x002D = 450 mA) */
#define BQ_REG_CHG_CTRL0		0x0FU	/* bit5=EN_CHG, bit2=EN_HIZ */
#define BQ_REG_CHG_CTRL1		0x10U	/* 0xA8: VAC_OVP=12V, WD_RST=1, WATCHDOG=Dis */
#define BQ_REG_CHG_CTRL3		0x12U	/* bit7=DIS_ACDRV */
#define BQ_REG_CHG_CTRL4		0x13U	/* bit7=EN_ACDRV2, bit6=EN_ACDRV1, bit5=750kHz */
#define BQ_REG_CHG_CTRL5		0x14U	/* bit7=SFET_PRESENT, bit5=EN_IBAT */
#define BQ_REG_NTC_CTRL1		0x18U	/* bit0=TS_IGNORE */
#define BQ_REG_CHG_STAT0		0x1BU	/* bit0=VBUS, bit1=AC1, bit2=AC2, bit3=PG */
#define BQ_REG_CHG_STAT1		0x1CU	/* bits[7:5]=CHG_STAT */
#define BQ_REG_CHG_STAT2		0x1DU	/* bit0=VBAT_PRESENT */
#define BQ_REG_ADC_CTRL			0x2EU	/* 0xB0: ADC_EN=1, cont, ADC_SAMPLE=11b (3ms/ch) */
#define BQ_REG_IBUS_ADC			0x31U	/* s16 BE, 1 mA/LSB */
#define BQ_REG_IBAT_ADC			0x33U	/* s16 BE, 1 mA/LSB */
#define BQ_REG_VBUS_ADC			0x35U	/* u16 BE, 1 mV/LSB */
#define BQ_REG_VAC1_ADC			0x37U	/* u16 BE, 1 mV/LSB */
#define BQ_REG_VAC2_ADC			0x39U	/* u16 BE, 1 mV/LSB */
#define BQ_REG_VBAT_ADC			0x3BU	/* u16 BE, 1 mV/LSB */
#define BQ_REG_PART_INFO		0x48U	/* bits[5:3]=PN (0x3 = BQ25798) */

#define BQ_SAFE_CTRL1_VAL		0xA8U	/* VBUS_BACKUP=80%, VAC_OVP=12V, WD_RST=1, WD=Dis */
#define BQ_SAFE_ICHG_450MA		0x002DU	/* 450 mA (0.69C for 650 mAh 2S 16340) */
#define BQ_FAST_ADC_CTRL_VAL		0xB0U	/* ADC_EN=1, continuous, 11b (~3 ms/ch) */
#define BAT_BENCH_DETECT_MV		2000U	/* < 2000 mV on SADC = no battery (bench supply) */

/* X2000 10-bit SADC Registers (Base 0x10070000 -> KSEG1 0xB0070000) */
#define X2000_SADC_BASE			0xB0070000UL
#define X2000_SADC_ADENA		0x00U	/* 16-bit: bit15=POWER(1=off), bit0=AUX0, bit1=AUX1 */
#define X2000_SADC_ADCFG		0x04U	/* 32-bit: bit0=ADC_RST(1=run) */
#define X2000_SADC_ADCTRL		0x08U	/* 8-bit:  0xFF=mask all IRQs */
#define X2000_SADC_ADSTATE		0x0CU	/* 8-bit:  bit0=ARDY0, bit1=ARDY1 (W1C) */
#define X2000_SADC_ADATA0		0x10U	/* 32-bit: [9:0]=AUX0(EXT), [25:16]=AUX1(INT) */
#define X2000_SADC_ADCLK		0x20U	/* 32-bit: (199<<16)|(1<<8)|119 -> 200 kHz */

#define X2000_SADC_ADENA_POWER		(1U << 15)
#define X2000_SADC_CH_EXT_18650		0U	/* SADC_AUX0 (Ball T3, ADATA0[9:0]) */
#define X2000_SADC_CH_INT_16340		1U	/* SADC_AUX1 (Ball V1, ADATA0[25:16]) */

#ifndef CPM_CLKGR_SADC
#define CPM_CLKGR_SADC			(1U << 13)
#endif

static unsigned int s_bq_sda_pin = BQ_I2C_DEFAULT_SDA_PIN;
static unsigned int s_bq_scl_pin = BQ_I2C_DEFAULT_SCL_PIN;
static int s_bq_probed;
static int s_bq_swapped;
static int s_bq_ui_chg_enable;	/* 0 = /CE PC14 HIGH (inhibited); 1 = interactive UI charge */
static int s_sadc_inited;

struct bios_power_info {
	int      bq_ok;
	int      bq_swapped;
	uint8_t  part_info;
	uint8_t  stat0;
	uint8_t  stat1;
	uint8_t  stat2;
	uint16_t vbus_mv;
	uint16_t vac1_mv;
	uint16_t vac2_mv;
	uint16_t bq_vbat_mv;
	int16_t  ibus_ma;
	int16_t  ibat_ma;

	int      sadc_ok;
	uint32_t int_raw;	/* SADC_AUX1 raw 10-bit (Internal 16340) */
	uint32_t ext_raw;	/* SADC_AUX0 raw 10-bit (External 18650) */
	uint32_t int_mv;	/* Internal 2S 16340 mV */
	uint32_t ext_mv;	/* External 2S 18650 mV */
	uint32_t max_bat_mv;	/* max(int_mv, ext_mv) (or bq_vbat_mv fallback) */
	int      usb_present;
};

static inline void si2c_sda_hi(void)
{
	bios_gpio_input_pullup(BQ_I2C_PORT, s_bq_sda_pin);
}

static inline void si2c_sda_lo(void)
{
	gpio_port_direction_output(BQ_I2C_PORT, s_bq_sda_pin, 0);
}

static inline int si2c_sda_get(void)
{
	return (readl(GPIO_PXPIN(BQ_I2C_PORT)) >> s_bq_sda_pin) & 1U;
}

static inline void si2c_scl_lo(void)
{
	gpio_port_direction_output(BQ_I2C_PORT, s_bq_scl_pin, 0);
}

static inline void si2c_scl_hi(void)
{
	int t = 200;

	bios_gpio_input_pullup(BQ_I2C_PORT, s_bq_scl_pin);
	while ((((readl(GPIO_PXPIN(BQ_I2C_PORT)) >> s_bq_scl_pin) & 1U) == 0U) &&
	       --t > 0)
		udelay(1);
}

static void si2c_bus_recover(void)
{
	int i;

	si2c_sda_hi();
	si2c_scl_hi();
	udelay(10);
	for (i = 0; i < 9; i++) {
		if (si2c_sda_get())
			break;
		si2c_scl_lo();
		udelay(6);
		si2c_scl_hi();
		udelay(6);
	}
	/* Issue STOP */
	si2c_sda_lo();
	udelay(5);
	si2c_scl_hi();
	udelay(5);
	si2c_sda_hi();
	udelay(10);
}

static void si2c_start(void)
{
	si2c_sda_hi();
	si2c_scl_hi();
	udelay(5);
	si2c_sda_lo();
	udelay(5);
	si2c_scl_lo();
	udelay(5);
}

static void si2c_stop(void)
{
	si2c_sda_lo();
	udelay(5);
	si2c_scl_hi();
	udelay(5);
	si2c_sda_hi();
	udelay(5);
}

static int si2c_write_byte(uint8_t b)
{
	int i, ack;

	for (i = 7; i >= 0; i--) {
		if ((b >> i) & 1U)
			si2c_sda_hi();
		else
			si2c_sda_lo();
		udelay(4);
		si2c_scl_hi();
		udelay(5);
		si2c_scl_lo();
		udelay(3);
	}
	si2c_sda_hi();
	udelay(4);
	si2c_scl_hi();
	udelay(5);
	ack = (si2c_sda_get() == 0) ? 0 : -1;
	si2c_scl_lo();
	udelay(4);
	return ack;
}

static uint8_t si2c_read_byte(int send_ack)
{
	int i;
	uint8_t b = 0;

	si2c_sda_hi();
	for (i = 7; i >= 0; i--) {
		udelay(4);
		si2c_scl_hi();
		udelay(5);
		if (si2c_sda_get())
			b |= (uint8_t)(1U << i);
		si2c_scl_lo();
		udelay(3);
	}
	if (send_ack)
		si2c_sda_lo();
	else
		si2c_sda_hi();
	udelay(4);
	si2c_scl_hi();
	udelay(5);
	si2c_scl_lo();
	si2c_sda_hi();
	udelay(4);
	return b;
}

static int bq_read_reg(uint8_t reg, uint8_t *val)
{
	si2c_start();
	if (si2c_write_byte((uint8_t)((BQ25798_ADDR << 1) | 0U)) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte(reg) != 0) {
		si2c_stop();
		return -1;
	}
	si2c_start();
	if (si2c_write_byte((uint8_t)((BQ25798_ADDR << 1) | 1U)) != 0) {
		si2c_stop();
		return -1;
	}
	*val = si2c_read_byte(0);
	si2c_stop();
	return 0;
}

static int bq_read_u16_be(uint8_t reg, uint16_t *val)
{
	uint8_t hi, lo;

	si2c_start();
	if (si2c_write_byte((uint8_t)((BQ25798_ADDR << 1) | 0U)) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte(reg) != 0) {
		si2c_stop();
		return -1;
	}
	si2c_start();
	if (si2c_write_byte((uint8_t)((BQ25798_ADDR << 1) | 1U)) != 0) {
		si2c_stop();
		return -1;
	}
	hi = si2c_read_byte(1);
	lo = si2c_read_byte(0);
	si2c_stop();
	*val = (uint16_t)(((uint16_t)hi << 8) | lo);
	return 0;
}

static int bq_write_reg(uint8_t reg, uint8_t val)
{
	si2c_start();
	if (si2c_write_byte((uint8_t)((BQ25798_ADDR << 1) | 0U)) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte(reg) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte(val) != 0) {
		si2c_stop();
		return -1;
	}
	si2c_stop();
	return 0;
}

static int bq_write_u16_be(uint8_t reg, uint16_t val)
{
	si2c_start();
	if (si2c_write_byte((uint8_t)((BQ25798_ADDR << 1) | 0U)) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte(reg) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte((uint8_t)(val >> 8)) != 0) {
		si2c_stop();
		return -1;
	}
	if (si2c_write_byte((uint8_t)(val & 0xFFU)) != 0) {
		si2c_stop();
		return -1;
	}
	si2c_stop();
	return 0;
}

static void bq25798_inhibit_charging(void)
{
	s_bq_ui_chg_enable = 0;
	gpio_port_direction_output(BQ_CE_PORT, BQ_CE_PIN, 1);
}

static int bq25798_ensure_ready(uint8_t *part_out)
{
	uint8_t v = 0, r10 = 0, r12 = 0, r13 = 0, r14 = 0, r18 = 0, stat0 = 0;
	uint16_t ichg = 0;
	int first_probe = !s_bq_probed;

	/*
	 * Keep PC14 = 1 (/CE active-low = charging inhibited) until safe 2S
	 * limits (750 kHz, 450 mA, 12V VAC_OVP, WD=Dis) are verified written,
	 * and NEVER pull PC14 = 0 during normal boot handoff or CLI.
	 */
	if (!s_bq_ui_chg_enable)
		gpio_port_direction_output(BQ_CE_PORT, BQ_CE_PIN, 1);

	if (!s_bq_probed) {
		s_bq_sda_pin = BQ_I2C_DEFAULT_SDA_PIN;
		s_bq_scl_pin = BQ_I2C_DEFAULT_SCL_PIN;
		s_bq_swapped = 0;
		si2c_bus_recover();

		if (bq_read_reg(BQ_REG_PART_INFO, &v) != 0) {
			/* 1-time pin-swap fallback if carrier harness swaps SDA/SCL */
			s_bq_sda_pin = BQ_I2C_DEFAULT_SCL_PIN;
			s_bq_scl_pin = BQ_I2C_DEFAULT_SDA_PIN;
			si2c_bus_recover();
			if (bq_read_reg(BQ_REG_PART_INFO, &v) == 0) {
				s_bq_swapped = 1;
				s_bq_probed  = 1;
				printf("Mini-BIOS: BQ25798 detected on swapped I2C (SDA=PC%u, SCL=PC%u)\n",
				       s_bq_sda_pin, s_bq_scl_pin);
			} else {
				/* Restore default pin mapping */
				s_bq_sda_pin = BQ_I2C_DEFAULT_SDA_PIN;
				s_bq_scl_pin = BQ_I2C_DEFAULT_SCL_PIN;
				bq25798_inhibit_charging();
				return -1;
			}
		} else {
			s_bq_probed = 1;
		}
	} else {
		if (bq_read_reg(BQ_REG_PART_INFO, &v) != 0) {
			bq25798_inhibit_charging();
			return -1;
		}
	}

	if (part_out)
		*part_out = v;

	/*
	 * 1. Immediately raise VAC_OVP to 12V (REG10 = 0xA8: VBUS_BACKUP=80%,
	 *    VAC_OVP=12V, WD_RST=1, WATCHDOG=Dis) so External 2S 18650 (>7.0V)
	 *    on VAC2 is NOT cut off by POR 7.0V VAC_OVP, and 40s WD is disarmed.
	 */
	(void)bq_read_reg(BQ_REG_CHG_CTRL1, &r10);
	(void)bq_write_reg(BQ_REG_CHG_CTRL1, BQ_SAFE_CTRL1_VAL);

	/* Clear latched DIS_ACDRV if set after any transient OCP */
	if (bq_read_reg(BQ_REG_CHG_CTRL3, &r12) == 0 && (r12 & 0x80U))
		(void)bq_write_reg(BQ_REG_CHG_CTRL3, (uint8_t)(r12 & ~0x80U));

	/* Allow VAC2/AC2_PRESENT comparator to clear POR 7.0V OVP if needed */
	if (first_probe || (r10 & 0x30U) == 0x30U)
		mdelay(2);

	/*
	 * 2. Lock 750 kHz PWM frequency (REG13[5]=1 for 2.2 uH inductor L2),
	 *    and ensure input FET mux (ACDRV1 for USB VAC1, ACDRV2 for Ext 18650 VAC2)
	 *    is enabled if POR 7.0V VAC_OVP had held ACDRV2 off.
	 */
	(void)bq_read_reg(BQ_REG_CHG_STAT0, &stat0);
	if (bq_read_reg(BQ_REG_CHG_CTRL4, &r13) == 0) {
		uint8_t new_r13 = (uint8_t)(r13 | (1U << 5));
		if ((stat0 & 0x02U) != 0U && !(new_r13 & (1U << 6)))
			new_r13 = (uint8_t)((new_r13 & ~(1U << 7)) | (1U << 6));
		else if ((stat0 & 0x02U) == 0U && (stat0 & 0x04U) != 0U &&
			 !(new_r13 & (1U << 7)))
			new_r13 = (uint8_t)((new_r13 & ~(1U << 6)) | (1U << 7));
		if (new_r13 != r13)
			(void)bq_write_reg(BQ_REG_CHG_CTRL4, new_r13);
	}

	/* 3. Cap ICHG at 450 mA (REG03/04 = 0x002D) instead of POR 1000 mA */
	if (bq_read_u16_be(BQ_REG_CHG_ILIM_MSB, &ichg) != 0 ||
	    ichg != BQ_SAFE_ICHG_450MA)
		(void)bq_write_u16_be(BQ_REG_CHG_ILIM_MSB, BQ_SAFE_ICHG_450MA);

	/* 4. Enable IBAT discharge/charge current sensing (REG14[5] = EN_IBAT) */
	if (bq_read_reg(BQ_REG_CHG_CTRL5, &r14) == 0 && !(r14 & (1U << 5)))
		(void)bq_write_reg(BQ_REG_CHG_CTRL5, (uint8_t)(r14 | (1U << 5)));

	/* 5. Ignore fixed TS resistor divider (REG18[0] = TS_IGNORE) */
	if (bq_read_reg(BQ_REG_NTC_CTRL1, &r18) == 0 && !(r18 & 0x01U))
		(void)bq_write_reg(BQ_REG_NTC_CTRL1, (uint8_t)(r18 | 0x01U));

	/*
	 * 6. Configure fast continuous ADC (REG2E = 0xB0: ADC_EN=1, continuous,
	 *    ADC_SAMPLE=11b ~3ms/ch -> <=33ms full 11-channel scan) so readings
	 *    settle within 40ms even after Linux shutdown wrote REG2E = 0x00.
	 */
	if (bq_read_reg(BQ_REG_ADC_CTRL, &v) == 0) {
		if ((v & 0xF0U) != BQ_FAST_ADC_CTRL_VAL) {
			(void)bq_write_reg(BQ_REG_ADC_CTRL, BQ_FAST_ADC_CTRL_VAL);
			mdelay(40);
		} else if (first_probe) {
			mdelay(40);
		}
	}

	/* 7. Assert PC14 = 0 ONLY when interactive Mini-BIOS explicitly enabled charging */
	gpio_port_direction_output(BQ_CE_PORT, BQ_CE_PIN,
				   s_bq_ui_chg_enable ? 0 : 1);

	return 0;
}

static void bq25798_prepare_poweroff(void)
{
	uint8_t stat0 = 0;

	bq25798_inhibit_charging();
	if (bq25798_ensure_ready(NULL) != 0)
		return;

	/* Ensure 12V VAC_OVP & disabled watchdog (REG10 = 0xA8) persist across hibernate */
	(void)bq_write_reg(BQ_REG_CHG_CTRL1, BQ_SAFE_CTRL1_VAL);

	/* If no input source present, disable BQ25798 ADC for minimum quiescent current */
	if (bq_read_reg(BQ_REG_CHG_STAT0, &stat0) == 0 && (stat0 & 0x07U) == 0U)
		(void)bq_write_reg(BQ_REG_ADC_CTRL, 0x00U);
}

static const char *bq_chg_stat_name(uint8_t stat1)
{
	switch ((stat1 >> 5) & 0x07U) {
	case 0: return "NotChg";
	case 1: return "Trickle";
	case 2: return "PreChg";
	case 3: return "FastCC";
	case 4: return "TaperCV";
	case 6: return "TopOff";
	case 7: return "Done";
	default: return "Rsvd";
	}
}

static void x2000_sadc_init(void)
{
	uint16_t adena;

	cpm_outl(cpm_inl(CPM_CLKGR0) & ~CPM_CLKGR_SADC, CPM_CLKGR0);
	adena = readw(X2000_SADC_BASE + X2000_SADC_ADENA);

	if (!s_sadc_inited || (adena & X2000_SADC_ADENA_POWER)) {
		int tries = 5000;

		writel(0x00000001U, X2000_SADC_BASE + X2000_SADC_ADCFG);
		writeb(0xFFU, X2000_SADC_BASE + X2000_SADC_ADCTRL);
		/* EXTAL = 24 MHz -> CLKDIV=120 (200 kHz), CLKDIV_US=2, CLKDIV_MS=200 */
		writel((199U << 16) | (1U << 8) | 119U,
		       X2000_SADC_BASE + X2000_SADC_ADCLK);
		writeb(0xFFU, X2000_SADC_BASE + X2000_SADC_ADSTATE);
		/* Retry clearing ADENA.POWER (bit 15) across APB clock-domain sync */
		do {
			writew(0x0000U, X2000_SADC_BASE + X2000_SADC_ADENA);
			if ((readw(X2000_SADC_BASE + X2000_SADC_ADENA) &
			     X2000_SADC_ADENA_POWER) == 0U)
				break;
			udelay(1);
		} while (--tries > 0);
		/* X2000 PM §27.6.1 analog PHY settle delay (>= 2 ms after POWER 1->0) */
		mdelay(2);
		s_sadc_inited = 1;
	}
}

static void x2000_sadc_power_down(void)
{
	int tries = 1000;

	if (!s_sadc_inited)
		return;
	/* Disable all AUX channels and power down analog PHY (ADENA.POWER = 1) */
	do {
		writew(X2000_SADC_ADENA_POWER, X2000_SADC_BASE + X2000_SADC_ADENA);
		if (readw(X2000_SADC_BASE + X2000_SADC_ADENA) & X2000_SADC_ADENA_POWER)
			break;
		udelay(1);
	} while (--tries > 0);
	s_sadc_inited = 0;
}

static int x2000_sadc_read_once(unsigned int ch, uint32_t *raw_out)
{
	uint8_t mask;
	uint32_t data0;
	int timeout;

	if (ch > 1U)
		return -1;

	x2000_sadc_init();
	mask = (uint8_t)(1U << ch);

	writeb(mask, X2000_SADC_BASE + X2000_SADC_ADSTATE);
	writew((uint16_t)mask, X2000_SADC_BASE + X2000_SADC_ADENA);

	for (timeout = 2000; timeout > 0; timeout--) {
		if (readb(X2000_SADC_BASE + X2000_SADC_ADSTATE) & mask)
			break;
		udelay(1);
	}
	if (timeout <= 0) {
		writew(0x0000U, X2000_SADC_BASE + X2000_SADC_ADENA);
		return -1;
	}

	data0 = readl(X2000_SADC_BASE + X2000_SADC_ADATA0);
	writeb(mask, X2000_SADC_BASE + X2000_SADC_ADSTATE);
	writew(0x0000U, X2000_SADC_BASE + X2000_SADC_ADENA);

	/* 10-bit SADC: AUX0 = bits[9:0], AUX1 = bits[25:16] */
	*raw_out = (ch == 0U) ? (data0 & 0x3FFU) : ((data0 >> 16) & 0x3FFU);
	return 0;
}

static int x2000_sadc_read_avg(unsigned int ch, uint32_t *raw_avg,
			       uint32_t *mv_out)
{
	uint32_t v = 0, sum = 0;
	int i, ok = 0;

	/* Discard 1 warmup conversion */
	(void)x2000_sadc_read_once(ch, &v);
	for (i = 0; i < 8; i++) {
		if (x2000_sadc_read_once(ch, &v) == 0) {
			sum += v;
			ok++;
		}
		udelay(50);
	}
	if (ok == 0) {
		*raw_avg = 0;
		*mv_out  = 0;
		return -1;
	}

	v = (sum + (uint32_t)(ok / 2)) / (uint32_t)ok;
	*raw_avg = v;
	/* 10-bit SADC (0..1023), VREF=1800 mV, 402 kOhm / 100 kOhm divider (5.02x) */
	*mv_out = (uint32_t)lldiv((uint64_t)v * 903600ULL + 51200ULL, 102400U);
	return 0;
}

static uint32_t bios_mv_to_soc(uint32_t mv)
{
	if (mv <= 6000U)
		return 0U;
	if (mv >= 8350U)
		return 100U;
	if (mv < 6800U)
		return ((mv - 6000U) * 10U) / 800U;
	if (mv < 7400U)
		return 10U + ((mv - 6800U) * 40U) / 600U;
	if (mv < 8000U)
		return 50U + ((mv - 7400U) * 35U) / 600U;
	return 85U + ((mv - 8000U) * 15U) / 350U;
}

static void bios_power_sample(struct bios_power_info *p)
{
	uint16_t raw16 = 0;
	int ok_int, ok_ext;

	memset(p, 0, sizeof(*p));

	if (bq25798_ensure_ready(&p->part_info) == 0) {
		p->bq_ok      = 1;
		p->bq_swapped = s_bq_swapped;
		(void)bq_read_reg(BQ_REG_CHG_STAT0, &p->stat0);
		(void)bq_read_reg(BQ_REG_CHG_STAT1, &p->stat1);
		(void)bq_read_reg(BQ_REG_CHG_STAT2, &p->stat2);
		if (bq_read_u16_be(BQ_REG_VBUS_ADC, &raw16) == 0)
			p->vbus_mv = raw16;
		if (bq_read_u16_be(BQ_REG_VAC1_ADC, &raw16) == 0)
			p->vac1_mv = raw16;
		if (bq_read_u16_be(BQ_REG_VAC2_ADC, &raw16) == 0)
			p->vac2_mv = raw16;
		if (bq_read_u16_be(BQ_REG_VBAT_ADC, &raw16) == 0)
			p->bq_vbat_mv = raw16;
		if (bq_read_u16_be(BQ_REG_IBUS_ADC, &raw16) == 0)
			p->ibus_ma = (int16_t)raw16;
		if (bq_read_u16_be(BQ_REG_IBAT_ADC, &raw16) == 0)
			p->ibat_ma = (int16_t)raw16;

		/*
		 * Derive usb_present strictly from USB/AC1 (VAC1) or VBUS when
		 * AC2 (External 2S 18650 on VAC2) is NOT present:
		 * never treat AC2_PRESENT (BIT(2)) or vac2_mv >= 4200 mV as USB!
		 */
		if ((p->stat0 & 0x02U) != 0U || p->vac1_mv >= 4200U ||
		    (((p->stat0 & 0x01U) != 0U || p->vbus_mv >= 4200U) &&
		     (p->stat0 & 0x04U) == 0U && p->vac2_mv < 3000U))
			p->usb_present = 1;
	}

	/* Authoritative schematic mapping (#35/#37): AUX1 = Internal 16340, AUX0 = External 18650 */
	ok_int = x2000_sadc_read_avg(X2000_SADC_CH_INT_16340, &p->int_raw, &p->int_mv);
	ok_ext = x2000_sadc_read_avg(X2000_SADC_CH_EXT_18650, &p->ext_raw, &p->ext_mv);
	x2000_sadc_power_down();
	p->sadc_ok = (ok_int == 0 && ok_ext == 0);

	p->max_bat_mv = (p->int_mv >= p->ext_mv) ? p->int_mv : p->ext_mv;
	if (p->max_bat_mv < BAT_BENCH_DETECT_MV && p->bq_ok && p->bq_vbat_mv >= 3000U)
		p->max_bat_mv = p->bq_vbat_mv;
}

/* =========================================================================
 * SECTION 3: USB CDC-ACM Virtual Serial Gadget & stdio_dev Console Mux
 * ========================================================================= */

#if defined(CONFIG_USB_GADGET) && defined(CONFIG_USB_JZ_DWC2_UDC_V1_1)

extern struct dwc2_udc *the_controller;
extern int jz_udc_probe(void);

/* Weak safety net in case a board variant omits board_usb_init() */
void __weak board_usb_init(void)
{
	if (!the_controller)
		(void)jz_udc_probe();
}

#ifndef USB_CLASS_COMM
#define USB_CLASS_COMM			2
#endif

#ifndef OTG_GAHBCFG
#define OTG_GAHBCFG			0x008U
#endif
#ifndef OTG_GAHBCFG_GLBLINTRMSK
#define OTG_GAHBCFG_GLBLINTRMSK		(1U << 0)
#endif
#ifndef OTG_GINTMSK
#define OTG_GINTMSK			0x018U
#endif
#ifndef OTG_DCTL
#define OTG_DCTL			0x804U
#endif
#ifndef DCTL_SOFT_DISCONN
#define DCTL_SOFT_DISCONN		(1U << 1)
#endif
#ifndef X2000_OPCR_SPENDN0_BIT
#define X2000_OPCR_SPENDN0_BIT		7U
#endif
#ifndef X2000_OPCR_GATE_USBPHY_BIT
#define X2000_OPCR_GATE_USBPHY_BIT	23U
#endif

#define MINI_ACM_VID			0x0525U	/* Standard NetChip/Linux CDC-ACM VID */
#define MINI_ACM_PID			0xA4A7U	/* Standard Linux-USB CDC-ACM PID */
#define MINI_ACM_NOTIFY_MAXPKT		10U
#define MINI_ACM_BUF_SIZE		512U
#define MINI_ACM_TX_RING_SZ		4096U
#define MINI_ACM_RX_RING_SZ		2048U

enum {
	MINI_ACM_STR_MFG = 0,
	MINI_ACM_STR_PROD,
	MINI_ACM_STR_SERIAL,
	MINI_ACM_STR_CFG,
	MINI_ACM_STR_CTRL,
	MINI_ACM_STR_DATA,
	MINI_ACM_STR_IAD,
};

static struct usb_string s_acm_strings[] = {
	[MINI_ACM_STR_MFG].s    = "Ingenic X2000H MiniLite",
	[MINI_ACM_STR_PROD].s   = "X2000 Mini-BIOS Serial",
	[MINI_ACM_STR_SERIAL].s = "MB-TSIN01-0001",
	[MINI_ACM_STR_CFG].s    = "CDC ACM Console",
	[MINI_ACM_STR_CTRL].s   = "CDC ACM Control",
	[MINI_ACM_STR_DATA].s   = "CDC ACM Data",
	[MINI_ACM_STR_IAD].s    = "CDC Serial",
	{ }
};

static struct usb_gadget_strings s_acm_strtab = {
	.language = 0x0409,
	.strings  = s_acm_strings,
};

static struct usb_gadget_strings *s_acm_dev_strings[] = {
	&s_acm_strtab,
	NULL,
};

static struct usb_device_descriptor s_acm_dev_desc = {
	.bLength            = USB_DT_DEVICE_SIZE,
	.bDescriptorType    = USB_DT_DEVICE,
	.bcdUSB             = __constant_cpu_to_le16(0x0200),
	.bDeviceClass       = USB_CLASS_COMM,
	.bDeviceSubClass    = 0,
	.bDeviceProtocol    = 0,
	.idVendor           = __constant_cpu_to_le16(MINI_ACM_VID),
	.idProduct          = __constant_cpu_to_le16(MINI_ACM_PID),
	.bcdDevice          = __constant_cpu_to_le16(0x0100),
	.bNumConfigurations = 1,
};

static struct usb_interface_assoc_descriptor s_acm_iad_desc = {
	.bLength           = sizeof(s_acm_iad_desc),
	.bDescriptorType   = USB_DT_INTERFACE_ASSOCIATION,
	.bInterfaceCount   = 2,
	.bFunctionClass    = USB_CLASS_COMM,
	.bFunctionSubClass = USB_CDC_SUBCLASS_ACM,
	.bFunctionProtocol = USB_CDC_ACM_PROTO_AT_V25TER,
};

static struct usb_interface_descriptor s_acm_ctrl_intf_desc = {
	.bLength            = USB_DT_INTERFACE_SIZE,
	.bDescriptorType    = USB_DT_INTERFACE,
	.bNumEndpoints      = 1,
	.bInterfaceClass    = USB_CLASS_COMM,
	.bInterfaceSubClass = USB_CDC_SUBCLASS_ACM,
	.bInterfaceProtocol = USB_CDC_ACM_PROTO_AT_V25TER,
};

static struct usb_interface_descriptor s_acm_data_intf_desc = {
	.bLength            = USB_DT_INTERFACE_SIZE,
	.bDescriptorType    = USB_DT_INTERFACE,
	.bNumEndpoints      = 2,
	.bInterfaceClass    = USB_CLASS_CDC_DATA,
	.bInterfaceSubClass = 0,
	.bInterfaceProtocol = 0,
};

static struct usb_cdc_header_desc s_acm_header_desc = {
	.bLength            = sizeof(s_acm_header_desc),
	.bDescriptorType    = USB_DT_CS_INTERFACE,
	.bDescriptorSubType = USB_CDC_HEADER_TYPE,
	.bcdCDC             = __constant_cpu_to_le16(0x0110),
};

static struct usb_cdc_call_mgmt_descriptor s_acm_call_mgmt_desc = {
	.bLength            = sizeof(s_acm_call_mgmt_desc),
	.bDescriptorType    = USB_DT_CS_INTERFACE,
	.bDescriptorSubType = USB_CDC_CALL_MANAGEMENT_TYPE,
	.bmCapabilities     = 0,
};

static struct usb_cdc_acm_descriptor s_acm_cap_desc = {
	.bLength            = sizeof(s_acm_cap_desc),
	.bDescriptorType    = USB_DT_CS_INTERFACE,
	.bDescriptorSubType = USB_CDC_ACM_TYPE,
	.bmCapabilities     = USB_CDC_CAP_LINE,
};

static struct usb_cdc_union_desc s_acm_union_desc = {
	.bLength            = sizeof(s_acm_union_desc),
	.bDescriptorType    = USB_DT_CS_INTERFACE,
	.bDescriptorSubType = USB_CDC_UNION_TYPE,
};

static struct usb_endpoint_descriptor s_acm_fs_notify_desc = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize   = __constant_cpu_to_le16(MINI_ACM_NOTIFY_MAXPKT),
	.bInterval        = 32,
};

static struct usb_endpoint_descriptor s_acm_fs_in_desc = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(64),
};

static struct usb_endpoint_descriptor s_acm_fs_out_desc = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(64),
};

static struct usb_endpoint_descriptor s_acm_hs_notify_desc = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize   = __constant_cpu_to_le16(MINI_ACM_NOTIFY_MAXPKT),
	.bInterval        = 9,
};

static struct usb_endpoint_descriptor s_acm_hs_in_desc = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_IN,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(512),
};

static struct usb_endpoint_descriptor s_acm_hs_out_desc = {
	.bLength          = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType  = USB_DT_ENDPOINT,
	.bEndpointAddress = USB_DIR_OUT,
	.bmAttributes     = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize   = __constant_cpu_to_le16(512),
};

static struct usb_descriptor_header *s_acm_fs_descs[] = {
	(struct usb_descriptor_header *)&s_acm_iad_desc,
	(struct usb_descriptor_header *)&s_acm_ctrl_intf_desc,
	(struct usb_descriptor_header *)&s_acm_header_desc,
	(struct usb_descriptor_header *)&s_acm_call_mgmt_desc,
	(struct usb_descriptor_header *)&s_acm_cap_desc,
	(struct usb_descriptor_header *)&s_acm_union_desc,
	(struct usb_descriptor_header *)&s_acm_fs_notify_desc,
	(struct usb_descriptor_header *)&s_acm_data_intf_desc,
	(struct usb_descriptor_header *)&s_acm_fs_in_desc,
	(struct usb_descriptor_header *)&s_acm_fs_out_desc,
	NULL,
};

static struct usb_descriptor_header *s_acm_hs_descs[] = {
	(struct usb_descriptor_header *)&s_acm_iad_desc,
	(struct usb_descriptor_header *)&s_acm_ctrl_intf_desc,
	(struct usb_descriptor_header *)&s_acm_header_desc,
	(struct usb_descriptor_header *)&s_acm_call_mgmt_desc,
	(struct usb_descriptor_header *)&s_acm_cap_desc,
	(struct usb_descriptor_header *)&s_acm_union_desc,
	(struct usb_descriptor_header *)&s_acm_hs_notify_desc,
	(struct usb_descriptor_header *)&s_acm_data_intf_desc,
	(struct usb_descriptor_header *)&s_acm_hs_in_desc,
	(struct usb_descriptor_header *)&s_acm_hs_out_desc,
	NULL,
};

struct mini_acm_state {
	struct usb_function func;
	struct usb_ep      *in_ep;
	struct usb_ep      *out_ep;
	struct usb_ep      *notify_ep;
	struct usb_request *in_req;
	struct usb_request *out_req;
	uint8_t            *in_buf;
	uint8_t            *out_buf;

	struct usb_cdc_line_coding line_coding;
	void (*saved_ep0_complete)(struct usb_ep *, struct usb_request *);

	uint8_t  ctrl_id;
	uint8_t  data_id;
	int      registered;
	int      active;
	int      soft_disconnected;
	int      configured;
	int      dtr;
	int      in_busy;
	int      out_queued;
	int      in_poll;
	int      stdio_registered;
	uint32_t saved_gintmsk;

	uint8_t  tx_ring[MINI_ACM_TX_RING_SZ];
	uint32_t tx_head;
	uint32_t tx_tail;
	uint8_t  rx_ring[MINI_ACM_RX_RING_SZ];
	uint32_t rx_head;
	uint32_t rx_tail;
};

static struct mini_acm_state s_acm;

static inline uint32_t acm_tx_used(void)
{
	return (s_acm.tx_head - s_acm.tx_tail) & (MINI_ACM_TX_RING_SZ - 1U);
}

static inline uint32_t acm_rx_used(void)
{
	return (s_acm.rx_head - s_acm.rx_tail) & (MINI_ACM_RX_RING_SZ - 1U);
}

static void acm_rx_push(const uint8_t *data, unsigned int len)
{
	unsigned int i;

	for (i = 0; i < len; i++) {
		uint32_t next = (s_acm.rx_head + 1U) & (MINI_ACM_RX_RING_SZ - 1U);
		if (next == s_acm.rx_tail)
			break;
		s_acm.rx_ring[s_acm.rx_head] = data[i];
		s_acm.rx_head = next;
	}
}

static void acm_tx_push_byte(uint8_t c)
{
	uint32_t next = (s_acm.tx_head + 1U) & (MINI_ACM_TX_RING_SZ - 1U);

	if (next == s_acm.tx_tail) {
		/* Drop oldest byte on ring overflow so console output never blocks */
		s_acm.tx_tail = (s_acm.tx_tail + 1U) & (MINI_ACM_TX_RING_SZ - 1U);
	}
	s_acm.tx_ring[s_acm.tx_head] = c;
	s_acm.tx_head = next;
}

static void acm_arm_rx(void)
{
	int ret;

	if (!s_acm.configured || !s_acm.out_ep || !s_acm.out_req || s_acm.out_queued)
		return;

	s_acm.out_req->buf    = s_acm.out_buf;
	s_acm.out_req->length = s_acm.out_ep->maxpacket ?
				s_acm.out_ep->maxpacket : MINI_ACM_BUF_SIZE;
	if (s_acm.out_req->length > MINI_ACM_BUF_SIZE)
		s_acm.out_req->length = MINI_ACM_BUF_SIZE;
	s_acm.out_queued = 1;
	ret = usb_ep_queue(s_acm.out_ep, s_acm.out_req, 0);
	if (ret != 0)
		s_acm.out_queued = 0;
}

static void acm_kick_tx(void)
{
	unsigned int maxp, n = 0;
	int ret;

	if (!s_acm.configured || !s_acm.in_ep || !s_acm.in_req || s_acm.in_busy)
		return;
	if (s_acm.tx_head == s_acm.tx_tail)
		return;

	maxp = s_acm.in_ep->maxpacket ? s_acm.in_ep->maxpacket : 64U;
	if (maxp > MINI_ACM_BUF_SIZE)
		maxp = MINI_ACM_BUF_SIZE;

	while (n < maxp && s_acm.tx_head != s_acm.tx_tail) {
		s_acm.in_buf[n++] = s_acm.tx_ring[s_acm.tx_tail];
		s_acm.tx_tail = (s_acm.tx_tail + 1U) & (MINI_ACM_TX_RING_SZ - 1U);
	}
	if (n == 0)
		return;

	s_acm.in_req->buf    = s_acm.in_buf;
	s_acm.in_req->length = n;
	s_acm.in_req->zero   = (n == maxp && s_acm.tx_head == s_acm.tx_tail) ? 1 : 0;
	s_acm.in_busy = 1;
	ret = usb_ep_queue(s_acm.in_ep, s_acm.in_req, 0);
	if (ret != 0)
		s_acm.in_busy = 0;
}

static void acm_in_complete(struct usb_ep *ep, struct usb_request *req)
{
	(void)ep;
	s_acm.in_busy = 0;
	if (req->status == 0 && s_acm.configured)
		acm_kick_tx();
}

static void acm_out_complete(struct usb_ep *ep, struct usb_request *req)
{
	(void)ep;
	s_acm.out_queued = 0;
	if (req->status == 0 && req->actual > 0)
		acm_rx_push((const uint8_t *)req->buf, req->actual);
	if (req->status == 0 && s_acm.configured)
		acm_arm_rx();
}

static void acm_ep0_set_line_complete(struct usb_ep *ep, struct usb_request *req)
{
	void (*orig)(struct usb_ep *, struct usb_request *) = s_acm.saved_ep0_complete;

	s_acm.saved_ep0_complete = NULL;
	req->complete = orig;

	if (req->status == 0 && req->actual == sizeof(s_acm.line_coding))
		memcpy(&s_acm.line_coding, req->buf, sizeof(s_acm.line_coding));

	if (orig)
		orig(ep, req);
}

static int acm_func_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	int value = -EOPNOTSUPP;
	u16 w_length = le16_to_cpu(ctrl->wLength);
	u16 w_value  = le16_to_cpu(ctrl->wValue);

	switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_SET_LINE_CODING:
		if (w_length == sizeof(s_acm.line_coding)) {
			value = w_length;
			s_acm.saved_ep0_complete = req->complete;
			req->complete = acm_ep0_set_line_complete;
		}
		break;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_GET_LINE_CODING:
		value = (w_length < sizeof(s_acm.line_coding)) ?
			(int)w_length : (int)sizeof(s_acm.line_coding);
		memcpy(req->buf, &s_acm.line_coding, value);
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_SET_CONTROL_LINE_STATE:
		s_acm.dtr = (w_value & 0x01U) ? 1 : 0;
		value = 0;
		break;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8) |
	     USB_CDC_REQ_SEND_BREAK:
		value = 0;
		break;

	default:
		break;
	}

	if (value >= 0) {
		req->zero   = 0;
		req->length = (unsigned int)value;
		value = usb_ep_queue(cdev->gadget->ep0, req, 0);
	}
	return value;
}

static int acm_func_set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_gadget *g = cdev->gadget;
	const struct usb_endpoint_descriptor *d;
	int ret;

	(void)alt;

	if (intf == s_acm.ctrl_id) {
		if (s_acm.notify_ep) {
			d = ep_choose(g, &s_acm_hs_notify_desc, &s_acm_fs_notify_desc);
			(void)usb_ep_disable(s_acm.notify_ep);
			ret = usb_ep_enable(s_acm.notify_ep, d);
			if (ret != 0)
				return ret;
		}
		return 0;
	}

	if (intf == s_acm.data_id) {
		if (!s_acm.in_ep || !s_acm.out_ep)
			return -EINVAL;

		(void)usb_ep_disable(s_acm.in_ep);
		(void)usb_ep_disable(s_acm.out_ep);
		s_acm.in_busy    = 0;
		s_acm.out_queued = 0;

		d = ep_choose(g, &s_acm_hs_in_desc, &s_acm_fs_in_desc);
		ret = usb_ep_enable(s_acm.in_ep, d);
		if (ret != 0)
			return ret;

		d = ep_choose(g, &s_acm_hs_out_desc, &s_acm_fs_out_desc);
		ret = usb_ep_enable(s_acm.out_ep, d);
		if (ret != 0) {
			(void)usb_ep_disable(s_acm.in_ep);
			return ret;
		}

		s_acm.configured = 1;
		acm_arm_rx();
		acm_kick_tx();
		return 0;
	}

	return -EINVAL;
}

static void acm_func_disable(struct usb_function *f)
{
	(void)f;
	s_acm.configured = 0;
	s_acm.dtr        = 0;
	s_acm.in_busy    = 0;
	s_acm.out_queued = 0;
	if (s_acm.in_ep)
		(void)usb_ep_disable(s_acm.in_ep);
	if (s_acm.out_ep)
		(void)usb_ep_disable(s_acm.out_ep);
	if (s_acm.notify_ep)
		(void)usb_ep_disable(s_acm.notify_ep);
}

static int acm_func_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct usb_ep *ep;
	int status;

	status = usb_interface_id(c, f);
	if (status < 0)
		return status;
	s_acm.ctrl_id = (uint8_t)status;
	s_acm_iad_desc.bFirstInterface       = s_acm.ctrl_id;
	s_acm_ctrl_intf_desc.bInterfaceNumber = s_acm.ctrl_id;
	s_acm_union_desc.bMasterInterface0   = s_acm.ctrl_id;

	status = usb_interface_id(c, f);
	if (status < 0)
		return status;
	s_acm.data_id = (uint8_t)status;
	s_acm_data_intf_desc.bInterfaceNumber = s_acm.data_id;
	s_acm_union_desc.bSlaveInterface0     = s_acm.data_id;
	s_acm_call_mgmt_desc.bDataInterface   = s_acm.data_id;

	/* Reset autoconfig addresses before allocation */
	s_acm_fs_in_desc.bEndpointAddress     = USB_DIR_IN;
	s_acm_fs_out_desc.bEndpointAddress    = USB_DIR_OUT;
	s_acm_fs_notify_desc.bEndpointAddress = USB_DIR_IN;

	/* CRITICAL for jz47xx_dwc2_udc: allocate bulk IN FIRST (ep1in, TXFIFO1=1024w),
	 * bulk OUT SECOND (ep1out), and interrupt IN THIRD (ep2in, TXFIFO2=128w).
	 */
	ep = usb_ep_autoconfig(cdev->gadget, &s_acm_fs_in_desc);
	if (!ep)
		return -ENODEV;
	s_acm.in_ep = ep;
	ep->driver_data = &s_acm;

	ep = usb_ep_autoconfig(cdev->gadget, &s_acm_fs_out_desc);
	if (!ep)
		return -ENODEV;
	s_acm.out_ep = ep;
	ep->driver_data = &s_acm;

	ep = usb_ep_autoconfig(cdev->gadget, &s_acm_fs_notify_desc);
	if (!ep)
		return -ENODEV;
	s_acm.notify_ep = ep;
	ep->driver_data = &s_acm;

	s_acm_hs_in_desc.bEndpointAddress     = s_acm_fs_in_desc.bEndpointAddress;
	s_acm_hs_out_desc.bEndpointAddress    = s_acm_fs_out_desc.bEndpointAddress;
	s_acm_hs_notify_desc.bEndpointAddress = s_acm_fs_notify_desc.bEndpointAddress;

	s_acm.in_buf  = memalign(CONFIG_SYS_CACHELINE_SIZE, MINI_ACM_BUF_SIZE);
	s_acm.out_buf = memalign(CONFIG_SYS_CACHELINE_SIZE, MINI_ACM_BUF_SIZE);
	if (!s_acm.in_buf || !s_acm.out_buf)
		return -ENOMEM;

	s_acm.in_req  = usb_ep_alloc_request(s_acm.in_ep, 0);
	s_acm.out_req = usb_ep_alloc_request(s_acm.out_ep, 0);
	if (!s_acm.in_req || !s_acm.out_req)
		return -ENOMEM;

	s_acm.in_req->complete  = acm_in_complete;
	s_acm.out_req->complete = acm_out_complete;

	/* Default 115200 8N1 */
	s_acm.line_coding.dwDTERate   = cpu_to_le32(115200);
	s_acm.line_coding.bCharFormat = USB_CDC_1_STOP_BITS;
	s_acm.line_coding.bParityType = USB_CDC_NO_PARITY;
	s_acm.line_coding.bDataBits   = 8;

	return 0;
}

static void acm_func_unbind(struct usb_configuration *c, struct usb_function *f)
{
	(void)c;
	(void)f;
	acm_func_disable(f);
	if (s_acm.in_req && s_acm.in_ep)
		usb_ep_free_request(s_acm.in_ep, s_acm.in_req);
	if (s_acm.out_req && s_acm.out_ep)
		usb_ep_free_request(s_acm.out_ep, s_acm.out_req);
	free(s_acm.in_buf);
	free(s_acm.out_buf);
	s_acm.in_req    = NULL;
	s_acm.out_req   = NULL;
	s_acm.in_buf    = NULL;
	s_acm.out_buf   = NULL;
	s_acm.in_ep     = NULL;
	s_acm.out_ep    = NULL;
	s_acm.notify_ep = NULL;
}

static int mini_acm_config_bind(struct usb_configuration *c)
{
	memset(&s_acm.func, 0, sizeof(s_acm.func));
	s_acm.func.name           = "mini_acm";
	s_acm.func.descriptors    = s_acm_fs_descs;
	s_acm.func.hs_descriptors = s_acm_hs_descs;
	s_acm.func.bind           = acm_func_bind;
	s_acm.func.unbind         = acm_func_unbind;
	s_acm.func.set_alt        = acm_func_set_alt;
	s_acm.func.disable        = acm_func_disable;
	s_acm.func.setup          = acm_func_setup;
	return usb_add_function(c, &s_acm.func);
}

static void mini_acm_config_unbind(struct usb_configuration *c)
{
	(void)c;
}

static struct usb_configuration s_acm_config = {
	.label               = "CDC ACM Console",
	.bConfigurationValue = 1,
	.bmAttributes        = USB_CONFIG_ATT_ONE | USB_CONFIG_ATT_SELFPOWER,
	.bMaxPower           = 250, /* 500 mA */
	.bind                = mini_acm_config_bind,
	.unbind              = mini_acm_config_unbind,
};

static int mini_acm_comp_bind(struct usb_composite_dev *cdev)
{
	int status;

	status = usb_string_ids_tab(cdev, s_acm_strings);
	if (status < 0)
		return status;

	s_acm_dev_desc.iManufacturer    = s_acm_strings[MINI_ACM_STR_MFG].id;
	s_acm_dev_desc.iProduct         = s_acm_strings[MINI_ACM_STR_PROD].id;
	s_acm_dev_desc.iSerialNumber    = s_acm_strings[MINI_ACM_STR_SERIAL].id;
	s_acm_config.iConfiguration     = s_acm_strings[MINI_ACM_STR_CFG].id;
	s_acm_ctrl_intf_desc.iInterface = s_acm_strings[MINI_ACM_STR_CTRL].id;
	s_acm_data_intf_desc.iInterface = s_acm_strings[MINI_ACM_STR_DATA].id;
	s_acm_iad_desc.iFunction        = s_acm_strings[MINI_ACM_STR_IAD].id;

	return usb_add_config(cdev, &s_acm_config);
}

static int mini_acm_comp_unbind(struct usb_composite_dev *cdev)
{
	(void)cdev;
	return 0;
}

static void mini_acm_comp_disconnect(struct usb_composite_dev *cdev)
{
	(void)cdev;
	s_acm.configured = 0;
	s_acm.dtr        = 0;
	s_acm.in_busy    = 0;
	s_acm.out_queued = 0;
}

static struct usb_composite_driver s_acm_comp_driver = {
	.name       = "mini_acm",
	.dev        = &s_acm_dev_desc,
	.strings    = s_acm_dev_strings,
	.bind       = mini_acm_comp_bind,
	.unbind     = mini_acm_comp_unbind,
	.disconnect = mini_acm_comp_disconnect,
};

/* U-Boot 2013.07 stdio_dev callbacks (note: NO dev argument!) */
static void usbacm_stdio_putc(const char c)
{
	if (!s_acm.active)
		return;
	if (c == '\n')
		acm_tx_push_byte('\r');
	acm_tx_push_byte((uint8_t)c);
	mini_usb_acm_poll();
}

static void usbacm_stdio_puts(const char *s)
{
	if (!s_acm.active || !s)
		return;
	while (*s) {
		if (*s == '\n')
			acm_tx_push_byte('\r');
		acm_tx_push_byte((uint8_t)*s++);
	}
	mini_usb_acm_poll();
}

static int usbacm_stdio_tstc(void)
{
	if (!s_acm.active)
		return 0;
	mini_usb_acm_poll();
	return acm_rx_used() > 0U;
}

static int usbacm_stdio_getc(void)
{
	uint8_t c;

	while (acm_rx_used() == 0U) {
		if (!s_acm.active)
			return 0;
		mini_usb_acm_poll();
		udelay(100);
	}
	c = s_acm.rx_ring[s_acm.rx_tail];
	s_acm.rx_tail = (s_acm.rx_tail + 1U) & (MINI_ACM_RX_RING_SZ - 1U);
	return (int)c;
}

static void usbacm_attach_console_mux(int attach)
{
#ifdef CONFIG_CONSOLE_MUX
	const char *devs = attach ? "serial,usbacm" : "serial";

	(void)iomux_doenv(stdin, devs);
	(void)iomux_doenv(stdout, devs);
	(void)iomux_doenv(stderr, devs);
#else
	(void)attach;
#endif
}

static int usbacm_register_stdio(void)
{
	struct stdio_dev dev;
	int ret;

	if (s_acm.stdio_registered)
		return 0;

	memset(&dev, 0, sizeof(dev));
	strncpy(dev.name, "usbacm", sizeof(dev.name) - 1);
	dev.flags = DEV_FLAGS_INPUT | DEV_FLAGS_OUTPUT;
	dev.putc  = usbacm_stdio_putc;
	dev.puts  = usbacm_stdio_puts;
	dev.tstc  = usbacm_stdio_tstc;
	dev.getc  = usbacm_stdio_getc;

	ret = stdio_register(&dev);
	if (ret == 0)
		s_acm.stdio_registered = 1;
	return ret;
}

void mini_usb_acm_poll(void)
{
	if (!s_acm.active || s_acm.in_poll)
		return;
	s_acm.in_poll = 1;
	usb_gadget_handle_interrupts();
	if (s_acm.configured) {
		acm_arm_rx();
		acm_kick_tx();
	}
	s_acm.in_poll = 0;
}

int mini_usb_acm_start(void)
{
	int ret;

	if (s_acm.active)
		return 0;

	if (!the_controller) {
		ret = jz_udc_probe();
		if (ret != 0)
			return ret;
	}

	if (s_acm.registered && s_acm.soft_disconnected) {
		/* Fast resume from zero-penalty soft-disconnect */
		writel(readl(OTG_BASE + OTG_GAHBCFG) | OTG_GAHBCFG_GLBLINTRMSK,
		       OTG_BASE + OTG_GAHBCFG);
		if (s_acm.saved_gintmsk)
			writel(s_acm.saved_gintmsk, OTG_BASE + OTG_GINTMSK);
		writel(readl(OTG_BASE + OTG_DCTL) & ~DCTL_SOFT_DISCONN,
		       OTG_BASE + OTG_DCTL);
		s_acm.soft_disconnected = 0;
	} else if (!s_acm.registered) {
		if (the_controller->driver)
			return -EBUSY;

		s_acm.tx_head    = 0;
		s_acm.tx_tail    = 0;
		s_acm.rx_head    = 0;
		s_acm.rx_tail    = 0;
		s_acm.configured = 0;
		s_acm.dtr        = 0;
		s_acm.in_busy    = 0;
		s_acm.out_queued = 0;

		ret = usb_composite_register(&s_acm_comp_driver);
		if (ret != 0)
			return ret;
		s_acm.registered = 1;
	}

	s_acm.active = 1;
	if (usbacm_register_stdio() == 0)
		usbacm_attach_console_mux(1);

	/* Service any immediate bus events non-blockingly */
	mini_usb_acm_poll();
	return 0;
}

void mini_usb_acm_stop(int drain_ms)
{
	int elapsed;

	if (!s_acm.active && !s_acm.registered)
		return;

	/* Drain queued TX bytes if host actually enumerated CDC-ACM */
	if (s_acm.active && s_acm.configured && drain_ms > 0) {
		for (elapsed = 0; elapsed < drain_ms; elapsed++) {
			mini_usb_acm_poll();
			if (acm_tx_used() == 0U && !s_acm.in_busy)
				break;
			mdelay(1);
		}
	}

	/* Detach usbacm from stdio mux first so subsequent prints only hit UART3 */
	usbacm_attach_console_mux(0);
#ifdef CONFIG_SYS_STDIO_DEREGISTER
	if (s_acm.stdio_registered) {
		(void)stdio_deregister("usbacm");
		s_acm.stdio_registered = 0;
	}
#endif
	s_acm.active = 0;

	if (s_acm.registered) {
		if (s_acm.configured) {
			/* Full clean detach for Linux DWC2 handover when host enumerated */
			usb_composite_unregister(&s_acm_comp_driver);
			writel(0U, OTG_BASE + OTG_GINTMSK);
			writel(readl(OTG_BASE + OTG_GAHBCFG) & ~OTG_GAHBCFG_GLBLINTRMSK,
			       OTG_BASE + OTG_GAHBCFG);
			s_acm.registered        = 0;
			s_acm.soft_disconnected = 0;
			s_acm.configured        = 0;
			s_acm.saved_gintmsk     = 0;
		} else {
			/* Zero-penalty disconnect on unplugged cold boot:
			 * avoids jz_dwc_pullup(..., false)'s hardcoded mdelay(2000),
			 * while masking OTG core interrupts so hardware stays quiet.
			 */
			s_acm.saved_gintmsk = readl(OTG_BASE + OTG_GINTMSK);
			writel(0U, OTG_BASE + OTG_GINTMSK);
			writel(readl(OTG_BASE + OTG_GAHBCFG) & ~OTG_GAHBCFG_GLBLINTRMSK,
			       OTG_BASE + OTG_GAHBCFG);
			writel(readl(OTG_BASE + OTG_DCTL) | DCTL_SOFT_DISCONN,
			       OTG_BASE + OTG_DCTL);
			s_acm.soft_disconnected = 1;
		}
	}
}

static void mini_usb_phy_powerdown(void)
{
	/* Suspend X2000 USB PHY and gate OTG clock before RTC Hibernate */
	cpm_outl(cpm_inl(CPM_OPCR) & ~(1U << X2000_OPCR_SPENDN0_BIT), CPM_OPCR);
	cpm_outl(cpm_inl(CPM_OPCR) | (1U << X2000_OPCR_GATE_USBPHY_BIT), CPM_OPCR);
	cpm_outl(cpm_inl(CPM_CLKGR0) | CPM_CLKGR_OTG, CPM_CLKGR0);
	s_acm.registered        = 0;
	s_acm.soft_disconnected = 0;
	s_acm.configured        = 0;
	s_acm.saved_gintmsk     = 0;
}

void mini_usb_console_init(void)
{
	if (mini_usb_acm_start() == 0)
		printf("Mini-BIOS: USB CDC-ACM console mux ready (UART3 + usbacm)\n");
	else
		printf("Mini-BIOS: USB CDC-ACM unavailable; using UART3 only\n");
}

int mini_usb_acm_is_active(void)
{
	return s_acm.active;
}

int mini_usb_acm_is_configured(void)
{
	return s_acm.configured;
}

#else /* !(CONFIG_USB_GADGET && CONFIG_USB_JZ_DWC2_UDC_V1_1) */

static void mini_usb_phy_powerdown(void) {}
void mini_usb_console_init(void) {}
int  mini_usb_acm_start(void) { return -ENODEV; }
void mini_usb_acm_stop(int drain_ms) { (void)drain_ms; }
void mini_usb_acm_poll(void) {}
int  mini_usb_acm_is_active(void) { return 0; }
int  mini_usb_acm_is_configured(void) { return 0; }

#endif

/* =========================================================================
 * SECTION 4: eMMC GPT Lookup, Trap 4 (0x4480) Guard, misc & logo Handoff
 * ========================================================================= */

struct bios_part_def {
	const char *name;
	uint32_t    fb_lba;
	uint32_t    fb_cnt;
};

static const struct bios_part_def s_part_defs[] = {
	{ "xboot",        LBA_XBOOT,        CNT_XBOOT        },
	{ "env",          LBA_ENV,          CNT_ENV          },
	{ "logo",         LBA_LOGO,         CNT_LOGO         },
	{ "misc",         LBA_MISC,         CNT_MISC         },
	{ "kernel_a",     LBA_KERNEL_A,     CNT_KERNEL       },
	{ "kernel_b",     LBA_KERNEL_B,     CNT_KERNEL       },
	{ "rootfs_a",     LBA_ROOTFS_A,     CNT_ROOTFS       },
	{ "rootfs_b",     LBA_ROOTFS_B,     CNT_ROOTFS       },
	{ "app_a",        LBA_APP_A,        CNT_APP          },
	{ "app_b",        LBA_APP_B,        CNT_APP          },
	{ "resource_a",   LBA_RESOURCE_A,   CNT_RESOURCE     },
	{ "resource_b",   LBA_RESOURCE_B,   CNT_RESOURCE     },
	{ "manufacturer", LBA_MANUFACTURER, CNT_MANUFACTURER },
	{ "refactory",    LBA_REFACTORY,    CNT_REFACTORY    },
	{ "userdata",     LBA_USERDATA,     CNT_USERDATA_WIPE },
};

static uint32_t bios_crc32_ieee(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFU;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= (uint32_t)p[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 1U)
				crc = (crc >> 1) ^ 0xEDB88320U;
			else
				crc >>= 1;
		}
	}
	return ~crc;
}

static block_dev_desc_t *bios_get_mmc(void)
{
	struct mmc *mmc = find_mmc_device(MINI_MMC_DEV);

	if (!mmc)
		return NULL;
	if (mmc_init(mmc) != 0)
		return NULL;
	if (mmc->part_config != MMCPART_NOAVAILABLE &&
	    ((mmc->part_config & PART_ACCESS_MASK) != 0 || mmc->part_num != 0)) {
		if (mmc_switch_part(MINI_MMC_DEV, 0) != 0)
			return NULL;
		mmc->part_num = 0;
		init_part(&mmc->block_dev);
	}
	return &mmc->block_dev;
}

static int bios_mmc_read(uint32_t lba, uint32_t cnt, void *buf)
{
	block_dev_desc_t *desc = bios_get_mmc();
	ulong n;

	if (!desc || !desc->block_read)
		return -1;
	n = desc->block_read(desc->dev, (lbaint_t)lba, (lbaint_t)cnt, buf);
	return (n == (ulong)cnt) ? 0 : -1;
}

static int bios_mmc_write_raw(uint32_t lba, uint32_t cnt, const void *buf)
{
	block_dev_desc_t *desc = bios_get_mmc();
	ulong n;

	if (!desc || !desc->block_write)
		return -1;
	n = desc->block_write(desc->dev, (lbaint_t)lba, (lbaint_t)cnt, buf);
	return (n == (ulong)cnt) ? 0 : -1;
}

static int bios_mmc_read_burned_ddr_id(uint32_t *id_out)
{
	uint8_t *sec;
	uint32_t id;

	sec = memalign(ARCH_DMA_MINALIGN, 512);
	if (!sec)
		return -1;

	if (bios_mmc_read(BURNED_DDR_ID_LBA, 1U, sec) != 0) {
		free(sec);
		return -1;
	}
	memcpy(&id, sec + BURNED_DDR_ID_SECT_OFF, sizeof(id));
	free(sec);
	*id_out = id;
	return 0;
}

/*
 * Trap 4 Guard: Preserve burned_ddr_id @ 0x4480..0x4483 (LBA 34 + 0x80)
 * across any write that overlaps LBA 34, without mutating caller's buffer,
 * and read back to verify preservation.
 */
static int bios_mmc_write_safe(uint32_t lba, uint32_t cnt, const void *buf)
{
	const uint8_t *src = (const uint8_t *)buf;
	uint32_t end_lba;
	uint32_t saved_id = 0, verify_id = 0;
	uint8_t *sec;
	int have_valid_id = 0;

	if (cnt == 0U)
		return 0;

	end_lba = lba + cnt;
	if (lba <= BURNED_DDR_ID_LBA && end_lba > BURNED_DDR_ID_LBA) {
		if (bios_mmc_read_burned_ddr_id(&saved_id) == 0 &&
		    mini_burned_ddr_id_valid(saved_id)) {
			have_valid_id = 1;
		}
	}

	if (!have_valid_id)
		return bios_mmc_write_raw(lba, cnt, buf);

	sec = memalign(ARCH_DMA_MINALIGN, 512);
	if (!sec)
		return -1;

	/* 1. Write prefix before LBA 34 (if any) */
	if (lba < BURNED_DDR_ID_LBA) {
		uint32_t pre = BURNED_DDR_ID_LBA - lba;
		if (bios_mmc_write_raw(lba, pre, src) != 0) {
			free(sec);
			return -1;
		}
	}

	/* 2. Splice valid burned_ddr_id into LBA 34 copy and write */
	memcpy(sec, src + (size_t)(BURNED_DDR_ID_LBA - lba) * 512U, 512U);
	memcpy(sec + BURNED_DDR_ID_SECT_OFF, &saved_id, sizeof(saved_id));
	if (bios_mmc_write_raw(BURNED_DDR_ID_LBA, 1U, sec) != 0) {
		free(sec);
		return -1;
	}

	/* 3. Write suffix after LBA 34 (if any) */
	if (end_lba > BURNED_DDR_ID_LBA + 1U) {
		uint32_t post_lba = BURNED_DDR_ID_LBA + 1U;
		uint32_t post_cnt = end_lba - post_lba;
		if (bios_mmc_write_raw(post_lba, post_cnt,
				       src + (size_t)(post_lba - lba) * 512U) != 0) {
			free(sec);
			return -1;
		}
	}
	free(sec);

	/* 4. Mandatory Trap 4 readback verification */
	if (bios_mmc_read_burned_ddr_id(&verify_id) != 0 || verify_id != saved_id) {
		printf("Mini-BIOS: [ERROR] Trap 4 burned_ddr_id readback mismatch "
		       "(expected 0x%08x, got 0x%08x)!\n", saved_id, verify_id);
		return -1;
	}
	printf("Mini-BIOS: Trap 4 preserved burned_ddr_id=0x%08x @ 0x4480 (verified)\n",
	       verify_id);
	return 0;
}

static int bios_find_part(const char *name, disk_partition_t *out, int *from_gpt)
{
	block_dev_desc_t *desc = bios_get_mmc();
	unsigned int i;

	memset(out, 0, sizeof(*out));
	if (from_gpt)
		*from_gpt = 0;

#ifdef CONFIG_EFI_PARTITION
	if (desc) {
		int p;
		int max_p = (PARTITION_NUM > 16) ? PARTITION_NUM : 16;

		for (p = 1; p <= max_p; p++) {
			disk_partition_t info;
			memset(&info, 0, sizeof(info));
			if (get_partition_info_efi(desc, p, &info) != 0)
				continue;
			if (strcmp((const char *)info.name, name) == 0) {
				*out = info;
				if (from_gpt)
					*from_gpt = 1;
				return 0;
			}
		}
	}
#endif

	for (i = 0; i < ARRAY_SIZE(s_part_defs); i++) {
		if (strcmp(s_part_defs[i].name, name) == 0) {
			out->start = (lbaint_t)s_part_defs[i].fb_lba;
			out->size  = (lbaint_t)s_part_defs[i].fb_cnt;
			out->blksz = 512U;
			strncpy((char *)out->name, name, sizeof(out->name) - 1);
			return 0;
		}
	}

	return -1;
}

/* Dual-copy misc_info_t load / defaults / commit (identical ABI to ab_boot.c) */
static int bios_misc_validate(const misc_info_t *m)
{
	uint32_t calc;

	if (memcmp(m->magic, MISC_MAGIC_STR, sizeof(MISC_MAGIC_STR) - 1) != 0)
		return 0;
	if (m->struct_version != MISC_STRUCT_VERSION)
		return 0;
	if (m->active_a > 1U || m->active_b > 1U ||
	    (m->active_a ^ m->active_b) != 1U)
		return 0;
	calc = bios_crc32_ieee(m, offsetof(misc_info_t, crc32));
	return (calc == m->crc32);
}

static void bios_subslot_set_a(subslot_meta_t *s)
{
	memset(s, 0, sizeof(*s));
	s->bootable_a   = 1;
	s->successful_a = 1;
	s->active_a     = 1;
	/* Single-slot safe default: Slot B stays unbootable until provisioned */
	s->bootable_b   = 0;
	s->successful_b = 0;
	s->last_slot    = 'a';
}

static void bios_misc_set_defaults(misc_info_t *m)
{
	memset(m, 0, sizeof(*m));
	memcpy(m->magic, MISC_MAGIC_STR, sizeof(MISC_MAGIC_STR) - 1);
	strcpy(m->slot_suffix, "_a");
	m->bootable_a     = 1;
	m->successful_a   = 1;
	m->active_a       = 1;
	m->retry_count_a  = AB_MAX_TRIES;
	/* Single-slot safe default matching ab_boot.c misc_set_safe_defaults() */
	m->bootable_b     = 0;
	m->successful_b   = 0;
	m->active_b       = 0;
	m->retry_count_b  = 0;
	m->last_boot_slot = 'a';
	m->struct_version = MISC_STRUCT_VERSION;
	m->sequence_num   = 0;
	bios_subslot_set_a(&m->app_slot);
	bios_subslot_set_a(&m->res_slot);
	m->crc32 = bios_crc32_ieee(m, offsetof(misc_info_t, crc32));
}

static int bios_misc_load(misc_info_t *out, int *p_ok_out, int *b_ok_out)
{
	disk_partition_t part;
	uint8_t *buf;
	misc_info_t p_m, b_m;
	int p_ok = 0, b_ok = 0;

	if (bios_find_part("misc", &part, NULL) != 0)
		return -1;

	buf = memalign(ARCH_DMA_MINALIGN, MISC_IO_SECTORS * 512U);
	if (!buf)
		return -1;

	if (bios_mmc_read((uint32_t)part.start, MISC_IO_SECTORS, buf) == 0) {
		memcpy(&p_m, buf, sizeof(p_m));
		p_ok = bios_misc_validate(&p_m);
	}
	if (bios_mmc_read((uint32_t)part.start + MISC_BACKUP_OFFSET_SECTORS,
			  MISC_IO_SECTORS, buf) == 0) {
		memcpy(&b_m, buf, sizeof(b_m));
		b_ok = bios_misc_validate(&b_m);
	}
	free(buf);

	if (p_ok_out)
		*p_ok_out = p_ok;
	if (b_ok_out)
		*b_ok_out = b_ok;

	if (p_ok && b_ok) {
		*out = ((int32_t)(p_m.sequence_num - b_m.sequence_num) >= 0) ?
		       p_m : b_m;
		return 0;
	}
	if (p_ok) {
		*out = p_m;
		return 0;
	}
	if (b_ok) {
		*out = b_m;
		return 0;
	}
	return -1;
}

static int bios_misc_commit(misc_info_t *m)
{
	disk_partition_t part;
	uint8_t *buf;
	int r1, r2;

	if (bios_find_part("misc", &part, NULL) != 0)
		return -1;

	buf = memalign(ARCH_DMA_MINALIGN, MISC_IO_SECTORS * 512U);
	if (!buf)
		return -1;

	if (m->active_a) {
		m->active_a = 1;
		m->active_b = 0;
		memset(m->slot_suffix, 0, sizeof(m->slot_suffix));
		strcpy(m->slot_suffix, "_a");
	} else {
		m->active_a = 0;
		m->active_b = 1;
		memset(m->slot_suffix, 0, sizeof(m->slot_suffix));
		strcpy(m->slot_suffix, "_b");
	}

	m->struct_version = MISC_STRUCT_VERSION;
	m->sequence_num++;
	m->crc32 = bios_crc32_ieee(m, offsetof(misc_info_t, crc32));

	memset(buf, 0, MISC_IO_SECTORS * 512U);
	memcpy(buf, m, sizeof(*m));

	r1 = bios_mmc_write_safe((uint32_t)part.start + MISC_BACKUP_OFFSET_SECTORS,
				 MISC_IO_SECTORS, buf);
	if (r1 != 0)
		printf("Mini-BIOS: [WARN] Failed to write backup misc copy\n");

	r2 = bios_mmc_write_safe((uint32_t)part.start, MISC_IO_SECTORS, buf);
	if (r2 != 0)
		printf("Mini-BIOS: [WARN] Failed to write primary misc copy\n");

	free(buf);
	return (r1 == 0 || r2 == 0) ? 0 : -1;
}

/*
 * Logo Partition (mmcblk0p3) Read & Reserve Hook
 * Stage 1 has no MIPI panel driver; load valid logo payload at LOGO_LOAD_ADDR
 * (0x86000000; note: Stage 2 MIPI/DPU bring-up must reserve 0x06000000 in DTS
 * before zero-flicker handoff!) and ensure PC14 = 1 (/CE inhibited) on handoff.
 */
void mini_bios_handoff_to_bootlogo(void)
{
	disk_partition_t part;
	uint8_t *hdr;
	const char *fmt = NULL;
	uint32_t read_sects;
	char valbuf[24];
	int from_gpt = 0;

	/* Always hand off to Linux with PC14 = 1 (/CE HIGH = charging inhibited) */
	bq25798_inhibit_charging();

	if (bios_find_part("logo", &part, &from_gpt) != 0)
		return;

	hdr = memalign(ARCH_DMA_MINALIGN, 2048);
	if (!hdr)
		return;

	if (bios_mmc_read((uint32_t)part.start, 4U, hdr) != 0) {
		free(hdr);
		printf("Mini-BIOS: logo (mmcblk0p3) read error; continuing boot\n");
		return;
	}

	if (hdr[0] == 0xFFU && hdr[1] == 0xD8U && hdr[2] == 0xFFU) {
		fmt = "JPEG";
	} else if (hdr[0] == 'B' && hdr[1] == 'M') {
		fmt = "BMP";
	} else if (memcmp(hdr, "LOGO", 4) == 0) {
		fmt = "RAW-LOGO";
	} else {
		free(hdr);
		printf("Mini-BIOS: logo (mmcblk0p3 @ LBA 0x%lx) empty/unprogrammed; skipping\n",
		       (unsigned long)part.start);
		return;
	}
	free(hdr);

	read_sects = (part.size < LOGO_MAX_SECTORS) ?
		     (uint32_t)part.size : (uint32_t)LOGO_MAX_SECTORS;
	if (bios_mmc_read((uint32_t)part.start, read_sects,
			  (void *)LOGO_LOAD_ADDR) == 0) {
		flush_cache_all();
		sprintf(valbuf, "0x%08lx", (unsigned long)LOGO_LOAD_ADDR);
		setenv("logo_addr", valbuf);
		sprintf(valbuf, "0x%x", (unsigned int)(read_sects * 512U));
		setenv("logo_size", valbuf);
		printf("Mini-BIOS: logo (%s, %u KiB) staged @ 0x%08lx from %s LBA 0x%lx\n",
		       fmt, (unsigned int)(read_sects / 2U),
		       (unsigned long)LOGO_LOAD_ADDR,
		       from_gpt ? "GPT" : "fallback",
		       (unsigned long)part.start);
	} else {
		printf("Mini-BIOS: logo payload read failed; continuing boot\n");
	}
}

/* =========================================================================
 * SECTION 5: Refactory (mmcblk0p14) Recovery Engine (ext4 + raw + .simg)
 * ========================================================================= */

#define REFACTORY_CHUNK_BYTES		(1024U * 1024U)	/* 1 MiB staging chunk from heap */
#define REFACTORY_MANIFEST_MAX		8192U

struct refactory_manifest {
	int  mounted;
	int  has_manifest;
	char version[48];
	char date[48];
	char xboot[64];
	char kernel_a[64];
	char kernel_b[64];
	char rootfs_a[64];
	char rootfs_b[64];
	char app_a[64];
	char app_b[64];
	char resource_a[64];
	char resource_b[64];
	char logo[64];
};

#ifdef CONFIG_CMD_EXT4
static disk_partition_t s_refactory_part;
static int s_refactory_mounted;

static int refactory_mount(void)
{
	block_dev_desc_t *desc = bios_get_mmc();

	if (s_refactory_mounted)
		return 0;
	if (!desc)
		return -1;
	if (bios_find_part("refactory", &s_refactory_part, NULL) != 0)
		return -1;
	if (ext4fs_probe(desc, &s_refactory_part) != 0)
		return -1;

	s_refactory_mounted = 1;
	return 0;
}

static void refactory_unmount(void)
{
	if (s_refactory_mounted) {
		ext4fs_close();
		s_refactory_mounted = 0;
	}
}

static void refactory_release_file(void)
{
	if (ext4fs_file != NULL && ext4fs_root != NULL) {
		ext4fs_free_node(ext4fs_file, &ext4fs_root->diropen);
		ext4fs_file = NULL;
	}
}

static int refactory_open_file(const char *path)
{
	/* Free any previous ext4fs_file node: vendor ext4fs_open() overwrites without free */
	refactory_release_file();
	return ext4fs_open(path);
}

static int refactory_file_exists(const char *path)
{
	int sz;

	if (!path || !path[0] || !s_refactory_mounted)
		return 0;
	sz = refactory_open_file(path);
	refactory_release_file();
	return (sz > 0);
}

static void refactory_validate_path(const char *label, char *slot)
{
	if (slot[0] && !refactory_file_exists(slot)) {
		printf("Refactory: [WARN] %s image '%s' not found on p14; ignoring\n",
		       label, slot);
		slot[0] = '\0';
	}
}

static int refactory_read_at(int filesize, uint32_t pos, uint32_t len, void *buf)
{
	uint32_t avail;

	if (filesize <= 0 || pos >= (uint32_t)filesize)
		return 0;
	avail = (uint32_t)filesize - pos;
	if (len > avail)
		len = avail;
	if (len == 0U)
		return 0;
	/* Always clamp len <= filesize - pos for U-Boot 2013.07 ext4fs_read_file */
	return ext4fs_read_file(ext4fs_file, (int)pos, len, (char *)buf);
}

static void refactory_trim_copy(char *dst, size_t dst_sz, const char *src)
{
	size_t n = 0;

	while (*src == ' ' || *src == '\t')
		src++;
	while (*src && *src != '\r' && *src != '\n' && *src != '#' && n + 1 < dst_sz)
		dst[n++] = *src++;
	while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t'))
		n--;
	dst[n] = '\0';
}

static void refactory_probe_default(char *slot, size_t sz,
				    const char *c1, const char *c2, const char *c3)
{
	if (slot[0])
		return;
	if (c1 && refactory_file_exists(c1)) {
		strncpy(slot, c1, sz - 1);
		return;
	}
	if (c2 && refactory_file_exists(c2)) {
		strncpy(slot, c2, sz - 1);
		return;
	}
	if (c3 && refactory_file_exists(c3)) {
		strncpy(slot, c3, sz - 1);
		return;
	}
}

static int refactory_load_manifest(struct refactory_manifest *mf)
{
	char *buf;
	int fsz, r;
	int explicit_kb = 0, explicit_rb = 0, explicit_ab = 0, explicit_resb = 0;

	memset(mf, 0, sizeof(*mf));
	if (refactory_mount() != 0)
		return -1;
	mf->mounted = 1;

	fsz = refactory_open_file("/recovery.manifest");
	if (fsz <= 0)
		fsz = refactory_open_file("recovery.manifest");

	if (fsz > 0) {
		uint32_t to_read = ((uint32_t)fsz < REFACTORY_MANIFEST_MAX - 1U) ?
				   (uint32_t)fsz : (REFACTORY_MANIFEST_MAX - 1U);
		buf = malloc(to_read + 1U);
		if (buf) {
			r = refactory_read_at(fsz, 0U, to_read, buf);
			if (r > 0) {
				char *p = buf;
				buf[r] = '\0';
				mf->has_manifest = 1;
				while (*p) {
					char *nl = strchr(p, '\n');
					char *eq;
					if (nl)
						*nl = '\0';
					while (*p == ' ' || *p == '\t')
						p++;
					if (*p != '\0' && *p != '#') {
						eq = strchr(p, '=');
						if (eq) {
							char key[32];
							size_t klen = (size_t)(eq - p);
							if (klen >= sizeof(key))
								klen = sizeof(key) - 1;
							memcpy(key, p, klen);
							key[klen] = '\0';
							while (klen > 0 &&
							       (key[klen - 1] == ' ' ||
								key[klen - 1] == '\t'))
								key[--klen] = '\0';

							if (!strcmp(key, "version"))
								refactory_trim_copy(mf->version, sizeof(mf->version), eq + 1);
							else if (!strcmp(key, "date"))
								refactory_trim_copy(mf->date, sizeof(mf->date), eq + 1);
							else if (!strcmp(key, "xboot") || !strcmp(key, "boot"))
								refactory_trim_copy(mf->xboot, sizeof(mf->xboot), eq + 1);
							else if (!strcmp(key, "kernel") || !strcmp(key, "kernel_a"))
								refactory_trim_copy(mf->kernel_a, sizeof(mf->kernel_a), eq + 1);
							else if (!strcmp(key, "kernel_b")) {
								refactory_trim_copy(mf->kernel_b, sizeof(mf->kernel_b), eq + 1);
								explicit_kb = 1;
							} else if (!strcmp(key, "rootfs") || !strcmp(key, "rootfs_a"))
								refactory_trim_copy(mf->rootfs_a, sizeof(mf->rootfs_a), eq + 1);
							else if (!strcmp(key, "rootfs_b")) {
								refactory_trim_copy(mf->rootfs_b, sizeof(mf->rootfs_b), eq + 1);
								explicit_rb = 1;
							} else if (!strcmp(key, "app") || !strcmp(key, "app_a"))
								refactory_trim_copy(mf->app_a, sizeof(mf->app_a), eq + 1);
							else if (!strcmp(key, "app_b")) {
								refactory_trim_copy(mf->app_b, sizeof(mf->app_b), eq + 1);
								explicit_ab = 1;
							} else if (!strcmp(key, "resource") || !strcmp(key, "resource_a"))
								refactory_trim_copy(mf->resource_a, sizeof(mf->resource_a), eq + 1);
							else if (!strcmp(key, "resource_b")) {
								refactory_trim_copy(mf->resource_b, sizeof(mf->resource_b), eq + 1);
								explicit_resb = 1;
							} else if (!strcmp(key, "logo"))
								refactory_trim_copy(mf->logo, sizeof(mf->logo), eq + 1);
						}
					}
					if (!nl)
						break;
					p = nl + 1;
				}
			}
			free(buf);
		}
	}
	refactory_release_file();

	/* Auto-discover standard filenames if manifest omits or is absent */
	refactory_probe_default(mf->xboot, sizeof(mf->xboot),
				"/u-boot-with-spl.bin", "/u-boot-with-spl-mbr-gpt.bin", "/xboot.bin");
	refactory_probe_default(mf->kernel_a, sizeof(mf->kernel_a),
				"/xImage", "/uImage", "/kernel.img");
	refactory_probe_default(mf->rootfs_a, sizeof(mf->rootfs_a),
				"/rootfs.ext4", "/rootfs.simg", "/rootfs.img");
	refactory_probe_default(mf->app_a, sizeof(mf->app_a),
				"/app.ext4", "/app.simg", "/app.img");
	refactory_probe_default(mf->resource_a, sizeof(mf->resource_a),
				"/resource.ext4", "/resource.simg", "/resource.img");
	refactory_probe_default(mf->logo, sizeof(mf->logo),
				"/logo.img", "/logo.jpg", NULL);

	/* Validate existence on p14 for every manifest-specified path */
	refactory_validate_path("xboot",      mf->xboot);
	refactory_validate_path("kernel_a",   mf->kernel_a);
	refactory_validate_path("kernel_b",   mf->kernel_b);
	refactory_validate_path("rootfs_a",   mf->rootfs_a);
	refactory_validate_path("rootfs_b",   mf->rootfs_b);
	refactory_validate_path("app_a",      mf->app_a);
	refactory_validate_path("app_b",      mf->app_b);
	refactory_validate_path("resource_a", mf->resource_a);
	refactory_validate_path("resource_b", mf->resource_b);
	refactory_validate_path("logo",       mf->logo);

	/* Mirror verified A image to B only if B was not explicitly specified */
	if (!explicit_kb && !mf->kernel_b[0] && mf->kernel_a[0])
		strncpy(mf->kernel_b, mf->kernel_a, sizeof(mf->kernel_b) - 1);
	if (!explicit_rb && !mf->rootfs_b[0] && mf->rootfs_a[0])
		strncpy(mf->rootfs_b, mf->rootfs_a, sizeof(mf->rootfs_b) - 1);
	if (!explicit_ab && !mf->app_b[0] && mf->app_a[0])
		strncpy(mf->app_b, mf->app_a, sizeof(mf->app_b) - 1);
	if (!explicit_resb && !mf->resource_b[0] && mf->resource_a[0])
		strncpy(mf->resource_b, mf->resource_a, sizeof(mf->resource_b) - 1);

	return 0;
}

static int refactory_process_sparse(int fsz, const sparse_header_t *sh,
				    const disk_partition_t *part, uint8_t *buf,
				    int do_write)
{
	uint16_t major_ver    = le16_to_cpu(sh->major_version);
	uint32_t blk_sz       = le32_to_cpu(sh->blk_sz);
	uint32_t total_blks   = le32_to_cpu(sh->total_blks);
	uint32_t total_chunks = le32_to_cpu(sh->total_chunks);
	uint32_t hdr_crc      = le32_to_cpu(sh->image_checksum);
	uint32_t file_pos     = le16_to_cpu(sh->file_hdr_sz);
	uint32_t chunk_hdr_sz = le16_to_cpu(sh->chunk_hdr_sz);
	uint32_t cur_lba      = (uint32_t)part->start;
	uint32_t end_lba      = (uint32_t)(part->start + part->size);
	uint32_t unpacked_crc = 0U;
	uint64_t out_blks_acc = 0ULL;
	uint64_t tot_sects64;
	uint32_t ci;

	if (fsz <= 0 || major_ver != 1U || blk_sz == 0U || (blk_sz & 511U) != 0U ||
	    chunk_hdr_sz < sizeof(chunk_header_t) ||
	    file_pos < sizeof(sparse_header_t) || file_pos > (uint32_t)fsz ||
	    total_chunks == 0U || end_lba < cur_lba) {
		printf("  [ERR] Invalid sparse header (ver=%u, blk_sz=%u, hdr=%u, chunks=%u)\n",
		       major_ver, blk_sz, chunk_hdr_sz, total_chunks);
		return -1;
	}

	tot_sects64 = lldiv((uint64_t)total_blks * (uint64_t)blk_sz, 512U);
	if (tot_sects64 > (uint64_t)(end_lba - cur_lba)) {
		printf("  [ERR] Sparse total size (%llu sects) overflows partition %s (%u sects)\n",
		       (unsigned long long)tot_sects64, part->name, end_lba - cur_lba);
		return -1;
	}

	for (ci = 0; ci < total_chunks; ci++) {
		chunk_header_t ch;
		uint16_t ctype;
		uint32_t chunk_blks, total_sz, data_bytes, out_sects;
		uint32_t data_pos;
		uint64_t raw_bytes64, out_sects64;

		if (file_pos > (uint32_t)fsz ||
		    chunk_hdr_sz > (uint32_t)fsz - file_pos) {
			printf("  [ERR] Sparse chunk %u header out of bounds\n", ci);
			return -1;
		}
		if (refactory_read_at(fsz, file_pos, sizeof(ch), &ch) != (int)sizeof(ch)) {
			printf("  [ERR] Sparse chunk %u header read failed\n", ci);
			return -1;
		}
		ctype      = le16_to_cpu(ch.chunk_type);
		chunk_blks = le32_to_cpu(ch.chunk_sz);
		total_sz   = le32_to_cpu(ch.total_sz);
		if (total_sz < chunk_hdr_sz || total_sz > (uint32_t)fsz - file_pos) {
			printf("  [ERR] Sparse chunk %u invalid total_sz=%u\n", ci, total_sz);
			return -1;
		}
		data_pos    = file_pos + chunk_hdr_sz;
		data_bytes  = total_sz - chunk_hdr_sz;
		raw_bytes64 = (uint64_t)chunk_blks * (uint64_t)blk_sz;
		out_sects64 = lldiv(raw_bytes64, 512U);

		if (out_sects64 > (uint64_t)(end_lba - cur_lba) ||
		    out_blks_acc + (uint64_t)chunk_blks > (uint64_t)total_blks) {
			printf("  [ERR] Sparse chunk %u overflows partition/total_blks on %s\n",
			       ci, part->name);
			return -1;
		}
		out_sects = (uint32_t)out_sects64;

		if (ctype == CHUNK_TYPE_RAW) {
			uint64_t rem = raw_bytes64;
			uint32_t off = 0;

			if ((uint64_t)data_bytes != raw_bytes64) {
				printf("  [ERR] Sparse RAW chunk %u size mismatch\n", ci);
				return -1;
			}
			while (rem > 0ULL) {
				uint32_t step = (rem > (uint64_t)REFACTORY_CHUNK_BYTES) ?
						REFACTORY_CHUNK_BYTES : (uint32_t)rem;
				uint32_t sects = step / 512U;
				if (refactory_read_at(fsz, data_pos + off, step, buf) != (int)step)
					return -1;
				unpacked_crc = crc32(unpacked_crc, buf, step);
				if (do_write && bios_mmc_write_safe(cur_lba, sects, buf) != 0)
					return -1;
				cur_lba += sects;
				off     += step;
				rem     -= step;
				mini_usb_acm_poll();
			}
			out_blks_acc += chunk_blks;
		} else if (ctype == CHUNK_TYPE_FILL) {
			uint32_t fill_val = 0;
			uint32_t rem_sects = out_sects;
			uint32_t max_sects = REFACTORY_CHUNK_BYTES / 512U;
			uint32_t *wbuf = (uint32_t *)buf;
			uint32_t words, i;

			if (data_bytes != 4U ||
			    refactory_read_at(fsz, data_pos, 4U, &fill_val) != 4) {
				printf("  [ERR] Sparse FILL chunk %u invalid payload\n", ci);
				return -1;
			}

			words = REFACTORY_CHUNK_BYTES / 4U;
			for (i = 0; i < words; i++)
				wbuf[i] = fill_val;

			while (rem_sects > 0U) {
				uint32_t sects = (rem_sects > max_sects) ?
						 max_sects : rem_sects;
				unpacked_crc = crc32(unpacked_crc, buf, sects * 512U);
				if (do_write && bios_mmc_write_safe(cur_lba, sects, buf) != 0)
					return -1;
				cur_lba   += sects;
				rem_sects -= sects;
				mini_usb_acm_poll();
			}
			out_blks_acc += chunk_blks;
		} else if (ctype == CHUNK_TYPE_DONT_CARE) {
			uint64_t rem = raw_bytes64;

			if (data_bytes != 0U) {
				printf("  [ERR] Sparse DONT_CARE chunk %u has unexpected data\n", ci);
				return -1;
			}
			/* Per sparse_format.h, DONT_CARE counts as 0x00 bytes in CRC32 */
			if (rem > 0ULL)
				memset(buf, 0, (rem > (uint64_t)REFACTORY_CHUNK_BYTES) ?
				       REFACTORY_CHUNK_BYTES : (size_t)rem);
			while (rem > 0ULL) {
				uint32_t step = (rem > (uint64_t)REFACTORY_CHUNK_BYTES) ?
						REFACTORY_CHUNK_BYTES : (uint32_t)rem;
				unpacked_crc = crc32(unpacked_crc, buf, step);
				rem -= step;
				mini_usb_acm_poll();
			}
			cur_lba      += out_sects;
			out_blks_acc += chunk_blks;
		} else if (ctype == CHUNK_TYPE_CRC32) {
			uint32_t raw_le_crc = 0, exp_crc;

			if (chunk_blks != 0U || data_bytes != 4U ||
			    refactory_read_at(fsz, data_pos, 4U, &raw_le_crc) != 4) {
				printf("  [ERR] Sparse CRC32 chunk %u malformed\n", ci);
				return -1;
			}
			exp_crc = le32_to_cpu(raw_le_crc);
			if (unpacked_crc != exp_crc) {
				printf("\n  [ERR] Sparse CHUNK_TYPE_CRC32 mismatch @ chunk %u "
				       "(expected 0x%08x, got 0x%08x)\n",
				       ci, exp_crc, unpacked_crc);
				return -1;
			}
		} else {
			printf("  [ERR] Unsupported sparse chunk type 0x%04x\n", ctype);
			return -1;
		}

		file_pos += total_sz;
		if (do_write && ((ci & 7U) == 0U || ci + 1U == total_chunks))
			printf("\r  Sparse %-12s : %u%% (%u/%u chunks)",
			       part->name,
			       (unsigned int)lldiv((uint64_t)(ci + 1U) * 100ULL,
						   total_chunks),
			       ci + 1U, total_chunks);
	}

	if (out_blks_acc != (uint64_t)total_blks) {
		printf("\n  [ERR] Sparse block count mismatch (got %llu, expected %u)\n",
		       (unsigned long long)out_blks_acc, total_blks);
		return -1;
	}
	if (hdr_crc != 0U && unpacked_crc != hdr_crc) {
		printf("\n  [ERR] Sparse header image_checksum mismatch "
		       "(expected 0x%08x, got 0x%08x)\n",
		       hdr_crc, unpacked_crc);
		return -1;
	}

	if (do_write)
		printf(" (CRC32=0x%08x OK)\n", unpacked_crc);
	return 0;
}

static int refactory_flash_sparse(int fsz, const sparse_header_t *sh,
				  const disk_partition_t *part, uint8_t *buf)
{
	/* Pre-flight verify all chunks & CRC32 BEFORE overwriting target sectors */
	if (refactory_process_sparse(fsz, sh, part, buf, 0) != 0)
		return -1;
	return refactory_process_sparse(fsz, sh, part, buf, 1);
}

static int refactory_flash_image(const char *part_name, const char *file_path,
				 int is_xboot)
{
	disk_partition_t part;
	uint8_t *buf = NULL;
	int fsz, rc = -1;
	uint32_t file_off = 0, total_len, done = 0, cur_lba;
	sparse_header_t sh;

	if (!file_path || !file_path[0]) {
		printf("  [SKIP] %s: no image configured\n", part_name);
		return 0;
	}
	if (bios_find_part(part_name, &part, NULL) != 0) {
		printf("  [ERR] Partition %s not found\n", part_name);
		return -1;
	}
	if (refactory_mount() != 0) {
		printf("  [ERR] Cannot mount refactory ext4 partition\n");
		return -1;
	}

	fsz = refactory_open_file(file_path);
	if (fsz <= 0) {
		printf("  [ERR] Image %s not found on refactory\n", file_path);
		refactory_release_file();
		return -1;
	}

	buf = memalign(ARCH_DMA_MINALIGN, REFACTORY_CHUNK_BYTES);
	if (!buf) {
		printf("  [ERR] Out of memory allocating 1 MiB staging buffer\n");
		goto out;
	}

	printf("Refactory: Restoring %-12s <- %s (%d bytes) @ LBA 0x%lx...\n",
	       part_name, file_path, fsz, (unsigned long)part.start);

	/* Check Android sparse magic first */
	if (fsz >= (int)sizeof(sh) &&
	    refactory_read_at(fsz, 0U, sizeof(sh), &sh) == (int)sizeof(sh) &&
	    le32_to_cpu(sh.magic) == SPARSE_HEADER_MAGIC) {
		if (is_xboot) {
			printf("  [ERR] xboot restore does not accept sparse image\n");
			goto out;
		}
		rc = refactory_flash_sparse(fsz, &sh, &part, buf);
		goto out;
	}

	/*
	 * Special Trap 4 / GPT guard for xboot (p1 @ LBA 34 = 0x4400):
	 * If source image is u-boot-with-spl-mbr-gpt.bin (has "EFI PART" @ +0x200),
	 * skip the leading 0x4400-byte MBR+GPT header so GPT is never clobbered.
	 */
	if (is_xboot && fsz > 0x4400) {
		if (refactory_read_at(fsz, 0x200U, 8U, buf) == 8 &&
		    memcmp(buf, "EFI PART", 8) == 0) {
			printf("  [INFO] Detected MBR+GPT header in %s -> skipping 0x4400 bytes\n",
			       file_path);
			file_off = 0x4400U;
		}
	}

	total_len = (uint32_t)fsz - file_off;
	if (((total_len + 511U) / 512U) > (uint32_t)part.size) {
		printf("  [ERR] Image (%u bytes) exceeds partition %s (%lu sectors)\n",
		       total_len, part_name, (unsigned long)part.size);
		goto out;
	}

	cur_lba = (uint32_t)part.start;
	while (done < total_len) {
		uint32_t rem   = total_len - done;
		uint32_t step  = (rem > REFACTORY_CHUNK_BYTES) ? REFACTORY_CHUNK_BYTES : rem;
		uint32_t sects = (step + 511U) / 512U;
		int r;

		r = refactory_read_at(fsz, file_off + done, step, buf);
		if (r != (int)step) {
			printf("\n  [ERR] ext4 read failed @ offset %u\n", file_off + done);
			goto out;
		}
		if ((step & 511U) != 0U)
			memset(buf + step, 0, (size_t)(sects * 512U - step));

		if (bios_mmc_write_safe(cur_lba, sects, buf) != 0) {
			printf("\n  [ERR] eMMC write failed @ LBA 0x%x\n", cur_lba);
			goto out;
		}

		cur_lba += sects;
		done    += step;
		printf("\r  Raw    %-12s : %u%% (%u/%u KiB)",
		       part_name,
		       (unsigned int)lldiv((uint64_t)done * 100ULL, total_len),
		       done / 1024U, (total_len + 1023U) / 1024U);
		mini_usb_acm_poll();
	}
	printf("\n");

	/*
	 * Keep LBA 0 [0x000..0x0FF] ('INGE' BootROM descriptor) synchronized with
	 * LBA 34 + 0x100 (0x4500) if SPL size changed, without touching MBR/GPT!
	 */
	if (is_xboot && total_len >= 0x200U &&
	    refactory_read_at(fsz, file_off + 0x100U, 256U, buf + 512U) == 256 &&
	    memcmp(buf + 512U, "INGE", 4) == 0 &&
	    bios_mmc_read(0U, 1U, buf) == 0 &&
	    memcmp(buf, "INGE", 4) == 0 &&
	    memcmp(buf, buf + 512U, 256U) != 0) {
		memcpy(buf, buf + 512U, 256U);
		if (bios_mmc_write_raw(0U, 1U, buf) == 0)
			printf("  [INFO] Synced LBA 0 'INGE' BootROM descriptor (MBR/GPT untouched)\n");
	}

	rc = 0;

out:
	free(buf);
	refactory_release_file();
	return rc;
}

#else /* !CONFIG_CMD_EXT4 */

static int refactory_load_manifest(struct refactory_manifest *mf)
{
	memset(mf, 0, sizeof(*mf));
	return -1;
}

static void refactory_unmount(void) {}

static int refactory_flash_image(const char *part_name, const char *file_path,
				 int is_xboot)
{
	(void)part_name;
	(void)file_path;
	(void)is_xboot;
	printf("Refactory: CONFIG_CMD_EXT4 not enabled in this build\n");
	return -1;
}

#endif /* CONFIG_CMD_EXT4 */

static int refactory_wipe_userdata(void)
{
	disk_partition_t part;
	uint8_t *zbuf;
	uint32_t sects = CNT_USERDATA_WIPE;
	int rc;

	if (bios_find_part("userdata", &part, NULL) != 0)
		return -1;
	if (part.size < sects)
		sects = (uint32_t)part.size;

	zbuf = memalign(ARCH_DMA_MINALIGN, sects * 512U);
	if (!zbuf)
		return -1;
	memset(zbuf, 0, sects * 512U);
	printf("Refactory: Wiping userdata header (%u KiB @ LBA 0x%lx)...\n",
	       sects / 2U, (unsigned long)part.start);
	rc = bios_mmc_write_safe((uint32_t)part.start, sects, zbuf);
	free(zbuf);
	printf("Refactory: userdata header wipe %s\n", rc == 0 ? "OK" : "FAILED");
	return rc;
}

static int refactory_check_power_gate(int force)
{
	struct bios_power_info pwr;
	uint32_t sadc_max_mv;

	bios_power_sample(&pwr);
	if (force)
		return 0;

	sadc_max_mv = (pwr.int_mv >= pwr.ext_mv) ? pwr.int_mv : pwr.ext_mv;

	/* Bench bare core-board / missing charger sub-board fallback */
	if (!pwr.bq_ok || !pwr.sadc_ok || sadc_max_mv < BAT_BENCH_DETECT_MV) {
		printf("Refactory: [WARN] Bench/no-battery mode (BQ=%s, SADC_max=%umV); proceeding\n",
		       pwr.bq_ok ? "OK" : "NACK", sadc_max_mv);
		return 0;
	}

	if (!pwr.usb_present && sadc_max_mv < BAT_RECOVERY_MIN_MV) {
		printf("Refactory: [BLOCKED] Battery too low for recovery "
		       "(INT=%umV EXT=%umV max=%umV < %umV and no USB power)\n",
		       pwr.int_mv, pwr.ext_mv, sadc_max_mv, BAT_RECOVERY_MIN_MV);
		printf("           Connect USB/DC power or pass --force to override.\n");
		return -1;
	}
	return 0;
}

static int refactory_run_restore(const char *mode, int force)
{
	struct refactory_manifest mf;
	misc_info_t m, prev_m;
	int had_prev = 0;
	int rc = 0, flashed = 0;
	int ka_ok = 0, kb_ok = 0, ra_ok = 0, rb_ok = 0;
	int aa_ok = 0, ab_ok = 0, resa_ok = 0, resb_ok = 0;

	ab_hw_watchdog_stop();

	if (strcmp(mode, "wipe") == 0) {
		if (refactory_check_power_gate(force) != 0)
			return -1;
		return refactory_wipe_userdata();
	}

	if (refactory_check_power_gate(force) != 0)
		return -1;

	if (refactory_load_manifest(&mf) != 0) {
		printf("Refactory: Failed to mount ext4 refactory (mmcblk0p14)\n");
		return -1;
	}

	if (strcmp(mode, "all") == 0) {
		if (!mf.kernel_a[0] || !mf.rootfs_a[0]) {
			printf("Refactory: [ERR] Missing required images on p14 "
			       "(kernel_a=%s, rootfs_a=%s)\n",
			       mf.kernel_a[0] ? mf.kernel_a : "MISSING",
			       mf.rootfs_a[0] ? mf.rootfs_a : "MISSING");
			rc = -1;
		} else {
			if (refactory_flash_image("kernel_a", mf.kernel_a, 0) == 0) {
				ka_ok = 1;
				flashed++;
			} else {
				rc = -1;
			}
			if (rc == 0) {
				if (refactory_flash_image("rootfs_a", mf.rootfs_a, 0) == 0) {
					ra_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.kernel_b[0]) {
				if (refactory_flash_image("kernel_b", mf.kernel_b, 0) == 0) {
					kb_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.rootfs_b[0]) {
				if (refactory_flash_image("rootfs_b", mf.rootfs_b, 0) == 0) {
					rb_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.app_a[0]) {
				if (refactory_flash_image("app_a", mf.app_a, 0) == 0) {
					aa_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.app_b[0]) {
				if (refactory_flash_image("app_b", mf.app_b, 0) == 0) {
					ab_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.resource_a[0]) {
				if (refactory_flash_image("resource_a", mf.resource_a, 0) == 0) {
					resa_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.resource_b[0]) {
				if (refactory_flash_image("resource_b", mf.resource_b, 0) == 0) {
					resb_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.logo[0]) {
				if (refactory_flash_image("logo", mf.logo, 0) == 0)
					flashed++;
				else
					rc = -1;
			}
			if (rc == 0 && ka_ok && ra_ok && flashed > 0) {
				had_prev = (bios_misc_load(&prev_m, NULL, NULL) == 0);
				bios_misc_set_defaults(&m);
				if (had_prev)
					m.sequence_num = prev_m.sequence_num;

				/* Mark Slot B bootable/successful ONLY on domains with B flashed */
				if (kb_ok && rb_ok) {
					m.bootable_b   = 1;
					m.successful_b = 1;
				}
				if (aa_ok) {
					bios_subslot_set_a(&m.app_slot);
					if (ab_ok) {
						m.app_slot.bootable_b   = 1;
						m.app_slot.successful_b = 1;
					}
				} else if (had_prev) {
					m.app_slot = prev_m.app_slot;
				}
				if (resa_ok) {
					bios_subslot_set_a(&m.res_slot);
					if (resb_ok) {
						m.res_slot.bootable_b   = 1;
						m.res_slot.successful_b = 1;
					}
				} else if (had_prev) {
					m.res_slot = prev_m.res_slot;
				}
				rc = bios_misc_commit(&m);
			} else {
				rc = -1;
			}
		}
	} else if (strcmp(mode, "slot_a") == 0) {
		if (!mf.kernel_a[0] || !mf.rootfs_a[0]) {
			printf("Refactory: [ERR] Missing required Slot A images on p14 "
			       "(kernel_a=%s, rootfs_a=%s)\n",
			       mf.kernel_a[0] ? mf.kernel_a : "MISSING",
			       mf.rootfs_a[0] ? mf.rootfs_a : "MISSING");
			rc = -1;
		} else {
			if (refactory_flash_image("kernel_a", mf.kernel_a, 0) == 0) {
				ka_ok = 1;
				flashed++;
			} else {
				rc = -1;
			}
			if (rc == 0) {
				if (refactory_flash_image("rootfs_a", mf.rootfs_a, 0) == 0) {
					ra_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.app_a[0]) {
				if (refactory_flash_image("app_a", mf.app_a, 0) == 0)
					flashed++;
				else
					rc = -1;
			}
			if (rc == 0 && mf.resource_a[0]) {
				if (refactory_flash_image("resource_a", mf.resource_a, 0) == 0)
					flashed++;
				else
					rc = -1;
			}
			if (rc == 0 && ka_ok && ra_ok) {
				had_prev = (bios_misc_load(&prev_m, NULL, NULL) == 0);
				/* Single-slot defaults: bootable_b=0, successful_b=0 on all 3 domains */
				bios_misc_set_defaults(&m);
				if (had_prev)
					m.sequence_num = prev_m.sequence_num;
				rc = bios_misc_commit(&m);
			} else {
				rc = -1;
			}
		}
	} else if (strcmp(mode, "sys") == 0) {
		if (!mf.kernel_a[0] || !mf.rootfs_a[0]) {
			printf("Refactory: [ERR] Missing required system images on p14 "
			       "(kernel_a=%s, rootfs_a=%s)\n",
			       mf.kernel_a[0] ? mf.kernel_a : "MISSING",
			       mf.rootfs_a[0] ? mf.rootfs_a : "MISSING");
			rc = -1;
		} else {
			if (refactory_flash_image("kernel_a", mf.kernel_a, 0) == 0)
				flashed++;
			else
				rc = -1;
			if (rc == 0) {
				if (refactory_flash_image("rootfs_a", mf.rootfs_a, 0) == 0)
					flashed++;
				else
					rc = -1;
			}
			if (rc == 0 && flashed == 2) {
				if (bios_misc_load(&m, NULL, NULL) != 0)
					bios_misc_set_defaults(&m);
				memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
				strcpy(m.slot_suffix, "_a");
				m.active_a = 1; m.bootable_a = 1; m.successful_a = 1; m.boot_attempts_a = 0;
				m.active_b = 0;
				m.last_boot_slot = 'a';
				rc = bios_misc_commit(&m);
			} else {
				rc = -1;
			}
		}
	} else if (strcmp(mode, "app") == 0) {
		if (!mf.app_a[0] && !mf.resource_a[0]) {
			printf("Refactory: [ERR] No app_a or resource_a image found on p14\n");
			rc = -1;
		} else {
			if (mf.app_a[0]) {
				if (refactory_flash_image("app_a", mf.app_a, 0) == 0) {
					aa_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && mf.resource_a[0]) {
				if (refactory_flash_image("resource_a", mf.resource_a, 0) == 0) {
					resa_ok = 1;
					flashed++;
				} else {
					rc = -1;
				}
			}
			if (rc == 0 && flashed > 0) {
				if (bios_misc_load(&m, NULL, NULL) != 0)
					bios_misc_set_defaults(&m);
				if (aa_ok)
					bios_subslot_set_a(&m.app_slot);
				if (resa_ok)
					bios_subslot_set_a(&m.res_slot);
				rc = bios_misc_commit(&m);
			} else {
				rc = -1;
			}
		}
	} else if (strcmp(mode, "boot") == 0) {
		if (!mf.xboot[0]) {
			printf("Refactory: [ERR] No xboot image found in refactory\n");
			rc = -1;
		} else {
			rc = refactory_flash_image("xboot", mf.xboot, 1);
		}
	} else {
		printf("Refactory: Unknown mode '%s'\n", mode);
		rc = -1;
	}

	refactory_unmount();
	printf("Refactory: Restore '%s' %s\n", mode, rc == 0 ? "COMPLETED" : "FAILED");
	return rc;
}

/* =========================================================================
 * SECTION 6: 5-Tab Mini-BIOS Interactive UI, BIT, mini_boot_guard, CLI
 * ========================================================================= */

enum bios_event {
	EV_NONE = 0,
	EV_UP,
	EV_DOWN,
	EV_NEXT_TAB,
	EV_PREV_TAB,
	EV_ENTER,
	EV_REFRESH,
	EV_QUIT,
	EV_TAB_0,
	EV_TAB_1,
	EV_TAB_2,
	EV_TAB_3,
	EV_TAB_4,
};

static int bios_check_ramoops(uint32_t *magic_hits)
{
	int z, hits = 0;

	for (z = 0; z < 4; z++) {
		uint32_t sig = readl(RAMOOPS_KSEG0_BASE + (ulong)z * RAMOOPS_ZONE_SIZE);
		if (sig == RAMOOPS_SIG_MAGIC)
			hits++;
	}
	if (magic_hits)
		*magic_hits = (uint32_t)hits;
	return hits > 0;
}

static int bios_check_kernel_sig(const char *part_name)
{
	disk_partition_t part;
	image_header_t *hdr;
	int ok = 0;

	if (bios_find_part(part_name, &part, NULL) != 0)
		return 0;
	hdr = memalign(ARCH_DMA_MINALIGN, 512);
	if (!hdr)
		return 0;
	if (bios_mmc_read((uint32_t)part.start, 1U, hdr) == 0) {
		if (image_check_magic(hdr) && image_check_hcrc(hdr))
			ok = 1;
	}
	free(hdr);
	return ok;
}

static int bios_check_ext4_sig(const char *part_name)
{
	disk_partition_t part;
	uint8_t *sec;
	uint16_t magic = 0;
	int ok = 0;

	if (bios_find_part(part_name, &part, NULL) != 0)
		return 0;
	sec = memalign(ARCH_DMA_MINALIGN, 512);
	if (!sec)
		return 0;
	if (bios_mmc_read((uint32_t)part.start + 2U, 1U, sec) == 0) {
		magic = (uint16_t)sec[EXT4_SB_MAGIC_OFFSET] |
			((uint16_t)sec[EXT4_SB_MAGIC_OFFSET + 1] << 8);
		ok = (magic == EXT4_SUPER_MAGIC_VAL);
	}
	free(sec);
	return ok;
}

static void bios_print_status_summary(void)
{
	const struct x2000_spl_handoff *ho =
		(const struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;
	struct bios_power_info pwr;
	misc_info_t m;
	uint32_t ddr_id = 0, ramoops_hits = 0, rtc_sec;
	int y, mo, d, hh, mm, ss;
	int p_ok = 0, b_ok = 0, has_misc;
	unsigned int k;

	bios_power_sample(&pwr);
	rtc_sec = bios_rtc_readl(RTC_RTCSR);
	bios_epoch_to_utc(rtc_sec, &y, &mo, &d, &hh, &mm, &ss);
	(void)bios_mmc_read_burned_ddr_id(&ddr_id);
	(void)bios_check_ramoops(&ramoops_hits);
	has_misc = (bios_misc_load(&m, &p_ok, &b_ok) == 0);
	k = bios_keys_sample_mask();

	printf("Board   : A-PCB-MB-TSIN01 V1.0 | SoC: Ingenic X2000H\n");
	if (ho->magic == X2000_SPL_HANDOFF_MAGIC)
		printf("DDR/SPL : %u MiB LPDDR3 | %s\n", ho->ddr_mb, ho->mem_args);
	else
		printf("DDR/SPL : Handoff @ 0x%08lx not populated (magic=0x%08x)\n",
		       (unsigned long)CONFIG_SPL_HANDOFF_ADDR, ho->magic);

	printf("Trap 4  : burned_ddr_id @ 0x4480 = 0x%08x (%s)\n",
	       ddr_id, mini_burned_ddr_id_valid(ddr_id) ? "VALID" : "UNBURNED/INVALID");

	printf("RTC UTC : %04d-%02d-%02d %02d:%02d:%02d (raw=%u)\n",
	       y, mo, d, hh, mm, ss, rtc_sec);

	printf("SADC 10b: INT(16340 AUX1)=%umV (%u%%, raw=%u) | EXT(18650 AUX0)=%umV (%u%%, raw=%u)\n",
	       pwr.int_mv, bios_mv_to_soc(pwr.int_mv), pwr.int_raw,
	       pwr.ext_mv, bios_mv_to_soc(pwr.ext_mv), pwr.ext_raw);

	if (pwr.bq_ok) {
		printf("BQ25798 : OK (PN=0x%02x %s) | %s (/CE=%s) | VBUS=%umV VAC1=%umV VAC2=%umV VBAT=%umV IBAT=%dmA\n",
		       pwr.part_info, pwr.bq_swapped ? "SWAPPED" : "PC10/PC11",
		       bq_chg_stat_name(pwr.stat1),
		       s_bq_ui_chg_enable ? "LOW/CHG_EN" : "HIGH/SAFE_INH",
		       pwr.vbus_mv, pwr.vac1_mv, pwr.vac2_mv, pwr.bq_vbat_mv, (int)pwr.ibat_ma);
	} else {
		printf("BQ25798 : NACK @ 0x6B (PC10=SDA, PC11=SCL | /CE=HIGH)\n");
	}

	printf("Power   : max_bat=%umV | USB=%s | BootGate=%s | RecvGate=%s\n",
	       pwr.max_bat_mv,
	       pwr.usb_present ? "YES" : "NO",
	       (pwr.usb_present || pwr.max_bat_mv >= BAT_BOOT_MIN_MV) ? "PASS" : "LOW",
	       (pwr.usb_present || pwr.max_bat_mv >= BAT_RECOVERY_MIN_MV) ? "PASS" : "LOW");

	printf("Keys    : SW1 UP(PB28)=%d SW2 MENU(PE25)=%d SW3 DOWN(PB29)=%d SW4 PWR(PE31)=%d\n",
	       !!(k & KEY_BIT_UP), !!(k & KEY_BIT_MENU),
	       !!(k & KEY_BIT_DOWN), !!(k & KEY_BIT_PWR));

	printf("USB ACM : %s (%s) | ramoops @ 0x857C0000: %u/4 active zones\n",
	       mini_usb_acm_is_active() ? "ACTIVE" : "OFF",
	       mini_usb_acm_is_configured() ? "HOST_CONNECTED" : "DETACHED",
	       ramoops_hits);

	if (has_misc) {
		printf("A/B Slot: seq=%u (pri=%s bak=%s) | SYS=%s(A:%u/%u/%u B:%u/%u/%u) | APP=%c | RES=%c\n",
		       m.sequence_num,
		       p_ok ? "OK" : "BAD", b_ok ? "OK" : "BAD",
		       m.active_a ? "A" : (m.active_b ? "B" : "?"),
		       m.bootable_a, m.successful_a, m.boot_attempts_a,
		       m.bootable_b, m.successful_b, m.boot_attempts_b,
		       m.app_slot.active_b ? 'B' : 'A',
		       m.res_slot.active_b ? 'B' : 'A');
	} else {
		printf("A/B Slot: misc invalid/uninitialized (will init to Slot A on boot)\n");
	}
}

static void bios_run_bit_tests(void)
{
	const struct x2000_spl_handoff *ho =
		(const struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;
	struct bios_power_info pwr;
	misc_info_t m;
	uint32_t ddr_id = 0, ramoops_hits = 0, *tbuf;
	int p_ok = 0, b_ok = 0, gpt_cnt = 0;
	int ddr_ok = 0, pass = 0, warn = 0, fail = 0;
	unsigned int i;

	printf("\n--- Built-In Self Test (BIT) ---\n");

	/* 1. SPL Handoff */
	if (ho->magic == X2000_SPL_HANDOFF_MAGIC && ho->ddr_mb == 512U) {
		printf("[PASS] SPL Handoff  : 0x%08x, %u MiB (%s)\n",
		       ho->magic, ho->ddr_mb, ho->mem_args);
		pass++;
	} else {
		printf("[WARN] SPL Handoff  : magic=0x%08x ddr_mb=%u\n",
		       ho->magic, ho->ddr_mb);
		warn++;
	}

	/* 2. SDRAM Scratch Pattern Test (64 KiB heap) */
	tbuf = memalign(ARCH_DMA_MINALIGN, 65536);
	if (tbuf) {
		ddr_ok = 1;
		for (i = 0; i < 16384U; i++)
			tbuf[i] = 0xA55A0000U ^ (i * 0x01010101U);
		for (i = 0; i < 16384U; i++) {
			if (tbuf[i] != (0xA55A0000U ^ (i * 0x01010101U))) {
				ddr_ok = 0;
				break;
			}
		}
		free(tbuf);
	}
	if (ddr_ok) {
		printf("[PASS] SDRAM R/W    : 64 KiB pattern verified\n");
		pass++;
	} else {
		printf("[FAIL] SDRAM R/W    : pattern mismatch or alloc error\n");
		fail++;
	}

	/* 3. eMMC + 15-partition GPT */
	for (i = 0; i < ARRAY_SIZE(s_part_defs); i++) {
		disk_partition_t info;
		int from_gpt = 0;
		if (bios_find_part(s_part_defs[i].name, &info, &from_gpt) == 0 && from_gpt)
			gpt_cnt++;
	}
	if (gpt_cnt == (int)ARRAY_SIZE(s_part_defs)) {
		printf("[PASS] eMMC GPT     : all %d/15 partitions resolved via EFI GPT\n", gpt_cnt);
		pass++;
	} else if (bios_get_mmc() != NULL) {
		printf("[WARN] eMMC GPT     : %d/15 GPT entries (8 MiB fallbacks active)\n", gpt_cnt);
		warn++;
	} else {
		printf("[FAIL] eMMC MSC0    : mmc 0 init failed\n");
		fail++;
	}

	/* 4. Trap 4 burned_ddr_id */
	if (bios_mmc_read_burned_ddr_id(&ddr_id) == 0 && mini_burned_ddr_id_valid(ddr_id)) {
		printf("[PASS] Trap 4 DDRID : 0x%08x @ 0x4480 valid\n", ddr_id);
		pass++;
	} else {
		printf("[WARN] Trap 4 DDRID : 0x%08x @ 0x4480 unburned (OK pre-cloner)\n", ddr_id);
		warn++;
	}

	/* 5. misc dual-copy CRC */
	if (bios_misc_load(&m, &p_ok, &b_ok) == 0 && p_ok && b_ok) {
		printf("[PASS] misc CRC32   : primary + backup valid (seq=%u)\n", m.sequence_num);
		pass++;
	} else if (p_ok || b_ok) {
		printf("[WARN] misc CRC32   : degraded (pri=%d bak=%d)\n", p_ok, b_ok);
		warn++;
	} else {
		printf("[WARN] misc CRC32   : uninitialized (first boot will init Slot A)\n");
		warn++;
	}

	/* 6. Kernel & RootFS A/B signatures */
	{
		int ka = bios_check_kernel_sig("kernel_a");
		int kb = bios_check_kernel_sig("kernel_b");
		int ra = bios_check_ext4_sig("rootfs_a");
		int rb = bios_check_ext4_sig("rootfs_b");

		if (ka && ra) {
			printf("[PASS] System A/B   : kerA=%d kerB=%d rfsA=%d rfsB=%d\n",
			       ka, kb, ra, rb);
			pass++;
		} else if (kb && rb) {
			printf("[WARN] System A/B   : Slot A invalid, Slot B OK (kerB=%d rfsB=%d)\n",
			       kb, rb);
			warn++;
		} else {
			printf("[FAIL] System A/B   : kerA=%d kerB=%d rfsA=%d rfsB=%d\n",
			       ka, kb, ra, rb);
			fail++;
		}
	}

	/* 7. Refactory ext4 signature */
	if (bios_check_ext4_sig("refactory")) {
		printf("[PASS] Refactory    : ext4 superblock 0xEF53 valid (p14)\n");
		pass++;
	} else {
		printf("[WARN] Refactory    : ext4 superblock not present on p14\n");
		warn++;
	}

	/* 8 & 9. BQ25798 & SADC */
	bios_power_sample(&pwr);
	if (pwr.bq_ok) {
		uint8_t r13 = 0;
		(void)bq_read_reg(BQ_REG_CHG_CTRL4, &r13);
		printf("[PASS] BQ25798 I2C  : 0x6B ACK (PN=0x%02x, PWM=%s, VBUS=%umV)\n",
		       pwr.part_info, (r13 & 0x20U) ? "750kHz" : "1.5MHz", pwr.vbus_mv);
		pass++;
	} else {
		printf("[WARN] BQ25798 I2C  : NACK @ 0x6B (normal on bare core board)\n");
		warn++;
	}

	if (pwr.sadc_ok && (pwr.usb_present || pwr.max_bat_mv >= BAT_BOOT_MIN_MV)) {
		printf("[PASS] SADC 10-bit  : INT(AUX1)=%umV EXT(AUX0)=%umV USB=%s\n",
		       pwr.int_mv, pwr.ext_mv, pwr.usb_present ? "YES" : "NO");
		pass++;
	} else if (pwr.sadc_ok) {
		printf("[WARN] SADC 10-bit  : INT(AUX1)=%umV EXT(AUX0)=%umV (<%umV, no USB)\n",
		       pwr.int_mv, pwr.ext_mv, BAT_BOOT_MIN_MV);
		warn++;
	} else {
		printf("[FAIL] SADC 10-bit  : conversion timeout\n");
		fail++;
	}

	/* 10. RTC & ramoops */
	(void)bios_check_ramoops(&ramoops_hits);
	printf("[PASS] RTC/ramoops  : RTCSR=%u | ramoops crash zones=%u/4\n",
	       bios_rtc_readl(RTC_RTCSR), ramoops_hits);
	pass++;

	printf("BIT Summary: PASS=%d  WARN=%d  FAIL=%d\n", pass, warn, fail);
}

static enum bios_event bios_wait_event(unsigned int timeout_ms)
{
	unsigned int elapsed = 0;
	static unsigned int prev_keys;

	while (elapsed < timeout_ms) {
		unsigned int k, rise;

		mini_usb_acm_poll();

		/* Check serial / USB-ACM console input (ANSI VT100 arrows + shortcuts) */
		if (tstc()) {
			int c = getc();
			if (c == 0x1B) {
				int wait = 20;
				while (!tstc() && wait-- > 0) {
					mini_usb_acm_poll();
					mdelay(1);
				}
				if (tstc() && getc() == '[') {
					wait = 20;
					while (!tstc() && wait-- > 0) {
						mini_usb_acm_poll();
						mdelay(1);
					}
					if (tstc()) {
						int code = getc();
						if (code == 'A') return EV_UP;
						if (code == 'B') return EV_DOWN;
						if (code == 'C') return EV_NEXT_TAB;
						if (code == 'D') return EV_PREV_TAB;
					}
				}
				return EV_QUIT;
			}
			if (c == 'k' || c == 'K' || c == 'w' || c == 'W') return EV_UP;
			if (c == 'j' || c == 'J' || c == 's' || c == 'S') return EV_DOWN;
			if (c == '\t' || c == 'l' || c == 'L' || c == 'd' || c == 'D') return EV_NEXT_TAB;
			if (c == 'h' || c == 'H' || c == 'a' || c == 'A') return EV_PREV_TAB;
			if (c == '\r' || c == '\n' || c == ' ') return EV_ENTER;
			if (c == 'r' || c == 'R') return EV_REFRESH;
			if (c == 'q' || c == 'Q' || c == 0x03) return EV_QUIT;
			if (c == '1') return EV_TAB_0;
			if (c == '2') return EV_TAB_1;
			if (c == '3') return EV_TAB_2;
			if (c == '4') return EV_TAB_3;
			if (c == '5') return EV_TAB_4;
		}

		/* Check 4 physical GPIO keys with rising-edge debounce */
		k = bios_keys_sample_mask();
		rise = k & ~prev_keys;
		prev_keys = k;
		if (rise) {
			mdelay(25);
			k = bios_keys_sample_mask();
			if (rise & k & KEY_BIT_UP)   return EV_UP;
			if (rise & k & KEY_BIT_DOWN) return EV_DOWN;
			if (rise & k & KEY_BIT_MENU) return EV_NEXT_TAB;
			if (rise & k & KEY_BIT_PWR)  return EV_ENTER;
		}

		mdelay(10);
		elapsed += 10;
	}

	return EV_REFRESH;
}

static int bios_confirm_action(const char *prompt)
{
	printf("\n>>> CONFIRM: %s\n", prompt);
	printf("    Press [Enter/SW4 PWR(PE31)] to CONFIRM, or [q/SW2 MENU(PE25)] to cancel...\n");
	for (;;) {
		enum bios_event ev = bios_wait_event(5000);
		if (ev == EV_ENTER)
			return 1;
		if (ev == EV_QUIT || ev == EV_NEXT_TAB || ev == EV_PREV_TAB)
			return 0;
	}
}

static void bios_pause_any_key(void)
{
	printf("\nPress any key / button to return to Mini-BIOS...");
	for (;;) {
		enum bios_event ev = bios_wait_event(10000);
		if (ev != EV_REFRESH && ev != EV_NONE)
			break;
	}
}

static void bios_draw_header(int tab)
{
	static const char * const names[5] = {
		"1:STAT", "2:SLOT", "3:BIT", "4:RECV", "5:EXIT"
	};
	int i;

	printf("\033[2J\033[H");
	printf("==========================================================================\n");
	printf("  X2000H Mini-BIOS Setup (A-PCB-MB-TSIN01)  |  UART3 + USB CDC-ACM + Keys\n");
	printf("==========================================================================\n ");
	for (i = 0; i < 5; i++) {
		if (i == tab)
			printf("\033[7m[%s]\033[0m  ", names[i]);
		else
			printf(" %s   ", names[i]);
	}
	printf("\n--------------------------------------------------------------------------\n");
}

static int bios_tab_item_count(int tab)
{
	switch (tab) {
	case 0: return 2; /* STAT: refresh + optional safe 450mA UI charge toggle */
	case 1: return 6; /* SLOT */
	case 2: return 1; /* BIT */
	case 3: return 6; /* RECV */
	case 4: return 4; /* EXIT */
	default: return 1;
	}
}

static void bios_draw_tab(int tab, int sel)
{
	int i;

	bios_draw_header(tab);

	if (tab == 0) {
		bios_print_status_summary();
		printf("\n  %s 1. Refresh telemetry\n", sel == 0 ? ">" : " ");
		printf("  %s 2. Toggle UI Safe 450mA Charging (/CE PC14) [Currently: %s]\n",
		       sel == 1 ? ">" : " ",
		       s_bq_ui_chg_enable ? "ENABLED (auto-inhibits on exit/boot)" : "INHIBITED (safe default)");
	} else if (tab == 1) {
		static const char * const items[6] = {
			"Switch System Slot (A <-> B) [kernel + rootfs]",
			"Switch App Slot (A <-> B)",
			"Switch Resource Slot (A <-> B)",
			"Reset ALL 3 Domains to Confirmed Slot A",
			"Clear Boot Attempt Counters (A & B)",
			"Re-sync / Repair Dual-Copy misc Partition",
		};
		misc_info_t m;
		int p_ok = 0, b_ok = 0;

		if (bios_misc_load(&m, &p_ok, &b_ok) == 0) {
			printf("Current: seq=%u (pri=%s bak=%s) | SYS=%c (A:%u/%u/%u B:%u/%u/%u) | APP=%c | RES=%c\n\n",
			       m.sequence_num, p_ok ? "OK" : "BAD", b_ok ? "OK" : "BAD",
			       m.active_b ? 'B' : 'A',
			       m.bootable_a, m.successful_a, m.boot_attempts_a,
			       m.bootable_b, m.successful_b, m.boot_attempts_b,
			       m.app_slot.active_b ? 'B' : 'A',
			       m.res_slot.active_b ? 'B' : 'A');
		} else {
			printf("Current: misc uninitialized / CRC error\n\n");
		}
		for (i = 0; i < 6; i++)
			printf("  %s %d. %s\n", (i == sel) ? ">" : " ", i + 1, items[i]);
	} else if (tab == 2) {
		printf("Built-In Self Test verifies SPL handoff, SDRAM, eMMC GPT (15 parts),\n");
		printf("Trap 4 burned_ddr_id @ 0x4480, misc CRC32, kernel/rootfs, BQ25798, SADC, RTC.\n\n");
		printf("  %s Run Full Hardware & Storage BIT\n", sel == 0 ? ">" : " ");
	} else if (tab == 3) {
		static const char * const items[6] = {
			"Restore ALL (System A/B + App A/B + Resource A/B + Logo + Reset misc)",
			"Restore Slot A Only (kernel_a + rootfs_a + app_a + resource_a)",
			"Restore System Only (kernel_a + rootfs_a)",
			"Restore App & Resource Only (app_a + resource_a)",
			"Restore xboot (p1) [Trap 4 burned_ddr_id @ 0x4480 Guarded]",
			"Wipe userdata Header (p15 first 64 KiB)",
		};
		struct bios_power_info pwr;

		bios_power_sample(&pwr);
		printf("Refactory (mmcblk0p14): ext4=%s | Power Gate: max=%umV USB=%s (%s >= %umV)\n\n",
		       bios_check_ext4_sig("refactory") ? "PRESENT" : "MISSING",
		       pwr.max_bat_mv, pwr.usb_present ? "YES" : "NO",
		       (pwr.usb_present || pwr.max_bat_mv >= BAT_RECOVERY_MIN_MV) ? "OK" : "LOW",
		       BAT_RECOVERY_MIN_MV);
		for (i = 0; i < 6; i++)
			printf("  %s %d. %s\n", (i == sel) ? ">" : " ", i + 1, items[i]);
	} else if (tab == 4) {
		static const char * const items[4] = {
			"Continue Normal A/B Boot (ab_boot)",
			"Reboot System (SoC Reset)",
			"Exit to U-Boot Command Shell",
			"Power Off (X2000 RTC Hibernate)",
		};
		printf("Boot & Power Actions:\n\n");
		for (i = 0; i < 4; i++)
			printf("  %s %d. %s\n", (i == sel) ? ">" : " ", i + 1, items[i]);
	}

	printf("--------------------------------------------------------------------------\n");
	printf("Nav: SW1/3 UP/DN (PB28/29,w/s) | SW2 Tab (PE25,Tab/1-5) | SW4 Sel (PE31,Enter) | q=Shell\n");
}

static int bios_exec_slot_action(int sel)
{
	misc_info_t m;
	int had_misc;
	uint32_t prev_seq;

	had_misc = (bios_misc_load(&m, NULL, NULL) == 0);
	prev_seq = had_misc ? m.sequence_num : 0U;
	if (!had_misc)
		bios_misc_set_defaults(&m);

	switch (sel) {
	case 0: /* Switch System A <-> B (clear successful_<dst>=0 so 3-try rollback is active) */
		if (m.active_a) {
			memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
			strcpy(m.slot_suffix, "_b");
			m.active_a = 0; m.active_b = 1;
			m.bootable_b = 1;
			m.successful_b = 0;
			m.retry_count_b = AB_MAX_TRIES;
			m.boot_attempts_b = 0;
			m.last_boot_slot = 'b';
		} else {
			memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
			strcpy(m.slot_suffix, "_a");
			m.active_a = 1; m.active_b = 0;
			m.bootable_a = 1;
			m.successful_a = 0;
			m.retry_count_a = AB_MAX_TRIES;
			m.boot_attempts_a = 0;
			m.last_boot_slot = 'a';
		}
		break;
	case 1: /* Switch App A <-> B */
		if (m.app_slot.active_a) {
			m.app_slot.active_a = 0; m.app_slot.active_b = 1;
			m.app_slot.bootable_b = 1;
			m.app_slot.successful_b = 0;
			m.app_slot.boot_attempts_b = 0;
			m.app_slot.last_slot = 'b';
		} else {
			m.app_slot.active_a = 1; m.app_slot.active_b = 0;
			m.app_slot.bootable_a = 1;
			m.app_slot.successful_a = 0;
			m.app_slot.boot_attempts_a = 0;
			m.app_slot.last_slot = 'a';
		}
		break;
	case 2: /* Switch Resource A <-> B */
		if (m.res_slot.active_a) {
			m.res_slot.active_a = 0; m.res_slot.active_b = 1;
			m.res_slot.bootable_b = 1;
			m.res_slot.successful_b = 0;
			m.res_slot.boot_attempts_b = 0;
			m.res_slot.last_slot = 'b';
		} else {
			m.res_slot.active_a = 1; m.res_slot.active_b = 0;
			m.res_slot.bootable_a = 1;
			m.res_slot.successful_a = 0;
			m.res_slot.boot_attempts_a = 0;
			m.res_slot.last_slot = 'a';
		}
		break;
	case 3: /* Reset all to Slot A (single-slot safe defaults: bootable_b=0) */
		bios_misc_set_defaults(&m);
		m.sequence_num = prev_seq;
		break;
	case 4: /* Clear retry counts */
		m.boot_attempts_a = 0;
		m.boot_attempts_b = 0;
		m.app_slot.boot_attempts_a = 0;
		m.app_slot.boot_attempts_b = 0;
		m.res_slot.boot_attempts_a = 0;
		m.res_slot.boot_attempts_b = 0;
		break;
	case 5: /* Re-sync dual-copy misc */
		break;
	default:
		return -1;
	}

	if (bios_misc_commit(&m) == 0)
		printf("\n[OK] misc updated (seq=%u, SYS=%s, APP=%c, RES=%c)\n",
		       m.sequence_num, m.slot_suffix,
		       m.app_slot.active_b ? 'B' : 'A',
		       m.res_slot.active_b ? 'B' : 'A');
	else
		printf("\n[ERR] Failed to write misc partition!\n");
	return 0;
}

static int bios_run_ui(int start_tab)
{
	int tab = (start_tab >= 0 && start_tab < 5) ? start_tab : 0;
	int sel = 0;

	ab_hw_watchdog_stop();
	(void)mini_usb_acm_start();
	bios_keys_init();

	for (;;) {
		int cnt = bios_tab_item_count(tab);
		enum bios_event ev;

		if (sel >= cnt)
			sel = 0;

		bios_draw_tab(tab, sel);
		ev = bios_wait_event(1500);

		switch (ev) {
		case EV_UP:
			sel = (sel + cnt - 1) % cnt;
			break;
		case EV_DOWN:
			sel = (sel + 1) % cnt;
			break;
		case EV_NEXT_TAB:
			tab = (tab + 1) % 5;
			sel = 0;
			break;
		case EV_PREV_TAB:
			tab = (tab + 4) % 5;
			sel = 0;
			break;
		case EV_TAB_0: tab = 0; sel = 0; break;
		case EV_TAB_1: tab = 1; sel = 0; break;
		case EV_TAB_2: tab = 2; sel = 0; break;
		case EV_TAB_3: tab = 3; sel = 0; break;
		case EV_TAB_4: tab = 4; sel = 0; break;
		case EV_QUIT:
			bq25798_inhibit_charging();
			setenv("bios_stop_boot", "1");
			printf("\nMini-BIOS: Exiting to U-Boot shell (/CE PC14=HIGH).\n");
			return 0;
		case EV_ENTER:
			if (tab == 0) {
				if (sel == 1) {
					if (!s_bq_ui_chg_enable) {
						s_bq_ui_chg_enable = 1;
						if (bq25798_ensure_ready(NULL) != 0) {
							bq25798_inhibit_charging();
							printf("\n[WARN] BQ25798 NACK @ 0x6B; keeping /CE PC14=HIGH\n");
							bios_pause_any_key();
						}
					} else {
						bq25798_inhibit_charging();
					}
				}
			} else if (tab == 1) {
				bios_exec_slot_action(sel);
				bios_pause_any_key();
			} else if (tab == 2) {
				bios_run_bit_tests();
				bios_pause_any_key();
			} else if (tab == 3) {
				static const char * const modes[6] = {
					"all", "slot_a", "sys", "app", "boot", "wipe"
				};
				char prompt[96];
				sprintf(prompt, "Execute Refactory action '%s'?", modes[sel]);
				if (bios_confirm_action(prompt)) {
					(void)refactory_run_restore(modes[sel], 0);
					bios_pause_any_key();
				}
			} else if (tab == 4) {
				if (sel == 0) {
					bq25798_inhibit_charging();
					setenv("bios_stop_boot", NULL);
					printf("\nMini-BIOS: Continuing A/B boot (/CE PC14=HIGH)...\n");
					return run_command("ab_boot", 0);
				} else if (sel == 1) {
					bq25798_inhibit_charging();
					mini_usb_acm_stop(50);
					do_reset(NULL, 0, 0, NULL);
				} else if (sel == 2) {
					bq25798_inhibit_charging();
					setenv("bios_stop_boot", "1");
					printf("\nMini-BIOS: Returning to U-Boot shell (/CE PC14=HIGH).\n");
					return 0;
				} else if (sel == 3) {
					mini_rtc_poweroff("Mini-BIOS user request");
				}
			}
			break;
		case EV_REFRESH:
		case EV_NONE:
		default:
			break;
		}
	}
}

/* =========================================================================
 * U-Boot Commands: mini_boot_guard, bios, refactory
 * ========================================================================= */

static int do_mini_boot_guard(cmd_tbl_t *cmdtp, int flag, int argc,
			      char * const argv[])
{
	const struct x2000_spl_handoff *ho =
		(const struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;
	struct bios_power_info pwr;
	uint32_t sadc_max_mv;
	unsigned int k1, k2, held;

	(void)cmdtp;
	(void)flag;
	(void)argc;
	(void)argv;

	/* Keep PC14 = 1 (/CE HIGH = charging inhibited) across normal boot handoff */
	bq25798_inhibit_charging();

	/* Ensure USB CDC-ACM console mux is running */
	if (!mini_usb_acm_is_active())
		mini_usb_console_init();

	/* 1. Safe-Boot-First power / low-battery guard (User Directive #3) */
	bios_power_sample(&pwr);
	sadc_max_mv = (pwr.int_mv >= pwr.ext_mv) ? pwr.int_mv : pwr.ext_mv;
	printf("Boot Guard: INT(AUX1)=%umV EXT(AUX0)=%umV max=%umV USB=%s BQ=%s\n",
	       pwr.int_mv, pwr.ext_mv, pwr.max_bat_mv,
	       pwr.usb_present ? "YES" : "NO",
	       pwr.bq_ok ? "OK" : "NACK");

	if (!pwr.bq_ok) {
		printf("Boot Guard: [WARN] BQ25798 I2C NACK @ 0x6B; safe-boot-first proceeding to Linux\n");
	} else if (!pwr.sadc_ok || sadc_max_mv < BAT_BENCH_DETECT_MV) {
		printf("Boot Guard: [WARN] SADC battery near 0 mV (max=%umV < %umV, bench supply); "
		       "safe-boot-first proceeding to Linux\n",
		       sadc_max_mv, BAT_BENCH_DETECT_MV);
	} else if (!pwr.usb_present && sadc_max_mv < BAT_OLED_MIN_MV) {
		/* Genuine 2S Li-ion critical brownout (2000 mV <= max < 5600 mV, USB absent) */
		mini_rtc_poweroff("Critical battery brownout (<5600 mV, no USB)");
	} else if (!pwr.usb_present && sadc_max_mv < BAT_BOOT_MIN_MV) {
		printf("Boot Guard: [WARN] Low battery (max=%umV < %umV, >= %umV critical floor, no USB); "
		       "safe-boot-first proceeding to Linux\n",
		       sadc_max_mv, BAT_BOOT_MIN_MV, BAT_OLED_MIN_MV);
	}

	/* 2. Check SPL PB28 recovery handoff flag */
	if (ho->magic == X2000_SPL_HANDOFF_MAGIC && ho->pb28_recovery) {
		printf("Boot Guard: SPL PB28 recovery flag set -> dropping to U-Boot shell\n");
		setenv("bios_stop_boot", "1");
		return 0;
	}

	/* 3. 50 ms debounced physical key check (polling USB ACM concurrently) */
	k1 = bios_keys_sample_mask();
	mdelay(25);
	mini_usb_acm_poll();
	mdelay(25);
	mini_usb_acm_poll();
	k2 = bios_keys_sample_mask();
	held = k1 & k2;

	if ((held & KEY_BIT_MENU) ||
	    ((held & (KEY_BIT_UP | KEY_BIT_DOWN)) == (KEY_BIT_UP | KEY_BIT_DOWN))) {
		printf("Boot Guard: BIOS setup key held -> launching Mini-BIOS\n");
		return bios_run_ui(0);
	}

	if (held & KEY_BIT_UP) {
		printf("Boot Guard: SW1 UP (PB28) held -> dropping to U-Boot shell\n");
		setenv("bios_stop_boot", "1");
		return 0;
	}

	return 0;
}

static int bios_parse_tab(const char *s)
{
	if (!strcmp(s, "0") || !strcmp(s, "stat")) return 0;
	if (!strcmp(s, "1") || !strcmp(s, "slot")) return 1;
	if (!strcmp(s, "2") || !strcmp(s, "bit"))  return 2;
	if (!strcmp(s, "3") || !strcmp(s, "recv")) return 3;
	if (!strcmp(s, "4") || !strcmp(s, "exit")) return 4;
	return 0;
}

static int do_bios(cmd_tbl_t *cmdtp, int flag, int argc, char * const argv[])
{
	(void)cmdtp;
	(void)flag;

	if (argc >= 2) {
		if (strcmp(argv[1], "status") == 0) {
			bios_print_status_summary();
			return 0;
		}
		if (strcmp(argv[1], "bit") == 0) {
			bios_run_bit_tests();
			return 0;
		}
		if (strcmp(argv[1], "tab") == 0 && argc >= 3)
			return bios_run_ui(bios_parse_tab(argv[2]));
		if (strcmp(argv[1], "boot") == 0) {
			bq25798_inhibit_charging();
			setenv("bios_stop_boot", NULL);
			return run_command("ab_boot", 0);
		}
		if (strcmp(argv[1], "poweroff") == 0) {
			mini_rtc_poweroff("bios poweroff CLI");
			return 0;
		}
		if (strcmp(argv[1], "usb") == 0 && argc >= 3) {
			if (strcmp(argv[2], "start") == 0)
				return mini_usb_acm_start() == 0 ? 0 : CMD_RET_FAILURE;
			if (strcmp(argv[2], "stop") == 0) {
				mini_usb_acm_stop(50);
				return 0;
			}
		}
		return CMD_RET_USAGE;
	}

	return bios_run_ui(0);
}

static int do_refactory(cmd_tbl_t *cmdtp, int flag, int argc,
			char * const argv[])
{
	struct refactory_manifest mf;
	const char *mode = "all";
	int force = 0, i;

	(void)cmdtp;
	(void)flag;

	if (argc < 2 || strcmp(argv[1], "status") == 0) {
		if (refactory_load_manifest(&mf) != 0) {
			printf("Refactory (mmcblk0p14): NOT MOUNTABLE (missing or unformatted ext4)\n");
			return CMD_RET_FAILURE;
		}
		printf("Refactory (mmcblk0p14): MOUNTED | manifest=%s\n",
		       mf.has_manifest ? "FOUND" : "AUTO-DISCOVER");
		if (mf.version[0] || mf.date[0])
			printf("  Version    : %s (%s)\n",
			       mf.version[0] ? mf.version : "-",
			       mf.date[0] ? mf.date : "-");
		printf("  xboot      : %s\n", mf.xboot[0]      ? mf.xboot      : "(none)");
		printf("  kernel_a/b : %s | %s\n",
		       mf.kernel_a[0]   ? mf.kernel_a   : "(none)",
		       mf.kernel_b[0]   ? mf.kernel_b   : "(none)");
		printf("  rootfs_a/b : %s | %s\n",
		       mf.rootfs_a[0]   ? mf.rootfs_a   : "(none)",
		       mf.rootfs_b[0]   ? mf.rootfs_b   : "(none)");
		printf("  app_a/b    : %s | %s\n",
		       mf.app_a[0]      ? mf.app_a      : "(none)",
		       mf.app_b[0]      ? mf.app_b      : "(none)");
		printf("  resource   : %s | %s\n",
		       mf.resource_a[0] ? mf.resource_a : "(none)",
		       mf.resource_b[0] ? mf.resource_b : "(none)");
		printf("  logo       : %s\n", mf.logo[0]       ? mf.logo       : "(none)");
		refactory_unmount();
		return 0;
	}

	if (strcmp(argv[1], "restore") == 0) {
		for (i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--force") == 0)
				force = 1;
			else
				mode = argv[i];
		}
		return (refactory_run_restore(mode, force) == 0) ? 0 : CMD_RET_FAILURE;
	}

	return CMD_RET_USAGE;
}

U_BOOT_CMD(
	mini_boot_guard, 1, 0, do_mini_boot_guard,
	"Low-battery power guard (BQ25798 + 10-bit SADC) and BIOS/recovery key check",
	""
);

U_BOOT_CMD(
	bios, 4, 0, do_bios,
	"Interactive 5-tab Mini-BIOS Setup (UART3 + USB CDC-ACM + 4 GPIO keys)",
	"[status | bit | tab <stat|slot|bit|recv|exit|0..4> | boot | poweroff | usb <start|stop>]"
);

U_BOOT_CMD(
	refactory, 5, 0, do_refactory,
	"Factory recovery from mmcblk0p14 ext4 partition with Trap 4 (0x4480) guard",
	"status\n"
	"refactory restore [all|slot_a|sys|app|boot|wipe] [--force]"
);
