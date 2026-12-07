/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Shared A/B Boot, Mini-BIOS, USB CDC-ACM Console Mux & X2000H Handoff Header
 * Target: A-PCB-MB-TSIN01 (Ingenic X2000H 512 MiB LPDDR3 + 64 GB eMMC MSC0)
 * U-Boot 2013.07 compatibility layer
 */

#ifndef __X2000_MINI_BIOS_H__
#define __X2000_MINI_BIOS_H__

#include <common.h>
#include <linux/types.h>
#include <linux/stddef.h>

/* =========================================================================
 * 1. SPL -> U-Boot Proper Memory Split Handoff (@ 0x80000800)
 *    Must stay 100% layout-identical to board/ingenic/x2000_base/board.c
 * ========================================================================= */
#ifndef CONFIG_SPL_HANDOFF_ADDR
#define CONFIG_SPL_HANDOFF_ADDR		0x80000800UL
#endif
#define X2000_SPL_HANDOFF_MAGIC		0x5832484FU	/* "X2HO" */

struct x2000_spl_handoff {
	uint32_t magic;
	uint32_t ddr_mb;
	uint32_t pb28_recovery;
	char     mem_args[192];
};

/* =========================================================================
 * 2. SDRAM Staging & Reserved Addresses (Low 256 MiB KSEG0 0x80000000..0x8FFFFFFF)
 *    - 0x80000800 : SPL handoff (256 B)
 *    - 0x80EFFFC0 : Zero-copy XIP xImage load buffer (0x80f00000 - 64B uImage hdr,
 *                   64-byte L2 cacheline aligned so payload lands @ ih_load)
 *    - 0x82000000 : Fallback kernel staging buffer for non-XIP/compressed uImage
 *    - 0x84000000 : VPU reserved_mem (23.75 MiB, phys 0x04000000)
 *    - 0x857C0000 : ramoops crash blackbox (256 KiB, phys 0x057C0000, DO NOT CLOBBER!)
 * ========================================================================= */
#define KERNEL_LOAD_ADDR		0x80EFFFC0UL
#define KERNEL_STAGE_ADDR		0x82000000UL
#define KERNEL_MAX_BYTES		(8U * 1024U * 1024U - 256U)

#define RAMOOPS_KSEG0_BASE		0x857C0000UL
#define RAMOOPS_TOTAL_SIZE		0x00040000UL	/* 256 KiB */
#define RAMOOPS_ZONE_SIZE		0x00010000UL	/* 64 KiB x 4 */
#define RAMOOPS_SIG_MAGIC		0x43474244U	/* 'DBGC' */

#define LOGO_LOAD_ADDR			0x86000000UL
#define LOGO_MAX_BYTES			0x00200000UL	/* 2 MiB */
#define LOGO_MAX_SECTORS		(LOGO_MAX_BYTES / 512U)

/* =========================================================================
 * 3. Authoritative 15-Partition 64 GB eMMC (59,000 MiB GPT) Fallback LBAs (512B)
 *    Strictly 8 MiB-aligned (matching partitions.tab: p15 userdata 2368m..58992m)
 * ========================================================================= */
#define MINI_MMC_DEV			0

#define LBA_XBOOT			0x000022U	/* p1: 17 KiB (LBA 34) */
#define CNT_XBOOT			0x003FDEU	/* 8175 KiB (ends @ 8 MiB) */
#define LBA_ENV				0x004000U	/* p2: 8 MiB */
#define CNT_ENV				0x004000U	/* 8 MiB */
#define LBA_LOGO			0x008000U	/* p3: 16 MiB */
#define CNT_LOGO			0x004000U	/* 8 MiB (<= 2 MiB payload) */
#define LBA_MISC			0x00C000U	/* p4: 24 MiB */
#define CNT_MISC			0x004000U	/* 8 MiB */
#define LBA_KERNEL_A			0x010000U	/* p5: 32 MiB */
#define LBA_KERNEL_B			0x014000U	/* p6: 40 MiB */
#define CNT_KERNEL			0x004000U	/* 8 MiB */
#define LBA_ROOTFS_A			0x018000U	/* p7: 48 MiB */
#define LBA_ROOTFS_B			0x058000U	/* p8: 176 MiB */
#define CNT_ROOTFS			0x040000U	/* 128 MiB */
#define LBA_APP_A			0x098000U	/* p9: 304 MiB */
#define LBA_APP_B			0x118000U	/* p10: 560 MiB */
#define CNT_APP				0x080000U	/* 256 MiB */
#define LBA_RESOURCE_A			0x198000U	/* p11: 816 MiB */
#define LBA_RESOURCE_B			0x218000U	/* p12: 1072 MiB */
#define CNT_RESOURCE			0x080000U	/* 256 MiB */
#define LBA_MANUFACTURER		0x298000U	/* p13: 1328 MiB */
#define CNT_MANUFACTURER		0x008000U	/* 16 MiB */
#define LBA_REFACTORY			0x2A0000U	/* p14: 1344 MiB */
#define CNT_REFACTORY			0x200000U	/* 1024 MiB */
#define LBA_USERDATA			0x4A0000U	/* p15: 2368 MiB */
#define CNT_USERDATA_WIPE		128U		/* 64 KiB header wipe */

