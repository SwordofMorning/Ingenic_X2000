/*
 * Copyright 2008, Freescale Semiconductor, Inc
 * Andy Fleming
 *
 * Based vaguely on the Linux code
 *
 * SPDX-License-Identifier:	GPL-2.0+
 */
#include <errno.h>
#include <config.h>
#include <common.h>
#include <malloc.h>
#include <part.h>
#include "mmc_private.h"

#ifndef ARCH_DMA_MINALIGN
#define ARCH_DMA_MINALIGN	64
#endif

/*
 * X2000 Trap 4 guard: burner_x2000 writes burned_ddr_id at byte 0x4480..0x4483
 * on raw eMMC (LBA 34 + 0x80), where valid IDs satisfy low16 == high16 and
 * are neither 0x00000000 nor 0xFFFFFFFF (ddr_innophy.c:L550-554).
 */
#define X2000_DDR_ID_LBA	34
#define X2000_DDR_ID_OFF	0x80
#define X2000_SECTOR_SIZE	512
#define X2000_BOUNCE_BLOCKS	64

static inline int x2000_ddr_id_valid(u32 id)
{
	return (id != 0x00000000U) &&
	       (id != 0xFFFFFFFFU) &&
	       ((id & 0xFFFFU) == (id >> 16));
}

static inline int x2000_is_emmc_user_area(int dev_num, const struct mmc *mmc)
{
	if (dev_num != 0 || !mmc)
		return 0;
	if (mmc->part_config != MMCPART_NOAVAILABLE)
		return ((mmc->part_config & PART_ACCESS_MASK) == 0);
	return (mmc->part_num == 0);
}

static ulong mmc_erase_t(struct mmc *mmc, ulong start, lbaint_t blkcnt)
{
	struct mmc_cmd cmd;
	ulong end;
	int err, start_cmd, end_cmd;

	if (mmc->high_capacity) {
		end = start + blkcnt - 1;
	} else {
		end = (start + blkcnt - 1) * mmc->write_bl_len;
		start *= mmc->write_bl_len;
	}

	if (IS_SD(mmc)) {
		start_cmd = SD_CMD_ERASE_WR_BLK_START;
		end_cmd = SD_CMD_ERASE_WR_BLK_END;
	} else {
		start_cmd = MMC_CMD_ERASE_GROUP_START;
		end_cmd = MMC_CMD_ERASE_GROUP_END;
	}

	cmd.cmdidx = start_cmd;
	cmd.cmdarg = start;
	cmd.resp_type = MMC_RSP_R1;

	err = mmc_send_cmd(mmc, &cmd, NULL);
	if (err)
		goto err_out;

	cmd.cmdidx = end_cmd;
	cmd.cmdarg = end;

	err = mmc_send_cmd(mmc, &cmd, NULL);
	if (err)
		goto err_out;

	cmd.cmdidx = MMC_CMD_ERASE;
	cmd.cmdarg = 0x00000000;	/* Normal Erase (avoid SECURE_ERASE 40.5s timeout) */
	cmd.resp_type = MMC_RSP_R1b;

	err = mmc_send_cmd(mmc, &cmd, NULL);
	if (err)
		goto err_out;

	return 0;

err_out:
	puts("mmc erase failed\n");
	return err;
}

unsigned long mmc_berase(int dev_num, lbaint_t start, lbaint_t blkcnt)
{
	int err = 0;
	struct mmc *mmc = find_mmc_device(dev_num);
	lbaint_t blk = 0, blk_end = 0, blk_r = 0;
	lbaint_t max_lba;
	int timeout = 30000;

	if (!mmc || blkcnt == 0)
		return 0;

	max_lba = mmc->block_dev.lba ? mmc->block_dev.lba :
		  (lbaint_t)(mmc->capacity / MMC_MAX_BLOCK_LEN);
	if (start >= max_lba)
		return 0;
	if (blkcnt > max_lba - start)
		blkcnt = max_lba - start;

	blk = start;
	blk_end = start + blkcnt;
	if (mmc->erase_grp_size > 1 &&
	    ((start % mmc->erase_grp_size) || (blkcnt % mmc->erase_grp_size))) {
		lbaint_t rem = blk_end % mmc->erase_grp_size;

		blk = start - (start % mmc->erase_grp_size);
		if (rem != 0) {
			lbaint_t pad = mmc->erase_grp_size - rem;
			blk_end = (pad > max_lba - blk_end) ? max_lba : (blk_end + pad);
		}
		printf("\n\nCaution! Your devices Erase group is 0x%x\n"
		       "The erase range would be change to "
		       "0x" LBAF "~0x" LBAF "\n\n",
		       mmc->erase_grp_size, blk, blk_end - 1);
	}

	if (blk_end <= blk)
		return 0;
	blk_r = blk_end - blk;

	/*
	 * Trap 4 guard ([P1-07]): never allow raw erase on eMMC dev 0 User Data Area
	 * to wipe LBA 34 (burned_ddr_id @ 0x4480..0x4483 + MBR/GPT/SPL).
	 * Callers updating SPL/U-Boot must use 'mmc write', which preserves 0x4480.
	 */
	if (x2000_is_emmc_user_area(dev_num, mmc) &&
	    blk <= X2000_DDR_ID_LBA &&
	    (X2000_DDR_ID_LBA - blk) < blk_r) {
		printf("MMC: [Trap 4] refusing erase 0x" LBAF "~0x" LBAF
		       " overlapping LBA 34 (burned_ddr_id @ 0x4480); use 'mmc write'\n",
		       blk, blk_end - 1);
		return 0;
	}

	err = mmc_erase_t(mmc, blk, blk_r);
	if (err) {
		printf("Err: erase mmc error\n");
		return 0;
	}

	/* Waiting for the ready status */
	if (mmc_send_status(mmc, timeout))
		return 0;

	return blk_r;
}

