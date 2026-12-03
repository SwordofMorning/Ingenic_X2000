// SPDX-License-Identifier: GPL-2.0+
/*
 * Shared A/B misc_info_t definition (3-Domain: System + App + Resource)
 * and table-driven IEEE 802.3 CRC32 for X2000H Mini-Lite xota, misc_gen,
 * and U-Boot cmd/ab_boot.c (100% binary-compatible layout).
 */

#ifndef XOTA_MISC_INFO_H
#define XOTA_MISC_INFO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define MISC_MAGIC_STR          "ANDROID_BOOT"
#define MISC_STRUCT_VERSION     0x00020001U
#define MISC_PRIMARY_OFFSET     0U
#define MISC_BACKUP_OFFSET      4096U
#define MISC_IO_SIZE            4096U
#define MISC_PART_SIZE          (1024U * 1024U)
#define AB_MAX_TRIES            3U
#define DEFAULT_RETRY_COUNT     1U

/* Independent userspace A/B subslot metadata (12 bytes) for App and Resource */
typedef struct __attribute__((packed)) {
    uint8_t  bootable_a;         /* [0]     1 = bootable, 0 = unbootable */
    uint8_t  successful_a;       /* [1]     1 = confirmed, 0 = unconfirmed */
    uint8_t  active_a;           /* [2]     1 = active, 0 = inactive */
    uint8_t  boot_attempts_a;    /* [3]     counted only while successful_a == 0 */
    uint8_t  bootable_b;         /* [4]     1 = bootable, 0 = unbootable */
    uint8_t  successful_b;       /* [5]     1 = confirmed, 0 = unconfirmed */
    uint8_t  active_b;           /* [6]     1 = active, 0 = inactive */
    uint8_t  boot_attempts_b;    /* [7]     counted only while successful_b == 0 */
    uint8_t  last_slot;          /* [8]     'a' or 'b' */
    uint8_t  reserved_pad[3];    /* [9..11] pad to 12 bytes */
} subslot_meta_t;

typedef struct __attribute__((packed, aligned(4))) {
    char     magic[16];          /* [0..15]      "ANDROID_BOOT\0\0\0\0" */
    char     slot_suffix[32];    /* [16..47]     System slot suffix ("_a" or "_b") */

    /* Domain 1: System (Kernel + Rootfs, strictly bound, managed by U-Boot) */
    uint8_t  bootable_a;         /* [48]         1 = bootable, 0 = unbootable */
    uint8_t  successful_a;       /* [49]         1 = confirmed, 0 = unconfirmed */
    uint8_t  active_a;           /* [50]         1 = active, 0 = inactive */
    uint8_t  retry_count_a;      /* [51]         reserved */
    uint8_t  bootable_b;         /* [52]         1 = bootable, 0 = unbootable */
    uint8_t  successful_b;       /* [53]         1 = confirmed, 0 = unconfirmed */
    uint8_t  active_b;           /* [54]         1 = active, 0 = inactive */
    uint8_t  retry_count_b;      /* [55]         reserved */
    uint8_t  boot_attempts_a;    /* [56]         counted only while successful_a == 0 */
    uint8_t  boot_attempts_b;    /* [57]         counted only while successful_b == 0 */
    uint8_t  last_boot_slot;     /* [58]         'a' or 'b' */
    uint8_t  ota_in_progress;    /* [59]         bit0=sys, bit1=app, bit2=res flashing */
    uint32_t struct_version;     /* [60..63]     MISC_STRUCT_VERSION (LE) */
    uint32_t sequence_num;       /* [64..67]     monotonic transaction counter (LE) */

    /* Domain 2 & 3: Independent App (/app) & Resource (/resource) A/B subslots */
    subslot_meta_t app_slot;     /* [68..79]     App partition A/B state */
    subslot_meta_t res_slot;     /* [80..91]     Resource partition A/B state */

    uint8_t  reserved[936];      /* [92..1027]   reserved metadata area */
    uint32_t crc32;              /* [1028..1031] IEEE 802.3 CRC32 over [0..1027] (LE) */
} misc_info_t;