/* Trap 4: burned_ddr_id physical location on mmc 0 (byte 0x4480..0x4483) */
#define BURNED_DDR_ID_LBA		34U		/* 0x4400 / 512 */
#define BURNED_DDR_ID_SECT_OFF		0x80U		/* +128 bytes inside LBA 34 */
#define BURNED_DDR_ID_RAW_OFF		0x4480U		/* byte offset on raw mmc0 */

/* =========================================================================
 * 4. 3-Domain A/B misc_info_t (100% binary compatible with Hi3559V200 & xOTA)
 * ========================================================================= */
#define MISC_MAGIC_STR			"ANDROID_BOOT"
#define MISC_STRUCT_VERSION		0x00020001U
#define MISC_IO_SECTORS			8U		/* 4 KiB per copy */
#define MISC_BACKUP_OFFSET_SECTORS	8U		/* +4096 B backup copy */
#define AB_MAX_TRIES			3U

#define EXT4_SUPER_MAGIC_VAL		0xEF53U
#define EXT4_SB_MAGIC_OFFSET		0x38U

typedef struct __attribute__((packed)) {
	uint8_t  bootable_a;
	uint8_t  successful_a;
	uint8_t  active_a;
	uint8_t  boot_attempts_a;
	uint8_t  bootable_b;
	uint8_t  successful_b;
	uint8_t  active_b;
	uint8_t  boot_attempts_b;
	uint8_t  last_slot;
	uint8_t  reserved_pad[3];
} subslot_meta_t;

typedef struct __attribute__((packed, aligned(4))) {
	char     magic[16];		/* [0..15]    "ANDROID_BOOT\0\0\0\0" */
	char     slot_suffix[32];	/* [16..47]   "_a" or "_b" */
	uint8_t  bootable_a;		/* [48]       1 = bootable, 0 = unbootable */
	uint8_t  successful_a;		/* [49]       1 = confirmed, 0 = unconfirmed */
	uint8_t  active_a;		/* [50]       1 = active, 0 = inactive */
	uint8_t  retry_count_a;		/* [51]       reserved */
	uint8_t  bootable_b;		/* [52]       1 = bootable, 0 = unbootable */
	uint8_t  successful_b;		/* [53]       1 = confirmed, 0 = unconfirmed */
	uint8_t  active_b;		/* [54]       1 = active, 0 = inactive */
	uint8_t  retry_count_b;		/* [55]       reserved */
	uint8_t  boot_attempts_a;	/* [56]       counted only while successful_a == 0 */
	uint8_t  boot_attempts_b;	/* [57]       counted only while successful_b == 0 */
	uint8_t  last_boot_slot;	/* [58]       'a' or 'b' */
	uint8_t  ota_in_progress;	/* [59]       bit0=sys, bit1=app, bit2=res */
	uint32_t struct_version;	/* [60..63]   MISC_STRUCT_VERSION */
	uint32_t sequence_num;		/* [64..67]   monotonic transaction counter */
	subslot_meta_t app_slot;	/* [68..79]   App A/B subslot metadata */
	subslot_meta_t res_slot;	/* [80..91]   Resource A/B subslot metadata */
	uint8_t  reserved[936];		/* [92..1027] reserved metadata area */
	uint32_t crc32;			/* [1028..1031] IEEE 802.3 CRC32 over [0..1027] */
} misc_info_t;

/* C89/gnu89-safe compile-time ABI assertions */
typedef char mini_assert_subslot_sz[(sizeof(subslot_meta_t) == 12) ? 1 : -1];
typedef char mini_assert_misc_sz[(sizeof(misc_info_t) == 1032) ? 1 : -1];
typedef char mini_assert_misc_crc[(offsetof(misc_info_t, crc32) == 1028) ? 1 : -1];

/* =========================================================================
 * 5. Battery Thresholds (millivolts, 2S Li-ion pack)
 * ========================================================================= */
#define BAT_BOOT_MIN_MV			6500U
#define BAT_OLED_MIN_MV			5600U
#define BAT_RECOVERY_MIN_MV		7200U

/* =========================================================================
 * 6. Cross-Module Hooks (ab_boot.c <-> mini_bios.c <-> board.c)
 * ========================================================================= */
void ab_hw_watchdog_stop(void);

void mini_usb_console_init(void);
int  mini_usb_acm_start(void);
void mini_usb_acm_stop(int drain_ms);
void mini_usb_acm_poll(void);
int  mini_usb_acm_is_active(void);
int  mini_usb_acm_is_configured(void);

void mini_bios_handoff_to_bootlogo(void);

static inline int mini_burned_ddr_id_valid(uint32_t id)
{
	return (id != 0U && id != 0xFFFFFFFFU &&
		((id & 0xFFFFU) == (id >> 16)));
}

#endif /* __X2000_MINI_BIOS_H__ */
