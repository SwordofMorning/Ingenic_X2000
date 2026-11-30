// SPDX-License-Identifier: GPL-2.0+
/*
 * xota.c - Ingenic X2000H Mini-Lite 3-Domain Combinatorial A/B OTA Engine
 *          (System + App + Resource), Native Android Sparse (.simg) & Raw
 *          Image Flasher, Dynamic 15-Partition GPT Resolver, and Mandatory
 *          Trap 4 (burned_ddr_id @ 0x4480..0x4483) Preservation Guard.
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <arpa/inet.h>
#include <getopt.h>
#include <stdint.h>
#include "misc_info.h"

#ifndef BLKZEROOUT
#define BLKZEROOUT              _IO(0x12, 127)
#endif

/* Trap 4: X2000H burned_ddr_id written by burner_x2000 at 0x4480..0x4483 on mmcblk0
 * (which corresponds to 0x80..0x83 inside /dev/mmcblk0p1 starting at LBA 34 = 0x4400) */
#define X2000_DDR_ID_OFFSET     0x4480ULL
#define X2000_XBOOT_GPT_START   0x4400ULL /* LBA 34 (17 KiB): mmcblk0p1 xboot start per partitions.tab */
#define X2000_DDR_ID_LEN        4U

#define IO_CHUNK_SIZE           (64U * 1024U)
#define XBOOT_RAW_MIN_BYTES         (0x4484U)
#define XBOOT_PART_MIN_BYTES        (0x0100U)
#define XBOOT_MAX_BYTES             (8U * 1024U * 1024U)
#define XBOOT_VALIDATE_PREFIX_BYTES (512U * 1024U)
#define LOGO_PARTITION_BYTES    (2U * 1024U * 1024U)
#define KERNEL_MAX_BYTES        (8ULL * 1024ULL * 1024ULL - 256ULL)
#define UIMAGE_MAGIC            0x27051956U
#define EXT4_SUPER_MAGIC        0xEF53U
#define EXT4_SUPER_OFFSET       1024U
#define EXT4_MAGIC_IN_SB        0x38U
#define SPARSE_HEADER_MAGIC     0xED26FF3AU
#define SPARSE_MAJOR_VERSION    1U
#define SPARSE_FILE_HDR_MIN_SZ  28U
#define SPARSE_CHUNK_HDR_MIN_SZ 12U
#define CHUNK_TYPE_RAW          0xCAC1U
#define CHUNK_TYPE_FILL         0xCAC2U
#define CHUNK_TYPE_DONT_CARE    0xCAC3U
#define CHUNK_TYPE_CRC32        0xCAC4U

typedef enum {
    PART_XBOOT = 0,
    PART_ENV,
    PART_LOGO,
    PART_MISC,
    PART_KERNEL_A,
    PART_KERNEL_B,
    PART_ROOTFS_A,
    PART_ROOTFS_B,
    PART_APP_A,
    PART_APP_B,
    PART_RES_A,
    PART_RES_B,
    PART_MANUF,
    PART_REFACTORY,
    PART_USERDATA,
    PART_COUNT
} part_id_t;

typedef struct {
    char     dev_path[128];
    uint64_t start_bytes;     /* Partition start offset on mmcblk0 in bytes (0 for raw disk) */
    int      from_sysfs;      /* 1 if discovered from sysfs PARTNAME uevent */
    int      is_raw_disk;     /* 1 if mapped to raw /dev/mmcblk0 */
} part_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;          /* 0xED26FF3A */
    uint16_t major_version;  /* 0x1 */
    uint16_t minor_version;  /* 0x0 */
    uint16_t file_hdr_sz;    /* >= 28 bytes */
    uint16_t chunk_hdr_sz;   /* >= 12 bytes */
    uint32_t blk_sz;         /* block size in bytes (>= 4096, multiple of 4096) */
    uint32_t total_blks;     /* total blocks in unpacked output image */
    uint32_t total_chunks;   /* total chunks in sparse stream */
    uint32_t image_checksum; /* optional sparse image checksum */
} sparse_header_t;

typedef struct __attribute__((packed)) {
    uint16_t chunk_type;     /* 0xCAC1 RAW, 0xCAC2 FILL, 0xCAC3 DONT_CARE, 0xCAC4 CRC32 */
    uint16_t reserved1;
    uint32_t chunk_sz;       /* number of output blocks covered by chunk */
    uint32_t total_sz;       /* total bytes in sparse file (chunk_hdr_sz + payload) */
} sparse_chunk_header_t;

_Static_assert(sizeof(sparse_header_t) == 28, "sparse_header_t size must be 28 bytes");
_Static_assert(sizeof(sparse_chunk_header_t) == 12, "sparse_chunk_header_t size must be 12 bytes");

typedef struct {
    int      is_sparse;       /* 1 = Android sparse (.simg), 0 = raw image */
    uint32_t expected_crc;    /* Full unpacked image IEEE CRC32 (before any Trap 4 splice) */
    uint64_t total_out_bytes; /* Unpacked image size in bytes */
    uint64_t file_bytes;      /* Input file size in bytes */
    uint32_t blk_sz;          /* Sparse block size (0 for raw) */
    uint32_t total_blks;      /* Sparse total blocks (0 for raw) */
    uint32_t total_chunks;    /* Sparse total chunks (0 for raw) */
} fs_image_info_t;

typedef struct __attribute__((packed)) {
    uint32_t ih_magic;
    uint32_t ih_hcrc;
    uint32_t ih_time;
    uint32_t ih_size;
    uint32_t ih_load;
    uint32_t ih_ep;
    uint32_t ih_dcrc;
    uint8_t  ih_os;
    uint8_t  ih_arch;
    uint8_t  ih_type;
    uint8_t  ih_comp;
    uint8_t  ih_name[32];
} uimage_hdr_t;

typedef struct {
    int      active;          /* 1 = Trap 4 burned_ddr_id guard enabled */
    uint64_t rel_offset;      /* Byte offset inside dst_fd corresponding to 0x4480 on disk */
    uint8_t  saved[X2000_DDR_ID_LEN];
    int      captured;        /* 1 = saved[] holds pre-read device bytes to splice */
    int      force_init;      /* 1 = --force-init-ddr-id allowed on short regular host files */
    uint8_t  captured_mask;   /* bitmask of bytes [0..3] observed when force_init==1 */
} ddr_id_guard_t;

static part_entry_t g_parts[PART_COUNT];
static int g_parts_resolved = 0;
static uint64_t g_first_gpt_part_bytes = 0; /* Lowest start offset of mmcblk0p* partitions */

static const char * const g_part_canonical[PART_COUNT] = {
    [PART_XBOOT]     = "xboot",
    [PART_ENV]       = "env",
    [PART_LOGO]      = "logo",
    [PART_MISC]      = "misc",
    [PART_KERNEL_A]  = "kernel_a",
    [PART_KERNEL_B]  = "kernel_b",
    [PART_ROOTFS_A]  = "rootfs_a",
    [PART_ROOTFS_B]  = "rootfs_b",
    [PART_APP_A]     = "app_a",
    [PART_APP_B]     = "app_b",
    [PART_RES_A]     = "resource_a",
    [PART_RES_B]     = "resource_b",
    [PART_MANUF]     = "manufacturer",
    [PART_REFACTORY] = "refactory",
    [PART_USERDATA]  = "userdata",
};

#if !defined(__mips__) && !defined(XOTA_HOST_TEST)
#define XOTA_HOST_TEST 1
#endif

static inline const char *xota_env_or(const char *env_key, const char *fallback)
{
    const char *v = getenv(env_key);
    return (v && v[0] != '\0') ? v : fallback;
}

/* Allow XOTA_PROC_MOUNTS override for live-mount guard testing on host */
#define PROC_MOUNTS       xota_env_or("XOTA_PROC_MOUNTS",     "/proc/mounts")

#ifdef XOTA_HOST_TEST
#define PROC_CMDLINE      xota_env_or("XOTA_PROC_CMDLINE",    "/proc/cmdline")
#define PROC_PARTITIONS   xota_env_or("XOTA_PROC_PARTITIONS", "/proc/partitions")
#define SYS_CLASS_BLOCK   xota_env_or("XOTA_SYS_CLASS_BLOCK", "/sys/class/block")
#define SYS_DEV_BLOCK     xota_env_or("XOTA_SYS_DEV_BLOCK",   "/sys/dev/block")
#define RAW_MMC_DEVICE    xota_env_or("XOTA_RAW_MMC_DEVICE",  "/dev/mmcblk0")
#else
#define PROC_CMDLINE      "/proc/cmdline"
#define PROC_PARTITIONS   "/proc/partitions"
#define SYS_CLASS_BLOCK   "/sys/class/block"
#define SYS_DEV_BLOCK     "/sys/dev/block"
#define RAW_MMC_DEVICE    "/dev/mmcblk0"
#endif

static inline const char *part_dev(part_id_t id)
{
    return g_parts[id].dev_path;
}

#define XBOOT_DEVICE        part_dev(PART_XBOOT)
#define ENV_DEVICE          part_dev(PART_ENV)
#define LOGO_DEVICE         part_dev(PART_LOGO)
#define MISC_DEVICE         part_dev(PART_MISC)
#define KERNEL_A_DEVICE     part_dev(PART_KERNEL_A)
#define KERNEL_B_DEVICE     part_dev(PART_KERNEL_B)
#define ROOTFS_A_DEVICE     part_dev(PART_ROOTFS_A)
#define ROOTFS_B_DEVICE     part_dev(PART_ROOTFS_B)
#define APP_A_DEVICE        part_dev(PART_APP_A)
#define APP_B_DEVICE        part_dev(PART_APP_B)
#define RES_A_DEVICE        part_dev(PART_RES_A)
#define RES_B_DEVICE        part_dev(PART_RES_B)
#define MANUF_DEVICE        part_dev(PART_MANUF)
#define REFACTORY_DEVICE    part_dev(PART_REFACTORY)
#define USERDATA_DEVICE     part_dev(PART_USERDATA)

static int match_partname_to_id(const char *name)
{
    if (!name || !name[0])
        return -1;
    if (strcasecmp(name, "xboot") == 0 || strcasecmp(name, "uboot") == 0 ||
        strcasecmp(name, "u-boot") == 0 || strcasecmp(name, "fastboot") == 0 ||
        strcasecmp(name, "boot") == 0 || strcasecmp(name, "spl") == 0)
        return PART_XBOOT;
    if (strcasecmp(name, "env") == 0 || strcasecmp(name, "uboot_env") == 0 ||
        strcasecmp(name, "u-boot-env") == 0)
        return PART_ENV;
    if (strcasecmp(name, "logo") == 0 || strcasecmp(name, "bootlogo") == 0)
        return PART_LOGO;
    if (strcasecmp(name, "misc") == 0)
        return PART_MISC;
    if (strcasecmp(name, "kernel_a") == 0 || strcasecmp(name, "kernel") == 0)
        return PART_KERNEL_A;
    if (strcasecmp(name, "kernel_b") == 0 || strcasecmp(name, "kernel2") == 0)
        return PART_KERNEL_B;
    if (strcasecmp(name, "rootfs_a") == 0 || strcasecmp(name, "rootfs") == 0)
        return PART_ROOTFS_A;
    if (strcasecmp(name, "rootfs_b") == 0 || strcasecmp(name, "rootfs2") == 0)
        return PART_ROOTFS_B;
    if (strcasecmp(name, "app_a") == 0)
        return PART_APP_A;
    if (strcasecmp(name, "app_b") == 0)
        return PART_APP_B;
    if (strcasecmp(name, "resource_a") == 0 || strcasecmp(name, "res_a") == 0)
        return PART_RES_A;
    if (strcasecmp(name, "resource_b") == 0 || strcasecmp(name, "res_b") == 0)
        return PART_RES_B;
    if (strcasecmp(name, "manufacturer") == 0 || strcasecmp(name, "manuf") == 0)
        return PART_MANUF;
    if (strcasecmp(name, "refactory") == 0 || strcasecmp(name, "recovery") == 0)
        return PART_REFACTORY;
    if (strcasecmp(name, "userdata") == 0 || strcasecmp(name, "data") == 0)
        return PART_USERDATA;
    return -1;
}

static uint64_t read_block_start_bytes(const char *sys_block_dir, const char *devname)
{
    char path[256];
    char buf[64];
    FILE *fp;
    uint64_t sectors = 0;

    snprintf(path, sizeof(path), "%s/%s/start", sys_block_dir, devname);
    fp = fopen(path, "r");
    if (!fp)
        return 0;
    if (fgets(buf, sizeof(buf), fp))
        sectors = strtoull(buf, NULL, 10);
    fclose(fp);
    return sectors * 512ULL;
}

static void scan_sysfs_gpt_uevents(void)
{
    const char *sys_dir = SYS_CLASS_BLOCK;
    DIR *dir = opendir(sys_dir);
    struct dirent *de;

    if (!dir)
        return;

    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "mmcblk0p", 8) != 0)
            continue;

        char uevent_path[320];
        FILE *fp;
        char line[256];
        char devname[64] = {0};
        char partname[64] = {0};

        snprintf(uevent_path, sizeof(uevent_path), "%s/%s/uevent", sys_dir, de->d_name);
        fp = fopen(uevent_path, "r");
        if (!fp)
            continue;

        while (fgets(line, sizeof(line), fp)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            if (strncmp(line, "DEVNAME=", 8) == 0)
                snprintf(devname, sizeof(devname), "%s", line + 8);
            else if (strncmp(line, "PARTNAME=", 9) == 0)
                snprintf(partname, sizeof(partname), "%s", line + 9);
        }
        fclose(fp);

        if (!devname[0])
            snprintf(devname, sizeof(devname), "%.63s", de->d_name);

        uint64_t start_bytes = read_block_start_bytes(sys_dir, devname);
        if (start_bytes > 0 &&
            (g_first_gpt_part_bytes == 0 || start_bytes < g_first_gpt_part_bytes)) {
            g_first_gpt_part_bytes = start_bytes;
        }

        int pid = match_partname_to_id(partname);
        if (pid >= 0 && pid < PART_COUNT) {
            snprintf(g_parts[pid].dev_path, sizeof(g_parts[pid].dev_path), "/dev/%s", devname);
            g_parts[pid].start_bytes = start_bytes;
            g_parts[pid].from_sysfs = 1;
            g_parts[pid].is_raw_disk = 0;
        }
    }
    closedir(dir);
}

static int scan_proc_partitions_max_p(void)
{
    FILE *fp = fopen(PROC_PARTITIONS, "r");
    char line[256];
    int max_p = 0;

    if (!fp)
        return 0;

    while (fgets(line, sizeof(line), fp)) {
        unsigned int major = 0, minor = 0;
        unsigned long long blocks = 0;
        char name[64] = {0};

        if (sscanf(line, " %u %u %llu %63s", &major, &minor, &blocks, name) == 4) {
            if (strncmp(name, "mmcblk0p", 8) == 0) {
                int pnum = atoi(name + 8);
                if (pnum > max_p)
                    max_p = pnum;
            }
        }
    }
    fclose(fp);
    return max_p;
}

static void resolve_gpt_partitions(void)
{
    if (g_parts_resolved)
        return;
    memset(g_parts, 0, sizeof(g_parts));
    g_first_gpt_part_bytes = 0;

    /* Step 1: Dynamic GPT PARTNAME discovery via /sys/class/block/mmcblk0pN/uevent */
    scan_sysfs_gpt_uevents();

    /*
     * Step 2: Cross-check /proc/partitions to select fallback table:
     * Default is the X2000 Mini-Lite 15-partition GPT layout (#25):
     *   p1=xboot (@ 17 KiB / LBA 34 / 0x4400), p2=env, p3=logo, p4=misc,
     *   p5=kernel_a, p6=kernel_b, p7=rootfs_a, p8=rootfs_b, p9=app_a, p10=app_b,
     *   p11=resource_a, p12=resource_b, p13=manufacturer, p14=refactory, p15=userdata
     * Fall back to 14-GPT + raw /dev/mmcblk0 ONLY if /proc/partitions explicitly
     * reports 14 partitions (or sysfs reports p1=env).
     */
    int max_p = scan_proc_partitions_max_p();
    int use_14_raw_layout = 0;
    if (!g_parts[PART_XBOOT].from_sysfs &&
        ((g_parts[PART_ENV].from_sysfs && strcmp(g_parts[PART_ENV].dev_path, "/dev/mmcblk0p1") == 0) ||
         (max_p > 0 && max_p <= 14))) {
        use_14_raw_layout = 1;
    }

    static const char * const fb_14_raw[PART_COUNT] = {
        [PART_XBOOT]     = "/dev/mmcblk0",
        [PART_ENV]       = "/dev/mmcblk0p1",
        [PART_LOGO]      = "/dev/mmcblk0p2",
        [PART_MISC]      = "/dev/mmcblk0p3",
        [PART_KERNEL_A]  = "/dev/mmcblk0p4",
        [PART_KERNEL_B]  = "/dev/mmcblk0p5",
        [PART_ROOTFS_A]  = "/dev/mmcblk0p6",
        [PART_ROOTFS_B]  = "/dev/mmcblk0p7",
        [PART_APP_A]     = "/dev/mmcblk0p8",
        [PART_APP_B]     = "/dev/mmcblk0p9",
        [PART_RES_A]     = "/dev/mmcblk0p10",
        [PART_RES_B]     = "/dev/mmcblk0p11",
        [PART_MANUF]     = "/dev/mmcblk0p12",
        [PART_REFACTORY] = "/dev/mmcblk0p13",
        [PART_USERDATA]  = "/dev/mmcblk0p14",
    };

    static const char * const fb_15_gpt[PART_COUNT] = {
        [PART_XBOOT]     = "/dev/mmcblk0p1",
        [PART_ENV]       = "/dev/mmcblk0p2",
        [PART_LOGO]      = "/dev/mmcblk0p3",
        [PART_MISC]      = "/dev/mmcblk0p4",
        [PART_KERNEL_A]  = "/dev/mmcblk0p5",
        [PART_KERNEL_B]  = "/dev/mmcblk0p6",
        [PART_ROOTFS_A]  = "/dev/mmcblk0p7",
        [PART_ROOTFS_B]  = "/dev/mmcblk0p8",
        [PART_APP_A]     = "/dev/mmcblk0p9",
        [PART_APP_B]     = "/dev/mmcblk0p10",
        [PART_RES_A]     = "/dev/mmcblk0p11",
        [PART_RES_B]     = "/dev/mmcblk0p12",
        [PART_MANUF]     = "/dev/mmcblk0p13",
        [PART_REFACTORY] = "/dev/mmcblk0p14",
        [PART_USERDATA]  = "/dev/mmcblk0p15",
    };

    const char * const *fb = use_14_raw_layout ? fb_14_raw : fb_15_gpt;
    for (int i = 0; i < PART_COUNT; i++) {
        if (!g_parts[i].dev_path[0]) {
            snprintf(g_parts[i].dev_path, sizeof(g_parts[i].dev_path), "%s", fb[i]);
            g_parts[i].is_raw_disk = (strcmp(fb[i], "/dev/mmcblk0") == 0);
            g_parts[i].start_bytes = (!use_14_raw_layout && i == PART_XBOOT)
                                     ? X2000_XBOOT_GPT_START : 0;
        }
    }

#ifdef XOTA_HOST_TEST
    static const char * const env_keys[PART_COUNT] = {
        [PART_XBOOT]     = "XOTA_XBOOT_DEVICE",
        [PART_ENV]       = "XOTA_ENV_DEVICE",
        [PART_LOGO]      = "XOTA_LOGO_DEVICE",
        [PART_MISC]      = "XOTA_MISC_DEVICE",
        [PART_KERNEL_A]  = "XOTA_KERNEL_A_DEVICE",
        [PART_KERNEL_B]  = "XOTA_KERNEL_B_DEVICE",
        [PART_ROOTFS_A]  = "XOTA_ROOTFS_A_DEVICE",
        [PART_ROOTFS_B]  = "XOTA_ROOTFS_B_DEVICE",
        [PART_APP_A]     = "XOTA_APP_A_DEVICE",
        [PART_APP_B]     = "XOTA_APP_B_DEVICE",
        [PART_RES_A]     = "XOTA_RES_A_DEVICE",
        [PART_RES_B]     = "XOTA_RES_B_DEVICE",
        [PART_MANUF]     = "XOTA_MANUF_DEVICE",
        [PART_REFACTORY] = "XOTA_REFACTORY_DEVICE",
        [PART_USERDATA]  = "XOTA_USERDATA_DEVICE",
    };
    for (int i = 0; i < PART_COUNT; i++) {
        const char *v = getenv(env_keys[i]);
        if ((!v || !v[0]) && i == PART_XBOOT)
            v = getenv("XOTA_FASTBOOT_DEVICE");
        if (v && v[0]) {
            snprintf(g_parts[i].dev_path, sizeof(g_parts[i].dev_path), "%s", v);
            g_parts[i].start_bytes = 0;
            g_parts[i].is_raw_disk = (i == PART_XBOOT);
        }
    }
    const char *xboot_start_env = getenv("XOTA_XBOOT_START_BYTES");
    if (xboot_start_env && xboot_start_env[0]) {
        g_parts[PART_XBOOT].start_bytes = strtoull(xboot_start_env, NULL, 0);
        g_parts[PART_XBOOT].is_raw_disk = (g_parts[PART_XBOOT].start_bytes == 0);
    }
#endif

    g_parts_resolved = 1;
}

/* --- Low-level I/O helpers --- */

