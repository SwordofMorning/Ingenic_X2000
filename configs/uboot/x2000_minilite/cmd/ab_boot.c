/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * A/B Partition Safe Boot Engine (3-Domain: System + App + Resource)
 * Target: A-PCB-MB-TSIN01 (Ingenic X2000H 512 MiB LPDDR3 + 64 GB eMMC MSC0)
 * U-Boot 2013.07 implementation with dynamic GPT lookup, SPL 512 MiB handoff,
 * dual-copy CRC32 misc metadata, and 45s X2000 TCU/WDT hardware watchdog.
 */

#include <common.h>
#include <command.h>
#include <mmc.h>
#include <part.h>
#ifdef CONFIG_EFI_PARTITION
#include <part_efi.h>
#endif
#include <malloc.h>
#include <image.h>
#include <u-boot/zlib.h>
#include <asm/byteorder.h>
#include <asm/io.h>
#include <asm/arch/base.h>
#include <asm/arch/cpm.h>
#include <asm/arch/wdt.h>
#include <linux/stddef.h>

#include "mini_bios.h"

#ifndef ARCH_DMA_MINALIGN
#define ARCH_DMA_MINALIGN	64
#endif

#ifndef CONFIG_CMD_MINI_BIOS
void __attribute__((weak)) mini_bios_handoff_to_bootlogo(void) {}
void __attribute__((weak)) mini_usb_console_init(void) {}
int  __attribute__((weak)) mini_usb_acm_is_active(void) { return 0; }
void __attribute__((weak)) mini_usb_acm_stop(int drain_ms)
{
	(void)drain_ms;
}
#endif

/* X2000 TCU/WDT register offsets relative to TCU_BASE / WDT_BASE (0xb0002000).
 * NOTE: Do NOT include <asm/arch/tcu.h> alongside <asm/arch/wdt.h> because
 * tcu.h defines TCU_TSCR as an absolute address while wdt.h defines it as 0x3c.
 */
#define X2000_TCU_TFCR_OFF	0x28U
#define X2000_TCU_TSSR_OFF	0x2CU
#define X2000_TCU_TSCR_OFF	0x3CU
#define X2000_TCU_WDT_STOP_BIT	(1U << 16)
#define X2000_TCU_WDT_FLAG_BIT	(1U << 24)

#define AB_WDT_TIMEOUT_SEC	45UL

#ifndef CONFIG_RMEM_MB
#define CONFIG_RMEM_MB		64
#endif

#ifndef PARTITION_NUM
#define PARTITION_NUM		16
#endif

struct ab_part_layout {
	uint32_t misc_lba;
	uint32_t kernel_a_lba;
	uint32_t kernel_a_cnt;
	uint32_t kernel_b_lba;
	uint32_t kernel_b_cnt;
	uint32_t rootfs_a_lba;
	uint32_t rootfs_b_lba;
	int      rootfs_a_part;
	int      rootfs_b_part;
	int      from_gpt;
};

static struct ab_part_layout g_parts;
static char g_bootargs[1024];

static uint32_t ab_crc32_ieee(const void *data, size_t len)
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

static block_dev_desc_t *ab_get_mmc_desc(void)
{
	struct mmc *mmc = find_mmc_device(MINI_MMC_DEV);

	if (!mmc) {
		printf("AB Boot: MMC device %d not found\n", MINI_MMC_DEV);
		return NULL;
	}
	if (mmc_init(mmc) != 0) {
		printf("AB Boot: Failed to initialize MMC device %d\n", MINI_MMC_DEV);
		return NULL;
	}
	if (mmc->part_config != MMCPART_NOAVAILABLE &&
	    ((mmc->part_config & PART_ACCESS_MASK) != 0 || mmc->part_num != 0)) {
		if (mmc_switch_part(MINI_MMC_DEV, 0) != 0) {
			printf("AB Boot: Failed to switch MMC %d to user area (part 0)\n",
			       MINI_MMC_DEV);
			return NULL;
		}
		mmc->part_num = 0;
		init_part(&mmc->block_dev);
	}
	return &mmc->block_dev;
}

static int ab_read_sectors(uint32_t lba, uint32_t cnt, void *aligned_buf)
{
	block_dev_desc_t *desc = ab_get_mmc_desc();
	ulong n;

	if (!desc || !desc->block_read)
		return -1;
	n = desc->block_read(desc->dev, (lbaint_t)lba, (lbaint_t)cnt, aligned_buf);
	return (n == (ulong)cnt) ? 0 : -1;
}

