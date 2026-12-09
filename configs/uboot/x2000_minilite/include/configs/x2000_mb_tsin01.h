#ifndef __X2000_MB_TSIN01_H__
#define __X2000_MB_TSIN01_H__

/*
 * Board: A-PCB-MB-TSIN01 V1.0 (Ingenic X2000H 512 MiB SiP LPDDR3 + 64 GB eMMC)
 * Product: x2000_minilite
 */

/* Board & SoC identity */
#define CONFIG_MB_TSIN01
#define CONFIG_X2000H

/*
 * Trap 3 Fix: X2000H 512 MiB SiP 16-bit LPDDR3 @ 750 MHz (CONFIG_DDR_DW32=0).
 * Enabling ONLY NK6CL256M16DKX-H1 ensures ARRAY_SIZE(supported_ddr_reg_values)==1
 * so ddr_innophy.c selects 512 MiB LPDDR3 both before and after burned_ddr_id.
 */
#define CONFIG_DDR_CHIP_CUSTOM
#define CONFIG_DDR_TYPE_LPDDR3
#define CONFIG_LPDDR3_NK6CL256M16DKX_H1

/* Memory split: mem=192M@0x0 rmem=64M@0xc000000 mem=256M@0x30000000 */
#ifndef CONFIG_RMEM_MB
#define CONFIG_RMEM_MB			64
#endif

/* Debug console: UART3 (PC25 RX / PC26 TX), 115200 8N1 (NEVER UART2) */
#ifndef CONFIG_SYS_UART_INDEX
#define CONFIG_SYS_UART_INDEX		3
#endif
#define CONFIG_BAUDRATE			115200
#define CONFIG_SPL_SERIAL_SUPPORT

/* MSC0 64 GB eMMC (PD17..PD26): 8-bit HS200 @ 93.75 MHz (1500 MHz / 16) */
#define CONFIG_SPL_JZ_MSC_BUS_8BIT
#define CONFIG_SDHCI_CARD_BUSWIDTH_8BIT
#ifndef MSC_INIT_CLK
#define MSC_INIT_CLK			(400 * 1000)
#endif
#ifndef MSC_WORKING_CLK
#define MSC_WORKING_CLK			93750000	/* HS52 fallback: 50000000 */
#endif

/*
 * Monitor & Environment placement:
 * - U-Boot proper (~252 KiB) fits inside 320 KiB SPL load window in p1 xboot
 * - Environment lives in p2 env @ 8 MiB (0x800000), never touching xboot/0x4480
 */
#define CONFIG_SYS_MONITOR_LEN		(320 * 1024)
#define CONFIG_SYS_MMC_ENV_PART		0
#define CONFIG_ENV_OFFSET		(8 * 1024 * 1024)
#define CONFIG_ENV_SIZE			(64 * 1024)

/* RootFS & SPL handoff (3-domain A/B on 15-partition GPT) */
#define CONFIG_ROOTFS_EXT4
#define CONFIG_ROOTFS2_EXT4
#define CONFIG_ROOTFS_DEV		"root=/dev/mmcblk0p7 rootwait"
#define CONFIG_ROOTFS2_DEV		"root=/dev/mmcblk0p8 rootwait"
#define CONFIG_ARGS_EXTRA		"loglevel=4"
#define CONFIG_BOOTARGS			"console=ttyS3,115200n8 loglevel=4 mem=192M@0x0 rmem=64M@0xc000000 mem=256M@0x30000000 root=/dev/mmcblk0p7 rootfstype=ext4 rw rootwait panic=3 slot_suffix=_a"
#define CONFIG_SPL_OS_NAME		"kernel_a"
#define CONFIG_SPL_HANDOFF_ADDR		0x80000800

/* Trap 5 Fix: 15-partition GPT requires PARTITION_NUM >= 16 */
#define PARTITION_NUM			16

/* Boot flow: guard low-battery/BIOS keys, then run 3-domain A/B boot */
#define CONFIG_BOOTDELAY		0
#define CONFIG_BOOTCOMMAND		"mini_boot_guard; ab_boot"

/* Commands & partition support (CONFIG_CMD_AB_BOOT visible to SPL spl_start_uboot) */
#ifndef CONFIG_CMD_BOOTM
#define CONFIG_CMD_BOOTM		1
#endif
#define CONFIG_BOOT_XIMAGE
#define CONFIG_PARTITION_UUIDS
#define CONFIG_CMD_PART
#define CONFIG_EFI_PARTITION
#define CONFIG_CMD_EXT4
#define CONFIG_CMD_FAT
#ifndef CONFIG_CMD_MMC
#define CONFIG_CMD_MMC
#endif
#define CONFIG_CMD_AB_BOOT
#define CONFIG_CMD_MINI_BIOS

/*
 * U-Boot proper only (#ifndef CONFIG_SPL_BUILD):
 * Console muxing and DWC2 USB CDC-ACM gadget must NEVER bloat the 18 KiB SPL.
 */
#ifndef CONFIG_SPL_BUILD
#define CONFIG_CONSOLE_MUX
#define CONFIG_SYS_CONSOLE_IS_IN_ENV
#define CONFIG_SYS_STDIO_DEREGISTER

#define CONFIG_USB_GADGET
#define CONFIG_USB_GADGET_DUALSPEED
#define CONFIG_USB_JZ_DWC2_UDC_V1_1
#define CONFIG_USB_VENDOR_ID		0x18d1
#define CONFIG_USB_PRODUCT_ID		0xdddd
#define CONFIG_USB_GADGET_VBUS_DRAW	500

#define CONFIG_EXTRA_ENV_SETTINGS \
	"stdin=serial\0" \
	"stdout=serial\0" \
	"stderr=serial\0"
#endif /* !CONFIG_SPL_BUILD */

#include "x2000_base_common.h"

#endif /* __X2000_MB_TSIN01_H__ */