static int get_block_device_size(const char *dev_path, uint64_t *size_out)
{
    int fd = open(dev_path, O_RDONLY);
    if (fd < 0)
        return -1;
    if (ioctl(fd, BLKGETSIZE64, size_out) < 0) {
        struct stat st;
        if ((errno == ENOTTY || errno == EINVAL) &&
            fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            *size_out = (uint64_t)st.st_size;
            close(fd);
            return 0;
        }
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static ssize_t read_eintr(int fd, void *buf, size_t len)
{
    ssize_t n;

    do {
        n = read(fd, buf, len);
    } while (n < 0 && errno == EINTR);
    return n;
}

static int read_exact(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t rem = len;

    while (rem > 0) {
        ssize_t n = read_eintr(fd, p, rem);
        if (n <= 0)
            return -1;
        p += (size_t)n;
        rem -= (size_t)n;
    }
    return 0;
}

static int pread_exact(int fd, void *buf, size_t len, off_t offset)
{
    uint8_t *p = (uint8_t *)buf;
    size_t rem = len;

    while (rem > 0) {
        ssize_t n = pread(fd, p, rem, offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += (size_t)n;
        rem -= (size_t)n;
        offset += n;
    }
    return 0;
}

static int pwrite_exact(int fd, const void *buf, size_t len, off_t offset)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t rem = len;

    while (rem > 0) {
        ssize_t n = pwrite(fd, p, rem, offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += (size_t)n;
        rem -= (size_t)n;
        offset += n;
    }
    return 0;
}

static void fill_pattern_buffer(uint8_t *buf, size_t buf_len, const uint8_t fill_bytes[4])
{
    size_t i;

    for (i = 0; i < buf_len; i++)
        buf[i] = fill_bytes[i & 3U];
}

/* --- Trap 4: Mandatory burned_ddr_id @ 0x4480..0x4483 Guard --- */

static int paths_refer_to_same_target(const char *a, const char *b)
{
    struct stat sa, sb;
    char ra[PATH_MAX], rb[PATH_MAX];

    if (!a || !b || !a[0] || !b[0])
        return 0;
    if (strcmp(a, b) == 0)
        return 1;
    if (stat(a, &sa) == 0 && stat(b, &sb) == 0) {
        if (S_ISBLK(sa.st_mode) && S_ISBLK(sb.st_mode))
            return (sa.st_rdev == sb.st_rdev) ? 1 : 0;
        if (sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino)
            return 1;
    }
    if (realpath(a, ra) != NULL && realpath(b, rb) != NULL && strcmp(ra, rb) == 0)
        return 1;
    return 0;
}

static int is_mmc_boot_or_other_disk_name(const char *name)
{
    if (!name || !name[0])
        return 0;
    if (strncmp(name, "mmcblk0boot", 11) == 0 ||
        strncmp(name, "mmcblk0rpmb", 11) == 0)
        return 1;
    if (strncmp(name, "mmcblk", 6) == 0 && name[6] != '0')
        return 1;
    return 0;
}

static int read_u64_file(const char *path, uint64_t *val_out)
{
    char buf[64];
    FILE *fp = fopen(path, "r");

    if (!fp)
        return -1;
    if (!fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *val_out = strtoull(buf, NULL, 10);
    return 0;
}

static void inspect_mmc_block_sysfs(unsigned int maj, unsigned int min,
                                    uint64_t *start_out, int *matched_out,
                                    int *rejected_out)
{
    char sys_base[256], path[320], line[256];
    char devname[64] = {0}, partname[64] = {0}, devtype[32] = {0};
    FILE *fp;
    uint64_t start_sec = 0, size_sec = 0;
    int have_start = 0, have_size = 0, is_part = 0;

    snprintf(sys_base, sizeof(sys_base), "%s/%u:%u", SYS_DEV_BLOCK, maj, min);

    snprintf(path, sizeof(path), "%s/uevent", sys_base);
    fp = fopen(path, "r");
    if (fp) {
        while (fgets(line, sizeof(line), fp)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            if (strncmp(line, "DEVNAME=", 8) == 0)
                snprintf(devname, sizeof(devname), "%s", line + 8);
            else if (strncmp(line, "PARTNAME=", 9) == 0)
                snprintf(partname, sizeof(partname), "%s", line + 9);
            else if (strncmp(line, "DEVTYPE=", 8) == 0)
                snprintf(devtype, sizeof(devtype), "%s", line + 8);
        }
        fclose(fp);
    }

    if (is_mmc_boot_or_other_disk_name(devname)) {
        *rejected_out = 1;
        return;
    }

    snprintf(path, sizeof(path), "%s/partition", sys_base);
    if (access(path, F_OK) == 0 || strcmp(devtype, "partition") == 0)
        is_part = 1;

    snprintf(path, sizeof(path), "%s/start", sys_base);
    if (read_u64_file(path, &start_sec) == 0)
        have_start = 1;
    snprintf(path, sizeof(path), "%s/size", sys_base);
    if (read_u64_file(path, &size_sec) == 0)
        have_size = 1;

    if (min == 0 && !is_part) {
        *start_out = 0;
        *matched_out = 1;
        return;
    }

    if (have_start) {
        uint64_t sb = start_sec * 512ULL;
        uint64_t sz_b = have_size ? (size_sec * 512ULL) : 0;
        if (sb <= X2000_DDR_ID_OFFSET &&
            (sz_b == 0 || sb + sz_b >= X2000_DDR_ID_OFFSET + X2000_DDR_ID_LEN)) {
            *start_out = sb;
            *matched_out = 1;
        } else {
            *rejected_out = 1;
        }
        return;
    }

    /* Fallback when /sys/dev/block/%u:%u/start is absent */
    if (min == 1) {
        if (strcmp(ENV_DEVICE, "/dev/mmcblk0p1") == 0 &&
            strcmp(XBOOT_DEVICE, "/dev/mmcblk0") == 0) {
            *rejected_out = 1;
        } else {
            *start_out = (g_parts[PART_XBOOT].start_bytes > 0)
                         ? g_parts[PART_XBOOT].start_bytes : X2000_XBOOT_GPT_START;
            *matched_out = 1;
        }
    } else if (match_partname_to_id(partname) == PART_XBOOT) {
        *start_out = (g_parts[PART_XBOOT].start_bytes > 0)
                     ? g_parts[PART_XBOOT].start_bytes : X2000_XBOOT_GPT_START;
        *matched_out = 1;
    }
}

static int match_xboot_path_single(const char *p, uint64_t *start_out, int *rejected_out)
{
    const char *base;

    if (!p || !p[0])
        return 0;
    base = strrchr(p, '/');
    base = base ? (base + 1) : p;

    if (is_mmc_boot_or_other_disk_name(base)) {
        *rejected_out = 1;
        return 0;
    }
    if (strcmp(p, RAW_MMC_DEVICE) == 0 || strcmp(p, "/dev/mmcblk0") == 0 ||
        strcmp(base, "mmcblk0") == 0 || strcmp(base, "179:0") == 0) {
        *start_out = 0;
        return 1;
    }
    if (strcmp(p, XBOOT_DEVICE) == 0) {
        *start_out = g_parts[PART_XBOOT].start_bytes;
        return 1;
    }
    if (strcmp(base, "179:1") == 0) {
        if (strcmp(ENV_DEVICE, "/dev/mmcblk0p1") == 0 &&
            strcmp(XBOOT_DEVICE, "/dev/mmcblk0") == 0) {
            *rejected_out = 1;
            return 0;
        }
        *start_out = (g_parts[PART_XBOOT].start_bytes > 0)
                     ? g_parts[PART_XBOOT].start_bytes : X2000_XBOOT_GPT_START;
        return 1;
    }
    if (strncmp(base, "mmcblk0p", 8) == 0 && isdigit((unsigned char)base[8])) {
        char *endp = NULL;
        long pnum = strtol(base + 8, &endp, 10);
        if (endp && *endp == '\0') {
            uint64_t sb = read_block_start_bytes(SYS_CLASS_BLOCK, base);
            if (sb > 0) {
                if (sb <= X2000_DDR_ID_OFFSET) {
                    *start_out = sb;
                    return 1;
                }
                *rejected_out = 1;
                return 0;
            }
            if (pnum == 1) {
                if (strcmp(ENV_DEVICE, "/dev/mmcblk0p1") == 0 &&
                    strcmp(XBOOT_DEVICE, "/dev/mmcblk0") == 0) {
                    *rejected_out = 1;
                    return 0;
                }
                *start_out = (g_parts[PART_XBOOT].start_bytes > 0)
                             ? g_parts[PART_XBOOT].start_bytes : X2000_XBOOT_GPT_START;
                return 1;
            }
        }
    }
    if (match_partname_to_id(base) == PART_XBOOT) {
        *start_out = g_parts[PART_XBOOT].is_raw_disk
                     ? 0
                     : ((g_parts[PART_XBOOT].start_bytes > 0)
                        ? g_parts[PART_XBOOT].start_bytes : X2000_XBOOT_GPT_START);
        return 1;
    }
    return 0;
}

static int is_xboot_target_name_or_dev(const char *part_name, const char *dst_dev,
                                       uint64_t *rel_off_out)
{
    uint64_t start_bytes = 0;
    int matched = 0;
    int rejected = 0;

    if (dst_dev && dst_dev[0]) {
        if (paths_refer_to_same_target(dst_dev, RAW_MMC_DEVICE)) {
            matched = 1;
            start_bytes = 0;
        } else if (paths_refer_to_same_target(dst_dev, XBOOT_DEVICE)) {
            matched = 1;
            start_bytes = g_parts[PART_XBOOT].start_bytes;
        } else {
            struct stat st;
            char resolved[PATH_MAX];
            int have_real = (realpath(dst_dev, resolved) != NULL);
            const char *raw_base = strrchr(dst_dev, '/');
            raw_base = raw_base ? (raw_base + 1) : dst_dev;
            const char *real_base = have_real ? strrchr(resolved, '/') : NULL;
            real_base = real_base ? (real_base + 1) : (have_real ? resolved : NULL);

            if (is_mmc_boot_or_other_disk_name(raw_base) ||
                (real_base && is_mmc_boot_or_other_disk_name(real_base))) {
                rejected = 1;
            } else if (stat(dst_dev, &st) == 0 && S_ISBLK(st.st_mode) &&
                       major(st.st_rdev) == 179U) {
                inspect_mmc_block_sysfs(major(st.st_rdev), minor(st.st_rdev),
                                        &start_bytes, &matched, &rejected);
            }

            if (!matched && !rejected && have_real)
                matched = match_xboot_path_single(resolved, &start_bytes, &rejected);
            if (!matched && !rejected)
                matched = match_xboot_path_single(dst_dev, &start_bytes, &rejected);
        }
    }

    if (!matched && !rejected && part_name &&
        match_partname_to_id(part_name) == PART_XBOOT) {
        matched = 1;
        if (!dst_dev || paths_refer_to_same_target(dst_dev, XBOOT_DEVICE))
            start_bytes = g_parts[PART_XBOOT].start_bytes;
    }

    if (rejected || !matched || start_bytes > X2000_DDR_ID_OFFSET)
        return 0;

    if (rel_off_out)
        *rel_off_out = X2000_DDR_ID_OFFSET - start_bytes;
    return 1;
}

static void ddr_id_guard_init(ddr_id_guard_t *g, const char *part_name,
                              const char *dst_dev, int force_init_ddr_id)
{
    uint64_t rel_off = X2000_DDR_ID_OFFSET;

    memset(g, 0, sizeof(*g));
    g->force_init = force_init_ddr_id;
    if (is_xboot_target_name_or_dev(part_name, dst_dev, &rel_off)) {
        g->active = 1;
        g->rel_offset = rel_off;
    }
}

static int ddr_id_guard_prepare(int dst_fd, const char *dst_dev,
                                uint64_t write_len, ddr_id_guard_t *g)
{
    if (!g || !g->active)
        return 0;

    /* If the outgoing write does not even reach rel_offset, nothing to splice */
    if (write_len <= g->rel_offset) {
        g->active = 0;
        return 0;
    }

    /* Step 1: Seek and pread existing 4 bytes at 0x4480..0x4483 BEFORE writing */
    if (pread_exact(dst_fd, g->saved, X2000_DDR_ID_LEN, (off_t)g->rel_offset) != 0) {
        struct stat st;
        if (g->force_init && fstat(dst_fd, &st) == 0 && S_ISREG(st.st_mode)) {
            fprintf(stderr,
                    "[Trap 4] WARN: pread(0x%llx) failed on regular host file %s; "
                    "--force-init-ddr-id set, initializing from image bytes\n",
                    (unsigned long long)g->rel_offset, dst_dev);
            g->captured = 0;
            g->captured_mask = 0;
            return 0;
        }
        fprintf(stderr,
                "Error: [Trap 4] Failed to pread existing burned_ddr_id at 0x%llx..0x%llx from %s (%s). "
                "Refusing to flash to prevent X2000H DDR brick! "
                "(Pass --force-init-ddr-id only for fresh host test files.)\n",
                (unsigned long long)g->rel_offset,
                (unsigned long long)(g->rel_offset + X2000_DDR_ID_LEN - 1ULL),
                dst_dev, strerror(errno));
        return -1;
    }

    uint32_t ddr_id = (uint32_t)g->saved[0] | ((uint32_t)g->saved[1] << 8) |
                      ((uint32_t)g->saved[2] << 16) | ((uint32_t)g->saved[3] << 24);
    if (ddr_id == 0x00000000U || ddr_id == 0xFFFFFFFFU) {
        if (g->force_init) {
            fprintf(stderr,
                    "[Trap 4] WARN: Existing burned_ddr_id @ 0x%llx on %s is blank (0x%08x); "
                    "--force-init-ddr-id set, initializing from image bytes\n",
                    (unsigned long long)g->rel_offset, dst_dev, ddr_id);
            g->captured = 0;
            g->captured_mask = 0;
            return 0;
        }
        if (ddr_id == 0x00000000U) {
            fprintf(stderr,
                    "Warning: [Trap 4] Existing burned_ddr_id @ 0x%llx on %s is 0x00000000 "
                    "(single-DDR / non-Cloner board); preserving 0x00000000 across flash\n",
                    (unsigned long long)g->rel_offset, dst_dev);
            memset(g->saved, 0, X2000_DDR_ID_LEN);
            g->captured = 1;
            return 0;
        }
        fprintf(stderr,
                "Error: [Trap 4] Existing burned_ddr_id @ 0x%llx on %s is blank/unprogrammed (0x%08x). "
                "Refusing to flash to prevent X2000H DDR brick! "
                "(Pass --force-init-ddr-id only for fresh image initialization.)\n",
                (unsigned long long)g->rel_offset, dst_dev, ddr_id);
        return -1;
    }

    g->captured = 1;
    printf("[Trap 4] Pre-read existing burned_ddr_id @ 0x%llx from %s: 0x%08x (%02x %02x %02x %02x)\n",
           (unsigned long long)g->rel_offset, dst_dev, ddr_id,
           g->saved[0], g->saved[1], g->saved[2], g->saved[3]);
    if ((ddr_id & 0xFFFFU) != (ddr_id >> 16)) {
        fprintf(stderr,
                "[Trap 4] WARN: Existing burned_ddr_id 0x%08x has non-matching halves "
                "(low=0x%04x, high=0x%04x); preserving exact 4 bytes anyway\n",
                ddr_id, ddr_id & 0xFFFFU, ddr_id >> 16);
    }
    return 0;
}

static inline int ddr_id_guard_overlaps(const ddr_id_guard_t *g,
                                        uint64_t span_off, uint64_t span_len)
{
    if (!g || !g->active || span_len == 0)
        return 0;
    uint64_t prot_start = g->rel_offset;
    uint64_t prot_end   = g->rel_offset + X2000_DDR_ID_LEN;
    uint64_t span_end   = span_off + span_len;
    return (span_off < prot_end && span_end > prot_start);
}

/* Step 2: Splice preserved 4 bytes into outgoing buffer covering 0x4480..0x4483 */
static void ddr_id_guard_splice(ddr_id_guard_t *g, uint8_t *buf,
                                uint64_t buf_off, size_t buf_len)
{
    if (!ddr_id_guard_overlaps(g, buf_off, (uint64_t)buf_len))
        return;

    uint64_t prot_start = g->rel_offset;
    uint64_t prot_end   = g->rel_offset + X2000_DDR_ID_LEN;
    uint64_t ov_start   = (buf_off > prot_start) ? buf_off : prot_start;
    uint64_t ov_end     = (buf_off + (uint64_t)buf_len < prot_end)
                          ? (buf_off + (uint64_t)buf_len) : prot_end;

    for (uint64_t pos = ov_start; pos < ov_end; pos++) {
        size_t b_idx = (size_t)(pos - buf_off);
        size_t p_idx = (size_t)(pos - prot_start);
        if (g->captured) {
            buf[b_idx] = g->saved[p_idx];
        } else if (g->force_init) {
            g->saved[p_idx] = buf[b_idx];
            g->captured_mask |= (uint8_t)(1U << p_idx);
        }
    }
}

/* Step 3: After fsync(), pread 0x4480..0x4483 back and verify exact 4-byte match */
static int ddr_id_guard_verify(int dst_fd, const char *dst_dev, const ddr_id_guard_t *g)
{
    uint8_t rb[X2000_DDR_ID_LEN];

    if (!g || !g->active)
        return 0;

    ioctl(dst_fd, BLKFLSBUF, 0);
    posix_fadvise(dst_fd, (off_t)g->rel_offset, X2000_DDR_ID_LEN, POSIX_FADV_DONTNEED);

    if (pread_exact(dst_fd, rb, sizeof(rb), (off_t)g->rel_offset) != 0) {
        fprintf(stderr, "Error: [Trap 4] Post-write pread failed at 0x%llx on %s (%s)\n",
                (unsigned long long)g->rel_offset, dst_dev, strerror(errno));
        return -1;
    }

    uint32_t exp_id = (uint32_t)g->saved[0] | ((uint32_t)g->saved[1] << 8) |
                      ((uint32_t)g->saved[2] << 16) | ((uint32_t)g->saved[3] << 24);
    uint32_t got_id = (uint32_t)rb[0] | ((uint32_t)rb[1] << 8) |
                      ((uint32_t)rb[2] << 16) | ((uint32_t)rb[3] << 24);

    if (memcmp(rb, g->saved, sizeof(rb)) != 0) {
        fprintf(stderr,
                "Error: [Trap 4] burned_ddr_id @ 0x%llx MISMATCH after write on %s! "
                "expected=0x%08x (%02x %02x %02x %02x), got=0x%08x (%02x %02x %02x %02x)\n",
                (unsigned long long)g->rel_offset, dst_dev,
                exp_id, g->saved[0], g->saved[1], g->saved[2], g->saved[3],
                got_id, rb[0], rb[1], rb[2], rb[3]);
        return -1;
    }

    printf("[Trap 4] Preserved burned_ddr_id @ 0x%llx on %s: 0x%08x (%02x %02x %02x %02x) — VERIFIED OK\n",
           (unsigned long long)g->rel_offset, dst_dev,
           got_id, rb[0], rb[1], rb[2], rb[3]);
    return 0;
}

/* --- Slot & Misc Management --- */

static char get_sys_slot(void)
{
    FILE *fp = fopen(PROC_CMDLINE, "r");
    char line[1024];

    if (fp) {
        if (fgets(line, sizeof(line), fp)) {
            fclose(fp);
            if (strstr(line, "slot_suffix=_a") || strstr(line, "ab_slot=a") ||
                strstr(line, "ab_slot=_a") || strstr(line, "PARTLABEL=rootfs_a"))
                return 'A';
            if (strstr(line, "slot_suffix=_b") || strstr(line, "ab_slot=b") ||
                strstr(line, "ab_slot=_b") || strstr(line, "PARTLABEL=rootfs_b"))
                return 'B';

            char root_a_tok[160], root_b_tok[160];
            snprintf(root_a_tok, sizeof(root_a_tok), "root=%s", ROOTFS_A_DEVICE);
            snprintf(root_b_tok, sizeof(root_b_tok), "root=%s", ROOTFS_B_DEVICE);
            if (strstr(line, root_a_tok))
                return 'A';
            if (strstr(line, root_b_tok))
                return 'B';
        } else {
            fclose(fp);
        }
    }

    /* Fallback: inspect /proc/mounts for '/' */
    fp = fopen(PROC_MOUNTS, "r");
    if (fp) {
        while (fgets(line, sizeof(line), fp)) {
            char dev[128] = {0}, mp[128] = {0};
            if (sscanf(line, "%127s %127s", dev, mp) == 2 && strcmp(mp, "/") == 0) {
                if (strcmp(dev, ROOTFS_A_DEVICE) == 0) {
                    fclose(fp);
                    return 'A';
                }
                if (strcmp(dev, ROOTFS_B_DEVICE) == 0) {
                    fclose(fp);
                    return 'B';
                }
            }
        }
        fclose(fp);
    }

    return 0;
}

static char get_inactive_slot(char slot)
{
    return (slot == 'A' || slot == 'a') ? 'B' : 'A';
}

static char normalize_slot_char(char c)
{
    if (c == 'A' || c == 'a')
        return 'A';
    if (c == 'B' || c == 'b')
        return 'B';
    return 0;
}

static char pick_subslot_char(const subslot_meta_t *sub)
{
    if (sub->active_a && sub->bootable_a)
        return 'A';
    if (sub->active_b && sub->bootable_b)
        return 'B';
    if (sub->bootable_a)
        return 'A';
    if (sub->bootable_b)
        return 'B';
    if (sub->successful_b && !sub->successful_a)
        return 'B';
    return 'A';
}

static char get_running_subslot(const char *mount_pt, const char *dev_a, const char *dev_b,
                                const subslot_meta_t *sub)
{
    FILE *fp = fopen(PROC_MOUNTS, "r");
    char line[512];

    if (fp) {
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, mount_pt)) {
                if (strstr(line, dev_a)) {
                    fclose(fp);
                    return 'A';
                }
                if (strstr(line, dev_b)) {
                    fclose(fp);
                    return 'B';
                }
            }
        }
        fclose(fp);
    }
    return pick_subslot_char(sub);
}

static void init_default_misc_for_slot(misc_info_t *m, char running_sys_slot)
{
    memset(m, 0, sizeof(misc_info_t));
    strcpy(m->magic, MISC_MAGIC_STR);
    m->retry_count_a = DEFAULT_RETRY_COUNT;
    m->retry_count_b = DEFAULT_RETRY_COUNT;
    m->struct_version = MISC_STRUCT_VERSION;
    m->sequence_num = 0;

    if (running_sys_slot == 'B') {
        strcpy(m->slot_suffix, "_b");
        m->bootable_b = 1;
        m->successful_b = 1;
        m->active_b = 1;
        m->bootable_a = 0;
        m->last_boot_slot = 'b';
    } else {
        strcpy(m->slot_suffix, "_a");
        m->bootable_a = 1;
        m->successful_a = 1;
        m->active_a = 1;
        m->bootable_b = 0;
        m->last_boot_slot = 'a';
    }
    xota_ensure_subslots_initialized(m);
}

static int misc_write_copy_fd(int fd, off_t offset, const misc_info_t *m)
{
    uint8_t buf[MISC_IO_SIZE];

    memset(buf, 0, sizeof(buf));
    memcpy(buf, m, sizeof(misc_info_t));
    if (pwrite_exact(fd, buf, sizeof(buf), offset) != 0)
        return -1;
    return fsync(fd);
}

static int misc_read_copy_fd(int fd, off_t offset, misc_info_t *m)
{
    uint8_t buf[MISC_IO_SIZE];

    if (pread_exact(fd, buf, sizeof(buf), offset) != 0)
        return -1;
    memcpy(m, buf, sizeof(misc_info_t));
    return 0;
}

static int misc_commit(misc_info_t *m)
{
    int fd = open(MISC_DEVICE, O_RDWR | O_SYNC);
    int bak_err, pri_err;

    if (fd < 0) {
        perror("open misc for commit");
        return -1;
    }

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

    xota_ensure_subslots_initialized(m);
    if (m->app_slot.active_a) {
        m->app_slot.active_a = 1;
        m->app_slot.active_b = 0;
    } else {
        m->app_slot.active_a = 0;
        m->app_slot.active_b = 1;
    }
    if (m->res_slot.active_a) {
        m->res_slot.active_a = 1;
        m->res_slot.active_b = 0;
    } else {
        m->res_slot.active_a = 0;
        m->res_slot.active_b = 1;
    }

    m->struct_version = MISC_STRUCT_VERSION;
    m->sequence_num++;
    m->crc32 = xota_crc32_ieee(m, offsetof(misc_info_t, crc32));

    bak_err = misc_write_copy_fd(fd, MISC_BACKUP_OFFSET, m);
    if (bak_err != 0)
        fprintf(stderr, "Warning: Failed to write backup misc copy\n");

    pri_err = misc_write_copy_fd(fd, MISC_PRIMARY_OFFSET, m);
    if (pri_err != 0)
        fprintf(stderr, "Warning: Failed to write primary misc copy\n");

    close(fd);
    return (bak_err == 0 || pri_err == 0) ? 0 : -1;
}

static int misc_load(misc_info_t *out, int readonly)
{
    int flags = readonly ? O_RDONLY : (O_RDWR | O_SYNC);
    int fd = open(MISC_DEVICE, flags);
    misc_info_t pri, bak;
    int pri_ok = 0, bak_ok = 0;

    if (fd < 0) {
        perror("open misc");
        return -1;
    }

    if (misc_read_copy_fd(fd, MISC_PRIMARY_OFFSET, &pri) == 0)
        pri_ok = xota_misc_validate(&pri);
    if (misc_read_copy_fd(fd, MISC_BACKUP_OFFSET, &bak) == 0)
        bak_ok = xota_misc_validate(&bak);

    if (pri_ok && bak_ok) {
        if ((int32_t)(pri.sequence_num - bak.sequence_num) >= 0) {
            memcpy(out, &pri, sizeof(misc_info_t));
            if (!readonly && memcmp(&pri, &bak, sizeof(misc_info_t)) != 0)
                misc_write_copy_fd(fd, MISC_BACKUP_OFFSET, &pri);
        } else {
            memcpy(out, &bak, sizeof(misc_info_t));
            if (!readonly)
                misc_write_copy_fd(fd, MISC_PRIMARY_OFFSET, &bak);
        }
        xota_ensure_subslots_initialized(out);
        close(fd);
        return 0;
    } else if (pri_ok) {
        memcpy(out, &pri, sizeof(misc_info_t));
        if (!readonly)
            misc_write_copy_fd(fd, MISC_BACKUP_OFFSET, &pri);
        xota_ensure_subslots_initialized(out);
        close(fd);
        return 0;
    } else if (bak_ok) {
        memcpy(out, &bak, sizeof(misc_info_t));
        if (!readonly)
            misc_write_copy_fd(fd, MISC_PRIMARY_OFFSET, &bak);
        xota_ensure_subslots_initialized(out);
        close(fd);
        return 0;
    }

    close(fd);
    return -1;
}

/* --- Image Validation (Raw, Sparse .simg, uImage/xImage, X2000 xboot) --- */

static int validate_sparse_image_file(const char *path, int fd, const struct stat *st,
                                      const char *target_dev, uint64_t max_bytes,
                                      int require_ext4, fs_image_info_t *info)
{
    sparse_header_t hdr;
    uint64_t file_sz = (uint64_t)st->st_size;
    uint64_t dev_cap = 0;

    if (file_sz < sizeof(sparse_header_t)) {
        fprintf(stderr, "Error: Sparse image %s is too small (%llu B)\n",
                path, (unsigned long long)file_sz);
        return -1;
    }
    if (lseek(fd, 0, SEEK_SET) < 0 || read_exact(fd, &hdr, sizeof(hdr)) != 0) {
        fprintf(stderr, "Error: Failed to read sparse header from %s\n", path);
        return -1;
    }

    if (hdr.magic != SPARSE_HEADER_MAGIC) {
        fprintf(stderr, "Error: %s invalid sparse magic 0x%08x\n", path, hdr.magic);
        return -1;
    }
    if (hdr.major_version != SPARSE_MAJOR_VERSION) {
        fprintf(stderr, "Error: %s unsupported sparse major_version=%u (expected %u)\n",
                path, hdr.major_version, SPARSE_MAJOR_VERSION);
        return -1;
    }
    if (hdr.file_hdr_sz < SPARSE_FILE_HDR_MIN_SZ || (uint64_t)hdr.file_hdr_sz > file_sz) {
        fprintf(stderr, "Error: %s invalid sparse file_hdr_sz=%u\n", path, hdr.file_hdr_sz);
        return -1;
    }
    if (hdr.chunk_hdr_sz < SPARSE_CHUNK_HDR_MIN_SZ) {
        fprintf(stderr, "Error: %s invalid sparse chunk_hdr_sz=%u\n", path, hdr.chunk_hdr_sz);
        return -1;
    }
    if (hdr.blk_sz < 4096U || (hdr.blk_sz % 4096U) != 0U) {
        fprintf(stderr, "Error: %s invalid sparse blk_sz=%u (must be >= 4096 and 4KB-aligned)\n",
                path, hdr.blk_sz);
        return -1;
    }
    if (hdr.total_blks == 0U || hdr.total_chunks == 0U) {
        fprintf(stderr, "Error: %s invalid sparse geometry (total_blks=%u, total_chunks=%u)\n",
                path, hdr.total_blks, hdr.total_chunks);
        return -1;
    }

    uint64_t total_out_bytes = (uint64_t)hdr.total_blks * (uint64_t)hdr.blk_sz;
    if (total_out_bytes > (uint64_t)INT64_MAX) {
        fprintf(stderr, "Error: %s unpacked size overflows off_t\n", path);
        return -1;
    }
    if (get_block_device_size(target_dev, &dev_cap) != 0) {
        fprintf(stderr, "Error: Cannot query partition capacity for %s\n", target_dev);
        return -1;
    }
    if (max_bytes > 0 && max_bytes < dev_cap)
        dev_cap = max_bytes;
    if (total_out_bytes > dev_cap) {
        fprintf(stderr, "Error: Sparse image %s unpacked size (%llu B) exceeds %s limit (%llu B)\n",
                path, (unsigned long long)total_out_bytes, target_dev, (unsigned long long)dev_cap);
        return -1;
    }

    if (hdr.file_hdr_sz > sizeof(sparse_header_t)) {
        if (lseek(fd, (off_t)(hdr.file_hdr_sz - sizeof(sparse_header_t)), SEEK_CUR) < 0)
            return -1;
    }

    uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
    if (!buf)
        return -1;

    uint64_t file_pos = (uint64_t)hdr.file_hdr_sz;
    uint64_t out_blks_accum = 0;
    uint32_t written_crc = 0xFFFFFFFFU;
    int saw_superblock = 0;
    uint32_t chunk_idx;

    for (chunk_idx = 0; chunk_idx < hdr.total_chunks; chunk_idx++) {
        sparse_chunk_header_t ch;

        if (file_pos + (uint64_t)hdr.chunk_hdr_sz > file_sz) {
            fprintf(stderr, "Error: %s truncated at chunk %u header\n", path, chunk_idx);
            free(buf);
            return -1;
        }
        if (read_exact(fd, &ch, sizeof(ch)) != 0) {
            fprintf(stderr, "Error: %s unexpected EOF reading chunk %u header\n", path, chunk_idx);
            free(buf);
            return -1;
        }
        if (hdr.chunk_hdr_sz > sizeof(ch)) {
            if (lseek(fd, (off_t)(hdr.chunk_hdr_sz - sizeof(ch)), SEEK_CUR) < 0) {
                free(buf);
                return -1;
            }
        }
        if ((uint64_t)ch.total_sz < (uint64_t)hdr.chunk_hdr_sz ||
            file_pos + (uint64_t)ch.total_sz > file_sz) {
            fprintf(stderr, "Error: %s chunk %u truncated or invalid total_sz=%u\n",
                    path, chunk_idx, ch.total_sz);
            free(buf);
            return -1;
        }

        uint64_t out_offset = out_blks_accum * (uint64_t)hdr.blk_sz;

        switch (ch.chunk_type) {
            case CHUNK_TYPE_RAW: {
                uint64_t payload_bytes = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + payload_bytes) {
                    fprintf(stderr, "Error: %s RAW chunk %u total_sz=%u != expected %llu\n",
                            path, chunk_idx, ch.total_sz,
                            (unsigned long long)((uint64_t)hdr.chunk_hdr_sz + payload_bytes));
                    free(buf);
                    return -1;
                }
                if (out_blks_accum + (uint64_t)ch.chunk_sz > (uint64_t)hdr.total_blks) {
                    fprintf(stderr, "Error: %s chunk %u exceeds total_blks (%u)\n",
                            path, chunk_idx, hdr.total_blks);
                    free(buf);
                    return -1;
                }

                uint64_t rem = payload_bytes;
                int first_block = 1;
                while (rem > 0) {
                    size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                    if (read_exact(fd, buf, step) != 0) {
                        fprintf(stderr, "Error: %s truncated inside RAW chunk %u\n", path, chunk_idx);
                        free(buf);
                        return -1;
                    }
                    if (require_ext4 && first_block && out_offset == 0 && step >= 4096U) {
                        uint16_t ext4_magic = (uint16_t)buf[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB] |
                                              ((uint16_t)buf[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB + 1U] << 8);
                        if (ext4_magic != EXT4_SUPER_MAGIC) {
                            fprintf(stderr, "Error: Sparse image %s payload is not valid ext4 (superblock magic=0x%04x)\n",
                                    path, ext4_magic);
                            free(buf);
                            return -1;
                        }
                        saw_superblock = 1;
                    }
                    first_block = 0;
                    written_crc = xota_crc32_update(written_crc, buf, step);
                    rem -= step;
                }
                out_blks_accum += ch.chunk_sz;
                break;
            }
            case CHUNK_TYPE_FILL: {
                uint8_t fill_bytes[4];
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + 4ULL) {
                    fprintf(stderr, "Error: %s FILL chunk %u invalid total_sz=%u\n",
                            path, chunk_idx, ch.total_sz);
                    free(buf);
                    return -1;
                }
                if (out_blks_accum + (uint64_t)ch.chunk_sz > (uint64_t)hdr.total_blks) {
                    fprintf(stderr, "Error: %s chunk %u exceeds total_blks (%u)\n",
                            path, chunk_idx, hdr.total_blks);
                    free(buf);
                    return -1;
                }
                if (read_exact(fd, fill_bytes, sizeof(fill_bytes)) != 0) {
                    fprintf(stderr, "Error: %s truncated reading FILL chunk %u\n", path, chunk_idx);
                    free(buf);
                    return -1;
                }
                if (require_ext4 && out_offset == 0 && ch.chunk_sz > 0U) {
                    fprintf(stderr, "Error: %s chunk %u uses CHUNK_TYPE_FILL at block 0 (missing ext4 superblock)\n",
                            path, chunk_idx);
                    free(buf);
                    return -1;
                }
                fill_pattern_buffer(buf, IO_CHUNK_SIZE, fill_bytes);
                uint64_t rem = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                while (rem > 0) {
                    size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                    written_crc = xota_crc32_update(written_crc, buf, step);
                    rem -= step;
                }
                out_blks_accum += ch.chunk_sz;
                break;
            }
            case CHUNK_TYPE_DONT_CARE: {
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz) {
                    fprintf(stderr, "Error: %s DONT_CARE chunk %u invalid total_sz=%u\n",
                            path, chunk_idx, ch.total_sz);
                    free(buf);
                    return -1;
                }
                if (out_blks_accum + (uint64_t)ch.chunk_sz > (uint64_t)hdr.total_blks) {
                    fprintf(stderr, "Error: %s chunk %u exceeds total_blks (%u)\n",
                            path, chunk_idx, hdr.total_blks);
                    free(buf);
                    return -1;
                }
                if (require_ext4 && out_offset == 0 && ch.chunk_sz > 0U) {
                    fprintf(stderr, "Error: %s chunk %u uses CHUNK_TYPE_DONT_CARE at block 0 (missing ext4 superblock)\n",
                            path, chunk_idx);
                    free(buf);
                    return -1;
                }
                uint64_t rem = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                if (rem > 0)
                    memset(buf, 0, (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem);
                while (rem > 0) {
                    size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                    written_crc = xota_crc32_update(written_crc, buf, step);
                    rem -= step;
                }
                out_blks_accum += ch.chunk_sz;
                break;
            }
            case CHUNK_TYPE_CRC32: {
                uint8_t crc_bytes[4];
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + 4ULL || ch.chunk_sz != 0U) {
                    fprintf(stderr, "Error: %s CRC32 chunk %u invalid header (total_sz=%u, chunk_sz=%u)\n",
                            path, chunk_idx, ch.total_sz, ch.chunk_sz);
                    free(buf);
                    return -1;
                }
                if (read_exact(fd, crc_bytes, sizeof(crc_bytes)) != 0) {
                    fprintf(stderr, "Error: %s truncated reading CRC32 chunk %u\n", path, chunk_idx);
                    free(buf);
                    return -1;
                }
                uint32_t chunk_crc = (uint32_t)crc_bytes[0] |
                                     ((uint32_t)crc_bytes[1] << 8) |
                                     ((uint32_t)crc_bytes[2] << 16) |
                                     ((uint32_t)crc_bytes[3] << 24);
                uint32_t calc_crc = ~written_crc;
                if (chunk_crc != calc_crc) {
                    fprintf(stderr,
                            "Error: %s sparse CHUNK_TYPE_CRC32 mismatch at chunk %u "
                            "(expected 0x%08x, got 0x%08x)\n",
                            path, chunk_idx, chunk_crc, calc_crc);
                    free(buf);
                    return -1;
                }
                break;
            }
            default:
                fprintf(stderr, "Error: %s chunk %u has unknown chunk_type=0x%04x\n",
                        path, chunk_idx, ch.chunk_type);
                free(buf);
                return -1;
        }

        file_pos += (uint64_t)ch.total_sz;
    }

    free(buf);

    if (out_blks_accum != (uint64_t)hdr.total_blks) {
        fprintf(stderr, "Error: %s sparse block count mismatch (chunks sum=%llu, total_blks=%u)\n",
                path, (unsigned long long)out_blks_accum, hdr.total_blks);
        return -1;
    }
    if (hdr.image_checksum != 0U && hdr.image_checksum != ~written_crc) {
        fprintf(stderr,
                "Error: %s sparse header image_checksum mismatch (expected 0x%08x, got 0x%08x)\n",
                path, hdr.image_checksum, ~written_crc);
        return -1;
    }
    if (require_ext4 && !saw_superblock) {
        fprintf(stderr, "Error: %s missing valid ext4 primary superblock at block 0\n", path);
        return -1;
    }

    memset(info, 0, sizeof(*info));
    info->is_sparse       = 1;
    info->expected_crc    = ~written_crc;
    info->total_out_bytes = total_out_bytes;
    info->file_bytes      = file_sz;
    info->blk_sz          = hdr.blk_sz;
    info->total_blks      = hdr.total_blks;
    info->total_chunks    = hdr.total_chunks;

    printf("  [simg] %s: sparse v%u.%u, %u blks x %u B = %llu B unpacked (%u chunks, CRC32=0x%08x)\n",
           path, hdr.major_version, hdr.minor_version, hdr.total_blks, hdr.blk_sz,
           (unsigned long long)total_out_bytes, hdr.total_chunks, info->expected_crc);
    return 0;
}