static int ab_write_sectors(uint32_t lba, uint32_t cnt, const void *aligned_buf)
{
	block_dev_desc_t *desc = ab_get_mmc_desc();
	ulong n;

	if (!desc || !desc->block_write)
		return -1;
	n = desc->block_write(desc->dev, (lbaint_t)lba, (lbaint_t)cnt, aligned_buf);
	return (n == (ulong)cnt) ? 0 : -1;
}

#ifdef CONFIG_EFI_PARTITION
static void ab_apply_part_match(const char *name, uint32_t start, uint32_t size,
				int part_num, int *found)
{
	if (!strcmp(name, "misc")) {
		g_parts.misc_lba = start;
		(*found)++;
	} else if (!strcmp(name, "kernel_a")) {
		g_parts.kernel_a_lba = start;
		g_parts.kernel_a_cnt = size;
		(*found)++;
	} else if (!strcmp(name, "kernel_b")) {
		g_parts.kernel_b_lba = start;
		g_parts.kernel_b_cnt = size;
		(*found)++;
	} else if (!strcmp(name, "rootfs_a")) {
		g_parts.rootfs_a_lba  = start;
		g_parts.rootfs_a_part = part_num;
		(*found)++;
	} else if (!strcmp(name, "rootfs_b")) {
		g_parts.rootfs_b_lba  = start;
		g_parts.rootfs_b_part = part_num;
		(*found)++;
	}
}

/*
 * Single-pass primary GPT parser (~45 ms faster than 8x get_partition_info_efi,
 * reading LBA 0..33 and verifying header + PTE CRC32 exactly once).
 */
static int ab_resolve_gpt_fast(block_dev_desc_t *desc, int *found_out)
{
	uint8_t *hdr_buf;
	uint8_t *pte_buf = NULL;
	const legacy_mbr *mbr;
	gpt_header *gpt_h;
	uint32_t hdr_sz, orig_hcrc, calc_crc, num_ents, ent_sz, pte_bytes, pte_blks;
	uint64_t pte_lba;
	int i, pmbr_ok = 0, found = 0;

	if (!desc || !desc->block_read || desc->blksz != 512U)
		return -1;

	hdr_buf = memalign(ARCH_DMA_MINALIGN, 1024U);
	if (!hdr_buf)
		return -1;

	if (desc->block_read(desc->dev, 0, 2, hdr_buf) != 2) {
		free(hdr_buf);
		return -1;
	}

	mbr = (const legacy_mbr *)hdr_buf;
	if (le16_to_cpu(mbr->signature) != MSDOS_MBR_SIGNATURE) {
		free(hdr_buf);
		return -1;
	}
	for (i = 0; i < 4; i++) {
		if (mbr->partition_record[i].sys_ind == EFI_PMBR_OSTYPE_EFI_GPT) {
			pmbr_ok = 1;
			break;
		}
	}
	if (!pmbr_ok) {
		free(hdr_buf);
		return -1;
	}

	gpt_h = (gpt_header *)(hdr_buf + 512U);
	hdr_sz = le32_to_cpu(gpt_h->header_size);
	if (le64_to_cpu(gpt_h->signature) != GPT_HEADER_SIGNATURE ||
	    hdr_sz < sizeof(gpt_header) || hdr_sz > 512U) {
		free(hdr_buf);
		return -1;
	}

	orig_hcrc = le32_to_cpu(gpt_h->header_crc32);
	gpt_h->header_crc32 = 0;
	calc_crc = crc32(0, (const unsigned char *)gpt_h, hdr_sz);
	gpt_h->header_crc32 = cpu_to_le32(orig_hcrc);
	if (calc_crc != orig_hcrc) {
		free(hdr_buf);
		return -1;
	}

	num_ents = le32_to_cpu(gpt_h->num_partition_entries);
	ent_sz   = le32_to_cpu(gpt_h->sizeof_partition_entry);
	pte_lba  = le64_to_cpu(gpt_h->partition_entry_lba);
	if (num_ents == 0U || num_ents > 256U ||
	    ent_sz < sizeof(gpt_entry) || ent_sz > 512U ||
	    pte_lba < 2ULL || pte_lba > 0xFFFFFFFFULL) {
		free(hdr_buf);
		return -1;
	}

	pte_bytes = num_ents * ent_sz;
	pte_blks  = (pte_bytes + 511U) / 512U;
	pte_buf   = memalign(ARCH_DMA_MINALIGN, pte_blks * 512U);
	if (!pte_buf) {
		free(hdr_buf);
		return -1;
	}

	if (desc->block_read(desc->dev, (lbaint_t)pte_lba,
			     (lbaint_t)pte_blks, pte_buf) != pte_blks) {
		free(pte_buf);
		free(hdr_buf);
		return -1;
	}

	calc_crc = crc32(0, pte_buf, pte_bytes);
	if (calc_crc != le32_to_cpu(gpt_h->partition_entry_array_crc32)) {
		free(pte_buf);
		free(hdr_buf);
		return -1;
	}

	for (i = 0; i < (int)num_ents && i < 16; i++) {
		const gpt_entry *pte = (const gpt_entry *)(pte_buf + (uint32_t)i * ent_sz);
		char name[PARTNAME_SZ + 1];
		uint64_t start_lba, end_lba;
		unsigned int k, guid_nz = 0;

		for (k = 0; k < sizeof(pte->partition_type_guid.b); k++)
			guid_nz |= pte->partition_type_guid.b[k];
		if (!guid_nz)
			break;

		for (k = 0; k < PARTNAME_SZ; k++)
			name[k] = (char)(le16_to_cpu(pte->partition_name[k]) & 0xFFU);
		name[PARTNAME_SZ] = '\0';

		start_lba = le64_to_cpu(pte->starting_lba);
		end_lba   = le64_to_cpu(pte->ending_lba);
		if (end_lba < start_lba)
			continue;

		ab_apply_part_match(name, (uint32_t)start_lba,
				    (uint32_t)(end_lba + 1ULL - start_lba),
				    i + 1, &found);
		if (found >= 5)
			break;
	}

	free(pte_buf);
	free(hdr_buf);
	*found_out = found;
	return 0;
}
#endif

