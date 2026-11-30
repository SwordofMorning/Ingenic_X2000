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

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [--single-slot | --dual-slot-ready] [--1m] -o <misc.img>\n"
            "\n"
            "Options:\n"
            "  --single-slot      Factory default: mark only Slot A bootable & successful\n"
            "                     (System, App, Resource: A=1/1 active, B=0/0 unprovisioned)\n"
            "  --dual-slot-ready  Mark both Slot A and Slot B bootable & successful (A active)\n"
            "  --1m               Emit full 1 MiB misc image (default: 64 KiB)\n"
            "  -o <misc.img>      Output image file path\n"
            "  -h, --help         Show this help message\n",
            prog);
}

int main(int argc, char *argv[])
{
    const char *out_path = NULL;
    int dual_slot_ready = 0;
    size_t img_size = 64U * 1024U;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dual-slot-ready") == 0) {
            dual_slot_ready = 1;
        } else if (strcmp(argv[i], "--single-slot") == 0) {
            dual_slot_ready = 0;
        } else if (strcmp(argv[i], "--1m") == 0) {
            img_size = MISC_PART_SIZE;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Error: Unknown option '%s'\n\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        } else {
            out_path = argv[i];
        }
    }

    if (!out_path) {
        print_usage(argv[0]);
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

    printf("Generated misc image: %s (%zu B, mode=%s, seq=%u, crc32=0x%08x, "
           "sys_a=%u/%u, sys_b=%u/%u, app_b=%u/%u, res_b=%u/%u)\n",
           out_path, img_size,
           dual_slot_ready ? "dual-slot-ready" : "single-slot-a-only",
           m.sequence_num, m.crc32,
           m.bootable_a, m.successful_a,
           m.bootable_b, m.successful_b,
           m.app_slot.bootable_b, m.app_slot.successful_b,
           m.res_slot.bootable_b, m.res_slot.successful_b);
    return 0;
}