static int extract_logical_prefix(int fd, const fs_image_info_t *info,
                                  uint8_t *out_buf, size_t buf_len, size_t *filled_len)
{
    if (!info || !filled_len || (buf_len > 0 && !out_buf))
        return -1;
    *filled_len = 0;

    if (buf_len == 0 || info->total_out_bytes == 0)
        return 0;

    size_t want = buf_len;
    if (info->total_out_bytes < (uint64_t)want)
        want = (size_t)info->total_out_bytes;

    if (!info->is_sparse) {
        if (info->file_bytes > 0 && (uint64_t)want > info->file_bytes)
            return -1;
        if (pread_exact(fd, out_buf, want, 0) != 0)
            return -1;
        *filled_len = want;
        return 0;
    }

    sparse_header_t hdr;
    if (info->file_bytes < (uint64_t)sizeof(hdr))
        return -1;
    if (pread_exact(fd, &hdr, sizeof(hdr), 0) != 0)
        return -1;

    if (hdr.magic != SPARSE_HEADER_MAGIC ||
        hdr.major_version != SPARSE_MAJOR_VERSION ||
        hdr.file_hdr_sz < SPARSE_FILE_HDR_MIN_SZ ||
        (uint64_t)hdr.file_hdr_sz > info->file_bytes ||
        hdr.chunk_hdr_sz < SPARSE_CHUNK_HDR_MIN_SZ ||
        hdr.blk_sz < 4096U || (hdr.blk_sz % 4096U) != 0U ||
        hdr.total_blks == 0U || hdr.total_chunks == 0U) {
        return -1;
    }

    uint64_t total_out = (uint64_t)hdr.total_blks * (uint64_t)hdr.blk_sz;
    if (total_out > (uint64_t)INT64_MAX || total_out != info->total_out_bytes)
        return -1;
    if ((info->blk_sz != 0U && hdr.blk_sz != info->blk_sz) ||
        (info->total_blks != 0U && hdr.total_blks != info->total_blks) ||
        (info->total_chunks != 0U && hdr.total_chunks != info->total_chunks)) {
        return -1;
    }

    uint64_t file_pos = (uint64_t)hdr.file_hdr_sz;
    uint64_t out_pos = 0;
    uint64_t out_blks_accum = 0;
    int full_extract = ((uint64_t)want == total_out);

    for (uint32_t chunk_idx = 0;
         chunk_idx < hdr.total_chunks && (out_pos < (uint64_t)want || full_extract);
         chunk_idx++) {
        sparse_chunk_header_t ch;

        if ((uint64_t)hdr.chunk_hdr_sz > info->file_bytes ||
            file_pos > info->file_bytes - (uint64_t)hdr.chunk_hdr_sz) {
            return -1;
        }
        if (pread_exact(fd, &ch, sizeof(ch), (off_t)file_pos) != 0)
            return -1;
        if ((uint64_t)ch.total_sz < (uint64_t)hdr.chunk_hdr_sz ||
            (uint64_t)ch.total_sz > info->file_bytes - file_pos) {
            return -1;
        }

        uint64_t payload_pos = file_pos + (uint64_t)hdr.chunk_hdr_sz;

        switch (ch.chunk_type) {
            case CHUNK_TYPE_RAW: {
                uint64_t chunk_bytes = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + chunk_bytes)
                    return -1;
                if (out_blks_accum + (uint64_t)ch.chunk_sz > (uint64_t)hdr.total_blks)
                    return -1;
                uint64_t rem_want = (uint64_t)want - out_pos;
                size_t to_copy = (chunk_bytes < rem_want) ? (size_t)chunk_bytes : (size_t)rem_want;
                if (to_copy > 0) {
                    if (pread_exact(fd, out_buf + out_pos, to_copy, (off_t)payload_pos) != 0)
                        return -1;
                    out_pos += to_copy;
                }
                out_blks_accum += (uint64_t)ch.chunk_sz;
                break;
            }
            case CHUNK_TYPE_FILL: {
                uint8_t fill_bytes[4];
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + 4ULL)
                    return -1;
                if (out_blks_accum + (uint64_t)ch.chunk_sz > (uint64_t)hdr.total_blks)
                    return -1;
                if (pread_exact(fd, fill_bytes, sizeof(fill_bytes), (off_t)payload_pos) != 0)
                    return -1;
                uint64_t chunk_bytes = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                uint64_t rem_want = (uint64_t)want - out_pos;
                size_t to_copy = (chunk_bytes < rem_want) ? (size_t)chunk_bytes : (size_t)rem_want;
                if (to_copy > 0) {
                    fill_pattern_buffer(out_buf + out_pos, to_copy, fill_bytes);
                    out_pos += to_copy;
                }
                out_blks_accum += (uint64_t)ch.chunk_sz;
                break;
            }
            case CHUNK_TYPE_DONT_CARE: {
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz)
                    return -1;
                if (out_blks_accum + (uint64_t)ch.chunk_sz > (uint64_t)hdr.total_blks)
                    return -1;
                uint64_t chunk_bytes = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                uint64_t rem_want = (uint64_t)want - out_pos;
                size_t to_copy = (chunk_bytes < rem_want) ? (size_t)chunk_bytes : (size_t)rem_want;
                if (to_copy > 0) {
                    memset(out_buf + out_pos, 0, to_copy);
                    out_pos += to_copy;
                }
                out_blks_accum += (uint64_t)ch.chunk_sz;
                break;
            }
            case CHUNK_TYPE_CRC32: {
                uint8_t crc_bytes[4];
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + 4ULL || ch.chunk_sz != 0U)
                    return -1;
                if (pread_exact(fd, crc_bytes, sizeof(crc_bytes), (off_t)payload_pos) != 0)
                    return -1;
                uint32_t chunk_crc = (uint32_t)crc_bytes[0] |
                                     ((uint32_t)crc_bytes[1] << 8) |
                                     ((uint32_t)crc_bytes[2] << 16) |
                                     ((uint32_t)crc_bytes[3] << 24);
                uint32_t calc_crc = xota_crc32_ieee(out_buf, (size_t)out_pos);
                if (chunk_crc != calc_crc)
                    return -1;
                break;
            }
            default:
                return -1;
        }

        file_pos += (uint64_t)ch.total_sz;
    }

    if (out_pos < (uint64_t)want)
        return -1;
    if (full_extract && hdr.image_checksum != 0U &&
        xota_crc32_ieee(out_buf, (size_t)out_pos) != hdr.image_checksum) {
        return -1;
    }

    *filled_len = (size_t)out_pos;
    return 0;
}

static int buffer_has_mbr_gpt(const uint8_t *buf, size_t len)
{
    if (!buf || len < 0x208U)
        return 0;
    /* Protective MBR 0x55AA at 0x1FE + GPT header "EFI PART" at 0x200 */
    if (buf[0x1FEU] == 0x55U && buf[0x1FFU] == 0xAAU &&
        memcmp(buf + 0x200U, "EFI PART", 8) == 0)
        return 1;
    /* Custom Ingenic MBR marker "INGE" at 0x1B0 or 0x000 + 0x55AA at 0x1FE */
    if (buf[0x1FEU] == 0x55U && buf[0x1FFU] == 0xAAU &&
        (memcmp(buf + 0x1B0U, "INGE", 4) == 0 || memcmp(buf, "INGE", 4) == 0))
        return 1;
    return 0;
}