static void ab_resolve_partitions(void)
{
	block_dev_desc_t *desc;
	int found = 0;

	/* Authoritative 8 MiB-aligned 64 GB eMMC fallback LBAs */
	g_parts.misc_lba      = LBA_MISC;
	g_parts.kernel_a_lba  = LBA_KERNEL_A;
	g_parts.kernel_a_cnt  = CNT_KERNEL;
	g_parts.kernel_b_lba  = LBA_KERNEL_B;
	g_parts.kernel_b_cnt  = CNT_KERNEL;
	g_parts.rootfs_a_lba  = LBA_ROOTFS_A;
	g_parts.rootfs_b_lba  = LBA_ROOTFS_B;
	g_parts.rootfs_a_part = 7;
	g_parts.rootfs_b_part = 8;
	g_parts.from_gpt      = 0;

	desc = ab_get_mmc_desc();
	if (!desc)
		return;

#ifdef CONFIG_EFI_PARTITION
	if (ab_resolve_gpt_fast(desc, &found) != 0) {
		disk_partition_t info;
		int part;

		for (part = 1; part <= 15; part++) {
			memset(&info, 0, sizeof(info));
			if (get_partition_info_efi(desc, part, &info) != 0)
				break;
			ab_apply_part_match((const char *)info.name,
					    (uint32_t)info.start,
					    (uint32_t)info.size,
					    part, &found);
			if (found >= 5)
				break;
		}
	}
#endif

	if (found > 0) {
		g_parts.from_gpt = 1;
		debug("AB Boot: GPT resolved (%d/5): misc=0x%x ka=0x%x kb=0x%x ra=0x%x rb=0x%x\n",
		      found, g_parts.misc_lba, g_parts.kernel_a_lba,
		      g_parts.kernel_b_lba, g_parts.rootfs_a_lba, g_parts.rootfs_b_lba);
	} else {
		printf("AB Boot: WARN - GPT unavailable, using 8MiB-aligned fallback LBAs\n");
	}
}

static int misc_validate(const misc_info_t *m)
{
	uint32_t calc_crc;

	if (memcmp(m->magic, MISC_MAGIC_STR, 12) != 0)
		return 0;
	if (m->struct_version != MISC_STRUCT_VERSION)
		return 0;
	if (m->active_a > 1U || m->active_b > 1U ||
	    (m->active_a ^ m->active_b) != 1U)
		return 0;
	calc_crc = ab_crc32_ieee(m, offsetof(misc_info_t, crc32));
	return (m->crc32 == calc_crc) ? 1 : 0;
}

static int misc_write_copy(uint32_t lba, const misc_info_t *m)
{
	void *io_buf = memalign(ARCH_DMA_MINALIGN, MISC_IO_SECTORS * 512U);
	int ret;

	if (!io_buf)
		return -1;
	memset(io_buf, 0, MISC_IO_SECTORS * 512U);
	memcpy(io_buf, m, sizeof(misc_info_t));
	ret = ab_write_sectors(lba, MISC_IO_SECTORS, io_buf);
	free(io_buf);
	return ret;
}

