// SPDX-License-Identifier: GPL-2.0+
/*
 * misc_gen.c - Host-side factory misc partition image generator for X2000H Mini-Lite
 * Produces a 64KB (or 1MB) misc image with valid primary (offset 0) and
 * backup (offset 4096) copies of misc_info_t.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "misc_info.h"

int main(int argc, char *argv[])
{
    const char *out_path = NULL;
    int dual_slot_ready = 0;
    size_t img_size = 64U * 1024U;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dual-slot-ready") == 0) {
            dual_slot_ready = 1;
        } else if (strcmp(argv[i], "--1m") == 0) {
            img_size = MISC_PART_SIZE;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (argv[i][0] != '-') {
            out_path = argv[i];
        }
    }

    if (!out_path) {
        fprintf(stderr, "Usage: %s [--dual-slot-ready] [--1m] -o <misc.img>\n", argv[0]);
        return 1;
    }

    misc_info_t m;
    memset(&m, 0, sizeof(m));
    strcpy(m.magic, MISC_MAGIC_STR);
    strcpy(m.slot_suffix, "_a");

    m.bootable_a = 1;
    m.successful_a = 1;
    m.active_a = 1;
    m.retry_count_a = DEFAULT_RETRY_COUNT;
    m.boot_attempts_a = 0;

    m.bootable_b = dual_slot_ready ? 1 : 0;
    m.successful_b = dual_slot_ready ? 1 : 0;
    m.active_b = 0;
    m.retry_count_b = DEFAULT_RETRY_COUNT;
    m.boot_attempts_b = 0;

    m.last_boot_slot = 'a';
    m.ota_in_progress = 0;
    m.struct_version = MISC_STRUCT_VERSION;
    m.sequence_num = 1;
    xota_ensure_subslots_initialized(&m);
    m.crc32 = xota_crc32_ieee(&m, offsetof(misc_info_t, crc32));

    uint8_t *buf = (uint8_t *)calloc(1, img_size);
    if (!buf) {
        perror("calloc");
        return 1;
    }

    memcpy(buf + MISC_PRIMARY_OFFSET, &m, sizeof(m));
    memcpy(buf + MISC_BACKUP_OFFSET, &m, sizeof(m));

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        perror("fopen");
        free(buf);
        return 1;
    }
    if (fwrite(buf, 1, img_size, fp) != img_size) {
        perror("fwrite");
        fclose(fp);
        free(buf);
        return 1;
    }
    fclose(fp);
    free(buf);

    printf("Generated misc image: %s (%zu B, seq=%u, crc32=0x%08x, slot_b_bootable=%u)\n",
           out_path, img_size, m.sequence_num, m.crc32, m.bootable_b);
    return 0;
}