static int xboot_image_has_mbr_gpt(const char *path)
{
    struct stat st;
    uint8_t head[1024];
    size_t filled = 0;
    fs_image_info_t info;
    int fd;

    if (!path || stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
        return 0;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;

    memset(&info, 0, sizeof(info));
    info.file_bytes = (uint64_t)st.st_size;
    info.total_out_bytes = (uint64_t)st.st_size;

    if (st.st_size >= (off_t)sizeof(sparse_header_t)) {
        sparse_header_t hdr;
        if (pread_exact(fd, &hdr, sizeof(hdr), 0) == 0 &&
            hdr.magic == SPARSE_HEADER_MAGIC) {
            if (hdr.major_version != SPARSE_MAJOR_VERSION ||
                hdr.file_hdr_sz < SPARSE_FILE_HDR_MIN_SZ ||
                (uint64_t)hdr.file_hdr_sz > info.file_bytes ||
                hdr.chunk_hdr_sz < SPARSE_CHUNK_HDR_MIN_SZ ||
                hdr.blk_sz < 4096U || (hdr.blk_sz % 4096U) != 0U ||
                hdr.total_blks == 0U || hdr.total_chunks == 0U) {
                close(fd);
                return 0;
            }
            uint64_t total_out = (uint64_t)hdr.total_blks * (uint64_t)hdr.blk_sz;
            if (total_out > (uint64_t)INT64_MAX) {
                close(fd);
                return 0;
            }
            info.is_sparse = 1;
            info.blk_sz = hdr.blk_sz;
            info.total_blks = hdr.total_blks;
            info.total_chunks = hdr.total_chunks;
            info.total_out_bytes = total_out;
        }
    }

    memset(head, 0, sizeof(head));
    int rc = extract_logical_prefix(fd, &info, head, sizeof(head), &filled);
    close(fd);
    if (rc != 0)
        return 0;

    return buffer_has_mbr_gpt(head, filled);
}

static const char *select_xboot_target_dev(const char *img_path)
{
#ifdef XOTA_HOST_TEST
    const char *env_raw = getenv("XOTA_RAW_MMC_DEVICE");
    if (env_raw && env_raw[0]) {
        if (xboot_image_has_mbr_gpt(img_path))
            return env_raw;
        return XBOOT_DEVICE;
    }
    const char *env_xboot = getenv("XOTA_XBOOT_DEVICE");
    if (!env_xboot || !env_xboot[0])
        env_xboot = getenv("XOTA_FASTBOOT_DEVICE");
    if (env_xboot && env_xboot[0])
        return XBOOT_DEVICE;
#endif
    /*
     * u-boot-with-spl-mbr-gpt.{bin,simg} begins with MBR+GPT (0x0..0x43FF) and SPL @ 0x4400
     * -> must be flashed to raw /dev/mmcblk0 (Trap 4 guard @ 0x4480..0x4483).
     * u-boot-with-spl.{bin,simg} begins directly with SPL (no MBR+GPT)
     * -> flashed to GPT xboot partition /dev/mmcblk0p1 starting @ 0x4400 (Trap 4 guard @ 0x80..0x83).
     */
    if (xboot_image_has_mbr_gpt(img_path))
        return RAW_MMC_DEVICE;
    return XBOOT_DEVICE;
}

static uint64_t xboot_write_limit_bytes(const char *target_dev)
{
    uint64_t limit = XBOOT_MAX_BYTES;
    uint64_t rel_off = 0;

    if (target_dev && is_xboot_target_name_or_dev(NULL, target_dev, &rel_off) &&
        rel_off >= X2000_DDR_ID_OFFSET) {
        /* Cap raw /dev/mmcblk0 xboot writes below the first non-xboot partition (env @ 8 MiB) */
        uint64_t env_start = g_parts[PART_ENV].start_bytes;
        if (env_start > XBOOT_RAW_MIN_BYTES && env_start < limit)
            limit = env_start;
        else if (g_first_gpt_part_bytes > XBOOT_RAW_MIN_BYTES &&
                 g_first_gpt_part_bytes != X2000_XBOOT_GPT_START &&
                 g_first_gpt_part_bytes < limit)
            limit = g_first_gpt_part_bytes;
    }
    return limit;
}

static int target_dev_has_live_gpt(const char *target_dev)
{
    uint8_t disk_hdr[1024];
    uint64_t rel_off = 0;
    int dfd;

    if (!target_dev || !target_dev[0])
        return 0;
    dfd = open(target_dev, O_RDONLY);
    if (dfd >= 0) {
        int ok = (pread_exact(dfd, disk_hdr, sizeof(disk_hdr), 0) == 0 &&
                  buffer_has_mbr_gpt(disk_hdr, sizeof(disk_hdr)));
        close(dfd);
        if (ok)
            return 1;
    }
    if (is_xboot_target_name_or_dev(NULL, target_dev, &rel_off) &&
        rel_off >= X2000_DDR_ID_OFFSET && g_first_gpt_part_bytes > 0) {
        return 1;
    }
    return 0;
}

static int validate_xboot_file(const char *path, const char *target_dev, fs_image_info_t *info)
{
    struct stat st;
    fs_image_info_t local_info;
    uint8_t magic_probe[4];
    uint64_t dev_cap = 0;
    uint64_t rel_off = X2000_DDR_ID_OFFSET;
    uint64_t limit = xboot_write_limit_bytes(target_dev);
    uint64_t min_bytes;

    memset(&local_info, 0, sizeof(local_info));
    is_xboot_target_name_or_dev("xboot", target_dev, &rel_off);
    min_bytes = (rel_off >= X2000_DDR_ID_OFFSET) ? XBOOT_RAW_MIN_BYTES : XBOOT_PART_MIN_BYTES;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(sparse_header_t)) {
        fprintf(stderr, "Error: Invalid X2000 xboot/uboot file %s\n", path);
        return -1;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open xboot");
        return -1;
    }

    if (pread_exact(fd, magic_probe, sizeof(magic_probe), 0) != 0) {
        close(fd);
        return -1;
    }

    uint32_t probe_le = (uint32_t)magic_probe[0] | ((uint32_t)magic_probe[1] << 8) |
                        ((uint32_t)magic_probe[2] << 16) | ((uint32_t)magic_probe[3] << 24);

    if (probe_le == SPARSE_HEADER_MAGIC) {
        if (validate_sparse_image_file(path, fd, &st, target_dev, limit, 0, &local_info) != 0) {
            close(fd);
            return -1;
        }
        if (local_info.total_out_bytes < min_bytes) {
            fprintf(stderr, "Error: Sparse xboot image %s unpacked size (%llu B) < %llu B\n",
                    path, (unsigned long long)local_info.total_out_bytes,
                    (unsigned long long)min_bytes);
            close(fd);
            return -1;
        }
    } else {
        local_info.is_sparse       = 0;
        local_info.total_out_bytes = (uint64_t)st.st_size;
        local_info.file_bytes      = (uint64_t)st.st_size;
    }

    /*
     * Materialize up to XBOOT_VALIDATE_PREFIX_BYTES (512 KiB) of logical unpacked
     * output from offset 0 so both raw and Android sparse (.simg) xboot images undergo
     * the exact same format rejection, MBR+GPT-on-p1 brick guard, and signature checks.
     */
    size_t prefix_cap = (local_info.total_out_bytes > (uint64_t)XBOOT_VALIDATE_PREFIX_BYTES)
                        ? XBOOT_VALIDATE_PREFIX_BYTES : (size_t)local_info.total_out_bytes;
    uint8_t *prefix = (uint8_t *)malloc(prefix_cap);
    if (!prefix) {
        close(fd);
        return -1;
    }

    size_t filled = 0;
    if (extract_logical_prefix(fd, &local_info, prefix, prefix_cap, &filled) != 0 || filled < 4U) {
        fprintf(stderr, "Error: Failed to extract logical prefix from xboot image %s\n", path);
        free(prefix);
        close(fd);
        return -1;
    }

    uint32_t m_le = (uint32_t)prefix[0] | ((uint32_t)prefix[1] << 8) |
                    ((uint32_t)prefix[2] << 16) | ((uint32_t)prefix[3] << 24);
    uint32_t m_be = ((uint32_t)prefix[0] << 24) | ((uint32_t)prefix[1] << 16) |
                    ((uint32_t)prefix[2] << 8) | (uint32_t)prefix[3];

    /* Reject JPEG, uImage/xImage, and ext4 (both raw and sparse-wrapped) */
    if (prefix[0] == 0xFFU && prefix[1] == 0xD8U) {
        fprintf(stderr, "Error: %s is a JPEG image (0xFFD8), not an X2000 bootloader\n", path);
        free(prefix);
        close(fd);
        return -1;
    }
    if (m_le == UIMAGE_MAGIC || m_be == UIMAGE_MAGIC) {
        fprintf(stderr, "Error: %s is a uImage/xImage kernel (magic=0x27051956), not an X2000 bootloader\n", path);
        free(prefix);
        close(fd);
        return -1;
    }
    if (filled >= (size_t)(EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB + 2U)) {
        uint16_t ext4_magic = (uint16_t)prefix[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB] |
                              ((uint16_t)prefix[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB + 1U] << 8);
        if (ext4_magic == EXT4_SUPER_MAGIC) {
            fprintf(stderr, "Error: %s is an ext4 filesystem image (magic=0xEF53), not an X2000 bootloader\n", path);
            free(prefix);
            close(fd);
            return -1;
        }
    }

    /* Prevent flashing MBR+GPT full image (raw or .simg) into offset-0x4400 partition mmcblk0p1 */
    int has_gpt = buffer_has_mbr_gpt(prefix, filled);
    if (rel_off < X2000_DDR_ID_OFFSET && has_gpt) {
        fprintf(stderr,
                "Error: %s contains an MBR+GPT header (u-boot-with-spl-mbr-gpt) "
                "and must be flashed to raw /dev/mmcblk0, NOT partition %s (start=0x%llx)\n",
                path, target_dev, (unsigned long long)(X2000_DDR_ID_OFFSET - rel_off));
        free(prefix);
        close(fd);
        return -1;
    }
    /* Symmetric guard: prevent flashing partition-only SPL image (!has_gpt) to raw /dev/mmcblk0
     * when a live GPT exists, which would clobber LBA 0..33 (MBR + Primary GPT). */
    if (rel_off >= X2000_DDR_ID_OFFSET && !has_gpt && target_dev_has_live_gpt(target_dev)) {
        fprintf(stderr,
                "Error: %s is a partition-only SPL image (no MBR+GPT header) and would overwrite "
                "the live GPT on %s; flash to %s (or use --xboot) instead\n",
                path, target_dev, XBOOT_DEVICE);
        free(prefix);
        close(fd);
        return -1;
    }

    /*
     * Catch images whose logical sector 0 (MBR/GPT or SPL header at offset 0) is completely
     * zeroed (e.g., a sparse image with CHUNK_TYPE_DONT_CARE covering block 0).
     */
    size_t hdr_check_len = (filled < 512U) ? filled : 512U;
    int hdr_nonzero = 0;
    for (size_t i = 0; i < hdr_check_len; i++) {
        if (prefix[i] != 0U) {
            hdr_nonzero = 1;
            break;
        }
    }
    if (!hdr_nonzero) {
        fprintf(stderr,
                "Error: %s has an empty/all-zero bootloader header (first %zu bytes are zero; "
                "missing MBR/GPT or SPL header)\n",
                path, hdr_check_len);
        free(prefix);
        close(fd);
        return -1;
    }

    /*
     * Validate X2000 bootloader markers (u-boot-with-spl-mbr-gpt or u-boot-with-spl):
     * - Ingenic header "INGE" at 0x00, SPL offset 0x100, or custom MBR signature at 0x1B0
     * - Ingenic X2000 MSPL magic "LPSM" at 0x00
     * - Protective MBR 0x55AA at 0x1FE..0x1FF + "EFI PART" at 0x200
     * - "U-Boot " banner inside logical prefix
     */
    int has_inge  = (memcmp(prefix, "INGE", 4) == 0 ||
                     (filled >= 0x104U && memcmp(prefix + 0x100U, "INGE", 4) == 0) ||
                     (filled >= 0x1B4U && memcmp(prefix + 0x1B0U, "INGE", 4) == 0));
    int has_spl   = (memcmp(prefix, "LPSM", 4) == 0);
    int has_uboot = (memmem(prefix, filled, "U-Boot ", 7) != NULL);

    if (!has_inge && !has_spl && !has_gpt && !has_uboot) {
        fprintf(stderr, "Error: %s does not contain a valid X2000 bootloader signature (INGE / SPL / GPT / U-Boot)\n",
                path);
        free(prefix);
        close(fd);
        return -1;
    }

    if (local_info.is_sparse) {
        free(prefix);
        close(fd);
        *info = local_info;
        printf("  [xboot] %s: sparse X2000 bootloader (.simg), %llu B -> %llu B unpacked (CRC32=0x%08x)\n",
               path, (unsigned long long)info->file_bytes,
               (unsigned long long)info->total_out_bytes, info->expected_crc);
        return 0;
    }

    if (local_info.total_out_bytes < min_bytes || local_info.total_out_bytes > limit) {
        fprintf(stderr, "Error: xboot file %s size (%llu B) out of bounds (%llu..%llu B)\n",
                path, (unsigned long long)local_info.total_out_bytes,
                (unsigned long long)min_bytes, (unsigned long long)limit);
        free(prefix);
        close(fd);
        return -1;
    }

    if (get_block_device_size(target_dev, &dev_cap) != 0) {
        fprintf(stderr, "Error: Cannot query capacity for %s\n", target_dev);
        free(prefix);
        close(fd);
        return -1;
    }
    if (local_info.total_out_bytes > dev_cap) {
        fprintf(stderr, "Error: xboot file %s (%llu B) exceeds %s capacity (%llu B)\n",
                path, (unsigned long long)local_info.total_out_bytes,
                target_dev, (unsigned long long)dev_cap);
        free(prefix);
        close(fd);
        return -1;
    }

    uint32_t crc = xota_crc32_update(0xFFFFFFFFU, prefix, filled);
    free(prefix);

    if (local_info.total_out_bytes > (uint64_t)filled) {
        uint8_t *tail_buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
        if (!tail_buf) {
            close(fd);
            return -1;
        }
        uint64_t pos = (uint64_t)filled;
        uint64_t rem = local_info.total_out_bytes - pos;
        while (rem > 0) {
            size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
            if (pread_exact(fd, tail_buf, step, (off_t)pos) != 0) {
                free(tail_buf);
                close(fd);
                return -1;
            }
            crc = xota_crc32_update(crc, tail_buf, step);
            pos += step;
            rem -= step;
        }
        free(tail_buf);
    }
    close(fd);

    local_info.expected_crc = ~crc;
    *info = local_info;

    printf("  [xboot] %s: raw X2000 bootloader, %llu B (CRC32=0x%08x)\n",
           path, (unsigned long long)info->total_out_bytes, info->expected_crc);
    return 0;
}