static int misc_read_copy(uint32_t lba, misc_info_t *m)
{
	void *io_buf = memalign(ARCH_DMA_MINALIGN, MISC_IO_SECTORS * 512U);
	int ret;

	if (!io_buf)
		return -1;
	ret = ab_read_sectors(lba, MISC_IO_SECTORS, io_buf);
	if (ret == 0)
		memcpy(m, io_buf, sizeof(misc_info_t));
	free(io_buf);
	return ret;
}

static void misc_set_safe_defaults(misc_info_t *m)
{
	memset(m, 0, sizeof(misc_info_t));
	strcpy(m->magic, MISC_MAGIC_STR);
	strcpy(m->slot_suffix, "_a");
	m->bootable_a = 1;
	m->successful_a = 1;
	m->active_a = 1;
	m->retry_count_a = AB_MAX_TRIES;
	m->boot_attempts_a = 0;

	/* Slot B defaults to bootable=0 until provisioned */
	m->bootable_b = 0;
	m->successful_b = 0;
	m->active_b = 0;
	m->retry_count_b = 0;
	m->boot_attempts_b = 0;

	m->last_boot_slot = 'a';
	m->ota_in_progress = 0;
	m->struct_version = MISC_STRUCT_VERSION;
	m->sequence_num = 0;

	m->app_slot.bootable_a = 1;
	m->app_slot.successful_a = 1;
	m->app_slot.active_a = 1;
	m->app_slot.last_slot = 'a';

	m->res_slot.bootable_a = 1;
	m->res_slot.successful_a = 1;
	m->res_slot.active_a = 1;
	m->res_slot.last_slot = 'a';
}

static int misc_commit(misc_info_t *m)
{
	uint32_t pri_lba = g_parts.misc_lba;
	uint32_t bak_lba = g_parts.misc_lba + MISC_BACKUP_OFFSET_SECTORS;
	int bak_err, pri_err;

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
	m->crc32 = ab_crc32_ieee(m, offsetof(misc_info_t, crc32));

	/* Write backup copy first, then primary; succeed if at least one succeeds */
	bak_err = misc_write_copy(bak_lba, m);
	if (bak_err != 0)
		printf("AB Boot: WARN - Failed to write backup misc copy\n");

	pri_err = misc_write_copy(pri_lba, m);
	if (pri_err != 0)
		printf("AB Boot: WARN - Failed to write primary misc copy\n");

	return (bak_err == 0 || pri_err == 0) ? 0 : -1;
}

static int misc_load(misc_info_t *out)
{
	uint32_t pri_lba = g_parts.misc_lba;
	uint32_t bak_lba = g_parts.misc_lba + MISC_BACKUP_OFFSET_SECTORS;
	misc_info_t pri, bak;
	int pri_ok = 0, bak_ok = 0;

	if (misc_read_copy(pri_lba, &pri) == 0)
		pri_ok = misc_validate(&pri);
	if (misc_read_copy(bak_lba, &bak) == 0)
		bak_ok = misc_validate(&bak);

	if (pri_ok && bak_ok) {
		if ((int32_t)(pri.sequence_num - bak.sequence_num) >= 0) {
			memcpy(out, &pri, sizeof(misc_info_t));
			if (memcmp(&pri, &bak, sizeof(misc_info_t)) != 0)
				(void)misc_write_copy(bak_lba, &pri);
		} else {
			printf("AB Boot: Backup misc has newer seq (%u > %u), recovering primary\n",
			       bak.sequence_num, pri.sequence_num);
			memcpy(out, &bak, sizeof(misc_info_t));
			(void)misc_write_copy(pri_lba, &bak);
		}
		return 0;
	} else if (pri_ok) {
		printf("AB Boot: Backup misc invalid, repairing from primary\n");
		memcpy(out, &pri, sizeof(misc_info_t));
		(void)misc_write_copy(bak_lba, &pri);
		return 0;
	} else if (bak_ok) {
		printf("AB Boot: Primary misc invalid, recovering from backup\n");
		memcpy(out, &bak, sizeof(misc_info_t));
		(void)misc_write_copy(pri_lba, &bak);
		return 0;
	}

	printf("AB Boot: Both misc copies uninitialized or invalid\n");
	return -1;
}

