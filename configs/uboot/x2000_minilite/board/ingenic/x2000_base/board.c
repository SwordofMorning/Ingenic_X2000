/*
 * Ingenic X2000H A-PCB-MB-TSIN01 board setup code
 *
 * Copyright (c) 2013 Ingenic Semiconductor Co.,Ltd
 * Author: cxtan <chenxi.tan@ingenic.cn>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston,
 * MA 02111-1307 USA
 */

#include <common.h>
#include <nand.h>
#include <net.h>
#include <netdev.h>
#include <linux/compiler.h>
#include <asm/io.h>
#include <asm/gpio.h>
#include <asm/arch/cpm.h>
#include <asm/arch/clk.h>
#include <asm/arch/rtc.h>

#ifndef CONFIG_SPL_HANDOFF_ADDR
#define CONFIG_SPL_HANDOFF_ADDR		0x80000800
#endif

#define X2000_SPL_HANDOFF_MAGIC		0x5832484FU /* "X2HO" */
#define X2000_RTC_UNLOCK_LOOPS		10000

struct x2000_spl_handoff {
	uint32_t magic;          /* 0x5832484F ("X2HO") */
	uint32_t ddr_mb;         /* get_ddr_size() -> 512 */
	uint32_t pb28_recovery;  /* 1 if PB28 held low in SPL */
	char     mem_args[192];  /* e.g. "mem=192M@0x0 rmem=64M@0xc000000 mem=256M@0x30000000" */
};

static unsigned int x2000_rtc_readl(unsigned int off)
{
	unsigned int v1, v2;
	int tries = 1000;

	do {
		v1 = readl(RTC_BASE + off);
		v2 = readl(RTC_BASE + off);
	} while (v1 != v2 && --tries > 0);

	return v1;
}

static int x2000_rtc_wait_wrdy(void)
{
	int tries = X2000_RTC_UNLOCK_LOOPS;

	while (!(x2000_rtc_readl(RTC_RTCCR) & RTC_RTCCR_WRDY)) {
		if (--tries <= 0)
			return -1;
		udelay(1);
	}
	return 0;
}

static void x2000_rtc_write_reg(unsigned int off, unsigned int val)
{
	int tries;

	if (x2000_rtc_wait_wrdy())
		return;

	writel(RTC_WENR_WENPAT_WRITABLE, RTC_BASE + RTC_WENR);

	if (x2000_rtc_wait_wrdy())
		return;

	tries = X2000_RTC_UNLOCK_LOOPS;
	while (!(x2000_rtc_readl(RTC_WENR) & RTC_WENR_WEN)) {
		if (--tries <= 0)
			return;
		udelay(1);
	}

	if (x2000_rtc_wait_wrdy())
		return;

	writel(val, RTC_BASE + off);
	x2000_rtc_wait_wrdy();
}

/*
 * Shared early hardware safety initialization for A-PCB-MB-TSIN01.
 * Runs in both SPL (spl_board_init) and U-Boot proper (board_early_init_f).
 */
static void x2000_mb_tsin01_early_hw_init(void)
{
	static const struct {
		u8 port;
		u8 pin;
		u8 val;
	} early_gpios[] = {
		{ GPIO_PORT_C,  0, 1 }, /* PC00 = 1: lock VDDIO_SD = 1.80 V */
		{ GPIO_PORT_E, 23, 1 }, /* PE23 = 1: disable AVDEFUSE P-MOS Q2 */
		{ GPIO_PORT_C,  5, 0 }, /* PC05 = 0: disable LASER_EN_3V3 (U14 TMI3258 EN) */
		{ GPIO_PORT_C,  7, 0 }, /* PC07 = 0: disable MS1836S (~428 mA) */
		{ GPIO_PORT_C, 14, 1 }, /* PC14 = 1: inhibit BQ25798 /CE until safe 450mA/750kHz init */
		{ GPIO_PORT_B,  0, 0 }, /* PB00 = 0: match kernel hog default low */
		{ GPIO_PORT_B,  1, 0 }, /* PB01 = 0: WiFi 3.3V rail default off */
		{ GPIO_PORT_B,  7, 0 }, /* PB07 = 0: match kernel hog default low */
		{ GPIO_PORT_E,  2, 0 }, /* PE02 = 0: WiFi 1.8V rail default off */
	};
	int i;

	/* Lock PC00 = 1 first, then CPM_EXCLK_DS[31:30] = 3 (1.8 V I/O pad mode) */
	gpio_port_direction_output(early_gpios[0].port, early_gpios[0].pin,
				   early_gpios[0].val);
	cpm_outl((cpm_inl(CPM_EXCLK_DS) & ~(3U << 30)) | (3U << 30),
		 CPM_EXCLK_DS);

	for (i = 1; i < ARRAY_SIZE(early_gpios); i++)
		gpio_port_direction_output(early_gpios[i].port,
					   early_gpios[i].pin,
					   early_gpios[i].val);

	/*
	 * Ungate RTC APB clock and program HIBERNATE wakeup filter to 1000 ms
	 * with bounded timeouts so SPL/U-Boot never hangs if 32 kHz XTAL is absent.
	 */
	cpm_outl(cpm_inl(CPM_CLKGR0) & ~CPM_CLKGR_RTC, CPM_CLKGR0);
	if ((x2000_rtc_readl(RTC_HWFCR) & RTC_HWFCR_HWFCR_MASK) !=
	    HWFCR_WAIT_TIME(1000))
		x2000_rtc_write_reg(RTC_HWFCR, HWFCR_WAIT_TIME(1000));
}