_Static_assert(sizeof(subslot_meta_t) == 12, "subslot_meta_t size must be 12 bytes");
_Static_assert(sizeof(misc_info_t) == 1032, "misc_info_t size must be 1032 bytes");
_Static_assert(offsetof(misc_info_t, bootable_a) == 48, "bootable_a offset must be 48");
_Static_assert(offsetof(misc_info_t, struct_version) == 60, "struct_version offset must be 60");
_Static_assert(offsetof(misc_info_t, sequence_num) == 64, "sequence_num offset must be 64");
_Static_assert(offsetof(misc_info_t, app_slot) == 68, "app_slot offset must be 68");
_Static_assert(offsetof(misc_info_t, res_slot) == 80, "res_slot offset must be 80");
_Static_assert(offsetof(misc_info_t, reserved) == 92, "reserved offset must be 92");
_Static_assert(offsetof(misc_info_t, crc32) == 1028, "crc32 offset must be 1028");

/* Fast 256-entry lookup table for IEEE 802.3 CRC32 */
static inline uint32_t xota_crc32_update(uint32_t crc_accum, const void *data, size_t len)
{
    static uint32_t table[256];
    static int table_init = 0;
    const uint8_t *p = (const uint8_t *)data;
    size_t i;

    if (!table_init) {
        uint32_t n;
        int k;
        for (n = 0; n < 256; n++) {
            uint32_t c = n;
            for (k = 0; k < 8; k++)
                c = (c & 1U) ? ((c >> 1) ^ 0xEDB88320U) : (c >> 1);
            table[n] = c;
        }
        table_init = 1;
    }

    for (i = 0; i < len; i++)
        crc_accum = table[(crc_accum ^ p[i]) & 0xFFU] ^ (crc_accum >> 8);

    return crc_accum;
}

static inline uint32_t xota_crc32_ieee(const void *data, size_t len)
{
    return ~xota_crc32_update(0xFFFFFFFFU, data, len);
}

static inline void xota_ensure_subslots_initialized(misc_info_t *m)
{
    if ((m->app_slot.active_a ^ m->app_slot.active_b) != 1) {
        memset(&m->app_slot, 0, sizeof(subslot_meta_t));
        m->app_slot.bootable_a   = m->bootable_a;
        m->app_slot.successful_a = m->successful_a;
        m->app_slot.active_a     = m->active_a ? 1 : 0;
        m->app_slot.bootable_b   = m->bootable_b;
        m->app_slot.successful_b = m->successful_b;
        m->app_slot.active_b     = m->active_a ? 0 : 1;
        m->app_slot.last_slot    = m->active_a ? 'a' : 'b';
    }
    if ((m->res_slot.active_a ^ m->res_slot.active_b) != 1) {
        memset(&m->res_slot, 0, sizeof(subslot_meta_t));
        m->res_slot.bootable_a   = m->bootable_a;
        m->res_slot.successful_a = m->successful_a;
        m->res_slot.active_a     = m->active_a ? 1 : 0;
        m->res_slot.bootable_b   = m->bootable_b;
        m->res_slot.successful_b = m->successful_b;
        m->res_slot.active_b     = m->active_a ? 0 : 1;
        m->res_slot.last_slot    = m->active_a ? 'a' : 'b';
    }
}

static inline int xota_misc_validate(const misc_info_t *m)
{
    uint32_t calc_crc;

    if (memcmp(m->magic, MISC_MAGIC_STR, 12) != 0)
        return 0;
    if (m->struct_version != MISC_STRUCT_VERSION)
        return 0;
    if ((m->active_a ^ m->active_b) != 1)
        return 0;
    calc_crc = xota_crc32_ieee(m, offsetof(misc_info_t, crc32));
    return (m->crc32 == calc_crc) ? 1 : 0;
}

#endif /* XOTA_MISC_INFO_H */