static char pick_slot(misc_info_t *m)
{
	if (m->active_a && m->bootable_a)
		return 'a';
	if (m->active_b && m->bootable_b)
		return 'b';
	if (m->bootable_a) {
		m->active_a = 1;
		m->active_b = 0;
		return 'a';
	}
	if (m->bootable_b) {
		m->active_a = 0;
		m->active_b = 1;
		return 'b';
	}
	/* Last-resort recovery when both slots marked unbootable */
	printf("AB Boot: WARN - both slots marked unbootable, entering last-resort selection\n");
	if (m->successful_b && !m->successful_a) {
		m->active_a = 0;
		m->active_b = 1;
		return 'b';
	}
	m->active_a = 1;
	m->active_b = 0;
	return 'a';
}

static int other_bootable(const misc_info_t *m, char current_slot)
{
	return (current_slot == 'a') ? (m->bootable_b != 0) : (m->bootable_a != 0);
}

static void mark_unbootable_and_switch(misc_info_t *m, char failed_slot)
{
	if (failed_slot == 'a') {
		m->bootable_a = 0;
		m->successful_a = 0;
		m->active_a = 0;
		m->boot_attempts_a = 0;
		m->active_b = 1;
		m->successful_b = 0;
		m->retry_count_b = AB_MAX_TRIES;
		m->boot_attempts_b = 0;
		memset(m->slot_suffix, 0, sizeof(m->slot_suffix));
		strcpy(m->slot_suffix, "_b");
		printf("AB Boot: Marked Slot A unbootable, switched active slot to B (unconfirmed, %u tries)\n",
		       AB_MAX_TRIES);
	} else {
		m->bootable_b = 0;
		m->successful_b = 0;
		m->active_b = 0;
		m->boot_attempts_b = 0;
		m->active_a = 1;
		m->successful_a = 0;
		m->retry_count_a = AB_MAX_TRIES;
		m->boot_attempts_a = 0;
		memset(m->slot_suffix, 0, sizeof(m->slot_suffix));
		strcpy(m->slot_suffix, "_a");
		printf("AB Boot: Marked Slot B unbootable, switched active slot to A (unconfirmed, %u tries)\n",
		       AB_MAX_TRIES);
	}
}

static int precheck_kernel(char slot, ulong *load_addr_out, uint32_t *size_out)
{
	uint32_t kernel_lba = (slot == 'a') ? g_parts.kernel_a_lba : g_parts.kernel_b_lba;
	uint32_t kernel_cnt = (slot == 'a') ? g_parts.kernel_a_cnt : g_parts.kernel_b_cnt;
	image_header_t *hdr = (image_header_t *)KERNEL_STAGE_ADDR;
	ulong target_addr = KERNEL_STAGE_ADDR;
	ulong ih_load;
	uint32_t total_size, blk_cnt;
	uint8_t img_type, ih_comp;

	if (ab_read_sectors(kernel_lba, 1U, (void *)KERNEL_STAGE_ADDR) != 0) {
		printf("AB Boot: Failed to read kernel_%c header @ LBA 0x%x\n", slot, kernel_lba);
		return -1;
	}
	if (!image_check_magic(hdr)) {
		printf("AB Boot: Invalid uImage/xImage magic on kernel_%c\n", slot);
		return -1;
	}
	if (!image_check_hcrc(hdr)) {
		printf("AB Boot: Invalid uImage/xImage header CRC on kernel_%c\n", slot);
		return -1;
	}

	img_type = image_get_type(hdr);
	if (img_type != IH_TYPE_KERNEL && img_type != IH_TYPE_KERNEL_NOLOAD) {
		printf("AB Boot: Unexpected image type %u on kernel_%c\n", img_type, slot);
		return -1;
	}

	total_size = image_get_image_size(hdr);
	if (total_size <= sizeof(image_header_t) || total_size > KERNEL_MAX_BYTES) {
		printf("AB Boot: Invalid kernel_%c image size %u\n", slot, total_size);
		return -1;
	}

	blk_cnt = (total_size + 511U) / 512U;
	if (kernel_cnt > 0U && blk_cnt > kernel_cnt) {
		printf("AB Boot: kernel_%c size (%u blks) exceeds partition (%u blks)\n",
		       slot, blk_cnt, kernel_cnt);
		return -1;
	}

	/*
	 * Zero-copy XIP placement for IH_COMP_NONE xImage (e.g. ih_load = 0x80f00000
	 * -> target_addr = KERNEL_LOAD_ADDR = 0x80EFFFC0, 64B L2-cacheline aligned):
	 * payload lands directly at ih_load so cmd_bootm skips 5.15 MiB memmove_wd.
	 */
	ih_load = image_get_load(hdr);
	ih_comp = image_get_comp(hdr);
	if (img_type == IH_TYPE_KERNEL && ih_comp == IH_COMP_NONE &&
	    ih_load >= 0x80200040UL && (ih_load + total_size) <= 0x83F00000UL &&
	    (((ih_load - sizeof(image_header_t)) & (ARCH_DMA_MINALIGN - 1UL)) == 0UL)) {
		target_addr = ih_load - sizeof(image_header_t);
	}

	if (ab_read_sectors(kernel_lba, blk_cnt, (void *)target_addr) != 0) {
		printf("AB Boot: Failed to read full kernel_%c (%u blocks)\n", slot, blk_cnt);
		return -1;
	}
	hdr = (image_header_t *)target_addr;
	if (!image_check_dcrc(hdr)) {
		printf("AB Boot: kernel_%c data CRC mismatch\n", slot);
		return -1;
	}

	if (load_addr_out)
		*load_addr_out = target_addr;
	if (size_out)
		*size_out = total_size;

	debug("AB Boot: kernel_%c verified @ 0x%08lx (%u bytes, type=%s, CRC OK)\n",
	      slot, target_addr, total_size,
	      (img_type == IH_TYPE_KERNEL_NOLOAD) ? "xImage" : "uImage");
	return 0;
}