static ulong mmc_write_blocks(struct mmc *mmc, lbaint_t start,
		lbaint_t blkcnt, const void *src)
{
	struct mmc_cmd cmd;
	struct mmc_data data;
	int timeout = 1000;

	if (blkcnt == 0)
		return 0;

	/* Overflow-safe bounds check (prevents 32-bit start + blkcnt wraparound) */
	if (start > mmc->block_dev.lba || blkcnt > (mmc->block_dev.lba - start)) {
		printf("MMC: block range [0x" LBAF ", +0x" LBAF ") exceeds max(0x" LBAF ")\n",
		       start, blkcnt, mmc->block_dev.lba);
		return 0;
	}

	if (blkcnt == 1)
		cmd.cmdidx = MMC_CMD_WRITE_SINGLE_BLOCK;
	else
		cmd.cmdidx = MMC_CMD_WRITE_MULTIPLE_BLOCK;

	if (mmc->high_capacity)
		cmd.cmdarg = start;
	else
		cmd.cmdarg = start * mmc->write_bl_len;

	cmd.resp_type = MMC_RSP_R1;

	data.src = src;
	data.blocks = blkcnt;
	data.blocksize = mmc->write_bl_len;
	data.flags = MMC_DATA_WRITE;

	if (mmc_send_cmd(mmc, &cmd, &data)) {
		printf("mmc write failed\n");
		blkcnt = 0;
	}

	/* SPI multiblock writes terminate using a special
	 * token, not a STOP_TRANSMISSION request.
	 */
	if (!mmc_host_is_spi(mmc) && blkcnt > 1) {
		cmd.cmdidx = MMC_CMD_STOP_TRANSMISSION;
		cmd.cmdarg = 0;
		cmd.resp_type = MMC_RSP_R1b;
		if (mmc_send_cmd(mmc, &cmd, NULL)) {
			printf("mmc fail to send stop cmd\n");
			return 0;
		}
	}

	/* Waiting for the ready status */
	if (mmc_send_status(mmc, timeout))
		return 0;

	return blkcnt;
}

static ulong mmc_bwrite_raw(struct mmc *mmc, lbaint_t start,
		lbaint_t blkcnt, const void *src)
{
	lbaint_t cur, blocks_todo = blkcnt;
	const u8 *buf = (const u8 *)src;

	if (blkcnt == 0)
		return 0;

	/*
	 * Bounce unaligned source buffers through an ARCH_DMA_MINALIGN buffer:
	 * sdhci_transfer_pio() dereferences *(u32 *)offs (MIPS32 AdEL fault on
	 * unaligned addresses) and SDMA requires cacheline-aligned buffers.
	 */
	if (((ulong)buf & (ARCH_DMA_MINALIGN - 1UL)) != 0UL) {
		ALLOC_CACHE_ALIGN_BUFFER(u8, stack_sec, MMC_MAX_BLOCK_LEN);
		lbaint_t bounce_max = (blkcnt > X2000_BOUNCE_BLOCKS) ?
				      X2000_BOUNCE_BLOCKS : blkcnt;
		u8 *bounce;

		if (bounce_max > mmc->b_max)
			bounce_max = mmc->b_max;
		if (bounce_max == 0)
			bounce_max = 1;

		bounce = (u8 *)memalign(ARCH_DMA_MINALIGN,
					(size_t)bounce_max * mmc->write_bl_len);
		if (!bounce) {
			bounce = stack_sec;
			bounce_max = 1;
		}

		do {
			size_t bytes;

			cur = (blocks_todo > bounce_max) ? bounce_max : blocks_todo;
			bytes = (size_t)cur * mmc->write_bl_len;
			memcpy(bounce, buf, bytes);
			if (mmc_write_blocks(mmc, start, cur, bounce) != cur) {
				if (bounce != stack_sec)
					free(bounce);
				return 0;
			}
			blocks_todo -= cur;
			start += cur;
			buf += bytes;
		} while (blocks_todo > 0);

		if (bounce != stack_sec)
			free(bounce);
		return blkcnt;
	}

	do {
		cur = (blocks_todo > mmc->b_max) ? mmc->b_max : blocks_todo;
		if (mmc_write_blocks(mmc, start, cur, buf) != cur)
			return 0;
		blocks_todo -= cur;
		start += cur;
		buf += (size_t)cur * mmc->write_bl_len;
	} while (blocks_todo > 0);

	return blkcnt;
}