/*
 * Read SW1 UP (PB28, active-low).
 * On X2000, PXPU is active-high (PXPUS enables pull-up, PXPDC clears pull-down);
 * program registers directly rather than vendor gpio_enable_pull() which writes PXPUC.
 */
static int x2000_pb28_is_pressed(void)
{
	gpio_port_direction_input(GPIO_PORT_B, 28);
	writel(1U << 28, GPIO_PXPDC(GPIO_PORT_B));
	writel(1U << 28, GPIO_PXPUS(GPIO_PORT_B));
	udelay(20);
	return ((readl(GPIO_PXPIN(GPIO_PORT_B)) >> 28) & 1U) == 0;
}

#ifndef CONFIG_SPL_BUILD

void __weak mini_usb_console_init(void)
{
}

#ifdef CONFIG_USB_GADGET
extern int jz_udc_probe(void);
void board_usb_init(void)
{
	jz_udc_probe();
}
#endif

int board_early_init_f(void)
{
	/* board_early_init_f() runs before timer_init(); start OST for RTC udelay() */
	cpm_outl(cpm_inl(CPM_CLKGR0) & ~CPM_CLKGR_OST, CPM_CLKGR0);
	timer_init();

	x2000_mb_tsin01_early_hw_init();
	return 0;
}

int board_early_init_r(void)
{
	return 0;
}

int misc_init_r(void)
{
	struct x2000_spl_handoff *ho =
		(struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;

	mini_usb_console_init();

	if (x2000_pb28_is_pressed() ||
	    (ho->magic == X2000_SPL_HANDOFF_MAGIC && ho->pb28_recovery)) {
		puts("Recovery: SW1 UP (PB28) detected -> entering U-Boot CLI\n");
		setenv("bootdelay", "-1");
		setenv("bootcmd", "");
	}

	return 0;
}

#ifdef CONFIG_MMC
extern void jz_mmc_init(void);
int board_mmc_init(bd_t *bd)
{
	jz_mmc_init();
	return 0;
}
#endif

#ifdef CONFIG_SYS_NAND_SELF_INIT
void board_nand_init(void)
{
	return;
}
#endif

int board_eth_init(bd_t *bis)
{
	return 0;
}

/* U-Boot common routines */
int checkboard(void)
{
	puts("Board: A-PCB-MB-TSIN01 (Ingenic XBurst2 X2000H 512MB LPDDR3)\n");
	return 0;
}

#else /* CONFIG_SPL_BUILD */

extern unsigned int get_ddr_size(void);
#ifdef CONFIG_SPL_AUTO_PROBE_ARGS_MEM
extern char *spl_board_process_mem_bootargs(char *arg);
#endif

void spl_board_init(void)
{
	struct x2000_spl_handoff *ho =
		(struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;
	static const char mem_tpl[] =
		"[mem-start------------------------------------------------------------mem-end]";
	char mem_buf[96];
	unsigned int ddr_mb;
	size_t len;

	x2000_mb_tsin01_early_hw_init();

	ddr_mb = get_ddr_size();

	memset(ho, 0, sizeof(*ho));
	ho->magic = X2000_SPL_HANDOFF_MAGIC;
	ho->ddr_mb = ddr_mb;
	ho->pb28_recovery = x2000_pb28_is_pressed() ? 1U : 0U;

	memcpy(mem_buf, mem_tpl, sizeof(mem_tpl));
#ifdef CONFIG_SPL_AUTO_PROBE_ARGS_MEM
	spl_board_process_mem_bootargs(mem_buf);
	len = strlen(mem_buf);
	if (len >= sizeof(ho->mem_args))
		len = sizeof(ho->mem_args) - 1;
	memcpy(ho->mem_args, mem_buf, len);
	ho->mem_args[len] = '\0';
#endif

	flush_cache((ulong)ho, 256);

	/* Note: SPL spl_printf only supports %d/%x/%s (not %u) */
	printf("SPL: X2000H DDR %dM (%s)\n", (int)ddr_mb, ho->mem_args);
	if (ho->pb28_recovery)
		puts("SPL: PB28 recovery\n");
}

int spl_start_uboot(void)
{
	struct x2000_spl_handoff *ho =
		(struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;
	int pressed = x2000_pb28_is_pressed();

	if (pressed) {
		if (ho->magic != X2000_SPL_HANDOFF_MAGIC) {
			memset(ho, 0, sizeof(*ho));
			ho->magic = X2000_SPL_HANDOFF_MAGIC;
		}
		if (!ho->pb28_recovery) {
			ho->pb28_recovery = 1U;
			flush_cache((ulong)ho, 256);
			puts("SPL: PB28 recovery\n");
		}
		return 1;
	}

	if (ho->magic == X2000_SPL_HANDOFF_MAGIC && ho->pb28_recovery)
		return 1;

#ifdef CONFIG_CMD_AB_BOOT
	return 1;
#else
	return 0;
#endif
}

#endif /* CONFIG_SPL_BUILD */