static int check_single_ext4_sb(uint32_t part_lba, const char *part_name)
{
	void *sb_buf = memalign(ARCH_DMA_MINALIGN, 1024U);
	uint16_t magic = 0;

	if (!sb_buf)
		return -1;
	/* ext4 superblock is at byte offset 1024 (LBA + 2), magic at +0x38 */
	if (ab_read_sectors(part_lba + 2U, 2U, sb_buf) == 0)
		memcpy(&magic, (const uint8_t *)sb_buf + EXT4_SB_MAGIC_OFFSET, sizeof(magic));
	free(sb_buf);

	if (magic != EXT4_SUPER_MAGIC_VAL) {
		printf("AB Boot: %s ext4 superblock magic invalid (0x%04x @ LBA 0x%x)\n",
		       part_name, magic, part_lba);
		return -1;
	}
	return 0;
}

static int precheck_rootfs_partition(char slot)
{
	uint32_t rootfs_lba = (slot == 'a') ? g_parts.rootfs_a_lba : g_parts.rootfs_b_lba;

	if (check_single_ext4_sb(rootfs_lba, (slot == 'a') ? "rootfs_a" : "rootfs_b") != 0)
		return -1;

	debug("AB Boot: System slot %c rootfs superblock OK\n", slot);
	return 0;
}

static void ab_get_mem_args(char *buf, size_t buf_sz)
{
	const struct x2000_spl_handoff *ho =
		(const struct x2000_spl_handoff *)CONFIG_SPL_HANDOFF_ADDR;
	unsigned int rmem_mb = (unsigned int)CONFIG_RMEM_MB;
	unsigned int low_mb;

	if (ho->magic == X2000_SPL_HANDOFF_MAGIC &&
	    ho->mem_args[0] != '\0' &&
	    strnlen(ho->mem_args, sizeof(ho->mem_args)) < sizeof(ho->mem_args) &&
	    strstr(ho->mem_args, "mem=") != NULL) {
		strncpy(buf, ho->mem_args, buf_sz - 1U);
		buf[buf_sz - 1U] = '\0';
		return;
	}

	if (rmem_mb >= 256U)
		rmem_mb = 64U;
	low_mb = 256U - rmem_mb;
	if (rmem_mb > 0U) {
		snprintf(buf, buf_sz,
			 "mem=%uM@0x0 rmem=%uM@0x%x mem=256M@0x30000000",
			 low_mb, rmem_mb, low_mb * 1024U * 1024U);
	} else {
		snprintf(buf, buf_sz, "mem=256M@0x0 mem=256M@0x30000000");
	}
}