ulong mmc_bwrite(int dev_num, lbaint_t start, lbaint_t blkcnt, const void *src)
{
	struct mmc *mmc = find_mmc_device(dev_num);
	if (!mmc || blkcnt == 0)
		return 0;

	/* Upfront total bounds & 32-bit overflow check BEFORE prefix/LBA34 writes */
	if (start > mmc->block_dev.lba || blkcnt > (mmc->block_dev.lba - start)) {
		printf("MMC: block range [0x" LBAF ", +0x" LBAF ") exceeds max(0x" LBAF ")\n",
		       start, blkcnt, mmc->block_dev.lba);
		return 0;
	}

	/*
	 * Trap 4 guard: protect burned_ddr_id @ 0x4480..0x4483 (LBA 34 + 0x80)
	 * on eMMC dev 0 User Data Area when incoming data lacks a valid ID.
	 */
	if (x2000_is_emmc_user_area(dev_num, mmc) &&
	    mmc->write_bl_len == X2000_SECTOR_SIZE &&
	    start <= X2000_DDR_ID_LBA &&
	    blkcnt > (X2000_DDR_ID_LBA - start)) {
		const u8 *src_bytes = (const u8 *)src;
		lbaint_t rel_blk = X2000_DDR_ID_LBA - start;
		u32 new_id = 0;

		memcpy(&new_id,
		       src_bytes + (rel_blk * X2000_SECTOR_SIZE) + X2000_DDR_ID_OFF,
		       sizeof(new_id));

		if (!x2000_ddr_id_valid(new_id) && mmc->block_dev.block_read) {
			ALLOC_CACHE_ALIGN_BUFFER(u8, sec_buf, X2000_SECTOR_SIZE);
			u32 old_id = 0;

			if (mmc->block_dev.block_read(dev_num, X2000_DDR_ID_LBA,
						      1, sec_buf) == 1) {
				memcpy(&old_id, sec_buf + X2000_DDR_ID_OFF,
				       sizeof(old_id));
			}

			if (x2000_ddr_id_valid(old_id)) {
				lbaint_t tail_cnt = blkcnt - rel_blk - 1;

				memcpy(sec_buf,
				       src_bytes + (rel_blk * X2000_SECTOR_SIZE),
				       X2000_SECTOR_SIZE);
				memcpy(sec_buf + X2000_DDR_ID_OFF,
				       &old_id, sizeof(old_id));

				printf("MMC: preserving burned_ddr_id 0x%08x @ 0x4480 (LBA 34+0x80)\n",
				       old_id);

				if (mmc_set_blocklen(mmc, mmc->write_bl_len))
					return 0;

				if (rel_blk > 0 &&
				    mmc_bwrite_raw(mmc, start, rel_blk,
						   src_bytes) != rel_blk)
					return 0;

				if (mmc_bwrite_raw(mmc, X2000_DDR_ID_LBA, 1,
						   sec_buf) != 1)
					return 0;

				if (tail_cnt > 0 &&
				    mmc_bwrite_raw(mmc, X2000_DDR_ID_LBA + 1,
						   tail_cnt,
						   src_bytes + ((rel_blk + 1) *
								X2000_SECTOR_SIZE)) != tail_cnt)
					return 0;

				return blkcnt;
			}
		}
	}

	if (mmc_set_blocklen(mmc, mmc->write_bl_len))
		return 0;

	return mmc_bwrite_raw(mmc, start, blkcnt, src);
}