static int validate_uimage_file(const char *path, const char *target_dev, uint32_t *crc_out, off_t *size_out)
{
    struct stat st;
    uint64_t dev_cap = 0;

    if (stat(path, &st) != 0 || st.st_size <= (off_t)sizeof(uimage_hdr_t)) {
        fprintf(stderr, "Error: Invalid kernel file %s\n", path);
        return -1;
    }
    if (get_block_device_size(target_dev, &dev_cap) != 0) {
        fprintf(stderr, "Error: Cannot query partition capacity for %s\n", target_dev);
        return -1;
    }
    if ((uint64_t)st.st_size > dev_cap || (uint64_t)st.st_size > KERNEL_MAX_BYTES) {
        fprintf(stderr, "Error: Kernel file (%lld B) exceeds limit (cap=%llu B, max=%llu B)\n",
                (long long)st.st_size, (unsigned long long)dev_cap,
                (unsigned long long)KERNEL_MAX_BYTES);
        return -1;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    uimage_hdr_t hdr, hdr_copy;
    if (read_exact(fd, &hdr, sizeof(hdr)) != 0) {
        close(fd);
        return -1;
    }
    if (ntohl(hdr.ih_magic) != UIMAGE_MAGIC) {
        fprintf(stderr, "Error: %s is not a valid uImage/xImage (magic=0x%08x)\n",
                path, ntohl(hdr.ih_magic));
        close(fd);
        return -1;
    }

    memcpy(&hdr_copy, &hdr, sizeof(hdr));
    hdr_copy.ih_hcrc = 0;
    if (xota_crc32_ieee(&hdr_copy, sizeof(hdr_copy)) != ntohl(hdr.ih_hcrc)) {
        fprintf(stderr, "Error: %s uImage/xImage header CRC mismatch\n", path);
        close(fd);
        return -1;
    }

    uint64_t data_size = (uint64_t)ntohl(hdr.ih_size);
    if ((uint64_t)sizeof(uimage_hdr_t) + data_size > (uint64_t)st.st_size) {
        fprintf(stderr, "Error: %s truncated (ih_size=%llu, file=%lld)\n",
                path, (unsigned long long)data_size, (long long)st.st_size);
        close(fd);
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
    if (!buf) {
        close(fd);
        return -1;
    }

    uint32_t file_crc = xota_crc32_update(0xFFFFFFFFU, &hdr, sizeof(hdr));
    uint32_t data_crc = 0xFFFFFFFFU;
    uint64_t data_rem = data_size;
    ssize_t n;

    while ((n = read_eintr(fd, buf, IO_CHUNK_SIZE)) > 0) {
        file_crc = xota_crc32_update(file_crc, buf, (size_t)n);
        if (data_rem > 0) {
            size_t d_chunk = ((uint64_t)n > data_rem) ? (size_t)data_rem : (size_t)n;
            data_crc = xota_crc32_update(data_crc, buf, d_chunk);
            data_rem -= d_chunk;
        }
    }
    free(buf);
    close(fd);

    if (n < 0)
        return -1;
    if (~data_crc != ntohl(hdr.ih_dcrc)) {
        fprintf(stderr, "Error: %s uImage/xImage payload CRC mismatch (expected 0x%08x, got 0x%08x)\n",
                path, ntohl(hdr.ih_dcrc), ~data_crc);
        return -1;
    }

    *crc_out = ~file_crc;
    *size_out = st.st_size;
    return 0;
}

static int validate_fs_or_raw_image_file(const char *path, const char *target_dev,
                                         uint64_t max_bytes, int require_ext4,
                                         fs_image_info_t *info)
{
    struct stat st;
    uint64_t dev_cap = 0;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        fprintf(stderr, "Error: Invalid image file %s\n", path);
        return -1;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open image");
        return -1;
    }

    if (st.st_size >= (off_t)sizeof(sparse_header_t)) {
        uint8_t magic_bytes[4];
        if (read_exact(fd, magic_bytes, sizeof(magic_bytes)) != 0) {
            close(fd);
            return -1;
        }
        uint32_t magic_le = (uint32_t)magic_bytes[0] | ((uint32_t)magic_bytes[1] << 8) |
                            ((uint32_t)magic_bytes[2] << 16) | ((uint32_t)magic_bytes[3] << 24);
        if (magic_le == SPARSE_HEADER_MAGIC) {
            int rc = validate_sparse_image_file(path, fd, &st, target_dev, max_bytes,
                                                require_ext4, info);
            close(fd);
            return rc;
        }
    }

    if (require_ext4 && st.st_size < 4096) {
        fprintf(stderr, "Error: Invalid raw ext4 image file %s (size=%lld B < 4096 B)\n",
                path, (long long)st.st_size);
        close(fd);
        return -1;
    }
    if (get_block_device_size(target_dev, &dev_cap) != 0) {
        fprintf(stderr, "Error: Cannot query partition capacity for %s\n", target_dev);
        close(fd);
        return -1;
    }
    if (max_bytes > 0 && max_bytes < dev_cap)
        dev_cap = max_bytes;
    if ((uint64_t)st.st_size > dev_cap) {
        fprintf(stderr, "Error: Image %s (%lld B) exceeds %s limit (%llu B)\n",
                path, (long long)st.st_size, target_dev, (unsigned long long)dev_cap);
        close(fd);
        return -1;
    }

    if (require_ext4) {
        uint8_t head[2048];
        if (lseek(fd, 0, SEEK_SET) < 0 || read_exact(fd, head, sizeof(head)) != 0) {
            close(fd);
            return -1;
        }
        uint16_t ext4_magic = (uint16_t)head[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB] |
                              ((uint16_t)head[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB + 1U] << 8);
        if (ext4_magic != EXT4_SUPER_MAGIC) {
            fprintf(stderr, "Error: %s is neither Android sparse (0xED26FF3A) nor valid raw ext4 (superblock magic=0x%04x)\n",
                    path, ext4_magic);
            close(fd);
            return -1;
        }
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
    if (!buf) {
        close(fd);
        return -1;
    }
    uint32_t crc = 0xFFFFFFFFU;
    ssize_t n;
    while ((n = read_eintr(fd, buf, IO_CHUNK_SIZE)) > 0)
        crc = xota_crc32_update(crc, buf, (size_t)n);

    free(buf);
    close(fd);
    if (n < 0)
        return -1;

    memset(info, 0, sizeof(*info));
    info->is_sparse       = 0;
    info->expected_crc    = ~crc;
    info->total_out_bytes = (uint64_t)st.st_size;
    info->file_bytes      = (uint64_t)st.st_size;

    printf("  [%s] %s: raw image, %llu B (CRC32=0x%08x)\n",
           require_ext4 ? "ext4" : "raw",
           path, (unsigned long long)info->total_out_bytes, info->expected_crc);
    return 0;
}

static int validate_fs_image_file(const char *path, const char *target_dev, fs_image_info_t *info)
{
    return validate_fs_or_raw_image_file(path, target_dev, 0, 1, info);
}

/* --- Verified Flashing (Raw & Sparse, with Live-Mount & Trap 4 Guards) --- */

static int check_target_not_live_mounted(const char *dst_dev)
{
    const char *mounts_path = PROC_MOUNTS;
    FILE *fp;
    struct stat dst_st;
    char dst_real[PATH_MAX];
    int have_dst_stat, have_dst_real;
    char line[1024];

    if (!dst_dev || !dst_dev[0])
        return 0;

    fp = fopen(mounts_path, "r");
    if (!fp)
        return 0;

    have_dst_stat = (stat(dst_dev, &dst_st) == 0);
    have_dst_real = (realpath(dst_dev, dst_real) != NULL);

    while (fgets(line, sizeof(line), fp)) {
        char fs_spec[512] = {0}, mnt_pt[512] = {0};
        char spec_real[PATH_MAX];
        struct stat spec_st;
        int matched = 0;

        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        if (sscanf(line, "%511s %511s", fs_spec, mnt_pt) != 2)
            continue;

        if (strcmp(fs_spec, dst_dev) == 0) {
            matched = 1;
        } else if (have_dst_real && strcmp(fs_spec, dst_real) == 0) {
            matched = 1;
        } else if (fs_spec[0] == '/') {
            if (realpath(fs_spec, spec_real) != NULL) {
                if (strcmp(spec_real, dst_dev) == 0 ||
                    (have_dst_real && strcmp(spec_real, dst_real) == 0)) {
                    matched = 1;
                }
            }
            if (!matched && have_dst_stat && stat(fs_spec, &spec_st) == 0) {
                if (S_ISBLK(dst_st.st_mode) && S_ISBLK(spec_st.st_mode) &&
                    dst_st.st_rdev == spec_st.st_rdev) {
                    matched = 1;
                } else if (S_ISREG(dst_st.st_mode) && S_ISREG(spec_st.st_mode) &&
                           dst_st.st_dev == spec_st.st_dev &&
                           dst_st.st_ino == spec_st.st_ino) {
                    matched = 1;
                }
            }
            if (!matched && have_dst_stat && S_ISBLK(dst_st.st_mode) &&
                strcmp(fs_spec, "/dev/root") == 0 && strcmp(mnt_pt, "/") == 0) {
                struct stat root_st;
                if (stat("/", &root_st) == 0 && root_st.st_dev == dst_st.st_rdev)
                    matched = 1;
            }
        }

        if (matched) {
            fclose(fp);
            fprintf(stderr,
                    "Error: Refusing to flash %s: target partition is currently mounted at %s (per %s)\n",
                    dst_dev, mnt_pt, mounts_path);
            return -1;
        }
    }

    fclose(fp);
    return 0;
}

static int verify_device_crc(const char *dev_path, off_t total_bytes, uint32_t expected_crc)
{
    int fd = open(dev_path, O_RDONLY);
    if (fd < 0)
        return -1;

    ioctl(fd, BLKFLSBUF, 0);
    posix_fadvise(fd, 0, total_bytes, POSIX_FADV_DONTNEED);
    uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
    if (!buf) {
        close(fd);
        return -1;
    }

    uint32_t crc = 0xFFFFFFFFU;
    off_t remaining = total_bytes;
    while (remaining > 0) {
        size_t to_read = (remaining > (off_t)IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)remaining;
        ssize_t n = read_eintr(fd, buf, to_read);
        if (n <= 0) {
            free(buf);
            close(fd);
            return -1;
        }
        crc = xota_crc32_update(crc, buf, (size_t)n);
        remaining -= n;
    }
    free(buf);
    close(fd);

    crc = ~crc;
    if (crc != expected_crc) {
        fprintf(stderr, "Error: Readback CRC mismatch on %s (expected 0x%08x, got 0x%08x)\n",
                dev_path, expected_crc, crc);
        return -1;
    }
    return 0;
}

static int flash_sparse_partition_verified(const char *dst_dev, const char *src_path,
                                           const fs_image_info_t *info,
                                           int superblock_last, ddr_id_guard_t *guard)
{
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) {
        perror("open sparse source image");
        return -1;
    }
    int dst_flags = (guard && guard->active) ? O_RDWR : O_WRONLY;
    int dst_fd = open(dst_dev, dst_flags);
    if (dst_fd < 0) {
        perror("open destination device");
        close(src_fd);
        return -1;
    }

    if (ddr_id_guard_prepare(dst_fd, dst_dev, info->total_out_bytes, guard) != 0) {
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    sparse_header_t hdr;
    if (read_exact(src_fd, &hdr, sizeof(hdr)) != 0 ||
        hdr.magic != SPARSE_HEADER_MAGIC ||
        hdr.blk_sz != info->blk_sz ||
        hdr.total_blks != info->total_blks ||
        hdr.total_chunks != info->total_chunks) {
        fprintf(stderr, "Error: Sparse header mismatch on %s\n", src_path);
        close(src_fd);
        close(dst_fd);
        return -1;
    }
    if (hdr.file_hdr_sz > sizeof(hdr)) {
        if (lseek(src_fd, (off_t)(hdr.file_hdr_sz - sizeof(hdr)), SEEK_CUR) < 0) {
            close(src_fd);
            close(dst_fd);
            return -1;
        }
    }

    uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
    if (!buf) {
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    uint8_t first_4k[4096];
    int have_first_4k = 0;

    if (superblock_last) {
        memset(buf, 0, 4096);
        ddr_id_guard_splice(guard, buf, 0, 4096);
        if (pwrite_exact(dst_fd, buf, 4096, 0) != 0 || fsync(dst_fd) != 0) {
            fprintf(stderr, "Error: Failed to invalidate primary superblock on %s\n", dst_dev);
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
    }

    uint64_t out_offset = 0;
    uint32_t raw_crc = 0xFFFFFFFFU;
    uint32_t written_crc = 0xFFFFFFFFU;
    uint32_t chunk_idx;

    for (chunk_idx = 0; chunk_idx < hdr.total_chunks; chunk_idx++) {
        sparse_chunk_header_t ch;
        if (read_exact(src_fd, &ch, sizeof(ch)) != 0) {
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
        if (hdr.chunk_hdr_sz > sizeof(ch)) {
            if (lseek(src_fd, (off_t)(hdr.chunk_hdr_sz - sizeof(ch)), SEEK_CUR) < 0) {
                free(buf);
                close(src_fd);
                close(dst_fd);
                return -1;
            }
        }

        switch (ch.chunk_type) {
            case CHUNK_TYPE_RAW: {
                uint64_t rem = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + rem ||
                    out_offset + rem > info->total_out_bytes) {
                    free(buf);
                    close(src_fd);
                    close(dst_fd);
                    return -1;
                }
                if (superblock_last && out_offset == 0 && rem >= sizeof(first_4k)) {
                    if (read_exact(src_fd, first_4k, sizeof(first_4k)) != 0) {
                        free(buf);
                        close(src_fd);
                        close(dst_fd);
                        return -1;
                    }
                    raw_crc = xota_crc32_update(raw_crc, first_4k, sizeof(first_4k));
                    ddr_id_guard_splice(guard, first_4k, 0, sizeof(first_4k));
                    written_crc = xota_crc32_update(written_crc, first_4k, sizeof(first_4k));
                    have_first_4k = 1;
                    out_offset += sizeof(first_4k);
                    rem -= sizeof(first_4k);
                }
                while (rem > 0) {
                    size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                    if (read_exact(src_fd, buf, step) != 0) {
                        free(buf);
                        close(src_fd);
                        close(dst_fd);
                        return -1;
                    }
                    raw_crc = xota_crc32_update(raw_crc, buf, step);
                    ddr_id_guard_splice(guard, buf, out_offset, step);
                    if (pwrite_exact(dst_fd, buf, step, (off_t)out_offset) != 0) {
                        fprintf(stderr, "Error: Sparse write failure on %s at offset %llu\n",
                                dst_dev, (unsigned long long)out_offset);
                        free(buf);
                        close(src_fd);
                        close(dst_fd);
                        return -1;
                    }
                    written_crc = xota_crc32_update(written_crc, buf, step);
                    out_offset += step;
                    rem -= step;
                }
                break;
            }
            case CHUNK_TYPE_FILL: {
                uint8_t fill_bytes[4];
                uint64_t rem = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + 4ULL ||
                    out_offset + rem > info->total_out_bytes ||
                    read_exact(src_fd, fill_bytes, sizeof(fill_bytes)) != 0) {
                    free(buf);
                    close(src_fd);
                    close(dst_fd);
                    return -1;
                }
                fill_pattern_buffer(buf, IO_CHUNK_SIZE, fill_bytes);
                if (superblock_last && out_offset == 0 && rem >= sizeof(first_4k)) {
                    memcpy(first_4k, buf, sizeof(first_4k));
                    raw_crc = xota_crc32_update(raw_crc, first_4k, sizeof(first_4k));
                    ddr_id_guard_splice(guard, first_4k, 0, sizeof(first_4k));
                    written_crc = xota_crc32_update(written_crc, first_4k, sizeof(first_4k));
                    have_first_4k = 1;
                    out_offset += sizeof(first_4k);
                    rem -= sizeof(first_4k);
                }
                while (rem > 0) {
                    size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                    raw_crc = xota_crc32_update(raw_crc, buf, step);
                    int overlapped = ddr_id_guard_overlaps(guard, out_offset, step);
                    if (overlapped)
                        ddr_id_guard_splice(guard, buf, out_offset, step);
                    if (pwrite_exact(dst_fd, buf, step, (off_t)out_offset) != 0) {
                        fprintf(stderr, "Error: Sparse FILL write failure on %s at offset %llu\n",
                                dst_dev, (unsigned long long)out_offset);
                        free(buf);
                        close(src_fd);
                        close(dst_fd);
                        return -1;
                    }
                    written_crc = xota_crc32_update(written_crc, buf, step);
                    if (overlapped)
                        fill_pattern_buffer(buf, step, fill_bytes);
                    out_offset += step;
                    rem -= step;
                }
                break;
            }
            case CHUNK_TYPE_DONT_CARE: {
                uint64_t cur_off = out_offset;
                uint64_t span_bytes = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz ||
                    cur_off + span_bytes > info->total_out_bytes) {
                    free(buf);
                    close(src_fd);
                    close(dst_fd);
                    return -1;
                }
                if (superblock_last && cur_off == 0 && span_bytes >= sizeof(first_4k)) {
                    memset(first_4k, 0, sizeof(first_4k));
                    raw_crc = xota_crc32_update(raw_crc, first_4k, sizeof(first_4k));
                    ddr_id_guard_splice(guard, first_4k, 0, sizeof(first_4k));
                    written_crc = xota_crc32_update(written_crc, first_4k, sizeof(first_4k));
                    have_first_4k = 1;
                    cur_off += sizeof(first_4k);
                    span_bytes -= sizeof(first_4k);
                }
                if (span_bytes > 0) {
                    int span_overlaps_ddr = ddr_id_guard_overlaps(guard, cur_off, span_bytes);
                    uint64_t range[2] = { cur_off, span_bytes };
                    /*
                     * Never call BLKZEROOUT across the Trap 4 burned_ddr_id region;
                     * write zeroed buffers with preserved burned_ddr_id spliced in instead.
                     */
                    if (!span_overlaps_ddr && ioctl(dst_fd, BLKZEROOUT, range) == 0) {
                        size_t zlen = (span_bytes > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)span_bytes;
                        memset(buf, 0, zlen);
                        uint64_t rem = span_bytes;
                        while (rem > 0) {
                            size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                            raw_crc = xota_crc32_update(raw_crc, buf, step);
                            written_crc = xota_crc32_update(written_crc, buf, step);
                            rem -= step;
                        }
                    } else {
                        size_t zlen = (span_bytes > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)span_bytes;
                        memset(buf, 0, zlen);
                        uint64_t rem = span_bytes;
                        uint64_t write_off = cur_off;
                        while (rem > 0) {
                            size_t step = (rem > IO_CHUNK_SIZE) ? IO_CHUNK_SIZE : (size_t)rem;
                            raw_crc = xota_crc32_update(raw_crc, buf, step);
                            int ov = ddr_id_guard_overlaps(guard, write_off, step);
                            if (ov)
                                ddr_id_guard_splice(guard, buf, write_off, step);
                            if (pwrite_exact(dst_fd, buf, step, (off_t)write_off) != 0) {
                                fprintf(stderr, "Error: Sparse DONT_CARE write failure on %s at offset %llu\n",
                                        dst_dev, (unsigned long long)write_off);
                                free(buf);
                                close(src_fd);
                                close(dst_fd);
                                return -1;
                            }
                            written_crc = xota_crc32_update(written_crc, buf, step);
                            if (ov)
                                memset(buf, 0, step);
                            write_off += step;
                            rem -= step;
                        }
                    }
                }
                out_offset = cur_off + span_bytes;
                break;
            }
            case CHUNK_TYPE_CRC32: {
                uint8_t crc_bytes[4];
                if ((uint64_t)ch.total_sz != (uint64_t)hdr.chunk_hdr_sz + 4ULL ||
                    ch.chunk_sz != 0U ||
                    read_exact(src_fd, crc_bytes, sizeof(crc_bytes)) != 0) {
                    free(buf);
                    close(src_fd);
                    close(dst_fd);
                    return -1;
                }
                uint32_t chunk_crc = (uint32_t)crc_bytes[0] |
                                     ((uint32_t)crc_bytes[1] << 8) |
                                     ((uint32_t)crc_bytes[2] << 16) |
                                     ((uint32_t)crc_bytes[3] << 24);
                uint32_t calc_raw_crc = ~raw_crc;
                if (chunk_crc != calc_raw_crc) {
                    fprintf(stderr,
                            "Error: %s sparse CHUNK_TYPE_CRC32 mismatch during flash at chunk %u "
                            "(expected 0x%08x, got 0x%08x)\n",
                            src_path, chunk_idx, chunk_crc, calc_raw_crc);
                    free(buf);
                    close(src_fd);
                    close(dst_fd);
                    return -1;
                }
                break;
            }
            default:
                free(buf);
                close(src_fd);
                close(dst_fd);
                return -1;
        }
    }

    if (hdr.image_checksum != 0U && hdr.image_checksum != ~raw_crc) {
        fprintf(stderr,
                "Error: %s sparse header image_checksum mismatch during flash "
                "(expected 0x%08x, got 0x%08x)\n",
                src_path, hdr.image_checksum, ~raw_crc);
        free(buf);
        close(src_fd);
        close(dst_fd);
        return -1;
    }
    if (~raw_crc != info->expected_crc) {
        fprintf(stderr,
                "Error: %s sparse unpacked CRC32 changed during flash "
                "(expected 0x%08x, got 0x%08x)\n",
                src_path, info->expected_crc, ~raw_crc);
        free(buf);
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    if ((superblock_last && !have_first_4k) || out_offset != info->total_out_bytes || fsync(dst_fd) != 0) {
        free(buf);
        close(src_fd);
        close(dst_fd);
        return -1;
    }

#ifdef XOTA_HOST_TEST
    if (superblock_last && getenv("XOTA_TEST_ABORT_BEFORE_SUPERBLOCK") != NULL) {
        fprintf(stderr, "XOTA_HOST_TEST: Simulated power loss before final 4KB superblock commit\n");
        free(buf);
        close(src_fd);
        close(dst_fd);
        return -1;
    }
#endif

    if (superblock_last) {
        if (pwrite_exact(dst_fd, first_4k, sizeof(first_4k), 0) != 0 || fsync(dst_fd) != 0) {
            fprintf(stderr, "Error: Failed to commit final superblock on %s\n", dst_dev);
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
    }

    int ddr_rc = ddr_id_guard_verify(dst_fd, dst_dev, guard);
    free(buf);
    close(src_fd);
    close(dst_fd);
    if (ddr_rc != 0)
        return -1;

    uint32_t expected_crc = (guard && guard->active) ? ~written_crc : info->expected_crc;
    return verify_device_crc(dst_dev, (off_t)info->total_out_bytes, expected_crc);
}

static int flash_partition_verified(const char *dst_dev, const char *src_path,
                                    int superblock_last, uint32_t expected_crc,
                                    off_t total_size, ddr_id_guard_t *guard)
{
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) {
        perror("open source image");
        return -1;
    }
    int dst_flags = (guard && guard->active) ? O_RDWR : O_WRONLY;
    int dst_fd = open(dst_dev, dst_flags);
    if (dst_fd < 0) {
        perror("open destination device");
        close(src_fd);
        return -1;
    }

    if (ddr_id_guard_prepare(dst_fd, dst_dev, (uint64_t)total_size, guard) != 0) {
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SIZE);
    if (!buf) {
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    uint8_t first_4k[4096];
    off_t offset = 0;
    uint32_t written_crc = 0xFFFFFFFFU;

    if (superblock_last && total_size > 4096) {
        if (pread_exact(src_fd, first_4k, sizeof(first_4k), 0) != 0) {
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
        ddr_id_guard_splice(guard, first_4k, 0, sizeof(first_4k));
        written_crc = xota_crc32_update(written_crc, first_4k, sizeof(first_4k));

        memset(buf, 0, 4096);
        ddr_id_guard_splice(guard, buf, 0, 4096);
        if (pwrite_exact(dst_fd, buf, 4096, 0) != 0 || fsync(dst_fd) != 0) {
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
        offset = 4096;
        if (lseek(src_fd, 4096, SEEK_SET) < 0) {
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
    }

    ssize_t n;
    while ((n = read_eintr(src_fd, buf, IO_CHUNK_SIZE)) > 0) {
        ddr_id_guard_splice(guard, buf, (uint64_t)offset, (size_t)n);
        if (pwrite_exact(dst_fd, buf, (size_t)n, offset) != 0) {
            fprintf(stderr, "Error: Write failure on %s at offset %lld\n", dst_dev, (long long)offset);
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
        written_crc = xota_crc32_update(written_crc, buf, (size_t)n);
        offset += n;
    }
    if (n < 0 || fsync(dst_fd) != 0) {
        free(buf);
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    if (superblock_last && total_size > 4096) {
        if (pwrite_exact(dst_fd, first_4k, sizeof(first_4k), 0) != 0 ||
            fsync(dst_fd) != 0) {
            free(buf);
            close(src_fd);
            close(dst_fd);
            return -1;
        }
    }

    int ddr_rc = ddr_id_guard_verify(dst_fd, dst_dev, guard);
    free(buf);
    close(src_fd);
    close(dst_fd);
    if (ddr_rc != 0)
        return -1;

    uint32_t verify_crc = (guard && guard->active) ? ~written_crc : expected_crc;
    return verify_device_crc(dst_dev, total_size, verify_crc);
}

static int flash_fs_image_verified(const char *domain_label, const char *dst_dev,
                                   const char *src_path, const fs_image_info_t *info)
{
    if (check_target_not_live_mounted(dst_dev) != 0)
        return -1;
    if (info->is_sparse) {
        printf("Flashing %s sparse image (.simg) to %s (%llu B -> %llu B unpacked, %u chunks, superblock-last)...\n",
               domain_label, dst_dev,
               (unsigned long long)info->file_bytes,
               (unsigned long long)info->total_out_bytes,
               info->total_chunks);
        return flash_sparse_partition_verified(dst_dev, src_path, info, 1, NULL);
    }

    printf("Flashing %s raw ext4 image to %s (%llu bytes, superblock-last)...\n",
           domain_label, dst_dev, (unsigned long long)info->total_out_bytes);
    return flash_partition_verified(dst_dev, src_path, 1, info->expected_crc,
                                    (off_t)info->total_out_bytes, NULL);
}

static int flash_xboot_verified(const char *dst_dev, const char *src_path,
                                const fs_image_info_t *info, int force_init_ddr_id)
{
    ddr_id_guard_t guard;

    if (check_target_not_live_mounted(dst_dev) != 0)
        return -1;

    ddr_id_guard_init(&guard, "xboot", dst_dev, force_init_ddr_id);
    if (info->is_sparse) {
        printf("Flashing X2000 xboot sparse image (.simg) to %s (%llu B -> %llu B, Trap 4 guarded)...\n",
               dst_dev, (unsigned long long)info->file_bytes,
               (unsigned long long)info->total_out_bytes);
        return flash_sparse_partition_verified(dst_dev, src_path, info, 0, &guard);
    }

    printf("Flashing X2000 xboot raw image to %s (%llu bytes, Trap 4 guarded)...\n",
           dst_dev, (unsigned long long)info->total_out_bytes);
    return flash_partition_verified(dst_dev, src_path, 0, info->expected_crc,
                                    (off_t)info->total_out_bytes, &guard);
}

static int flash_generic_target(const char *target_arg, const char *img_path,
                                int force_init_ddr_id)
{
    const char *dst_dev = target_arg;
    const char *part_name = NULL;
    int pid = match_partname_to_id(target_arg);
    ddr_id_guard_t guard;
    fs_image_info_t info;
    uint64_t limit = 0;

    if (pid >= 0 && pid < PART_COUNT) {
        dst_dev = part_dev((part_id_t)pid);
        part_name = g_part_canonical[pid];
    } else if (dst_dev && dst_dev[0]) {
        for (int i = 0; i < PART_COUNT; i++) {
            if (paths_refer_to_same_target(dst_dev, g_parts[i].dev_path)) {
                pid = i;
                part_name = g_part_canonical[i];
                break;
            }
        }
    }

    if (check_target_not_live_mounted(dst_dev) != 0)
        return -1;

    ddr_id_guard_init(&guard, part_name ? part_name : target_arg, dst_dev, force_init_ddr_id);
    if (guard.active) {
        limit = xboot_write_limit_bytes(dst_dev);
        if (validate_xboot_file(img_path, dst_dev, &info) != 0)
            return -1;
        return flash_xboot_verified(dst_dev, img_path, &info, force_init_ddr_id);
    }

    int is_ext4_part = (pid == PART_ROOTFS_A || pid == PART_ROOTFS_B ||
                        pid == PART_APP_A || pid == PART_APP_B ||
                        pid == PART_RES_A || pid == PART_RES_B ||
                        pid == PART_MANUF || pid == PART_REFACTORY);

    if (validate_fs_or_raw_image_file(img_path, dst_dev, limit, is_ext4_part, &info) != 0)
        return -1;

    if (info.is_sparse) {
        printf("Flashing sparse image (.simg) to %s (%llu B -> %llu B)...\n",
               dst_dev, (unsigned long long)info.file_bytes,
               (unsigned long long)info.total_out_bytes);
        return flash_sparse_partition_verified(dst_dev, img_path, &info, is_ext4_part, NULL);
    }

    printf("Flashing raw image to %s (%llu bytes)...\n",
           dst_dev, (unsigned long long)info.total_out_bytes);
    return flash_partition_verified(dst_dev, img_path, is_ext4_part, info.expected_crc,
                                    (off_t)info.total_out_bytes, NULL);
}

static int flash_logo_partition(const char *jpeg_path)
{
    struct stat st;
    if (check_target_not_live_mounted(LOGO_DEVICE) != 0)
        return -1;
    if (stat(jpeg_path, &st) != 0 || st.st_size < 128 || st.st_size > (off_t)LOGO_PARTITION_BYTES) {
        fprintf(stderr, "Error: Logo file %s invalid size (must be between 128 and %u bytes)\n",
                jpeg_path, LOGO_PARTITION_BYTES);
        return -1;
    }

    uint8_t *img = (uint8_t *)calloc(1, LOGO_PARTITION_BYTES);
    if (!img)
        return -1;

    int lfd = open(jpeg_path, O_RDONLY);
    if (lfd < 0) {
        perror("open logo");
        free(img);
        return -1;
    }
    if (read_exact(lfd, img, (size_t)st.st_size) != 0) {
        close(lfd);
        free(img);
        return -1;
    }
    close(lfd);

    if (img[0] != 0xFF || img[1] != 0xD8) {
        fprintf(stderr, "Error: %s is not a valid JPEG (missing SOI 0xFFD8)\n", jpeg_path);
        free(img);
        return -1;
    }
    if (img[st.st_size - 2] != 0xFF || img[st.st_size - 1] != 0xD9) {
        fprintf(stderr, "Error: %s is missing trailing EOI marker (0xFFD9)\n", jpeg_path);
        free(img);
        return -1;
    }

    int found_sof0 = 0;
    uint16_t width = 0, height = 0;
    size_t pos = 2;
    while (pos + 4 < (size_t)st.st_size) {
        if (img[pos] != 0xFF) {
            pos++;
            continue;
        }
        while (pos < (size_t)st.st_size && img[pos] == 0xFF)
            pos++;
        if (pos >= (size_t)st.st_size)
            break;
        uint8_t marker = img[pos++];
        if (marker == 0xD8 || marker == 0xD9 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
            continue;
        if (marker == 0xDA)
            break;
        if (pos + 2 > (size_t)st.st_size)
            break;
        uint16_t seg_len = ((uint16_t)img[pos] << 8) | img[pos + 1];
        if (seg_len < 2 || pos + seg_len > (size_t)st.st_size)
            break;
        if (marker == 0xC2) {
            fprintf(stderr, "Error: Progressive JPEG (SOF2) is not supported; use Baseline JPEG\n");
            free(img);
            return -1;
        }
        if (marker == 0xC0 && seg_len >= 7) {
            found_sof0 = 1;
            height = ((uint16_t)img[pos + 3] << 8) | img[pos + 4];
            width  = ((uint16_t)img[pos + 5] << 8) | img[pos + 6];
            break;
        }
        pos += seg_len;
    }

    if (!found_sof0 || width == 0 || height == 0 || width > 1920 || height > 1080) {
        fprintf(stderr, "Error: Logo JPEG must be valid Baseline SOF0 <= 1920x1080 (got sof0=%d, %ux%u)\n",
                found_sof0, width, height);
        free(img);
        return -1;
    }
    if (!((width == 1440 && height == 1080) || (width == 960 && height == 720))) {
        fprintf(stderr, "Warning: Logo dimensions %ux%u (expected 1440x1080 or 960x720 for SY049)\n",
                width, height);
    }

    uint32_t expected_crc = xota_crc32_ieee(img, LOGO_PARTITION_BYTES);

    int dst_fd = open(LOGO_DEVICE, O_WRONLY);
    if (dst_fd < 0) {
        perror("open logo partition");
        free(img);
        return -1;
    }
    int write_rc = pwrite_exact(dst_fd, img, LOGO_PARTITION_BYTES, 0);
    int sync_rc = fsync(dst_fd);
    close(dst_fd);
    free(img);

    if (write_rc != 0 || sync_rc != 0) {
        fprintf(stderr, "Error: Incomplete write to %s\n", LOGO_DEVICE);
        return -1;
    }
    if (verify_device_crc(LOGO_DEVICE, LOGO_PARTITION_BYTES, expected_crc) != 0)
        return -1;

    printf("Logo flashed and verified successfully to %s (%lld bytes, %ux%u, padded to 2MB)\n",
           LOGO_DEVICE, (long long)st.st_size, width, height);
    return 0;
}

static int boot_check_subslot(subslot_meta_t *sub, const char *domain_name, int *modified)
{
    char s = pick_subslot_char(sub);
    uint8_t succ = (s == 'A') ? sub->successful_a : sub->successful_b;
    uint8_t att  = (s == 'A') ? sub->boot_attempts_a : sub->boot_attempts_b;
    uint8_t other_boot = (s == 'A') ? sub->bootable_b : sub->bootable_a;

    if (!succ) {
        if (att >= AB_MAX_TRIES) {
            fprintf(stderr, "xota: Unconfirmed %s slot %c exceeded max tries (%u >= %u)\n",
                    domain_name, s, att, AB_MAX_TRIES);
            if (other_boot) {
                if (s == 'A') {
                    sub->bootable_a = 0;
                    sub->active_a = 0;
                    sub->boot_attempts_a = 0;
                    sub->active_b = 1;
                } else {
                    sub->bootable_b = 0;
                    sub->active_b = 0;
                    sub->boot_attempts_b = 0;
                    sub->active_a = 1;
                }
                *modified = 1;
                s = pick_subslot_char(sub);
                succ = (s == 'A') ? sub->successful_a : sub->successful_b;
                fprintf(stderr, "xota: Switched %s to fallback slot %c\n", domain_name, s);
            }
        }
        if (!succ) {
            if (s == 'A' && sub->boot_attempts_a < AB_MAX_TRIES)
                sub->boot_attempts_a++;
            else if (s == 'B' && sub->boot_attempts_b < AB_MAX_TRIES)
                sub->boot_attempts_b++;
            sub->last_slot = (s == 'A') ? 'a' : 'b';
            *modified = 1;
        }
    }
    return 0;
}

static int rollback_subslot(subslot_meta_t *sub, char cur, const char *domain_name)
{
    uint8_t other_boot = (cur == 'A') ? sub->bootable_b : sub->bootable_a;
    if (!other_boot) {
        fprintf(stderr, "Error: Fallback %s slot is not bootable; refusing rollback\n", domain_name);
        return -1;
    }
    if (cur == 'A') {
        sub->bootable_a = 0;
        sub->successful_a = 0;
        sub->active_a = 0;
        sub->boot_attempts_a = 0;
        sub->active_b = 1;
        sub->boot_attempts_b = 0;
    } else {
        sub->bootable_b = 0;
        sub->successful_b = 0;
        sub->active_b = 0;
        sub->boot_attempts_b = 0;
        sub->active_a = 1;
        sub->boot_attempts_a = 0;
    }
    printf("Rolled back %s from slot %c to slot %c\n", domain_name, cur, get_inactive_slot(cur));
    return 0;
}

static int switch_subslot(subslot_meta_t *sub, char dst_slot, const char *domain_name, int force)
{
    uint8_t target_boot = (dst_slot == 'A') ? sub->bootable_a : sub->bootable_b;
    if (!target_boot && !force) {
        fprintf(stderr, "Error: Target %s slot %c is not bootable (use --force to override)\n",
                domain_name, dst_slot);
        return -1;
    }
    if (dst_slot == 'A') {
        if (force)
            sub->bootable_a = 1;
        sub->successful_a = 0;
        sub->active_a = 1;
        sub->active_b = 0;
        sub->boot_attempts_a = 0;
    } else {
        if (force)
            sub->bootable_b = 1;
        sub->successful_b = 0;
        sub->active_b = 1;
        sub->active_a = 0;
        sub->boot_attempts_b = 0;
    }
    printf("Switched %s active slot to %c (successful=0, attempts=0)\n", domain_name, dst_slot);
    return 0;
}

static void print_slot_info(const misc_info_t *misc, char sys_cur, char app_cur, char res_cur)
{
    printf("Active Combination: System=%c, App=%c, Resource=%c\n", sys_cur, app_cur, res_cur);
    printf("  System (%c):   kernel=%s, rootfs=%s (/)\n",
           sys_cur,
           (sys_cur == 'A') ? KERNEL_A_DEVICE : KERNEL_B_DEVICE,
           (sys_cur == 'A') ? ROOTFS_A_DEVICE : ROOTFS_B_DEVICE);
    printf("  App (%c):      app=%s (/app)\n",
           app_cur, (app_cur == 'A') ? APP_A_DEVICE : APP_B_DEVICE);
    printf("  Resource (%c): resource=%s (/resource)\n",
           res_cur, (res_cur == 'A') ? RES_A_DEVICE : RES_B_DEVICE);
    printf("  Boot/Meta:    xboot=%s (Trap4 @ 0x%llx), env=%s, logo=%s, misc=%s\n",
           XBOOT_DEVICE,
           (unsigned long long)(X2000_DDR_ID_OFFSET - g_parts[PART_XBOOT].start_bytes),
           ENV_DEVICE, LOGO_DEVICE, MISC_DEVICE);
    printf("  Shared:       manufacturer=%s, refactory=%s, userdata=%s\n\n",
           MANUF_DEVICE, REFACTORY_DEVICE, USERDATA_DEVICE);

    printf("Misc partition info (%s):\n", MISC_DEVICE);
    printf("  Magic: %.16s\n", misc->magic);
    printf("  Struct version: 0x%08x\n", misc->struct_version);
    printf("  Sequence num: %u\n", misc->sequence_num);
    printf("  CRC32: 0x%08x\n", misc->crc32);
    printf("  Active slot: %.32s\n", misc->slot_suffix);
    printf("  Last boot slot: %c\n", misc->last_boot_slot ? (char)misc->last_boot_slot : '?');
    printf("  OTA in progress: %d\n\n", misc->ota_in_progress);

    printf("Slot A (System):\n");
    printf("  Bootable: %d\n  Successful: %d\n  Active: %d\n  Retry count: %d\n  Boot attempts: %d\n\n",
           misc->bootable_a, misc->successful_a, misc->active_a, misc->retry_count_a, misc->boot_attempts_a);
    printf("Slot B (System):\n");
    printf("  Bootable: %d\n  Successful: %d\n  Active: %d\n  Retry count: %d\n  Boot attempts: %d\n\n",
           misc->bootable_b, misc->successful_b, misc->active_b, misc->retry_count_b, misc->boot_attempts_b);

    printf("App Subslot:\n");
    printf("  A: bootable=%d, successful=%d, active=%d, attempts=%d\n",
           misc->app_slot.bootable_a, misc->app_slot.successful_a,
           misc->app_slot.active_a, misc->app_slot.boot_attempts_a);
    printf("  B: bootable=%d, successful=%d, active=%d, attempts=%d\n\n",
           misc->app_slot.bootable_b, misc->app_slot.successful_b,
           misc->app_slot.active_b, misc->app_slot.boot_attempts_b);

    printf("Resource Subslot:\n");
    printf("  A: bootable=%d, successful=%d, active=%d, attempts=%d\n",
           misc->res_slot.bootable_a, misc->res_slot.successful_a,
           misc->res_slot.active_a, misc->res_slot.boot_attempts_a);
    printf("  B: bootable=%d, successful=%d, active=%d, attempts=%d\n",
           misc->res_slot.bootable_b, misc->res_slot.successful_b,
           misc->res_slot.active_b, misc->res_slot.boot_attempts_b);
}

static void print_usage(const char *prog)
{
    printf("Usage: %s [OPTIONS]\n\n", prog);
    printf("Ingenic X2000H Mini-Lite 3-Domain A/B OTA & Verified Image Flasher\n\n");
    printf("Options:\n");
    printf("  --status, --slot, -s          Show 3-domain slot status, GPT devices, and misc info\n");
    printf("  --switch, -S <A|B|dom:A|B>    Switch active slot (use -d <sys|app|res|all>, default: sys)\n");
    printf("  --confirm, --mark-successful, -m\n");
    printf("                                Confirm active System/App/Resource slots (boot_ok)\n");
    printf("  --init-misc, -I               Initialize clean dual-CRC misc partition\n");
    printf("  --get-dev, -G <domain|part>   Print resolved block device node (app|res|sys|kernel|...)\n");
    printf("  --boot-check, -B              Check & increment unconfirmed App/Resource attempts\n");
    printf("  --upgrade, -u                 Upgrade domain combination (raw ext4 & Android .simg):\n");
    printf("    --kernel, -k <file>         Kernel uImage/xImage (must pair with --rootfs)\n");
    printf("    --rootfs, -f <file>         Rootfs raw ext4 or .simg (must pair with --kernel)\n");
    printf("    --app, -a <file>            App raw ext4 or .simg (independent or combined)\n");
    printf("    --resource, -r <file>       Resource raw ext4 or .simg (independent or combined)\n");
    printf("  --uboot, --xboot, -U <file>   Flash X2000 xboot/uboot (Trap 4 0x4480 preserved)\n");
    printf("  --flash, -F <part|dev> <img|  Flash raw or .simg to named partition/device\n");
    printf("             --image <file>>    (automatic Trap 4 0x4480 guard on xboot/mmcblk0)\n");
    printf("  --logo, -L <file.jpg>         Flash Baseline JPEG to logo partition\n");
    printf("  --rollback, -R                Roll back unconfirmed or specified domain\n");
    printf("    --domain, -d <sys|app|res|all> Target domain\n");
    printf("  --clear-in-progress, -c       Clear stale ota_in_progress flag\n");
    printf("  --set-label, -l               Set slot attribute (admin/debug):\n");
    printf("    --target-slot, -t <A|B>     Target slot\n");
    printf("    --label, -n <name>          bootable|successful|active|boot_attempts\n");
    printf("    --value, -v <val>           Value\n");
    printf("  --force                       Force --switch even if target slot bootable=0\n");
    printf("  --force-init-ddr-id           Allow flashing fresh host file when pread(0x4480) fails\n");
#ifdef XOTA_HOST_TEST
    printf("  --self-test, --host-selftest  Run built-in host unit tests (sparse xboot & Trap 4)\n");
#endif
    printf("  --help, -h                    Show this help message\n");
}

#ifdef XOTA_HOST_TEST
typedef struct {
    uint16_t       type;
    uint32_t       blks;
    const uint8_t *raw_data;
    uint8_t        fill_bytes[4];
} host_simg_chunk_t;

static int host_write_file_bytes(const char *path, const uint8_t *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    int rc = (len > 0) ? pwrite_exact(fd, data, len, 0) : 0;
    close(fd);
    return rc;
}

static int host_read_file_slice(const char *path, off_t off, uint8_t *out, size_t len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    int rc = pread_exact(fd, out, len, off);
    close(fd);
    return rc;
}

static int host_create_disk_file(const char *path, size_t sz, uint8_t fill_byte,
                                 off_t ddr_off, const uint8_t ddr_id[4])
{
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf)
        return -1;
    memset(buf, fill_byte, sz);
    if (ddr_id && (size_t)ddr_off + 4U <= sz)
        memcpy(buf + ddr_off, ddr_id, 4U);
    int rc = host_write_file_bytes(path, buf, sz);
    free(buf);
    return rc;
}

static int host_write_simg_ex(const char *path, uint32_t blk_sz,
                              const host_simg_chunk_t *chunks, uint32_t nchunks,
                              uint32_t image_checksum)
{
    uint32_t total_blks = 0;
    for (uint32_t i = 0; i < nchunks; i++) {
        if (chunks[i].type != CHUNK_TYPE_CRC32)
            total_blks += chunks[i].blks;
    }

    sparse_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic          = SPARSE_HEADER_MAGIC;
    hdr.major_version  = SPARSE_MAJOR_VERSION;
    hdr.minor_version  = 0;
    hdr.file_hdr_sz    = (uint16_t)sizeof(sparse_header_t);
    hdr.chunk_hdr_sz   = (uint16_t)sizeof(sparse_chunk_header_t);
    hdr.blk_sz         = blk_sz;
    hdr.total_blks     = total_blks;
    hdr.total_chunks   = nchunks;
    hdr.image_checksum = image_checksum;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;

    off_t pos = 0;
    if (pwrite_exact(fd, &hdr, sizeof(hdr), pos) != 0) {
        close(fd);
        return -1;
    }
    pos += (off_t)sizeof(hdr);

    for (uint32_t i = 0; i < nchunks; i++) {
        sparse_chunk_header_t ch;
        memset(&ch, 0, sizeof(ch));
        ch.chunk_type = chunks[i].type;
        ch.chunk_sz   = (chunks[i].type == CHUNK_TYPE_CRC32) ? 0U : chunks[i].blks;

        if (chunks[i].type == CHUNK_TYPE_RAW) {
            size_t payload = (size_t)chunks[i].blks * (size_t)blk_sz;
            ch.total_sz = (uint32_t)(sizeof(ch) + payload);
            if (pwrite_exact(fd, &ch, sizeof(ch), pos) != 0) { close(fd); return -1; }
            pos += (off_t)sizeof(ch);
            if (payload > 0 && pwrite_exact(fd, chunks[i].raw_data, payload, pos) != 0) {
                close(fd);
                return -1;
            }
            pos += (off_t)payload;
        } else if (chunks[i].type == CHUNK_TYPE_FILL || chunks[i].type == CHUNK_TYPE_CRC32) {
            ch.total_sz = (uint32_t)(sizeof(ch) + 4U);
            if (pwrite_exact(fd, &ch, sizeof(ch), pos) != 0) { close(fd); return -1; }
            pos += (off_t)sizeof(ch);
            if (pwrite_exact(fd, chunks[i].fill_bytes, 4U, pos) != 0) { close(fd); return -1; }
            pos += 4;
        } else if (chunks[i].type == CHUNK_TYPE_DONT_CARE) {
            ch.total_sz = (uint32_t)sizeof(ch);
            if (pwrite_exact(fd, &ch, sizeof(ch), pos) != 0) { close(fd); return -1; }
            pos += (off_t)sizeof(ch);
        } else {
            close(fd);
            return -1;
        }
    }

    close(fd);
    return 0;
}

static int host_write_simg(const char *path, uint32_t blk_sz,
                           const host_simg_chunk_t *chunks, uint32_t nchunks)
{
    return host_write_simg_ex(path, blk_sz, chunks, nchunks, 0);
}

static int run_xota_host_selftest(void)
{
    char tmpdir[] = "/tmp/xota_selftest_XXXXXX";
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }

    char raw_disk[256], p1_disk[256];
    char simg_mixed[256], simg_mbr_gpt[256], simg_part[256];
    char simg_garbage[256], simg_ext4[256], simg_dc_hdr[256];
    char simg_fill_trap4[256], simg_dc_trap4[256], raw_prefix_f[256];

    snprintf(raw_disk,        sizeof(raw_disk),        "%s/raw_mmcblk0.img", tmpdir);
    snprintf(p1_disk,         sizeof(p1_disk),         "%s/mmcblk0p1.img", tmpdir);
    snprintf(simg_mixed,      sizeof(simg_mixed),      "%s/mixed.simg", tmpdir);
    snprintf(simg_mbr_gpt,    sizeof(simg_mbr_gpt),    "%s/u-boot-with-spl-mbr-gpt.simg", tmpdir);
    snprintf(simg_part,       sizeof(simg_part),       "%s/u-boot-with-spl.simg", tmpdir);
    snprintf(simg_garbage,    sizeof(simg_garbage),    "%s/garbage.simg", tmpdir);
    snprintf(simg_ext4,       sizeof(simg_ext4),       "%s/fake_ext4.simg", tmpdir);
    snprintf(simg_dc_hdr,     sizeof(simg_dc_hdr),     "%s/dontcare_hdr.simg", tmpdir);
    snprintf(simg_fill_trap4, sizeof(simg_fill_trap4), "%s/fill_trap4.simg", tmpdir);
    snprintf(simg_dc_trap4,   sizeof(simg_dc_trap4),   "%s/dc_trap4.simg", tmpdir);
    snprintf(raw_prefix_f,    sizeof(raw_prefix_f),    "%s/raw_prefix.bin", tmpdir);

    int failed = 0;
    const size_t disk_sz = 512U * 1024U;
    const uint8_t ddr_raw[4] = { 0x34, 0x12, 0x34, 0x12 };
    const uint8_t ddr_p1[4]  = { 0x78, 0x56, 0x78, 0x56 };

    /* Configure host test environment: raw mmcblk0 (start=0) + GPT p1 xboot (start=0x4400) */
    setenv("XOTA_RAW_MMC_DEVICE", raw_disk, 1);
    setenv("XOTA_XBOOT_DEVICE", p1_disk, 1);
    setenv("XOTA_XBOOT_START_BYTES", "0x4400", 1);
    g_parts_resolved = 0;
    resolve_gpt_partitions();

    /* --- Test 1: extract_logical_prefix & validate_sparse on mixed CRC32/RAW/FILL/DONT_CARE/RAW --- */
    {
        uint8_t blk0[4096], blk3[4096], exp_all[16384];
        const uint8_t fill_pat[4] = { 0xEF, 0xBE, 0xAD, 0xDE };
        for (size_t i = 0; i < sizeof(blk0); i++) blk0[i] = (uint8_t)(i & 0xFFU);
        for (size_t i = 0; i < sizeof(blk3); i++) blk3[i] = (uint8_t)(0xA0U + (i & 0x3FU));

        memcpy(exp_all, blk0, 4096);
        fill_pattern_buffer(exp_all + 4096, 4096, fill_pat);
        memset(exp_all + 8192, 0, 4096);
        memcpy(exp_all + 12288, blk3, 4096);

        uint32_t crc_blk0 = xota_crc32_ieee(exp_all, 4096);
        uint32_t crc_all  = xota_crc32_ieee(exp_all, sizeof(exp_all));

        host_simg_chunk_t chunks[7] = {
            { CHUNK_TYPE_CRC32,     0, NULL, { 0x00, 0x00, 0x00, 0x00 } },
            { CHUNK_TYPE_RAW,       1, blk0, { 0, 0, 0, 0 } },
            { CHUNK_TYPE_CRC32,     0, NULL, { (uint8_t)crc_blk0, (uint8_t)(crc_blk0 >> 8),
                                               (uint8_t)(crc_blk0 >> 16), (uint8_t)(crc_blk0 >> 24) } },
            { CHUNK_TYPE_FILL,      1, NULL, { 0xEF, 0xBE, 0xAD, 0xDE } },
            { CHUNK_TYPE_DONT_CARE, 1, NULL, { 0, 0, 0, 0 } },
            { CHUNK_TYPE_RAW,       1, blk3, { 0, 0, 0, 0 } },
            { CHUNK_TYPE_CRC32,     0, NULL, { (uint8_t)crc_all, (uint8_t)(crc_all >> 8),
                                               (uint8_t)(crc_all >> 16), (uint8_t)(crc_all >> 24) } },
        };
        if (host_create_disk_file(raw_disk, disk_sz, 0x00U, 0x4480, ddr_raw) != 0 ||
            host_write_simg_ex(simg_mixed, 4096, chunks, 7, crc_all) != 0 ||
            host_write_file_bytes(raw_prefix_f, blk0, sizeof(blk0)) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Failed to create Test 1 fixtures\n");
            failed = 1;
            goto cleanup;
        }
        struct stat st;
        stat(simg_mixed, &st);
        fs_image_info_t info, vinfo;
        memset(&info, 0, sizeof(info));
        info.is_sparse       = 1;
        info.blk_sz          = 4096;
        info.total_blks      = 4;
        info.total_chunks    = 7;
        info.total_out_bytes = 16384;
        info.file_bytes      = (uint64_t)st.st_size;

        uint8_t out[16384];
        size_t filled = 0;
        int fd = open(simg_mixed, O_RDONLY);
        int rc = extract_logical_prefix(fd, &info, out, sizeof(out), &filled);
        close(fd);
        if (rc != 0 || filled != 16384U || memcmp(out, exp_all, sizeof(exp_all)) != 0 ||
            validate_fs_or_raw_image_file(simg_mixed, raw_disk, 0, 0, &vinfo) != 0 ||
            vinfo.expected_crc != crc_all) {
            fprintf(stderr, "[SELFTEST FAIL] Test 1: extract_logical_prefix / CRC32 sparse mismatch\n");
            failed = 1;
            goto cleanup;
        }

        /* Also verify raw prefix extraction */
        fs_image_info_t raw_info;
        memset(&raw_info, 0, sizeof(raw_info));
        raw_info.is_sparse       = 0;
        raw_info.total_out_bytes = sizeof(blk0);
        raw_info.file_bytes      = sizeof(blk0);
        uint8_t raw_out[1024];
        fd = open(raw_prefix_f, O_RDONLY);
        rc = extract_logical_prefix(fd, &raw_info, raw_out, sizeof(raw_out), &filled);
        close(fd);
        if (rc != 0 || filled != 1024U || memcmp(raw_out, blk0, 1024U) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 1b: extract_logical_prefix raw mismatch\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 1: extract_logical_prefix (CRC32/RAW/FILL/DONT_CARE + raw)\n");
    }

    /* Build realistic sparse MBR+GPT xboot and partition-only xboot fixtures */
    {
        uint8_t *mbr_img = (uint8_t *)calloc(1, 64U * 1024U);
        uint8_t *part_img = (uint8_t *)calloc(1, 32U * 1024U);
        if (!mbr_img || !part_img) {
            free(mbr_img);
            free(part_img);
            failed = 1;
            goto cleanup;
        }

        /* u-boot-with-spl-mbr-gpt layout: INGE @ 0, 55AA @ 0x1FE, EFI PART @ 0x200, LPSM @ 0x4400 */
        memcpy(mbr_img, "INGE", 4);
        mbr_img[0x1FEU] = 0x55U;
        mbr_img[0x1FFU] = 0xAAU;
        memcpy(mbr_img + 0x200U, "EFI PART", 8);
        memcpy(mbr_img + 0x4400U, "LPSM", 4);
        mbr_img[0x4480U] = 0xBEU; mbr_img[0x4481U] = 0xBAU;
        mbr_img[0x4482U] = 0xFEU; mbr_img[0x4483U] = 0xCAU;
        memcpy(mbr_img + 0x4500U, "INGE", 4);
        memcpy(mbr_img + 0x826DU, "U-Boot 2020.07-x2000", 20);

        host_simg_chunk_t mbr_chunks[3] = {
            { CHUNK_TYPE_RAW,       1, mbr_img,          { 0, 0, 0, 0 } },
            { CHUNK_TYPE_DONT_CARE, 3, NULL,             { 0, 0, 0, 0 } },
            { CHUNK_TYPE_RAW,      12, mbr_img + 0x4000, { 0, 0, 0, 0 } },
        };

        /* u-boot-with-spl (partition-only) layout: LPSM @ 0, ddr_id @ 0x80, INGE @ 0x100 */
        memcpy(part_img, "LPSM", 4);
        part_img[0x80U] = 0xDEU; part_img[0x81U] = 0xC0U;
        part_img[0x82U] = 0xADU; part_img[0x83U] = 0xBAU;
        memcpy(part_img + 0x100U, "INGE", 4);
        memcpy(part_img + 0x3E6DU, "U-Boot 2020.07-spl", 18);

        host_simg_chunk_t part_chunks[1] = {
            { CHUNK_TYPE_RAW, 8, part_img, { 0, 0, 0, 0 } },
        };

        int wrc = host_write_simg(simg_mbr_gpt, 4096, mbr_chunks, 3) |
                  host_write_simg(simg_part, 4096, part_chunks, 1);
        free(mbr_img);
        free(part_img);
        if (wrc != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Failed to write xboot .simg fixtures\n");
            failed = 1;
            goto cleanup;
        }
    }

    /* --- Test 2 (a): Sparse MBR+GPT .simg via --xboot routes to raw mmcblk0 & preserves 0x4480 --- */
    if (host_create_disk_file(raw_disk, disk_sz, 0x5AU, 0x4480, ddr_raw) != 0 ||
        host_create_disk_file(p1_disk,  disk_sz, 0xA5U, 0x0080, ddr_p1) != 0) {
        failed = 1;
        goto cleanup;
    }
    {
        const char *u_dev = select_xboot_target_dev(simg_mbr_gpt);
        fs_image_info_t u_info;
        uint8_t rb_ddr[4], rb_hdr[8], rb_p1[4];

        if (strcmp(u_dev, raw_disk) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 2: expected raw disk %s, got %s\n", raw_disk, u_dev);
            failed = 1;
            goto cleanup;
        }
        if (validate_xboot_file(simg_mbr_gpt, u_dev, &u_info) != 0 ||
            flash_xboot_verified(u_dev, simg_mbr_gpt, &u_info, 0) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 2: validate/flash sparse MBR+GPT to raw disk failed\n");
            failed = 1;
            goto cleanup;
        }
        if (host_read_file_slice(raw_disk, 0x4480, rb_ddr, 4) != 0 ||
            memcmp(rb_ddr, ddr_raw, 4) != 0 ||
            host_read_file_slice(raw_disk, 0x200, rb_hdr, 8) != 0 ||
            memcmp(rb_hdr, "EFI PART", 8) != 0 ||
            host_read_file_slice(p1_disk, 0, rb_p1, 4) != 0 ||
            rb_p1[0] != 0xA5U || rb_p1[3] != 0xA5U) {
            fprintf(stderr, "[SELFTEST FAIL] Test 2: raw disk / Trap 4 0x4480 / p1 isolation check failed\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 2 (a): Sparse MBR+GPT .simg --xboot -> raw mmcblk0 & Trap 4 @ 0x4480 preserved\n");
    }

    /* --- Test 3 (b): Sparse MBR+GPT .simg via --flash xboot (p1) REJECTED by brick guard --- */
    if (host_create_disk_file(p1_disk, disk_sz, 0xA5U, 0x0080, ddr_p1) != 0) {
        failed = 1;
        goto cleanup;
    }
    {
        uint8_t rb_p1[4];
        if (flash_generic_target("xboot", simg_mbr_gpt, 0) == 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 3: sparse MBR+GPT .simg on --flash xboot (p1) was NOT rejected!\n");
            failed = 1;
            goto cleanup;
        }
        if (host_read_file_slice(p1_disk, 0, rb_p1, 4) != 0 ||
            rb_p1[0] != 0xA5U || rb_p1[3] != 0xA5U) {
            fprintf(stderr, "[SELFTEST FAIL] Test 3: rejected --flash xboot modified p1!\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 3 (b): Sparse MBR+GPT .simg --flash xboot (p1) REJECTED by brick guard\n");
    }

    /* --- Test 4 (c): Sparse partition-only .simg via --xboot & --flash xboot -> p1 & Trap 4 @ 0x80 --- */
    if (host_create_disk_file(raw_disk, disk_sz, 0x5AU, 0x4480, ddr_raw) != 0 ||
        host_create_disk_file(p1_disk,  disk_sz, 0xA5U, 0x0080, ddr_p1) != 0) {
        failed = 1;
        goto cleanup;
    }
    {
        const char *u_dev = select_xboot_target_dev(simg_part);
        fs_image_info_t u_info;
        uint8_t rb_ddr[4], rb_spl[4], rb_raw[4];

        if (strcmp(u_dev, p1_disk) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 4: expected p1 %s, got %s\n", p1_disk, u_dev);
            failed = 1;
            goto cleanup;
        }
        if (validate_xboot_file(simg_part, u_dev, &u_info) != 0 ||
            flash_xboot_verified(u_dev, simg_part, &u_info, 0) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 4: --xboot partition-only .simg failed\n");
            failed = 1;
            goto cleanup;
        }
        if (host_read_file_slice(p1_disk, 0x0080, rb_ddr, 4) != 0 ||
            memcmp(rb_ddr, ddr_p1, 4) != 0 ||
            host_read_file_slice(p1_disk, 0x0000, rb_spl, 4) != 0 ||
            memcmp(rb_spl, "LPSM", 4) != 0 ||
            host_read_file_slice(raw_disk, 0, rb_raw, 4) != 0 ||
            rb_raw[0] != 0x5AU || rb_raw[3] != 0x5AU) {
            fprintf(stderr, "[SELFTEST FAIL] Test 4: p1 SPL / Trap 4 0x80 / raw isolation check failed\n");
            failed = 1;
            goto cleanup;
        }
        /* Also test via --flash xboot */
        if (flash_generic_target("xboot", simg_part, 0) != 0 ||
            host_read_file_slice(p1_disk, 0x0080, rb_ddr, 4) != 0 ||
            memcmp(rb_ddr, ddr_p1, 4) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 4b: --flash xboot partition-only .simg failed\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 4 (c): Sparse partition-only .simg --xboot/--flash xboot -> p1 & Trap 4 @ 0x80 preserved\n");
    }

    /* --- Test 5 (d): Sparse garbage, ext4, and DONT_CARE-block-0 .simg REJECTED --- */
    {
        uint8_t garb[8192], ext4b[8192], dc_blk1[4096];
        memset(garb, 'G', sizeof(garb));
        memcpy(garb, "GARBAGE!", 8);

        memset(ext4b, 0, sizeof(ext4b));
        ext4b[0] = 0x01;
        ext4b[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB]      = (uint8_t)(EXT4_SUPER_MAGIC & 0xFFU);
        ext4b[EXT4_SUPER_OFFSET + EXT4_MAGIC_IN_SB + 1U] = (uint8_t)(EXT4_SUPER_MAGIC >> 8);
        memcpy(ext4b + 4096, "U-Boot ", 7); /* Must still reject because ext4 superblock! */

        memset(dc_blk1, 0x41, sizeof(dc_blk1));
        memcpy(dc_blk1 + 0x100, "U-Boot ", 7); /* Block 0 is DONT_CARE (zeros)! */

        host_simg_chunk_t c_garb[1] = { { CHUNK_TYPE_RAW, 2, garb, { 0, 0, 0, 0 } } };
        host_simg_chunk_t c_ext4[1] = { { CHUNK_TYPE_RAW, 2, ext4b, { 0, 0, 0, 0 } } };
        host_simg_chunk_t c_dch[2]  = {
            { CHUNK_TYPE_DONT_CARE, 1, NULL,    { 0, 0, 0, 0 } },
            { CHUNK_TYPE_RAW,       1, dc_blk1, { 0, 0, 0, 0 } },
        };

        if (host_write_simg(simg_garbage, 4096, c_garb, 1) != 0 ||
            host_write_simg(simg_ext4,    4096, c_ext4, 1) != 0 ||
            host_write_simg(simg_dc_hdr,  4096, c_dch,  2) != 0) {
            failed = 1;
            goto cleanup;
        }

        fs_image_info_t info;
        if (validate_xboot_file(simg_garbage, select_xboot_target_dev(simg_garbage), &info) == 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 5a: sparse garbage .simg was NOT rejected!\n");
            failed = 1;
            goto cleanup;
        }
        if (validate_xboot_file(simg_ext4, select_xboot_target_dev(simg_ext4), &info) == 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 5b: sparse ext4 .simg was NOT rejected!\n");
            failed = 1;
            goto cleanup;
        }
        if (validate_xboot_file(simg_dc_hdr, select_xboot_target_dev(simg_dc_hdr), &info) == 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 5c: sparse DONT_CARE block 0 .simg was NOT rejected!\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 5 (d): Sparse garbage / ext4 / DONT_CARE-header .simg all REJECTED\n");
    }

    /* --- Test 6: Trap 4 preservation across 128 KiB FILL and 128 KiB DONT_CARE chunks --- */
    {
        uint8_t hdr_blk[4096];
        memset(hdr_blk, 0, sizeof(hdr_blk));
        memcpy(hdr_blk, "INGE", 4);
        hdr_blk[0x1FEU] = 0x55U;
        hdr_blk[0x1FFU] = 0xAAU;
        memcpy(hdr_blk + 0x200U, "EFI PART", 8);

        host_simg_chunk_t c_fill[2] = {
            { CHUNK_TYPE_RAW,  1,  hdr_blk, { 0, 0, 0, 0 } },
            { CHUNK_TYPE_FILL, 32, NULL,    { 0x44, 0x33, 0x22, 0x11 } },
        };
        host_simg_chunk_t c_dc[2] = {
            { CHUNK_TYPE_RAW,       1,  hdr_blk, { 0, 0, 0, 0 } },
            { CHUNK_TYPE_DONT_CARE, 32, NULL,    { 0, 0, 0, 0 } },
        };
        if (host_write_simg(simg_fill_trap4, 4096, c_fill, 2) != 0 ||
            host_write_simg(simg_dc_trap4,   4096, c_dc,   2) != 0) {
            failed = 1;
            goto cleanup;
        }

        const uint8_t exp_fill[4] = { 0x44, 0x33, 0x22, 0x11 };
        const uint8_t exp_zero[4] = { 0x00, 0x00, 0x00, 0x00 };
        uint8_t rb_ddr[4], rb_next[4];
        fs_image_info_t u_info;

        if (host_create_disk_file(raw_disk, disk_sz, 0x5AU, 0x4480, ddr_raw) != 0) {
            failed = 1;
            goto cleanup;
        }
        const char *u_dev = select_xboot_target_dev(simg_fill_trap4);
        if (strcmp(u_dev, raw_disk) != 0 ||
            validate_xboot_file(simg_fill_trap4, u_dev, &u_info) != 0 ||
            flash_xboot_verified(u_dev, simg_fill_trap4, &u_info, 0) != 0 ||
            host_read_file_slice(raw_disk, 0x4480, rb_ddr, 4) != 0 ||
            memcmp(rb_ddr, ddr_raw, 4) != 0 ||
            host_read_file_slice(raw_disk, 0x14480, rb_next, 4) != 0 ||
            memcmp(rb_next, exp_fill, 4) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 6a: 128 KiB FILL Trap 4 preservation failed\n");
            failed = 1;
            goto cleanup;
        }

        if (host_create_disk_file(raw_disk, disk_sz, 0x5AU, 0x4480, ddr_raw) != 0) {
            failed = 1;
            goto cleanup;
        }
        u_dev = select_xboot_target_dev(simg_dc_trap4);
        if (strcmp(u_dev, raw_disk) != 0 ||
            validate_xboot_file(simg_dc_trap4, u_dev, &u_info) != 0 ||
            flash_xboot_verified(u_dev, simg_dc_trap4, &u_info, 0) != 0 ||
            host_read_file_slice(raw_disk, 0x4480, rb_ddr, 4) != 0 ||
            memcmp(rb_ddr, ddr_raw, 4) != 0 ||
            host_read_file_slice(raw_disk, 0x14480, rb_next, 4) != 0 ||
            memcmp(rb_next, exp_zero, 4) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 6b: 128 KiB DONT_CARE Trap 4 preservation failed\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 6: 128 KiB FILL & DONT_CARE Trap 4 @ 0x4480 preserved (no 0x14480 leak)\n");

        /* --- Test 7: Symmetric guard rejects partition-only SPL (!has_gpt) on raw disk with live GPT --- */
        uint8_t rb_gpt[8];
        if (flash_generic_target(raw_disk, simg_part, 0) == 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 7: partition-only SPL on raw disk with live GPT was NOT rejected!\n");
            failed = 1;
            goto cleanup;
        }
        if (host_read_file_slice(raw_disk, 0x200, rb_gpt, 8) != 0 ||
            memcmp(rb_gpt, "EFI PART", 8) != 0) {
            fprintf(stderr, "[SELFTEST FAIL] Test 7: rejected partition-only flash corrupted live GPT on raw disk!\n");
            failed = 1;
            goto cleanup;
        }
        printf("[SELFTEST PASS] Test 7: Partition-only SPL (!has_gpt) --flash raw disk w/ live GPT REJECTED\n");
    }

    /* --- Test 8: Corrupted CHUNK_TYPE_CRC32 & hdr.image_checksum REJECTED + valid xboot .simg w/ CRC32+splice --- */
    {
        char bad_ccrc[256], bad_hcrc[256], crc_xboot[256], dst_generic[256];
        snprintf(bad_ccrc,    sizeof(bad_ccrc),    "%s/bad_chunk_crc.simg", tmpdir);
        snprintf(bad_hcrc,    sizeof(bad_hcrc),    "%s/bad_hdr_crc.simg", tmpdir);
        snprintf(crc_xboot,   sizeof(crc_xboot),   "%s/crc_xboot.simg", tmpdir);
        snprintf(dst_generic, sizeof(dst_generic), "%s/generic_part.img", tmpdir);

        uint8_t blk[8192];
        memset(blk, 0x5CU, sizeof(blk));
        uint32_t good_crc = xota_crc32_ieee(blk, sizeof(blk));
        uint32_t bad_crc  = good_crc ^ 0xDEADBEEFU;

        host_simg_chunk_t c_bad_chunk[2] = {
            { CHUNK_TYPE_RAW,   2, blk,  { 0, 0, 0, 0 } },
            { CHUNK_TYPE_CRC32, 0, NULL, { (uint8_t)bad_crc, (uint8_t)(bad_crc >> 8),
                                           (uint8_t)(bad_crc >> 16), (uint8_t)(bad_crc >> 24) } },
        };
        host_simg_chunk_t c_good_chunk[2] = {
            { CHUNK_TYPE_RAW,   2, blk,  { 0, 0, 0, 0 } },
            { CHUNK_TYPE_CRC32, 0, NULL, { (uint8_t)good_crc, (uint8_t)(good_crc >> 8),
                                           (uint8_t)(good_crc >> 16), (uint8_t)(good_crc >> 24) } },
        };

        uint8_t xboot_buf[32768];
        memset(xboot_buf, 0, sizeof(xboot_buf));
        memcpy(xboot_buf, "LPSM", 4);
        xboot_buf[0x80U] = 0xEFU; xboot_buf[0x81U] = 0xBEU;
        xboot_buf[0x82U] = 0xADU; xboot_buf[0x83U] = 0xDEU;
        memcpy(xboot_buf + 0x100U, "INGE", 4);
        memcpy(xboot_buf + 0x1000U, "U-Boot 2020.07-crc", 18);
        uint32_t xb_crc = xota_crc32_ieee(xboot_buf, sizeof(xboot_buf));
        host_simg_chunk_t c_xb[2] = {
            { CHUNK_TYPE_RAW,   8, xboot_buf, { 0, 0, 0, 0 } },
            { CHUNK_TYPE_CRC32, 0, NULL,      { (uint8_t)xb_crc, (uint8_t)(xb_crc >> 8),
                                                (uint8_t)(xb_crc >> 16), (uint8_t)(xb_crc >> 24) } },
        };

        if (host_create_disk_file(dst_generic, disk_sz, 0xAAU, 0, NULL) != 0 ||
            host_write_simg_ex(bad_ccrc, 4096, c_bad_chunk, 2, 0) != 0 ||
            host_write_simg_ex(bad_hcrc, 4096, c_good_chunk, 2, bad_crc) != 0 ||
            host_write_simg_ex(crc_xboot, 4096, c_xb, 2, xb_crc) != 0) {
            failed = 1;
        } else {
            fs_image_info_t info;
            uint8_t rb_ddr[4];
            if (validate_fs_or_raw_image_file(bad_ccrc, dst_generic, 0, 0, &info) == 0 ||
                flash_generic_target(dst_generic, bad_ccrc, 0) == 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 8a: corrupted CHUNK_TYPE_CRC32 was NOT rejected!\n");
                failed = 1;
            }
            if (validate_fs_or_raw_image_file(bad_hcrc, dst_generic, 0, 0, &info) == 0 ||
                flash_generic_target(dst_generic, bad_hcrc, 0) == 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 8b: corrupted hdr.image_checksum was NOT rejected!\n");
                failed = 1;
            }
            if (host_create_disk_file(p1_disk, disk_sz, 0xA5U, 0x0080, ddr_p1) != 0 ||
                validate_xboot_file(crc_xboot, p1_disk, &info) != 0 ||
                flash_xboot_verified(p1_disk, crc_xboot, &info, 0) != 0 ||
                host_read_file_slice(p1_disk, 0x0080, rb_ddr, 4) != 0 ||
                memcmp(rb_ddr, ddr_p1, 4) != 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 8c: valid xboot .simg w/ CHUNK_TYPE_CRC32 + hdr.image_checksum + splice failed!\n");
                failed = 1;
            }
        }
        unlink(bad_ccrc);
        unlink(bad_hcrc);
        unlink(crc_xboot);
        unlink(dst_generic);
        if (failed)
            goto cleanup;
        printf("[SELFTEST PASS] Test 8: Corrupted CHUNK_TYPE_CRC32 & hdr.image_checksum REJECTED; valid CRC32+splice xboot PASSED\n");
    }

    /* --- Test 9: Symlink mmcblk0p1 / mmcblk0 / 179:1 Trap 4 Guard & 0x00000000 Single-DDR Warn-Preserve --- */
    {
        char dev_mmc0[256], dev_p1[256], sym_raw[256], sym_p1[256], sym_179_1[256];
        snprintf(dev_mmc0,  sizeof(dev_mmc0),  "%s/mmcblk0", tmpdir);
        snprintf(dev_p1,    sizeof(dev_p1),    "%s/mmcblk0p1", tmpdir);
        snprintf(sym_raw,   sizeof(sym_raw),   "%s/sym_raw_link", tmpdir);
        snprintf(sym_p1,    sizeof(sym_p1),    "%s/sym_p1_link", tmpdir);
        snprintf(sym_179_1, sizeof(sym_179_1), "%s/179:1", tmpdir);

        /* Reset XOTA_RAW_MMC_DEVICE / XOTA_XBOOT_DEVICE so realpath basename resolution is exercised directly */
        unsetenv("XOTA_RAW_MMC_DEVICE");
        unsetenv("XOTA_XBOOT_DEVICE");
        unsetenv("XOTA_XBOOT_START_BYTES");
        g_parts_resolved = 0;
        resolve_gpt_partitions();

        const uint8_t zero_ddr[4] = { 0, 0, 0, 0 };
        const uint8_t erased_ddr[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
        uint8_t rb_ddr[4];

        if (host_create_disk_file(dev_mmc0, disk_sz, 0x5AU, 0x4480, ddr_raw) != 0 ||
            host_create_disk_file(dev_p1,   disk_sz, 0xA5U, 0x0080, ddr_p1) != 0 ||
            symlink(dev_mmc0, sym_raw) != 0 ||
            symlink(dev_p1,   sym_p1) != 0 ||
            symlink(dev_p1,   sym_179_1) != 0) {
            failed = 1;
        } else {
            /* MBR+GPT on sym_p1 must be REJECTED */
            if (flash_generic_target(sym_p1, simg_mbr_gpt, 0) == 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 9a: MBR+GPT via symlink->mmcblk0p1 was NOT rejected!\n");
                failed = 1;
            }
            /* Partition SPL on sym_p1 & 179:1 must SUCCEED and preserve +0x80 */
            if (flash_generic_target(sym_p1, simg_part, 0) != 0 ||
                host_read_file_slice(dev_p1, 0x0080, rb_ddr, 4) != 0 ||
                memcmp(rb_ddr, ddr_p1, 4) != 0 ||
                flash_generic_target(sym_179_1, simg_part, 0) != 0 ||
                host_read_file_slice(dev_p1, 0x0080, rb_ddr, 4) != 0 ||
                memcmp(rb_ddr, ddr_p1, 4) != 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 9b: Trap 4 @ +0x80 via symlink->mmcblk0p1 / 179:1 failed!\n");
                failed = 1;
            }
            /* MBR+GPT on sym_raw must SUCCEED and preserve +0x4480; partition SPL on live-GPT sym_raw must be REJECTED */
            if (flash_generic_target(sym_raw, simg_mbr_gpt, 0) != 0 ||
                host_read_file_slice(dev_mmc0, 0x4480, rb_ddr, 4) != 0 ||
                memcmp(rb_ddr, ddr_raw, 4) != 0 ||
                flash_generic_target(sym_raw, simg_part, 0) == 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 9c: Trap 4 @ +0x4480 / live-GPT guard via symlink->mmcblk0 failed!\n");
                failed = 1;
            }
            /* Single-DDR 0x00000000 must WARN and PRESERVE 0x00000000 without --force-init-ddr-id */
            if (host_create_disk_file(dev_p1, disk_sz, 0xA5U, 0x0080, zero_ddr) != 0 ||
                flash_generic_target(sym_p1, simg_part, 0) != 0 ||
                host_read_file_slice(dev_p1, 0x0080, rb_ddr, 4) != 0 ||
                memcmp(rb_ddr, zero_ddr, 4) != 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 9d: 0x00000000 single-DDR warn-preserve failed!\n");
                failed = 1;
            }
            /* Erased 0xFFFFFFFF must still be REJECTED without --force-init-ddr-id */
            if (host_create_disk_file(dev_p1, disk_sz, 0xA5U, 0x0080, erased_ddr) != 0 ||
                flash_generic_target(sym_p1, simg_part, 0) == 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 9e: 0xFFFFFFFF erased ddr_id was NOT rejected!\n");
                failed = 1;
            }
        }
        unlink(sym_179_1);
        unlink(sym_p1);
        unlink(sym_raw);
        unlink(dev_p1);
        unlink(dev_mmc0);
        if (failed)
            goto cleanup;
        printf("[SELFTEST PASS] Test 9: Symlink mmcblk0p1/mmcblk0/179:1 Trap 4 guard & 0x00000000 single-DDR preserve PASSED\n");
    }

    /* --- Test 10: XOTA_PROC_MOUNTS live-mount block & KERNEL_MAX_BYTES = 8MiB - 256B --- */
    {
        char mnt_dev[256], mnt_sym[256], mnt_file[256], raw_img[256], mnt_line[600];
        snprintf(mnt_dev,  sizeof(mnt_dev),  "%s/rootfs_live.img", tmpdir);
        snprintf(mnt_sym,  sizeof(mnt_sym),  "%s/sym_rootfs_live", tmpdir);
        snprintf(mnt_file, sizeof(mnt_file), "%s/proc_mounts", tmpdir);
        snprintf(raw_img,  sizeof(raw_img),  "%s/payload.bin", tmpdir);

        uint8_t dummy[4096];
        memset(dummy, 0x33U, sizeof(dummy));
        snprintf(mnt_line, sizeof(mnt_line), "%s / ext4 rw,noatime 0 0\n", mnt_dev);

        if (KERNEL_MAX_BYTES != (8ULL * 1024ULL * 1024ULL - 256ULL)) {
            fprintf(stderr, "[SELFTEST FAIL] Test 10a: KERNEL_MAX_BYTES != 8MiB - 256B\n");
            failed = 1;
        } else if (host_create_disk_file(mnt_dev, 16384U, 0xAAU, 0, NULL) != 0 ||
                   symlink(mnt_dev, mnt_sym) != 0 ||
                   host_write_file_bytes(raw_img, dummy, sizeof(dummy)) != 0 ||
                   host_write_file_bytes(mnt_file, (const uint8_t *)mnt_line, strlen(mnt_line)) != 0) {
            failed = 1;
        } else {
            setenv("XOTA_PROC_MOUNTS", mnt_file, 1);
            if (flash_generic_target(mnt_dev, raw_img, 0) == 0 ||
                flash_generic_target(mnt_sym, raw_img, 0) == 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 10b: live-mounted target was NOT refused!\n");
                failed = 1;
            }
            unsetenv("XOTA_PROC_MOUNTS");
            if (flash_generic_target(mnt_sym, raw_img, 0) != 0) {
                fprintf(stderr, "[SELFTEST FAIL] Test 10c: unmounted target flash failed!\n");
                failed = 1;
            }
        }
        unlink(raw_img);
        unlink(mnt_file);
        unlink(mnt_sym);
        unlink(mnt_dev);
        if (failed)
            goto cleanup;
        printf("[SELFTEST PASS] Test 10: XOTA_PROC_MOUNTS live-mount guard & KERNEL_MAX_BYTES (8,388,352 B) PASSED\n");
    }

cleanup:
    unlink(raw_disk);
    unlink(p1_disk);
    unlink(simg_mixed);
    unlink(simg_mbr_gpt);
    unlink(simg_part);
    unlink(simg_garbage);
    unlink(simg_ext4);
    unlink(simg_dc_hdr);
    unlink(simg_fill_trap4);
    unlink(simg_dc_trap4);
    unlink(raw_prefix_f);
    rmdir(tmpdir);
    unsetenv("XOTA_RAW_MMC_DEVICE");
    unsetenv("XOTA_XBOOT_DEVICE");
    unsetenv("XOTA_XBOOT_START_BYTES");

    if (!failed)
        printf("=== ALL XOTA HOST SELFTESTS PASSED ===\n");
    return failed ? 1 : 0;
}
#endif

int main(int argc, char *argv[])
{
    int opt;
    int show_slot = 0, do_upgrade = 0, do_set_label = 0, do_boot_check = 0;
    int do_mark_succ = 0, do_rollback = 0, do_clear_prog = 0, do_init_misc = 0;
    int force_flag = 0, force_init_ddr_id = 0;
#ifdef XOTA_HOST_TEST
    int do_host_selftest = 0;
#endif
    const char *get_dev_domain = NULL, *domain_arg = NULL, *switch_arg = NULL;
    const char *flash_target = NULL, *flash_image = NULL;
    const char *kernel_file = NULL, *rootfs_file = NULL, *app_file = NULL, *res_file = NULL;
    const char *uboot_file = NULL, *logo_file = NULL, *label_name = NULL;
    char target_slot = 0;
    int label_value = 0;

    enum {
        OPT_FORCE = 1000,
        OPT_FORCE_INIT_DDR_ID,
        OPT_IMAGE,
#ifdef XOTA_HOST_TEST
        OPT_HOST_SELFTEST,
#endif
    };

    static struct option long_options[] = {
        {"status",            no_argument,       0, 's'},
        {"slot",              no_argument,       0, 's'},
        {"switch",            required_argument, 0, 'S'},
        {"confirm",           no_argument,       0, 'm'},
        {"mark-successful",   no_argument,       0, 'm'},
        {"get-dev",           required_argument, 0, 'G'},
        {"boot-check",        no_argument,       0, 'B'},
        {"upgrade",           no_argument,       0, 'u'},
        {"uboot",             required_argument, 0, 'U'},
        {"xboot",             required_argument, 0, 'U'},
        {"flash",             required_argument, 0, 'F'},
        {"image",             required_argument, 0, OPT_IMAGE},
        {"kernel",            required_argument, 0, 'k'},
        {"rootfs",            required_argument, 0, 'f'},
        {"app",               required_argument, 0, 'a'},
        {"resource",          required_argument, 0, 'r'},
        {"logo",              required_argument, 0, 'L'},
        {"rollback",          no_argument,       0, 'R'},
        {"domain",            required_argument, 0, 'd'},
        {"clear-in-progress", no_argument,       0, 'c'},
        {"init-misc",         no_argument,       0, 'I'},
        {"set-label",         no_argument,       0, 'l'},
        {"target-slot",       required_argument, 0, 't'},
        {"label",             required_argument, 0, 'n'},
        {"value",             required_argument, 0, 'v'},
        {"force",             no_argument,       0, OPT_FORCE},
        {"force-init-ddr-id", no_argument,       0, OPT_FORCE_INIT_DDR_ID},
#ifdef XOTA_HOST_TEST
        {"self-test",         no_argument,       0, OPT_HOST_SELFTEST},
        {"host-selftest",     no_argument,       0, OPT_HOST_SELFTEST},
#endif
        {"help",              no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    resolve_gpt_partitions();

    while ((opt = getopt_long(argc, argv, "sS:G:BuU:F:k:f:a:r:L:mRd:cIlt:n:v:h",
                              long_options, NULL)) != -1) {
        switch (opt) {
            case 's': show_slot = 1; break;
            case 'S': switch_arg = optarg; break;
            case 'G': get_dev_domain = optarg; break;
            case 'B': do_boot_check = 1; break;
            case 'u': do_upgrade = 1; break;
            case 'U': uboot_file = optarg; break;
            case 'F': flash_target = optarg; break;
            case OPT_IMAGE: flash_image = optarg; break;
            case 'k': kernel_file = optarg; break;
            case 'f': rootfs_file = optarg; break;
            case 'a': app_file = optarg; break;
            case 'r': res_file = optarg; break;
            case 'L': logo_file = optarg; break;
            case 'm': do_mark_succ = 1; break;
            case 'R': do_rollback = 1; break;
            case 'd': domain_arg = optarg; break;
            case 'c': do_clear_prog = 1; break;
            case 'I': do_init_misc = 1; break;
            case 'l': do_set_label = 1; break;
            case 't': target_slot = optarg[0]; break;
            case 'n': label_name = optarg; break;
            case 'v': label_value = atoi(optarg); break;
            case OPT_FORCE: force_flag = 1; break;
            case OPT_FORCE_INIT_DDR_ID: force_init_ddr_id = 1; break;
#ifdef XOTA_HOST_TEST
            case OPT_HOST_SELFTEST: do_host_selftest = 1; break;
#endif
            case 'h':
            default:
                print_usage(argv[0]);
                return (opt == 'h') ? 0 : 1;
        }
    }

#ifdef XOTA_HOST_TEST
    if (do_host_selftest)
        return run_xota_host_selftest();
#endif

    if (do_rollback && !domain_arg && optind < argc)
        domain_arg = argv[optind];
    if (flash_target && !flash_image && optind < argc)
        flash_image = argv[optind];

    if (flash_target) {
        if (!flash_image) {
            fprintf(stderr, "Error: --flash <part|dev> requires an image path\n");
            return 1;
        }
        return (flash_generic_target(flash_target, flash_image, force_init_ddr_id) == 0) ? 0 : 1;
    }

    if (logo_file)
        return (flash_logo_partition(logo_file) == 0) ? 0 : 1;

    if (uboot_file && !do_upgrade) {
        if (kernel_file || rootfs_file || app_file || res_file) {
            fprintf(stderr, "Error: Specify --upgrade (-u) when combining --uboot/-U with domain images\n");
            return 1;
        }
        const char *u_dev = select_xboot_target_dev(uboot_file);
        fs_image_info_t u_info;
        printf("Validating X2000 xboot/uboot image for %s...\n", u_dev);
        if (validate_xboot_file(uboot_file, u_dev, &u_info) != 0)
            return 1;
        if (flash_xboot_verified(u_dev, uboot_file, &u_info, force_init_ddr_id) != 0)
            return 1;
        printf("X2000 xboot/uboot flashed and verified successfully to %s (%llu bytes)\n",
               u_dev, (unsigned long long)u_info.total_out_bytes);
        return 0;
    }

    char sys_slot = get_sys_slot();

    if (do_init_misc) {
        misc_info_t m;
        char init_slot = sys_slot ? sys_slot : 'A';
        init_default_misc_for_slot(&m, init_slot);
        if (misc_commit(&m) != 0)
            return 1;
        printf("Initialized misc partition %s for slot %c (seq=%u, crc32=0x%08x)\n",
               MISC_DEVICE, init_slot, m.sequence_num, m.crc32);
        return 0;
    }

    if (get_dev_domain) {
        misc_info_t m;
        if (misc_load(&m, 1) != 0)
            init_default_misc_for_slot(&m, sys_slot ? sys_slot : 'A');
        if (strcmp(get_dev_domain, "app") == 0) {
            char s = pick_subslot_char(&m.app_slot);
            printf("%s\n", (s == 'A') ? APP_A_DEVICE : APP_B_DEVICE);
            return 0;
        } else if (strcmp(get_dev_domain, "res") == 0 || strcmp(get_dev_domain, "resource") == 0) {
            char s = pick_subslot_char(&m.res_slot);
            printf("%s\n", (s == 'A') ? RES_A_DEVICE : RES_B_DEVICE);
            return 0;
        } else if (strcmp(get_dev_domain, "sys") == 0 || strcmp(get_dev_domain, "rootfs") == 0) {
            char s = sys_slot ? sys_slot : (m.active_a ? 'A' : 'B');
            printf("%s\n", (s == 'A') ? ROOTFS_A_DEVICE : ROOTFS_B_DEVICE);
            return 0;
        } else if (strcmp(get_dev_domain, "kernel") == 0) {
            char s = sys_slot ? sys_slot : (m.active_a ? 'A' : 'B');
            printf("%s\n", (s == 'A') ? KERNEL_A_DEVICE : KERNEL_B_DEVICE);
            return 0;
        } else {
            int pid = match_partname_to_id(get_dev_domain);
            if (pid >= 0 && pid < PART_COUNT) {
                printf("%s\n", part_dev((part_id_t)pid));
                return 0;
            }
        }
        fprintf(stderr, "Error: Unknown domain/partition '%s'\n", get_dev_domain);
        return 1;
    }

    if (do_boot_check) {
        misc_info_t m;
        int modified = 0;
        if (misc_load(&m, 0) != 0) {
            init_default_misc_for_slot(&m, sys_slot ? sys_slot : 'A');
            modified = 1;
        }
        const char *want_suffix = m.active_a ? "_a" : "_b";
        if (strcmp(m.slot_suffix, want_suffix) != 0) {
            memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
            strcpy(m.slot_suffix, want_suffix);
            modified = 1;
        }
        boot_check_subslot(&m.app_slot, "App", &modified);
        boot_check_subslot(&m.res_slot, "Resource", &modified);
        if (modified && misc_commit(&m) != 0)
            return 1;
        return 0;
    }

    if (show_slot) {
        misc_info_t misc;
        if (misc_load(&misc, 1) != 0) {
            fprintf(stderr, "Warning: Misc partition %s uninitialized or invalid (run --init-misc)\n",
                    MISC_DEVICE);
            return 1;
        }
        char cur_sys = sys_slot ? sys_slot : (misc.active_a ? 'A' : 'B');
        char app_cur = get_running_subslot(" /app ", APP_A_DEVICE, APP_B_DEVICE, &misc.app_slot);
        char res_cur = get_running_subslot(" /resource ", RES_A_DEVICE, RES_B_DEVICE, &misc.res_slot);
        printf("Current slot: %c%s\n", cur_sys, sys_slot ? "" : " (from misc)");
        print_slot_info(&misc, cur_sys, app_cur, res_cur);
        return 0;
    }

    if (switch_arg) {
        misc_info_t m;
        const char *dom = domain_arg ? domain_arg : "sys";
        const char *colon = strchr(switch_arg, ':');
        char dom_buf[32];
        char dst_slot = 0;

        if (colon) {
            size_t dlen = (size_t)(colon - switch_arg);
            if (dlen >= sizeof(dom_buf))
                dlen = sizeof(dom_buf) - 1;
            memcpy(dom_buf, switch_arg, dlen);
            dom_buf[dlen] = '\0';
            dom = dom_buf;
            dst_slot = normalize_slot_char(colon[1]);
        } else {
            dst_slot = normalize_slot_char(switch_arg[0]);
        }

        if (!dst_slot) {
            fprintf(stderr, "Error: Invalid switch slot '%s' (expected A|B or domain:A|B)\n",
                    switch_arg);
            return 1;
        }
        if (misc_load(&m, 0) != 0) {
            fprintf(stderr, "Error: Cannot switch with invalid misc partition (run --init-misc first)\n");
            return 1;
        }

        if (strcmp(dom, "sys") == 0 || strcmp(dom, "system") == 0 || strcmp(dom, "all") == 0) {
            uint8_t target_boot = (dst_slot == 'A') ? m.bootable_a : m.bootable_b;
            if (!target_boot && !force_flag) {
                fprintf(stderr, "Error: Target System slot %c is not bootable (use --force to override)\n",
                        dst_slot);
                return 1;
            }
            if (dst_slot == 'A') {
                if (force_flag)
                    m.bootable_a = 1;
                m.successful_a = 0;
                m.active_a = 1;
                m.active_b = 0;
                m.boot_attempts_a = 0;
                m.retry_count_a = DEFAULT_RETRY_COUNT;
                memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                strcpy(m.slot_suffix, "_a");
            } else {
                if (force_flag)
                    m.bootable_b = 1;
                m.successful_b = 0;
                m.active_b = 1;
                m.active_a = 0;
                m.boot_attempts_b = 0;
                m.retry_count_b = DEFAULT_RETRY_COUNT;
                memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                strcpy(m.slot_suffix, "_b");
            }
            printf("Switched System active slot to %c (successful=0, attempts=0, retry=%u)\n",
                   dst_slot, (unsigned int)DEFAULT_RETRY_COUNT);
        }
        if (strcmp(dom, "app") == 0 || strcmp(dom, "all") == 0) {
            if (switch_subslot(&m.app_slot, dst_slot, "App", force_flag) != 0)
                return 1;
        }
        if (strcmp(dom, "res") == 0 || strcmp(dom, "resource") == 0 || strcmp(dom, "all") == 0) {
            if (switch_subslot(&m.res_slot, dst_slot, "Resource", force_flag) != 0)
                return 1;
        }
        if (strcmp(dom, "sys") != 0 && strcmp(dom, "system") != 0 &&
            strcmp(dom, "app") != 0 && strcmp(dom, "res") != 0 &&
            strcmp(dom, "resource") != 0 && strcmp(dom, "all") != 0) {
            fprintf(stderr, "Error: Unknown domain '%s' (expected sys|app|res|all)\n", dom);
            return 1;
        }

        if (misc_commit(&m) != 0)
            return 1;
        return 0;
    }

    if (do_mark_succ) {
        misc_info_t m;
        int misc_ok = (misc_load(&m, 0) == 0);
        char cur_sys = sys_slot ? sys_slot : (misc_ok ? (m.active_a ? 'A' : 'B') : 0);
        if (!cur_sys) {
            fprintf(stderr, "Error: Failed to determine active System slot for --confirm\n");
            return 1;
        }
        if (!misc_ok)
            init_default_misc_for_slot(&m, cur_sys);

        char app_cur = get_running_subslot(" /app ", APP_A_DEVICE, APP_B_DEVICE, &m.app_slot);
        char res_cur = get_running_subslot(" /resource ", RES_A_DEVICE, RES_B_DEVICE, &m.res_slot);

        if (cur_sys == 'A') {
            m.bootable_a = 1; m.successful_a = 1; m.active_a = 1; m.active_b = 0; m.boot_attempts_a = 0;
        } else {
            m.bootable_b = 1; m.successful_b = 1; m.active_b = 1; m.active_a = 0; m.boot_attempts_b = 0;
        }
        if (app_cur == 'A') {
            m.app_slot.bootable_a = 1; m.app_slot.successful_a = 1; m.app_slot.active_a = 1;
            m.app_slot.active_b = 0; m.app_slot.boot_attempts_a = 0;
        } else {
            m.app_slot.bootable_b = 1; m.app_slot.successful_b = 1; m.app_slot.active_b = 1;
            m.app_slot.active_a = 0; m.app_slot.boot_attempts_b = 0;
        }
        if (res_cur == 'A') {
            m.res_slot.bootable_a = 1; m.res_slot.successful_a = 1; m.res_slot.active_a = 1;
            m.res_slot.active_b = 0; m.res_slot.boot_attempts_a = 0;
        } else {
            m.res_slot.bootable_b = 1; m.res_slot.successful_b = 1; m.res_slot.active_b = 1;
            m.res_slot.active_a = 0; m.res_slot.boot_attempts_b = 0;
        }
        m.ota_in_progress = 0;
        if (misc_commit(&m) != 0)
            return 1;
        printf("Confirmed active combination: System=%c, App=%c, Resource=%c\n",
               cur_sys, app_cur, res_cur);
        return 0;
    }

    if (do_clear_prog) {
        misc_info_t m;
        int misc_ok = (misc_load(&m, 0) == 0);
        char cur_sys = sys_slot ? sys_slot : (misc_ok ? (m.active_a ? 'A' : 'B') : 0);
        if (!cur_sys)
            return 1;
        if (!misc_ok)
            init_default_misc_for_slot(&m, cur_sys);
        if (m.ota_in_progress) {
            uint8_t prog = m.ota_in_progress;
            m.ota_in_progress = 0;
            if (prog & 0x1U) {
                if (cur_sys == 'A') m.bootable_b = 0; else m.bootable_a = 0;
            }
            if (prog & 0x2U) {
                char app_cur = get_running_subslot(" /app ", APP_A_DEVICE, APP_B_DEVICE, &m.app_slot);
                if (app_cur == 'A') m.app_slot.bootable_b = 0; else m.app_slot.bootable_a = 0;
            }
            if (prog & 0x4U) {
                char res_cur = get_running_subslot(" /resource ", RES_A_DEVICE, RES_B_DEVICE, &m.res_slot);
                if (res_cur == 'A') m.res_slot.bootable_b = 0; else m.res_slot.bootable_a = 0;
            }
            if (misc_commit(&m) != 0)
                return 1;
            printf("Cleared interrupted OTA state (mask=0x%x)\n", prog);
        }
        return 0;
    }

    if (do_rollback) {
        misc_info_t m;
        if (misc_load(&m, 0) != 0) {
            fprintf(stderr, "Error: Cannot rollback with invalid misc partition\n");
            return 1;
        }
        char cur_sys = sys_slot ? sys_slot : (m.active_a ? 'A' : 'B');
        char app_cur = get_running_subslot(" /app ", APP_A_DEVICE, APP_B_DEVICE, &m.app_slot);
        char res_cur = get_running_subslot(" /resource ", RES_A_DEVICE, RES_B_DEVICE, &m.res_slot);
        const char *dom = domain_arg ? domain_arg : "auto";
        int rolled = 0;

        if (strcmp(dom, "app") == 0) {
            if (rollback_subslot(&m.app_slot, app_cur, "App") != 0)
                return 1;
            rolled = 1;
        } else if (strcmp(dom, "res") == 0 || strcmp(dom, "resource") == 0) {
            if (rollback_subslot(&m.res_slot, res_cur, "Resource") != 0)
                return 1;
            rolled = 1;
        } else if (strcmp(dom, "sys") == 0 || strcmp(dom, "system") == 0) {
            uint8_t other_boot = (cur_sys == 'A') ? m.bootable_b : m.bootable_a;
            if (!other_boot) {
                fprintf(stderr, "Error: Fallback System slot is not bootable\n");
                return 1;
            }
            if (cur_sys == 'A') {
                m.bootable_a = 0; m.successful_a = 0; m.active_a = 0; m.boot_attempts_a = 0;
                m.active_b = 1; m.boot_attempts_b = 0; m.retry_count_b = DEFAULT_RETRY_COUNT;
                memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                strcpy(m.slot_suffix, "_b");
            } else {
                m.bootable_b = 0; m.successful_b = 0; m.active_b = 0; m.boot_attempts_b = 0;
                m.active_a = 1; m.boot_attempts_a = 0; m.retry_count_a = DEFAULT_RETRY_COUNT;
                memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                strcpy(m.slot_suffix, "_a");
            }
            printf("Rolled back System from slot %c to slot %c\n", cur_sys, get_inactive_slot(cur_sys));
            rolled = 1;
        } else {
            uint8_t sys_succ = (cur_sys == 'A') ? m.successful_a : m.successful_b;
            uint8_t app_succ = (app_cur == 'A') ? m.app_slot.successful_a : m.app_slot.successful_b;
            uint8_t res_succ = (res_cur == 'A') ? m.res_slot.successful_a : m.res_slot.successful_b;

            if (!app_succ && rollback_subslot(&m.app_slot, app_cur, "App") == 0)
                rolled = 1;
            if (!res_succ && rollback_subslot(&m.res_slot, res_cur, "Resource") == 0)
                rolled = 1;
            if (!sys_succ || (!rolled && strcmp(dom, "auto") == 0)) {
                uint8_t other_boot = (cur_sys == 'A') ? m.bootable_b : m.bootable_a;
                if (!other_boot) {
                    if (!rolled) {
                        fprintf(stderr, "Error: Fallback System slot is not bootable\n");
                        return 1;
                    }
                } else {
                    if (cur_sys == 'A') {
                        m.bootable_a = 0; m.successful_a = 0; m.active_a = 0; m.boot_attempts_a = 0;
                        m.active_b = 1; m.boot_attempts_b = 0; m.retry_count_b = DEFAULT_RETRY_COUNT;
                        memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                        strcpy(m.slot_suffix, "_b");
                    } else {
                        m.bootable_b = 0; m.successful_b = 0; m.active_b = 0; m.boot_attempts_b = 0;
                        m.active_a = 1; m.boot_attempts_a = 0; m.retry_count_a = DEFAULT_RETRY_COUNT;
                        memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                        strcpy(m.slot_suffix, "_a");
                    }
                    printf("Rolled back System from slot %c to slot %c\n", cur_sys, get_inactive_slot(cur_sys));
                    rolled = 1;
                }
            }
        }

        if (!rolled)
            return 1;
        m.ota_in_progress = 0;
        return (misc_commit(&m) == 0) ? 0 : 1;
    }

    if (do_upgrade) {
        if ((kernel_file != NULL) != (rootfs_file != NULL)) {
            fprintf(stderr, "Error: System domain requires BOTH --kernel (-k) and --rootfs (-f) together\n");
            return 1;
        }
        int upg_uboot = (uboot_file != NULL) ? 1 : 0;
        int upg_sys   = (kernel_file && rootfs_file) ? 1 : 0;
        int upg_app   = (app_file != NULL) ? 1 : 0;
        int upg_res   = (res_file != NULL) ? 1 : 0;

        if (!upg_uboot && !upg_sys && !upg_app && !upg_res) {
            fprintf(stderr, "Error: At least one target (--uboot, --kernel+--rootfs, --app, or --resource) required for --upgrade\n");
            return 1;
        }

        fs_image_info_t u_info, f_info, a_info, r_info;
        memset(&u_info, 0, sizeof(u_info));
        memset(&f_info, 0, sizeof(f_info));
        memset(&a_info, 0, sizeof(a_info));
        memset(&r_info, 0, sizeof(r_info));

        if (upg_uboot && !upg_sys && !upg_app && !upg_res) {
            const char *u_dev = select_xboot_target_dev(uboot_file);
            printf("Validating X2000 xboot/uboot image for %s...\n", u_dev);
            if (validate_xboot_file(uboot_file, u_dev, &u_info) != 0)
                return 1;
            if (flash_xboot_verified(u_dev, uboot_file, &u_info, force_init_ddr_id) != 0)
                return 1;
            printf("X2000 xboot/uboot flashed and verified successfully to %s (%llu bytes)\n",
                   u_dev, (unsigned long long)u_info.total_out_bytes);
            return 0;
        }

        if (!sys_slot) {
            fprintf(stderr, "Error: Cannot determine current running System slot\n");
            return 1;
        }

        misc_info_t m;
        if (misc_load(&m, 1) != 0)
            init_default_misc_for_slot(&m, sys_slot);

        char app_cur = get_running_subslot(" /app ", APP_A_DEVICE, APP_B_DEVICE, &m.app_slot);
        char res_cur = get_running_subslot(" /resource ", RES_A_DEVICE, RES_B_DEVICE, &m.res_slot);

        if (upg_sys) {
            uint8_t s_succ = (sys_slot == 'A') ? m.successful_a : m.successful_b;
            if (!s_succ) {
                fprintf(stderr, "Error: Current System slot %c is unconfirmed (successful=0); confirm before upgrading\n",
                        sys_slot);
                return 1;
            }
        }
        if (upg_app) {
            uint8_t a_succ = (app_cur == 'A') ? m.app_slot.successful_a : m.app_slot.successful_b;
            if (!a_succ) {
                fprintf(stderr, "Error: Current App slot %c is unconfirmed (successful=0); confirm before upgrading\n",
                        app_cur);
                return 1;
            }
        }
        if (upg_res) {
            uint8_t r_succ = (res_cur == 'A') ? m.res_slot.successful_a : m.res_slot.successful_b;
            if (!r_succ) {
                fprintf(stderr, "Error: Current Resource slot %c is unconfirmed (successful=0); confirm before upgrading\n",
                        res_cur);
                return 1;
            }
        }

        char sys_target = get_inactive_slot(sys_slot);
        char app_target = get_inactive_slot(app_cur);
        char res_target = get_inactive_slot(res_cur);

        const char *k_dev = (sys_target == 'A') ? KERNEL_A_DEVICE : KERNEL_B_DEVICE;
        const char *f_dev = (sys_target == 'A') ? ROOTFS_A_DEVICE : ROOTFS_B_DEVICE;
        const char *a_dev = (app_target == 'A') ? APP_A_DEVICE    : APP_B_DEVICE;
        const char *r_dev = (res_target == 'A') ? RES_A_DEVICE    : RES_B_DEVICE;

        uint32_t k_crc = 0;
        off_t k_sz = 0;

        const char *u_dev = upg_uboot ? select_xboot_target_dev(uboot_file) : XBOOT_DEVICE;

        /* Validate all requested images completely BEFORE any flashing or misc modification */
        if (upg_uboot) {
            printf("Validating X2000 xboot/uboot image for %s...\n", u_dev);
            if (validate_xboot_file(uboot_file, u_dev, &u_info) != 0)
                return 1;
        }
        if (upg_sys) {
            printf("Validating System images (uImage/xImage + raw ext4/.simg) for target slot %c...\n", sys_target);
            if (validate_uimage_file(kernel_file, k_dev, &k_crc, &k_sz) != 0 ||
                validate_fs_image_file(rootfs_file, f_dev, &f_info) != 0)
                return 1;
        }
        if (upg_app) {
            printf("Validating App image (raw ext4/.simg) for target slot %c...\n", app_target);
            if (validate_fs_image_file(app_file, a_dev, &a_info) != 0)
                return 1;
        }
        if (upg_res) {
            printf("Validating Resource image (raw ext4/.simg) for target slot %c...\n", res_target);
            if (validate_fs_image_file(res_file, r_dev, &r_info) != 0)
                return 1;
        }

        if (upg_uboot) {
            if (flash_xboot_verified(u_dev, uboot_file, &u_info, force_init_ddr_id) != 0)
                return 1;
        }

        /* Mark target subslots unbootable and set ota_in_progress bitmask before flashing */
        uint8_t prog_mask = 0;
        if (upg_sys) {
            prog_mask |= 0x1U;
            if (sys_target == 'A') { m.bootable_a = 0; m.successful_a = 0; m.active_a = 0; m.active_b = 1; }
            else                   { m.bootable_b = 0; m.successful_b = 0; m.active_b = 0; m.active_a = 1; }
        }
        if (upg_app) {
            prog_mask |= 0x2U;
            if (app_target == 'A') { m.app_slot.bootable_a = 0; m.app_slot.successful_a = 0; m.app_slot.active_a = 0; m.app_slot.active_b = 1; }
            else                   { m.app_slot.bootable_b = 0; m.app_slot.successful_b = 0; m.app_slot.active_b = 0; m.app_slot.active_a = 1; }
        }
        if (upg_res) {
            prog_mask |= 0x4U;
            if (res_target == 'A') { m.res_slot.bootable_a = 0; m.res_slot.successful_a = 0; m.res_slot.active_a = 0; m.res_slot.active_b = 1; }
            else                   { m.res_slot.bootable_b = 0; m.res_slot.successful_b = 0; m.res_slot.active_b = 0; m.res_slot.active_a = 1; }
        }
        m.ota_in_progress = prog_mask;
        if (misc_commit(&m) != 0)
            return 1;

        if (upg_sys) {
            printf("Flashing System kernel to %s (%lld bytes)...\n", k_dev, (long long)k_sz);
            if (flash_partition_verified(k_dev, kernel_file, 0, k_crc, k_sz, NULL) != 0)
                return 1;
            if (flash_fs_image_verified("System rootfs", f_dev, rootfs_file, &f_info) != 0)
                return 1;
        }
        if (upg_app) {
            if (flash_fs_image_verified("App", a_dev, app_file, &a_info) != 0)
                return 1;
        }
        if (upg_res) {
            if (flash_fs_image_verified("Resource", r_dev, res_file, &r_info) != 0)
                return 1;
        }

        /* Atomically activate upgraded domain(s) */
        if (upg_sys) {
            if (sys_target == 'A') {
                m.bootable_a = 1; m.successful_a = 0; m.active_a = 1;
                m.boot_attempts_a = 0; m.retry_count_a = DEFAULT_RETRY_COUNT; m.active_b = 0;
                memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                strcpy(m.slot_suffix, "_a");
            } else {
                m.bootable_b = 1; m.successful_b = 0; m.active_b = 1;
                m.boot_attempts_b = 0; m.retry_count_b = DEFAULT_RETRY_COUNT; m.active_a = 0;
                memset(m.slot_suffix, 0, sizeof(m.slot_suffix));
                strcpy(m.slot_suffix, "_b");
            }
        }
        if (upg_app) {
            if (app_target == 'A') {
                m.app_slot.bootable_a = 1; m.app_slot.successful_a = 0; m.app_slot.active_a = 1;
                m.app_slot.boot_attempts_a = 0; m.app_slot.active_b = 0;
            } else {
                m.app_slot.bootable_b = 1; m.app_slot.successful_b = 0; m.app_slot.active_b = 1;
                m.app_slot.boot_attempts_b = 0; m.app_slot.active_a = 0;
            }
        }
        if (upg_res) {
            if (res_target == 'A') {
                m.res_slot.bootable_a = 1; m.res_slot.successful_a = 0; m.res_slot.active_a = 1;
                m.res_slot.boot_attempts_a = 0; m.res_slot.active_b = 0;
            } else {
                m.res_slot.bootable_b = 1; m.res_slot.successful_b = 0; m.res_slot.active_b = 1;
                m.res_slot.boot_attempts_b = 0; m.res_slot.active_a = 0;
            }
        }
        m.ota_in_progress = 0;
        if (misc_commit(&m) != 0)
            return 1;

        printf("Upgrade completed and verified! Next boot combination: System=%c, App=%c, Resource=%c\n",
               upg_sys ? sys_target : sys_slot,
               upg_app ? app_target : app_cur,
               upg_res ? res_target : res_cur);
        return 0;
    }

    if (do_set_label) {
        if (!target_slot || !label_name) {
            print_usage(argv[0]);
            return 1;
        }
        misc_info_t m;
        if (misc_load(&m, 0) != 0)
            init_default_misc_for_slot(&m, sys_slot ? sys_slot : 'A');

        int is_a = (target_slot == 'A' || target_slot == 'a');
        const char *dom = domain_arg ? domain_arg : "sys";

        if (strcmp(dom, "app") == 0 || strcmp(dom, "res") == 0 || strcmp(dom, "resource") == 0) {
            subslot_meta_t *sub = (strcmp(dom, "app") == 0) ? &m.app_slot : &m.res_slot;
            if (strcmp(label_name, "bootable") == 0) {
                if (is_a) sub->bootable_a = (uint8_t)label_value; else sub->bootable_b = (uint8_t)label_value;
            } else if (strcmp(label_name, "successful") == 0) {
                if (is_a) sub->successful_a = (uint8_t)label_value; else sub->successful_b = (uint8_t)label_value;
            } else if (strcmp(label_name, "active") == 0) {
                if (is_a) { sub->active_a = label_value ? 1 : 0; sub->active_b = sub->active_a ? 0 : 1; }
                else      { sub->active_b = label_value ? 1 : 0; sub->active_a = sub->active_b ? 0 : 1; }
            } else if (strcmp(label_name, "boot_attempts") == 0) {
                if (is_a) sub->boot_attempts_a = (uint8_t)label_value; else sub->boot_attempts_b = (uint8_t)label_value;
            } else {
                fprintf(stderr, "Unknown label: %s\n", label_name);
                return 1;
            }
        } else {
            if (strcmp(label_name, "bootable") == 0) {
                if (is_a) m.bootable_a = (uint8_t)label_value; else m.bootable_b = (uint8_t)label_value;
            } else if (strcmp(label_name, "successful") == 0) {
                if (is_a) m.successful_a = (uint8_t)label_value; else m.successful_b = (uint8_t)label_value;
            } else if (strcmp(label_name, "active") == 0) {
                if (is_a) { m.active_a = label_value ? 1 : 0; m.active_b = m.active_a ? 0 : 1; }
                else      { m.active_b = label_value ? 1 : 0; m.active_a = m.active_b ? 0 : 1; }
            } else if (strcmp(label_name, "boot_attempts") == 0) {
                if (is_a) m.boot_attempts_a = (uint8_t)label_value; else m.boot_attempts_b = (uint8_t)label_value;
            } else {
                fprintf(stderr, "Unknown label: %s\n", label_name);
                return 1;
            }
        }
        if (misc_commit(&m) != 0)
            return 1;
        printf("Updated %s (%s)=%d on slot %c\n", label_name, dom, label_value, target_slot);
        return 0;
    }

    print_usage(argv[0]);
    return 1;
}