static int ab_set_bootargs(char slot)
{
	int part_idx = (slot == 'a') ? g_parts.rootfs_a_part : g_parts.rootfs_b_part;
	const char *extra_args = getenv("extra_bootargs");
	char root_dev[32];
	char mem_args[192];
	int n;

	if (part_idx <= 0)
		part_idx = (slot == 'a') ? 7 : 8;
	snprintf(root_dev, sizeof(root_dev), "/dev/mmcblk0p%d", part_idx);

	ab_get_mem_args(mem_args, sizeof(mem_args));

	while (extra_args && (*extra_args == ' ' || *extra_args == '\t'))
		extra_args++;

	if (extra_args && *extra_args) {
		n = snprintf(g_bootargs, sizeof(g_bootargs),
			     "console=ttyS3,115200n8 loglevel=4 %s root=%s rootfstype=ext4 rw "
			     "rootwait panic=3 slot_suffix=_%c %s",
			     mem_args, root_dev, slot, extra_args);
	} else {
		n = snprintf(g_bootargs, sizeof(g_bootargs),
			     "console=ttyS3,115200n8 loglevel=4 %s root=%s rootfstype=ext4 rw "
			     "rootwait panic=3 slot_suffix=_%c",
			     mem_args, root_dev, slot);
	}
	if (n <= 0 || n >= (int)sizeof(g_bootargs)) {
		printf("AB Boot: ERROR - bootargs buffer overflow (%d)\n", n);
		return -1;
	}

	setenv("active_slot", (slot == 'a') ? "a" : "b");
	setenv("slot_suffix", (slot == 'a') ? "_a" : "_b");
	setenv("root_dev", root_dev);
	debug("AB Boot: bootargs = %s\n", g_bootargs);
	return setenv("bootargs", g_bootargs);
}

static void ab_hw_watchdog_start(unsigned long timeout_sec)
{
	unsigned long rtc_clk_hz;
	unsigned long tdr_full, tdr_half;
	uint32_t clkgr0;

	/* Ungate TCU & RTC clocks in CPM_CLKGR0 */
	clkgr0 = cpm_inl(CPM_CLKGR0);
	clkgr0 &= ~(CPM_CLKGR_TCU | CPM_CLKGR_RTC);
	cpm_outl(clkgr0, CPM_CLKGR0);

	/*
	 * Per X2000 PM §20.4.2.4 (p.654), WDT registers cannot be written while
	 * TCU_TSSR.WDTS (BIT(16)) is set: clear WDTS in TCU_TSCR FIRST!
	 */
	writel(X2000_TCU_WDT_STOP_BIT, TCU_BASE + X2000_TCU_TSCR_OFF);
	writel(X2000_TCU_WDT_FLAG_BIT, TCU_BASE + X2000_TCU_TFCR_OFF);

	/* Stop counter before reprogramming TDR/TCNT/TCSR */
	writel(0U, WDT_BASE + WDT_TCER);

	/* Determine RTCCLK source frequency (32768 Hz XTAL vs EXTAL/512 = 46875 Hz) */
	if (cpm_inl(CPM_OPCR) & OPCR_ERCS)
		rtc_clk_hz = RTC_FREQ;
	else
		rtc_clk_hz = CONFIG_SYS_EXTAL / 512UL;

	/* Prescaler /1024 -> 32 ticks/s @ 32768 Hz (45s = 1440 <= 0xFFFF, max ~2047s) */
	tdr_full = (rtc_clk_hz * timeout_sec) / 1024UL;
	if (tdr_full < 1UL)
		tdr_full = 1UL;
	if (tdr_full > 0xFFFFUL)
		tdr_full = 0xFFFFUL;
	tdr_half = (tdr_full * 2UL) / 3UL;

	writel(((uint32_t)tdr_half << 16) | (uint32_t)tdr_full, WDT_BASE + WDT_TDR);
	writel(0U, WDT_BASE + WDT_TCNT);
	writel(TCSR_PRESCALE_1024 | TCSR_RTC_EN | TCSR_CLRZ, WDT_BASE + WDT_TCSR);
	writel(TCER_TCEN, WDT_BASE + WDT_TCER);

	debug("AB Boot: X2000 WDT started (%lu s, clk=%lu Hz / 1024, tdr=%lu)\n",
	      timeout_sec, rtc_clk_hz, tdr_full);
}

void ab_hw_watchdog_stop(void)
{
	uint32_t clkgr0 = cpm_inl(CPM_CLKGR0);

	clkgr0 &= ~(CPM_CLKGR_TCU | CPM_CLKGR_RTC);
	cpm_outl(clkgr0, CPM_CLKGR0);

	writel(X2000_TCU_WDT_STOP_BIT, TCU_BASE + X2000_TCU_TSCR_OFF);
	writel(0U, WDT_BASE + WDT_TCER);
	writel(0U, WDT_BASE + WDT_TCNT);
	writel(X2000_TCU_WDT_FLAG_BIT, TCU_BASE + X2000_TCU_TFCR_OFF);
	writel(X2000_TCU_WDT_STOP_BIT, TCU_BASE + X2000_TCU_TSSR_OFF);
}

static int do_ab_boot(cmd_tbl_t *cmdtp, int flag, int argc, char *const argv[])
{
	misc_info_t m;
	int tries;

	(void)cmdtp;
	(void)flag;
	(void)argc;
	(void)argv;

	/* Honor explicit request from mini_boot_guard / bios to drop to U-Boot shell */
	if (getenv("bios_stop_boot")) {
		setenv("bios_stop_boot", NULL);
		if (!mini_usb_acm_is_active())
			mini_usb_console_init();
		printf("AB Boot: Stopped by Mini-BIOS (entering U-Boot shell)\n");
		return 0;
	}

	ab_resolve_partitions();

	if (misc_load(&m) != 0) {
		printf("AB Boot: Initializing safe default misc state (Slot A active)\n");
		misc_set_safe_defaults(&m);
		(void)misc_commit(&m);
	}

	debug("AB Boot: seq=%u, A(act=%u,boot=%u,succ=%u,try=%u), B(act=%u,boot=%u,succ=%u,try=%u)\n",
	      m.sequence_num,
	      m.active_a, m.bootable_a, m.successful_a, m.boot_attempts_a,
	      m.active_b, m.bootable_b, m.successful_b, m.boot_attempts_b);

	for (tries = 0; tries < 2; tries++) {
		char s = pick_slot(&m);
		uint8_t successful = (s == 'a') ? m.successful_a : m.successful_b;
		uint8_t attempts   = (s == 'a') ? m.boot_attempts_a : m.boot_attempts_b;
		ulong kaddr = KERNEL_LOAD_ADDR;
		uint32_t kbytes = 0;

		/* Only count boot_attempts while slot is unconfirmed (successful == 0) */
		if (!successful) {
			if (attempts >= AB_MAX_TRIES) {
				printf("AB Boot: Unconfirmed System slot %c exceeded max tries (%u >= %u)\n",
				       s, attempts, AB_MAX_TRIES);
				if (other_bootable(&m, s)) {
					mark_unbootable_and_switch(&m, s);
					(void)misc_commit(&m);
					continue;
				}
				printf("AB Boot: No bootable fallback System slot, keeping slot %c without wrap-around\n", s);
			} else {
				if (s == 'a')
					m.boot_attempts_a++;
				else
					m.boot_attempts_b++;
				m.last_boot_slot = (uint8_t)s;
				(void)misc_commit(&m);
			}
		}

		if (precheck_kernel(s, &kaddr, &kbytes) != 0 ||
		    precheck_rootfs_partition(s) != 0) {
			printf("AB Boot: System precheck failed on slot %c\n", s);
			if (other_bootable(&m, s)) {
				mark_unbootable_and_switch(&m, s);
				(void)misc_commit(&m);
				continue;
			}
			printf("AB Boot: No fallback available, attempting boot on slot %c anyway\n", s);
		}

		if (ab_set_bootargs(s) == 0) {
			char boot_cmd[32];

			printf("AB: slot=%c seq=%u (%uB @0x%08lx, WDT=%lus)\n",
			       s, m.sequence_num, kbytes, kaddr, AB_WDT_TIMEOUT_SEC);
			mini_bios_handoff_to_bootlogo();
			mini_usb_acm_stop(50);
			/* precheck_kernel already verified image_check_dcrc; skip 2nd CRC pass */
			setenv("verify", "no");
			snprintf(boot_cmd, sizeof(boot_cmd), "bootm 0x%08lx", kaddr);
			ab_hw_watchdog_start(AB_WDT_TIMEOUT_SEC);
			run_command(boot_cmd, 0);
			ab_hw_watchdog_stop();
			setenv("verify", NULL);
			/* If bootm unexpectedly returns, switch to fallback if possible */
			if (other_bootable(&m, s)) {
				mark_unbootable_and_switch(&m, s);
				(void)misc_commit(&m);
				continue;
			}
			break;
		}
	}

	ab_hw_watchdog_stop();
	if (!mini_usb_acm_is_active())
		mini_usb_console_init();
	printf("AB Boot: Both slots unbootable! Launching Mini-BIOS Recovery Console...\n");
	run_command("bios tab recv", 0);
	return CMD_RET_FAILURE;
}

U_BOOT_CMD(
	ab_boot, 1, 0, do_ab_boot,
	"Boot from A/B slot based on dual-copy CRC misc partition with 45s X2000 WDT",
	""
);
