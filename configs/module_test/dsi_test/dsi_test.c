// SPDX-License-Identifier: GPL-2.0
/*
 * dsi_test.c -- Ingenic X2000H Mini-Lite + SeeYA SY049WDM01 (0.49" Micro-OLED)
 *               2-Lane MIPI-DSI Display Pattern, Boot Logo, & Telemetry CLI
 *
 * Architecture & Hardware Notes (A-PCB-MB-TSIN01 + THG02-OLED):
 *   - Kernel stack: S10ko load-display -> soc_fb.ko + lcd_sy049wdm01.ko
 *   - Framebuffer layout: S10ko configures layer0_frames=0, layer1_frames=0,
 *     layer2_frames=2 -> /dev/fb2 holds 2x ARGB8888 mmap buffers while /dev/fb0
 *     is reserved for zero-copy VIC0 NV12 camera preview (Stage 3).
 *   - Mode switching: /sys/devices/platform/seeya049/mode MUST be written while
 *     all /dev/fb* descriptors are closed (jzfb_get_open_count() == 0).
 *   - Boot logo: reads raw JPEG stream (0xFF 0xD8 .. 0xFF 0xD9) from eMMC logo
 *     partition (/dev/mmcblk0p3, up to 2 MiB) with fallback to /usr/share/logo.jpg,
 *     decodes via libjpeg-turbo, aspect-preserving scales & centers onto /dev/fb2.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/fb.h>

#include <jpeglib.h>
#include <jerror.h>

#define SEEYA_SYSFS_DIR       "/sys/devices/platform/seeya049"
#define SEEYA_STATUS_PATH     SEEYA_SYSFS_DIR "/status"
#define SEEYA_MODE_PATH       SEEYA_SYSFS_DIR "/mode"
#define SEEYA_BRIGHTNESS_PATH SEEYA_SYSFS_DIR "/brightness"
#define SEEYA_ROTATE_PATH     SEEYA_SYSFS_DIR "/mirror_flip"
#define SEEYA_COLORBAR_PATH   SEEYA_SYSFS_DIR "/colorbar"
#define SEEYA_STANDBY_PATH    SEEYA_SYSFS_DIR "/standby"

#define UNDERRUN_PARAM_PATH   "/sys/module/soc_fb/parameters/tft_underrun_count"
#define CLK_SUMMARY_PATH      "/sys/kernel/debug/clk/clk_summary"
#define S10KO_SCRIPT_PATH     "/etc/init.d/S10ko"

#define LOGO_PART_BY_LABEL    "/dev/disk/by-partlabel/logo"
#define LOGO_PART_DEV         "/dev/mmcblk0p3"
#define LOGO_SCAN_MAX_BYTES   (2U * 1024U * 1024U)
#define LOGO_READ_CHUNK_BYTES (256U * 1024U)
#define LOGO_FILE_MAX_BYTES   (16U * 1024U * 1024U)

#define EXIT_OK               0
#define EXIT_LINK_OR_FB_ERR   1
#define EXIT_HW_I2C_NACK      2

enum pattern_id {
	PAT_STRIPE = 0,
	PAT_CHECKER,
	PAT_BORDER,
	PAT_CROSS,
	PAT_SOLID,
	PAT_COLORBAR,
	PAT_LOGO,
};

struct mode_desc {
	const char *name;
	uint32_t w;
	uint32_t h;
	uint32_t fps;
	const char *summary;
};

static const struct mode_desc g_known_modes[] = {
	{ "960p50",  960,  720, 50, "960x720@50Hz -> 1440x1080 (1.5x SCACTRL=2, CASET=0x00A0, 780Mbps) [default]" },
	{ "960p60",  960,  720, 60, "960x720@60Hz -> 1440x1080 (1.5x SCACTRL=2, CASET=0x00A0, 780Mbps)" },
	{ "1440p40", 1440, 1080, 40, "1440x1080@40Hz native 1:1 (SCACTRL=0, CASET=0x00A0, 975Mbps)" },
	{ "1440p50", 1440, 1080, 50, "1440x1080@50Hz native 1:1 (SCACTRL=0, 1000Mbps cap diagnostic)" },
	{ "1280p50", 1280,  720, 50, "1280x720@50Hz -> 1920x1080/1440 window (SCACTRL=1, CASET=0x0050, 950Mbps)" },
	{ "540p50",  720,  540, 50, "720x540@50Hz -> 1440x1080 (2.0x SCACTRL=3, CASET=0x00A0, 500Mbps)" },
};

struct seeya_telemetry {
	bool status_read_ok;
	bool has_tps_ack;
	int  tps65132_ack;
	bool has_sy049_ack;
	int  sy049_ack;
	bool has_softstart;
	int  softstart_active;
	bool has_last_err;
	int  last_i2c_err;

	bool has_0a00;
	uint32_t r0a00;
	bool has_0500;
	uint32_t r0500;
	bool has_6600;
	uint32_t r6600;
	bool has_6800;
	uint32_t r6800;

	bool b608_locked;
	bool has_b608;
	uint32_t rb608;

	bool has_underrun;
	long underrun_count;

	long epll_hz;
	long mpll_hz;
	long mux_lcd_hz;
	long div_lcd_hz;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void install_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGHUP, SIG_IGN);
}

static long long monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

static int read_text_file(const char *path, char *buf, size_t sz)
{
	int fd;
	ssize_t n;

	if (!buf || sz == 0)
		return -1;
	buf[0] = '\0';
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sz - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	return 0;
}

static void trim_inplace(char *s)
{
	size_t len;
	char *p = s;

	while (*p && isspace((unsigned char)*p))
		p++;
	if (p != s)
		memmove(s, p, strlen(p) + 1);
	len = strlen(s);
	while (len > 0 && isspace((unsigned char)s[len - 1]))
		s[--len] = '\0';
}

static int write_sysfs_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	ssize_t n, want;
	int saved_errno;

	if (fd < 0)
		return -errno;
	want = (ssize_t)strlen(val);
	n = write(fd, val, (size_t)want);
	saved_errno = errno;
	close(fd);
	if (n < 0)
		return -saved_errno;
	return (n == want) ? 0 : -EIO;
}

/* --------------------------------------------------------------------------
 * Process & Module Auto-Load Helpers
 * -------------------------------------------------------------------------- */

static bool proc_alive_non_zombie(pid_t pid)
{
	char path[64], buf[256];
	char *rparen;

	if (kill(pid, 0) != 0 && errno == ESRCH)
		return false;
	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	if (read_text_file(path, buf, sizeof(buf)) != 0)
		return false;
	rparen = strrchr(buf, ')');
	if (rparen && rparen[1] == ' ' && rparen[2] == 'Z')
		return false;
	return true;
}

static void stop_other_dsi_test_instances(void)
{
	DIR *d = opendir("/proc");
	struct dirent *de;
	pid_t self = getpid();
	pid_t pids[32];
	int n = 0;

	if (!d)
		return;

	while ((de = readdir(d)) != NULL && n < (int)(sizeof(pids) / sizeof(pids[0]))) {
		char path[64], comm[64];
		pid_t pid;

		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		pid = (pid_t)atoi(de->d_name);
		if (pid <= 1 || pid == self)
			continue;
		snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
		if (read_text_file(path, comm, sizeof(comm)) != 0)
			continue;
		trim_inplace(comm);
		if (strcmp(comm, "dsi_test") == 0)
			pids[n++] = pid;
	}
	closedir(d);

	if (n == 0)
		return;

	for (int i = 0; i < n; i++)
		(void)kill(pids[i], SIGTERM);

	for (int waited_ms = 0; waited_ms < 1500; waited_ms += 50) {
		int alive = 0;

		for (int i = 0; i < n; i++) {
			if (proc_alive_non_zombie(pids[i]))
				alive++;
		}
		if (alive == 0)
			return;
		usleep(50 * 1000);
	}

	for (int i = 0; i < n; i++)
		(void)kill(pids[i], SIGKILL);
	usleep(100 * 1000);
}

static int ensure_display_modules_loaded(const char *initial_mode)
{
	pid_t pid;
	int status = 0;

	if (access(SEEYA_STATUS_PATH, R_OK) == 0)
		return 0;

	if (access(S10KO_SCRIPT_PATH, X_OK) != 0) {
		fprintf(stderr, "[dsi_test] ERROR: %s missing and %s not executable\n",
			SEEYA_STATUS_PATH, S10KO_SCRIPT_PATH);
		return -1;
	}

	printf("[dsi_test] %s absent; auto-loading display stack via '%s load-display'%s%s...\n",
	       SEEYA_STATUS_PATH, S10KO_SCRIPT_PATH,
	       initial_mode ? " (SY049_DEFAULT_MODE=" : "",
	       initial_mode ? initial_mode : "");
	fflush(stdout);

	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "[dsi_test] ERROR: fork() failed: %s\n", strerror(errno));
		return -1;
	}
	if (pid == 0) {
		char *const args[] = { (char *)S10KO_SCRIPT_PATH, (char *)"load-display", NULL };

		if (initial_mode && initial_mode[0])
			setenv("SY049_DEFAULT_MODE", initial_mode, 1);
		execv(S10KO_SCRIPT_PATH, args);
		_exit(127);
	}

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			break;
	}

	for (int tries = 0; tries < 20; tries++) {
		if (access(SEEYA_STATUS_PATH, R_OK) == 0)
			return 0;
		usleep(50 * 1000);
	}

	fprintf(stderr, "[dsi_test] ERROR: %s still absent after '%s load-display'\n",
		SEEYA_STATUS_PATH, S10KO_SCRIPT_PATH);
	return -1;
}

/* --------------------------------------------------------------------------
 * Mode Normalization & Pre-Open Mode Switch
 * -------------------------------------------------------------------------- */

static const char *normalize_mode_name(const char *arg)
{
	if (!arg || !arg[0])
		return NULL;
	if (!strcasecmp(arg, "960p50") || !strcasecmp(arg, "960@50") || !strcasecmp(arg, "960x720@50"))
		return "960p50";
	if (!strcasecmp(arg, "960p60") || !strcasecmp(arg, "960@60") || !strcasecmp(arg, "960x720@60"))
		return "960p60";
	if (!strcasecmp(arg, "1440p40") || !strcasecmp(arg, "1440@40") || !strcasecmp(arg, "1440x1080@40"))
		return "1440p40";
	if (!strcasecmp(arg, "1440p50") || !strcasecmp(arg, "1440@50") || !strcasecmp(arg, "1440x1080@50"))
		return "1440p50";
	if (!strcasecmp(arg, "1280p50") || !strcasecmp(arg, "1280@50") || !strcasecmp(arg, "720p50"))
		return "1280p50";
	if (!strcasecmp(arg, "540p50") || !strcasecmp(arg, "540@50") || !strcasecmp(arg, "720x540@50"))
		return "540p50";
	return NULL;
}

static void powerdown_fb_before_mode_switch(void)
{
	static const char *const cands[] = { "/dev/fb2", "/dev/fb0", "/dev/fb1", "/dev/fb3" };

	for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
		int fd = open(cands[i], O_RDWR);

		if (fd < 0)
			continue;
		(void)ioctl(fd, FBIOBLANK, FB_BLANK_POWERDOWN);
		close(fd);
	}
}

static int apply_panel_mode_pre_open(const char *mode_name)
{
	char cur[64];
	int rc;

	if (!mode_name)
		return 0;

	if (read_text_file(SEEYA_MODE_PATH, cur, sizeof(cur)) == 0) {
		trim_inplace(cur);
		/* Handle formats like "960p50" or "[960p50] 960p60 ..." */
		if (strcmp(cur, mode_name) == 0) {
			printf("[dsi_test] mode already '%s'\n", mode_name);
			return 0;
		}
		char bracketed[32];

		snprintf(bracketed, sizeof(bracketed), "[%s]", mode_name);
		if (strstr(cur, bracketed) != NULL) {
			printf("[dsi_test] mode already '%s'\n", mode_name);
			return 0;
		}
	}

	/* Ensure all layers are powered down and all /dev/fb* fds are closed first */
	powerdown_fb_before_mode_switch();

	printf("[dsi_test] switching %s -> %s (with all /dev/fb* closed)...\n",
	       SEEYA_MODE_PATH, mode_name);
	rc = write_sysfs_str(SEEYA_MODE_PATH, mode_name);
	if (rc < 0) {
		fprintf(stderr, "[dsi_test] ERROR: write '%s' to %s failed: %s\n",
			mode_name, SEEYA_MODE_PATH, strerror(-rc));
		return -1;
	}
	return 0;
}

/* --------------------------------------------------------------------------
 * Framebuffer Auto-Discovery & Pixel Drawing Primitives
 * -------------------------------------------------------------------------- */

struct fb_ctx {
	int fd;
	char dev_path[64];
	struct fb_fix_screeninfo fix;
	struct fb_var_screeninfo var;
	uint8_t *map;
	uint8_t *draw_base;
	size_t map_len;
	size_t frame_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t bpp;
	uint32_t target_yoffset;
};

static int open_and_select_fb(const char *explicit_dev, struct fb_ctx *ctx)
{
	static const char *const auto_devs[] = {
		"/dev/fb2", "/dev/fb0", "/dev/fb1", "/dev/fb3"
	};
	const char *const *list = auto_devs;
	size_t count = sizeof(auto_devs) / sizeof(auto_devs[0]);

	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = -1;

	if (explicit_dev && explicit_dev[0]) {
		list = &explicit_dev;
		count = 1;
	}

	for (size_t i = 0; i < count; i++) {
		const char *path = list[i];
		struct fb_fix_screeninfo fix;
		struct fb_var_screeninfo var;
		size_t bytes_pp, min_bytes;
		int fd = open(path, O_RDWR);

		if (fd < 0)
			continue;

		memset(&fix, 0, sizeof(fix));
		memset(&var, 0, sizeof(var));
		if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) < 0 ||
		    ioctl(fd, FBIOGET_VSCREENINFO, &var) < 0) {
			close(fd);
			continue;
		}

		bytes_pp = (var.bits_per_pixel + 7U) / 8U;
		min_bytes = (size_t)var.xres * (size_t)var.yres * bytes_pp;
		if (min_bytes == 0 || (size_t)fix.smem_len < min_bytes) {
			if (explicit_dev) {
				fprintf(stderr,
					"[dsi_test] ERROR: %s has smem_len=%u (< %zu needed for %ux%u@%ubpp)\n",
					path, fix.smem_len, min_bytes,
					var.xres, var.yres, var.bits_per_pixel);
			}
			close(fd);
			continue;
		}

		ctx->fd = fd;
		snprintf(ctx->dev_path, sizeof(ctx->dev_path), "%s", path);
		ctx->fix = fix;
		ctx->var = var;
		ctx->width = var.xres;
		ctx->height = var.yres;
		ctx->stride = fix.line_length ? fix.line_length : (uint32_t)(var.xres * bytes_pp);
		ctx->bpp = var.bits_per_pixel;
		ctx->frame_bytes = (size_t)ctx->stride * (size_t)ctx->height;
		ctx->map_len = fix.smem_len;

		ctx->map = mmap(NULL, ctx->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (ctx->map == MAP_FAILED) {
			fprintf(stderr, "[dsi_test] ERROR: mmap(%s, %zu) failed: %s\n",
				path, ctx->map_len, strerror(errno));
			ctx->map = NULL;
			close(fd);
			ctx->fd = -1;
			return -1;
		}

		/*
		 * Select inactive back-buffer when double-buffered (e.g. /dev/fb2
		 * yres_virtual = 2 * yres): during early boot the kernel kthread
		 * scans frame 0 (yoffset = 0, black) throughout the dark curtain,
		 * so rendering into frame 1 (yoffset = yres) and flipping with
		 * FBIOPAN_DISPLAY guarantees atomic, tear-free presentation.
		 */
		if (ctx->var.yres_virtual >= 2U * ctx->height &&
		    ctx->fix.ypanstep > 0U &&
		    (ctx->height % ctx->fix.ypanstep) == 0U &&
		    ctx->map_len >= 2U * ctx->frame_bytes) {
			ctx->target_yoffset = (ctx->var.yoffset < ctx->height) ?
					      ctx->height : 0U;
		} else {
			ctx->target_yoffset = 0U;
		}
		ctx->draw_base = ctx->map + (size_t)ctx->target_yoffset * (size_t)ctx->stride;

		printf("[dsi_test] selected %s: %ux%u (virtual %ux%u, cur_yoff=%u -> draw_yoff=%u), %ubpp, stride=%u, smem_len=%u (%zu frames)\n",
		       ctx->dev_path, ctx->width, ctx->height,
		       ctx->var.xres_virtual, ctx->var.yres_virtual,
		       ctx->var.yoffset, ctx->target_yoffset,
		       ctx->bpp, ctx->stride, ctx->fix.smem_len,
		       ctx->frame_bytes ? (ctx->map_len / ctx->frame_bytes) : 0);
		return 0;
	}

	fprintf(stderr, "[dsi_test] ERROR: no usable framebuffer found with smem_len >= xres*yres*bpp\n");
	return -1;
}

static void close_fb(struct fb_ctx *ctx, bool keep_display, bool had_colorbar)
{
	if (!ctx)
		return;

	if (!keep_display) {
		uint8_t *base = ctx->draw_base ? ctx->draw_base : ctx->map;

		if (had_colorbar)
			(void)write_sysfs_str(SEEYA_COLORBAR_PATH, "0");
		if (ctx->map && base && ctx->frame_bytes > 0 &&
		    (size_t)(base - ctx->map) + ctx->frame_bytes <= ctx->map_len)
			memset(base, 0, ctx->frame_bytes);
		if (ctx->fd >= 0)
			(void)ioctl(ctx->fd, FBIOBLANK, FB_BLANK_POWERDOWN);
	}

	if (ctx->map && ctx->map != MAP_FAILED) {
		munmap(ctx->map, ctx->map_len);
		ctx->map = NULL;
		ctx->draw_base = NULL;
	}
	if (ctx->fd >= 0) {
		close(ctx->fd);
		ctx->fd = -1;
	}
}

static inline uint32_t pack_pixel32(const struct fb_var_screeninfo *v,
				    uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t px = 0;

	if (v->red.length == 8 && v->green.length == 8 && v->blue.length == 8) {
		px |= ((uint32_t)r << v->red.offset);
		px |= ((uint32_t)g << v->green.offset);
		px |= ((uint32_t)b << v->blue.offset);
		if (v->transp.length > 0)
			px |= (((1U << v->transp.length) - 1U) << v->transp.offset);
		else
			px |= 0xFF000000U;
		return px;
	}
	return 0xFF000000U | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint16_t pack_pixel16(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((uint16_t)(r >> 3) << 11) |
			  ((uint16_t)(g >> 2) << 5) |
			  (uint16_t)(b >> 3));
}

static inline void put_px(struct fb_ctx *ctx, uint32_t x, uint32_t y,
			  uint8_t r, uint8_t g, uint8_t b)
{
	if (x >= ctx->width || y >= ctx->height)
		return;
	uint8_t *row = ctx->draw_base + (size_t)y * ctx->stride;

	if (ctx->bpp == 32) {
		((uint32_t *)row)[x] = pack_pixel32(&ctx->var, r, g, b);
	} else if (ctx->bpp == 16) {
		((uint16_t *)row)[x] = pack_pixel16(r, g, b);
	}
}

static void fill_rect(struct fb_ctx *ctx, uint32_t x0, uint32_t y0,
		      uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t x1 = (x0 + w > ctx->width) ? ctx->width : (x0 + w);
	uint32_t y1 = (y0 + h > ctx->height) ? ctx->height : (y0 + h);

	if (x0 >= x1 || y0 >= y1)
		return;

	if (ctx->bpp == 32) {
		uint32_t px = pack_pixel32(&ctx->var, r, g, b);

		for (uint32_t y = y0; y < y1; y++) {
			uint32_t *row = (uint32_t *)(ctx->draw_base + (size_t)y * ctx->stride);

			for (uint32_t x = x0; x < x1; x++)
				row[x] = px;
		}
	} else {
		for (uint32_t y = y0; y < y1; y++) {
			for (uint32_t x = x0; x < x1; x++)
				put_px(ctx, x, y, r, g, b);
		}
	}
}

static void draw_hline(struct fb_ctx *ctx, uint32_t x0, uint32_t x1, uint32_t y,
		       uint8_t r, uint8_t g, uint8_t b)
{
	if (y >= ctx->height)
		return;
	if (x0 > x1) {
		uint32_t t = x0;
		x0 = x1;
		x1 = t;
	}
	if (x1 >= ctx->width)
		x1 = ctx->width - 1;
	fill_rect(ctx, x0, y, x1 - x0 + 1, 1, r, g, b);
}

static void draw_vline(struct fb_ctx *ctx, uint32_t x, uint32_t y0, uint32_t y1,
		       uint8_t r, uint8_t g, uint8_t b)
{
	if (x >= ctx->width)
		return;
	if (y0 > y1) {
		uint32_t t = y0;
		y0 = y1;
		y1 = t;
	}
	if (y1 >= ctx->height)
		y1 = ctx->height - 1;
	fill_rect(ctx, x, y0, 1, y1 - y0 + 1, r, g, b);
}

/* Minimal 5x7 ASCII glyph table for digits + 'x' + 'p' + '-' */
static const uint8_t *glyph_5x7(char c)
{
	static const uint8_t digits[10][7] = {
		{0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, /* 0 */
		{0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* 1 */
		{0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}, /* 2 */
		{0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E}, /* 3 */
		{0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, /* 4 */
		{0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, /* 5 */
		{0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, /* 6 */
		{0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, /* 7 */
		{0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, /* 8 */
		{0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, /* 9 */
	};
	static const uint8_t gx[7] = {0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x00};
	static const uint8_t gp[7] = {0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10, 0x10};
	static const uint8_t gd[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};

	if (c >= '0' && c <= '9')
		return digits[c - '0'];
	if (c == 'x' || c == 'X')
		return gx;
	if (c == 'p' || c == 'P')
		return gp;
	if (c == '-')
		return gd;
	return NULL;
}

static void draw_label_5x7(struct fb_ctx *ctx, uint32_t x0, uint32_t y0,
			   const char *text, uint32_t scale,
			   uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t x = x0;

	if (!text || scale == 0)
		return;
	for (const char *p = text; *p; p++) {
		const uint8_t *gl = glyph_5x7(*p);

		if (gl) {
			for (uint32_t row = 0; row < 7; row++) {
				for (uint32_t col = 0; col < 5; col++) {
					if (gl[row] & (1U << (4U - col))) {
						fill_rect(ctx,
							  x + col * scale,
							  y0 + row * scale,
							  scale, scale, r, g, b);
					}
				}
			}
		}
		x += 6U * scale;
	}
}

/* --------------------------------------------------------------------------
 * Test Pattern Renderers (ARGB8888 / RGB565)
 * -------------------------------------------------------------------------- */

static void render_stripe(struct fb_ctx *ctx)
{
	/*
	 * Top 60%: 8 vertical RGBW+CMYK color bars (White, Yellow, Cyan, Green,
	 *          Magenta, Red, Blue, Black)
	 * Next 28%: 4 smooth horizontal 256-step ramps (Red, Green, Blue, Gray)
	 * Bottom 12%: alternating 1px/2px/4px/8px vertical sharpness bursts
	 * Plus 1px white outer perimeter to catch any scaler edge crop immediately.
	 */
	static const uint8_t bars[8][3] = {
		{255, 255, 255}, /* White   */
		{255, 255,   0}, /* Yellow  */
		{  0, 255, 255}, /* Cyan    */
		{  0, 255,   0}, /* Green   */
		{255,   0, 255}, /* Magenta */
		{255,   0,   0}, /* Red     */
		{  0,   0, 255}, /* Blue    */
		{  0,   0,   0}, /* Black   */
	};
	uint32_t w = ctx->width;
	uint32_t h = ctx->height;
	uint32_t y_bars_end = (h * 60U) / 100U;
	uint32_t y_ramp_end = (h * 88U) / 100U;
	uint32_t ramp_h = (y_ramp_end - y_bars_end) / 4U;

	for (int i = 0; i < 8; i++) {
		uint32_t bx0 = (w * (uint32_t)i) / 8U;
		uint32_t bx1 = (w * (uint32_t)(i + 1)) / 8U;

		fill_rect(ctx, bx0, 0, bx1 - bx0, y_bars_end,
			  bars[i][0], bars[i][1], bars[i][2]);
	}

	for (uint32_t band = 0; band < 4; band++) {
		uint32_t by0 = y_bars_end + band * ramp_h;
		uint32_t bh = (band == 3) ? (y_ramp_end - by0) : ramp_h;

		for (uint32_t x = 0; x < w; x++) {
			uint8_t lv = (w > 1) ? (uint8_t)((x * 255U) / (w - 1U)) : 0;
			uint8_t r = (band == 0 || band == 3) ? lv : 0;
			uint8_t g = (band == 1 || band == 3) ? lv : 0;
			uint8_t b = (band == 2 || band == 3) ? lv : 0;

			fill_rect(ctx, x, by0, 1, bh, r, g, b);
		}
	}

	for (uint32_t x = 0; x < w; x++) {
		uint32_t zone = (x * 4U) / w;
		uint32_t period = 1U << zone; /* 1px, 2px, 4px, 8px */
		uint8_t v = (((x / period) & 1U) == 0) ? 255 : 0;

		fill_rect(ctx, x, y_ramp_end, 1, h - y_ramp_end, v, v, v);
	}

	/* 1px white border around full active area */
	draw_hline(ctx, 0, w - 1, 0, 255, 255, 255);
	draw_hline(ctx, 0, w - 1, h - 1, 255, 255, 255);
	draw_vline(ctx, 0, 0, h - 1, 255, 255, 255);
	draw_vline(ctx, w - 1, 0, h - 1, 255, 255, 255);
}

static void render_checker(struct fb_ctx *ctx)
{
	uint32_t w = ctx->width;
	uint32_t h = ctx->height;
	uint32_t cell = (w >= 1280) ? 45U : 30U;

	for (uint32_t y = 0; y < h; y++) {
		uint32_t cy = y / cell;

		for (uint32_t x = 0; x < w; x++) {
			uint8_t v = (((x / cell) + cy) & 1U) ? 255 : 0;

			put_px(ctx, x, y, v, v, v);
		}
	}

	/* 1px white border around (0,0)-(w-1,h-1) */
	draw_hline(ctx, 0, w - 1, 0, 255, 255, 255);
	draw_hline(ctx, 0, w - 1, h - 1, 255, 255, 255);
	draw_vline(ctx, 0, 0, h - 1, 255, 255, 255);
	draw_vline(ctx, w - 1, 0, h - 1, 255, 255, 255);
}

static void render_border(struct fb_ctx *ctx)
{
	/*
	 * Zero-clipping verification pattern for 1.5x SCACTRL=2 + CASET=0x00A0:
	 *   - Solid black canvas
	 *   - Exact 1px white outer perimeter at x=0, x=w-1, y=0, y=h-1
	 *   - Inner 1px gray reference perimeter at inset=8px
	 *   - Distinct colored L-brackets + 1px diagonal ticks at all 4 corners:
	 *       TL = Red, TR = Green, BL = Cyan, BR = Yellow
	 *   - 1px white center crosshair at (w/2, h/2) with 32px ticks
	 *   - Active resolution label (e.g. "960x720") above center
	 */
	uint32_t w = ctx->width;
	uint32_t h = ctx->height;
	uint32_t cx = w / 2U;
	uint32_t cy = h / 2U;
	uint32_t arm = (w < 800) ? 28U : 40U;
	char label[32];

	fill_rect(ctx, 0, 0, w, h, 0, 0, 0);

	/* Inner reference box at 8px inset */
	if (w > 20 && h > 20) {
		draw_hline(ctx, 8, w - 9, 8, 96, 96, 96);
		draw_hline(ctx, 8, w - 9, h - 9, 96, 96, 96);
		draw_vline(ctx, 8, 8, h - 9, 96, 96, 96);
		draw_vline(ctx, w - 9, 8, h - 9, 96, 96, 96);
	}

	/* Center crosshair + tick marks */
	draw_hline(ctx, 0, w - 1, cy, 255, 255, 255);
	draw_vline(ctx, cx, 0, h - 1, 255, 255, 255);
	for (uint32_t off = 64; off < cx; off += 64) {
		draw_vline(ctx, cx - off, cy - 5, cy + 5, 180, 180, 180);
		draw_vline(ctx, cx + off, cy - 5, cy + 5, 180, 180, 180);
	}
	for (uint32_t off = 64; off < cy; off += 64) {
		draw_hline(ctx, cx - 5, cx + 5, cy - off, 180, 180, 180);
		draw_hline(ctx, cx - 5, cx + 5, cy + off, 180, 180, 180);
	}

	/* Corner markers at 2px inset (inside the 1px white outer border) */
	if (w > arm * 2 && h > arm * 2) {
		/* Top-Left: Red */
		fill_rect(ctx, 2, 2, arm, 3, 255, 40, 40);
		fill_rect(ctx, 2, 2, 3, arm, 255, 40, 40);
		/* Top-Right: Green */
		fill_rect(ctx, w - 2 - arm, 2, arm, 3, 40, 255, 40);
		fill_rect(ctx, w - 5, 2, 3, arm, 40, 255, 40);
		/* Bottom-Left: Cyan */
		fill_rect(ctx, 2, h - 5, arm, 3, 0, 220, 255);
		fill_rect(ctx, 2, h - 2 - arm, 3, arm, 0, 220, 255);
		/* Bottom-Right: Yellow */
		fill_rect(ctx, w - 2 - arm, h - 5, arm, 3, 255, 230, 0);
		fill_rect(ctx, w - 5, h - 2 - arm, 3, arm, 255, 230, 0);
	}

	/* Exact 1px white perimeter on (0,0)-(w-1,h-1) drawn last so never overwritten */
	draw_hline(ctx, 0, w - 1, 0, 255, 255, 255);
	draw_hline(ctx, 0, w - 1, h - 1, 255, 255, 255);
	draw_vline(ctx, 0, 0, h - 1, 255, 255, 255);
	draw_vline(ctx, w - 1, 0, h - 1, 255, 255, 255);

	snprintf(label, sizeof(label), "%ux%u", w, h);
	if (cx > 80 && cy > 48)
		draw_label_5x7(ctx, cx + 16, cy - 32, label, 3, 255, 255, 255);
}

static void render_cross(struct fb_ctx *ctx)
{
	uint32_t w = ctx->width;
	uint32_t h = ctx->height;
	uint32_t cx = w / 2U;
	uint32_t cy = h / 2U;

	fill_rect(ctx, 0, 0, w, h, 0, 0, 0);
	draw_hline(ctx, 0, w - 1, cy, 255, 255, 255);
	draw_vline(ctx, cx, 0, h - 1, 255, 255, 255);

	/* Concentric reticle boxes around center */
	for (uint32_t r = 40; r < ((cx < cy) ? cx : cy); r += 80) {
		draw_hline(ctx, cx - r, cx + r, cy - r, 0, 200, 0);
		draw_hline(ctx, cx - r, cx + r, cy + r, 0, 200, 0);
		draw_vline(ctx, cx - r, cy - r, cy + r, 0, 200, 0);
		draw_vline(ctx, cx + r, cy - r, cy + r, 0, 200, 0);
	}

	/* 1px white corner pixels */
	put_px(ctx, 0, 0, 255, 255, 255);
	put_px(ctx, w - 1, 0, 255, 255, 255);
	put_px(ctx, 0, h - 1, 255, 255, 255);
	put_px(ctx, w - 1, h - 1, 255, 255, 255);
}

/* --------------------------------------------------------------------------
 * Boot Logo JPEG Scanner (/dev/mmcblk0p3) + libjpeg Decoder + Aspect Scaler
 * -------------------------------------------------------------------------- */

struct jpeg_jmp_err {
	struct jpeg_error_mgr pub;
	jmp_buf env;
	char msg[JMSG_LENGTH_MAX];
};

static void jpeg_err_exit_cb(j_common_ptr cinfo)
{
	struct jpeg_jmp_err *jerr = (struct jpeg_jmp_err *)cinfo->err;

	(*cinfo->err->format_message)(cinfo, jerr->msg);
	longjmp(jerr->env, 1);
}

/*
 * Locate a complete [0xFF 0xD8 .. outer 0xFF 0xD9] JPEG stream inside raw
 * partition or file bytes (immune to EXIF thumbnails and trailing 0x00/0xFF
 * padding in /dev/mmcblk0p3). During incremental 256 KiB chunk reads, pass
 * allow_tail_fallback=false so embedded EXIF thumbnails cannot prematurely
 * match the backwards tail scan before the outer SOS scan finishes.
 */
static bool find_jpeg_span(const uint8_t *buf, size_t len,
			   size_t *soi_out, size_t *jlen_out,
			   bool allow_tail_fallback)
{
	size_t soi = (size_t)-1;
	size_t min_tail_pos;

	if (!buf || len < 4)
		return false;

	for (size_t i = 0; i + 3 < len; i++) {
		if (buf[i] == 0xFF && buf[i + 1] == 0xD8 && buf[i + 2] == 0xFF) {
			soi = i;
			break;
		}
	}
	if (soi == (size_t)-1)
		return false;

	size_t p = soi + 2;
	min_tail_pos = soi + 4;
	while (p < len) {
		if (buf[p] != 0xFF) {
			p++;
			continue;
		}
		while (p < len && buf[p] == 0xFF)
			p++;
		if (p >= len)
			break;

		uint8_t marker = buf[p++];
		if (marker == 0xD9) { /* Outer EOI */
			*soi_out = soi;
			*jlen_out = p - soi;
			return true;
		}
		if (marker == 0x00 || marker == 0x01 ||
		    (marker >= 0xD0 && marker <= 0xD8)) {
			continue;
		}
		if (p + 2 > len)
			break;

		uint16_t seg_len = ((uint16_t)buf[p] << 8) | (uint16_t)buf[p + 1];
		if (seg_len < 2 || p + seg_len > len)
			break;
		p += seg_len;
		if (p + 2 > min_tail_pos)
			min_tail_pos = p + 2;

		if (marker == 0xDA) { /* SOS: scan entropy-coded data */
			while (p < len) {
				if (buf[p] != 0xFF) {
					p++;
					continue;
				}
				if (p + 1 >= len) {
					p++;
					break;
				}
				uint8_t next = buf[p + 1];

				if (next == 0x00 || (next >= 0xD0 && next <= 0xD7)) {
					p += 2; /* Stuffed 0x00 or RSTn */
					continue;
				}
				if (next == 0xFF) {
					p++;
					continue;
				}
				/* Next real marker (e.g. 0xFFD9 EOI or multi-scan SOS/DHT) */
				break;
			}
		}
	}

	if (!allow_tail_fallback)
		return false;

	/* Fallback at EOF/max_bytes: scan backwards past header segments for last 0xFF 0xD9 */
	for (size_t i = len; i >= min_tail_pos; i--) {
		if (buf[i - 2] == 0xFF && buf[i - 1] == 0xD9) {
			*soi_out = soi;
			*jlen_out = i - soi;
			return true;
		}
	}
	return false;
}

static uint8_t *load_jpeg_from_source(const char *path, size_t max_bytes,
				      size_t *jpeg_len_out, size_t *soi_off_out)
{
	struct stat st;
	int fd;
	size_t cap = max_bytes;
	uint8_t *raw = NULL;
	size_t total = 0;
	size_t soi = 0, jlen = 0;
	bool found = false;
	bool hit_eof = false;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;

	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
		if (st.st_size <= 4) {
			close(fd);
			return NULL;
		}
		cap = (size_t)st.st_size;
		if (cap > LOGO_FILE_MAX_BYTES)
			cap = LOGO_FILE_MAX_BYTES;
	}

	raw = malloc(cap);
	if (!raw) {
		close(fd);
		return NULL;
	}

	/*
	 * Read in 256 KiB chunks and check for outer JPEG EOI (0xFF 0xD9) after
	 * each chunk so a ~183 KiB logo in /dev/mmcblk0p3 reads only 256 KiB
	 * instead of scanning the full 2 MiB partition (while still supporting
	 * up to 2 MiB JPEGs).
	 */
	while (total < cap && !hit_eof) {
		size_t chunk_goal = total + LOGO_READ_CHUNK_BYTES;

		if (chunk_goal > cap)
			chunk_goal = cap;

		while (total < chunk_goal) {
			ssize_t n = read(fd, raw + total, chunk_goal - total);

			if (n < 0) {
				if (errno == EINTR)
					continue;
				hit_eof = true;
				break;
			}
			if (n == 0) {
				hit_eof = true;
				break;
			}
			total += (size_t)n;
		}

		if (find_jpeg_span(raw, total, &soi, &jlen, false)) {
			found = true;
			break;
		}
	}
	close(fd);

	if (!found && !find_jpeg_span(raw, total, &soi, &jlen, true)) {
		free(raw);
		return NULL;
	}

	if (soi > 0)
		memmove(raw, raw + soi, jlen);
	*jpeg_len_out = jlen;
	if (soi_off_out)
		*soi_off_out = soi;
	return raw;
}

static void clear_letterbox_bars(struct fb_ctx *ctx,
				 uint32_t dst_x0, uint32_t dst_y0,
				 uint32_t dst_w, uint32_t dst_h)
{
	if (dst_y0 > 0)
		fill_rect(ctx, 0, 0, ctx->width, dst_y0, 0, 0, 0);
	if (dst_y0 + dst_h < ctx->height)
		fill_rect(ctx, 0, dst_y0 + dst_h,
			  ctx->width, ctx->height - (dst_y0 + dst_h), 0, 0, 0);
	if (dst_x0 > 0)
		fill_rect(ctx, 0, dst_y0, dst_x0, dst_h, 0, 0, 0);
	if (dst_x0 + dst_w < ctx->width)
		fill_rect(ctx, dst_x0 + dst_w, dst_y0,
			  ctx->width - (dst_x0 + dst_w), dst_h, 0, 0, 0);
}

static void compute_centered_rect(uint32_t src_w, uint32_t src_h,
				  uint32_t fb_w, uint32_t fb_h,
				  uint32_t *dst_w_out, uint32_t *dst_h_out,
				  uint32_t *dst_x0_out, uint32_t *dst_y0_out)
{
	uint32_t dst_w, dst_h;

	if ((uint64_t)src_w * (uint64_t)fb_h >= (uint64_t)src_h * (uint64_t)fb_w) {
		dst_w = fb_w;
		dst_h = (uint32_t)(((uint64_t)src_h * (uint64_t)fb_w + src_w / 2U) / src_w);
	} else {
		dst_h = fb_h;
		dst_w = (uint32_t)(((uint64_t)src_w * (uint64_t)fb_h + src_h / 2U) / src_h);
	}
	if (dst_w == 0)
		dst_w = 1;
	if (dst_w > fb_w)
		dst_w = fb_w;
	if (dst_h == 0)
		dst_h = 1;
	if (dst_h > fb_h)
		dst_h = fb_h;

	*dst_w_out = dst_w;
	*dst_h_out = dst_h;
	*dst_x0_out = (fb_w - dst_w) / 2U;
	*dst_y0_out = (fb_h - dst_h) / 2U;
}

static int decode_and_scale_jpeg_to_fb(const uint8_t *jpeg_buf, size_t jpeg_len,
				       const char *src_desc, struct fb_ctx *ctx)
{
	struct jpeg_decompress_struct cinfo;
	struct jpeg_jmp_err jerr;
	uint8_t * volatile rgb_img = NULL;
	uint32_t src_w, src_h, dst_w, dst_h, dst_x0, dst_y0;
	bool is_cmyk, is_1to1;
	bool volatile direct_fb32 = false;

	memset(&cinfo, 0, sizeof(cinfo));
	memset(&jerr, 0, sizeof(jerr));
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpeg_err_exit_cb;

	if (setjmp(jerr.env)) {
		fprintf(stderr, "[dsi_test] WARN: libjpeg decode failed on %s: %s\n",
			src_desc, jerr.msg);
		jpeg_destroy_decompress(&cinfo);
		free(rgb_img);
		return -1;
	}

	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, (unsigned char *)jpeg_buf, (unsigned long)jpeg_len);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo);
		return -1;
	}

	if (cinfo.image_width == 0 || cinfo.image_height == 0 ||
	    cinfo.image_width > 8192 || cinfo.image_height > 8192) {
		jpeg_destroy_decompress(&cinfo);
		return -1;
	}

	compute_centered_rect(cinfo.image_width, cinfo.image_height,
			      ctx->width, ctx->height,
			      &dst_w, &dst_h, &dst_x0, &dst_y0);

	is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK ||
		   cinfo.jpeg_color_space == JCS_YCCK);
	is_1to1 = (dst_w == cinfo.image_width && dst_h == cinfo.image_height);

#ifdef JCS_EXTENSIONS
	if (is_1to1 && !is_cmyk && ctx->bpp == 32 &&
	    ctx->var.red.length == 8 &&
	    ctx->var.green.length == 8 &&
	    ctx->var.blue.length == 8) {
		if (ctx->var.blue.offset == 0 &&
		    ctx->var.green.offset == 8 &&
		    ctx->var.red.offset == 16) {
			cinfo.out_color_space = JCS_EXT_BGRA;
			direct_fb32 = true;
		} else if (ctx->var.red.offset == 0 &&
			   ctx->var.green.offset == 8 &&
			   ctx->var.blue.offset == 16) {
			cinfo.out_color_space = JCS_EXT_RGBA;
			direct_fb32 = true;
		}
	}
#endif
	if (!direct_fb32)
		cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;

	jpeg_start_decompress(&cinfo);
	src_w = cinfo.output_width;
	src_h = cinfo.output_height;
	if (src_w == 0 || src_h == 0 || src_w > 8192 || src_h > 8192) {
		jpeg_destroy_decompress(&cinfo);
		return -1;
	}

	if (direct_fb32) {
		if (cinfo.output_components != 4 || src_w != dst_w || src_h != dst_h) {
			jpeg_destroy_decompress(&cinfo);
			return -1;
		}

		/* Clear only letterbox/pillarbox borders (0 memset for 960x720->960x720) */
		clear_letterbox_bars(ctx, dst_x0, dst_y0, dst_w, dst_h);

		while (cinfo.output_scanline < cinfo.output_height) {
			JSAMPROW rows[16];
			uint32_t rem = cinfo.output_height - cinfo.output_scanline;
			uint32_t batch = (rem > 16U) ? 16U : rem;

			for (uint32_t r = 0; r < batch; r++) {
				size_t fb_y = (size_t)(dst_y0 + cinfo.output_scanline + r);

				rows[r] = (JSAMPROW)(ctx->draw_base +
						     fb_y * (size_t)ctx->stride +
						     (size_t)dst_x0 * 4U);
			}
			jpeg_read_scanlines(&cinfo, rows, (JDIMENSION)batch);
		}

		jpeg_finish_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);

		printf("[dsi_test] logo decoded direct->fb (%s, %zu bytes, %ux%u @ yoff=%u)\n",
		       src_desc, jpeg_len, src_w, src_h, ctx->target_yoffset);
		return 0;
	}

	if ((cinfo.out_color_space == JCS_CMYK && cinfo.output_components != 4) ||
	    (cinfo.out_color_space != JCS_CMYK && cinfo.output_components != 3)) {
		fprintf(stderr, "[dsi_test] WARN: unexpected JPEG output_components=%d on %s\n",
			cinfo.output_components, src_desc);
		jpeg_destroy_decompress(&cinfo);
		return -1;
	}

	int row_stride = (int)(cinfo.output_width * (unsigned int)cinfo.output_components);
	JSAMPARRAY scan_buf = (*cinfo.mem->alloc_sarray)((j_common_ptr)&cinfo,
							 JPOOL_IMAGE, (JDIMENSION)row_stride, 1);

	/* 1:1 non-BGRA32 fast path (e.g. RGB565 or CMYK): single-scanline direct pack, 0 heap alloc */
	if (src_w == dst_w && src_h == dst_h) {
		clear_letterbox_bars(ctx, dst_x0, dst_y0, dst_w, dst_h);

		while (cinfo.output_scanline < cinfo.output_height) {
			uint32_t y = cinfo.output_scanline;
			const uint8_t *s;

			jpeg_read_scanlines(&cinfo, scan_buf, 1);
			s = scan_buf[0];
			if (cinfo.out_color_space == JCS_CMYK && cinfo.output_components == 4) {
				for (uint32_t x = 0; x < dst_w; x++) {
					uint32_t c = s[x * 4 + 0];
					uint32_t m = s[x * 4 + 1];
					uint32_t yk = s[x * 4 + 2];
					uint32_t k = s[x * 4 + 3];

					put_px(ctx, dst_x0 + x, dst_y0 + y,
					       (uint8_t)((c * k) / 255U),
					       (uint8_t)((m * k) / 255U),
					       (uint8_t)((yk * k) / 255U));
				}
			} else {
				for (uint32_t x = 0; x < dst_w; x++) {
					put_px(ctx, dst_x0 + x, dst_y0 + y,
					       s[x * 3 + 0], s[x * 3 + 1], s[x * 3 + 2]);
				}
			}
		}

		jpeg_finish_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);

		printf("[dsi_test] logo decoded from %s (%zu bytes, %ux%u -> %ux%u @ (%u,%u) yoff=%u)\n",
		       src_desc, jpeg_len, src_w, src_h, dst_w, dst_h, dst_x0, dst_y0,
		       ctx->target_yoffset);
		return 0;
	}

	rgb_img = malloc((size_t)src_w * (size_t)src_h * 3U);
	if (!rgb_img) {
		jpeg_destroy_decompress(&cinfo);
		return -1;
	}

	while (cinfo.output_scanline < cinfo.output_height) {
		uint32_t y = cinfo.output_scanline;
		uint8_t *dst_row = rgb_img + (size_t)y * (size_t)src_w * 3U;

		jpeg_read_scanlines(&cinfo, scan_buf, 1);
		if (cinfo.out_color_space == JCS_CMYK && cinfo.output_components == 4) {
			const uint8_t *s = scan_buf[0];

			for (uint32_t x = 0; x < src_w; x++) {
				uint32_t c = s[x * 4 + 0];
				uint32_t m = s[x * 4 + 1];
				uint32_t yk = s[x * 4 + 2];
				uint32_t k = s[x * 4 + 3];

				dst_row[x * 3 + 0] = (uint8_t)((c * k) / 255U);
				dst_row[x * 3 + 1] = (uint8_t)((m * k) / 255U);
				dst_row[x * 3 + 2] = (uint8_t)((yk * k) / 255U);
			}
		} else {
			memcpy(dst_row, scan_buf[0], (size_t)src_w * 3U);
		}
	}

	jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);

	compute_centered_rect(src_w, src_h, ctx->width, ctx->height,
			      &dst_w, &dst_h, &dst_x0, &dst_y0);
	clear_letterbox_bars(ctx, dst_x0, dst_y0, dst_w, dst_h);

	/* 16.16 fixed-point bilinear interpolation */
	{
		uint32_t max_sx_fp = (src_w - 1U) << 16;
		uint32_t max_sy_fp = (src_h - 1U) << 16;

		for (uint32_t dy = 0; dy < dst_h; dy++) {
			int64_t sy_c = (((int64_t)(2U * dy + 1U) * (int64_t)src_h) << 15) / (int64_t)dst_h - 32768;
			uint32_t sy_fp = (sy_c < 0) ? 0U :
					 ((uint64_t)sy_c > max_sy_fp ? max_sy_fp : (uint32_t)sy_c);
			uint32_t y0 = sy_fp >> 16;
			uint32_t y1 = (y0 + 1U < src_h) ? (y0 + 1U) : y0;
			uint32_t wy = (sy_fp >> 8) & 0xFFU;
			const uint8_t *row0 = rgb_img + (size_t)y0 * (size_t)src_w * 3U;
			const uint8_t *row1 = rgb_img + (size_t)y1 * (size_t)src_w * 3U;

			for (uint32_t dx = 0; dx < dst_w; dx++) {
				int64_t sx_c = (((int64_t)(2U * dx + 1U) * (int64_t)src_w) << 15) / (int64_t)dst_w - 32768;
				uint32_t sx_fp = (sx_c < 0) ? 0U :
						 ((uint64_t)sx_c > max_sx_fp ? max_sx_fp : (uint32_t)sx_c);
				uint32_t x0 = sx_fp >> 16;
				uint32_t x1 = (x0 + 1U < src_w) ? (x0 + 1U) : x0;
				uint32_t wx = (sx_fp >> 8) & 0xFFU;

				const uint8_t *p00 = row0 + x0 * 3U;
				const uint8_t *p10 = row0 + x1 * 3U;
				const uint8_t *p01 = row1 + x0 * 3U;
				const uint8_t *p11 = row1 + x1 * 3U;

				uint32_t w00 = (256U - wx) * (256U - wy);
				uint32_t w10 = wx * (256U - wy);
				uint32_t w01 = (256U - wx) * wy;
				uint32_t w11 = wx * wy;

				uint8_t r = (uint8_t)((p00[0] * w00 + p10[0] * w10 +
						       p01[0] * w01 + p11[0] * w11 + 32768U) >> 16);
				uint8_t g = (uint8_t)((p00[1] * w00 + p10[1] * w10 +
						       p01[1] * w01 + p11[1] * w11 + 32768U) >> 16);
				uint8_t b = (uint8_t)((p00[2] * w00 + p10[2] * w10 +
						       p01[2] * w01 + p11[2] * w11 + 32768U) >> 16);

				put_px(ctx, dst_x0 + dx, dst_y0 + dy, r, g, b);
			}
		}
	}

	printf("[dsi_test] logo decoded from %s (%zu bytes, %ux%u -> %ux%u @ (%u,%u) yoff=%u)\n",
	       src_desc, jpeg_len, src_w, src_h, dst_w, dst_h, dst_x0, dst_y0,
	       ctx->target_yoffset);

	free(rgb_img);
	return 0;
}

static int render_logo(struct fb_ctx *ctx, const char *explicit_logo_path)
{
	static const char *const default_sources[] = {
		LOGO_PART_BY_LABEL,
		LOGO_PART_DEV,
		"/usr/share/logo.jpg",
		"/logo.jpg",
		"/etc/logo.jpg",
		"/resource/logo.jpg",
	};

	if (explicit_logo_path && explicit_logo_path[0]) {
		size_t jlen = 0, soi = 0;
		uint8_t *jbuf = load_jpeg_from_source(explicit_logo_path,
						      LOGO_FILE_MAX_BYTES, &jlen, &soi);

		if (!jbuf) {
			fprintf(stderr, "[dsi_test] ERROR: no valid JPEG SOI..EOI found in '%s'\n",
				explicit_logo_path);
			return -1;
		}
		int rc = decode_and_scale_jpeg_to_fb(jbuf, jlen, explicit_logo_path, ctx);

		free(jbuf);
		return rc;
	}

	for (size_t i = 0; i < sizeof(default_sources) / sizeof(default_sources[0]); i++) {
		const char *src = default_sources[i];
		bool is_part = (strncmp(src, "/dev/", 5) == 0);
		size_t max_scan = is_part ? LOGO_SCAN_MAX_BYTES : LOGO_FILE_MAX_BYTES;
		size_t jlen = 0, soi = 0;
		uint8_t *jbuf;

		if (access(src, R_OK) != 0)
			continue;
		jbuf = load_jpeg_from_source(src, max_scan, &jlen, &soi);
		if (!jbuf)
			continue;

		char desc[128];
		snprintf(desc, sizeof(desc), "%s+0x%zx", src, soi);
		int rc = decode_and_scale_jpeg_to_fb(jbuf, jlen, desc, ctx);
		free(jbuf);
		if (rc == 0)
			return 0;
	}

	fprintf(stderr,
		"[dsi_test] ERROR: failed to load boot logo from %s (0..2MiB) or /usr/share/logo.jpg\n",
		LOGO_PART_DEV);
	return -1;
}

/* --------------------------------------------------------------------------
 * Telemetry Parser, Clock/Underrun Reader, & Health Gate Evaluator
 * -------------------------------------------------------------------------- */

static bool parse_u32_auto(const char *s, uint32_t *out, int default_base)
{
	char *end = NULL;
	unsigned long v;

	if (!s || !s[0])
		return false;
	while (*s && isspace((unsigned char)*s))
		s++;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		default_base = 16;
	errno = 0;
	v = strtoul(s, &end, default_base);
	if (errno != 0 || end == s)
		return false;
	*out = (uint32_t)v;
	return true;
}

static void apply_status_kv(struct seeya_telemetry *st, const char *raw_key, const char *raw_val)
{
	char key[64], val[64];
	uint32_t uval = 0;

	snprintf(key, sizeof(key), "%s", raw_key);
	snprintf(val, sizeof(val), "%s", raw_val);
	trim_inplace(key);
	trim_inplace(val);
	if (!key[0] || !val[0])
		return;

	if (!strcasecmp(key, "sy049_ack") || !strcasecmp(key, "panel_online") ||
	    !strcasecmp(key, "sy049_online")) {
		st->has_sy049_ack = true;
		st->sy049_ack = atoi(val);
	} else if (!strcasecmp(key, "tps65132_ack")) {
		st->has_tps_ack = true;
		st->tps65132_ack = atoi(val);
	} else if (!strcasecmp(key, "softstart_active") || !strcasecmp(key, "softstart")) {
		st->has_softstart = true;
		st->softstart_active = atoi(val);
	} else if (!strcasecmp(key, "last_i2c_err")) {
		st->has_last_err = true;
		st->last_i2c_err = atoi(val);
	} else if (strcasestr(key, "0A00") != NULL) {
		if (parse_u32_auto(val, &uval, 16)) {
			st->has_0a00 = true;
			st->r0a00 = uval;
		}
	} else if (strcasestr(key, "0500") != NULL) {
		if (parse_u32_auto(val, &uval, 16)) {
			st->has_0500 = true;
			st->r0500 = uval;
		}
	} else if (strcasestr(key, "6600") != NULL) {
		if (parse_u32_auto(val, &uval, 16)) {
			st->has_6600 = true;
			st->r6600 = uval;
		}
	} else if (strcasestr(key, "6800") != NULL) {
		if (parse_u32_auto(val, &uval, 16)) {
			st->has_6800 = true;
			st->r6800 = uval;
		}
	} else if (strcasestr(key, "B608") != NULL) {
		if (strncasecmp(val, "LOCKED", 6) == 0 ||
		    strncasecmp(val, "SOFTSTART", 9) == 0 ||
		    strncasecmp(val, "DEFER", 5) == 0 ||
		    strncasecmp(val, "N/A", 3) == 0) {
			st->b608_locked = true;
		} else if (parse_u32_auto(val, &uval, 16)) {
			st->has_b608 = true;
			st->rb608 = uval;
		}
	}
}

static long read_clk_rate_sysfs(const char *clk_name)
{
	char path[128], buf[64];

	snprintf(path, sizeof(path), "/sys/kernel/debug/clk/%s/clk_rate", clk_name);
	if (read_text_file(path, buf, sizeof(buf)) != 0)
		return -1;
	trim_inplace(buf);
	return strtol(buf, NULL, 10);
}

static void parse_clk_summary(struct seeya_telemetry *st)
{
	FILE *fp;
	char line[256];

	st->epll_hz = read_clk_rate_sysfs("epll");
	st->mpll_hz = read_clk_rate_sysfs("mpll");
	st->mux_lcd_hz = read_clk_rate_sysfs("mux_lcd");
	st->div_lcd_hz = read_clk_rate_sysfs("div_lcd");

	if (st->epll_hz >= 0 && st->div_lcd_hz >= 0)
		return;

	fp = fopen(CLK_SUMMARY_PATH, "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp) != NULL) {
		char name[64];
		unsigned long en = 0, prep = 0, prot = 0, rate = 0;

		if (sscanf(line, " %63s %lu %lu %lu %lu", name, &en, &prep, &prot, &rate) == 5) {
			if (strcmp(name, "epll") == 0)
				st->epll_hz = (long)rate;
			else if (strcmp(name, "mpll") == 0)
				st->mpll_hz = (long)rate;
			else if (strcmp(name, "mux_lcd") == 0)
				st->mux_lcd_hz = (long)rate;
			else if (strcmp(name, "div_lcd") == 0)
				st->div_lcd_hz = (long)rate;
		}
	}
	fclose(fp);
}

static void collect_and_print_telemetry(int sec_mark, struct seeya_telemetry *st)
{
	char status_buf[2048];
	char undr_buf[64];

	memset(st, 0, sizeof(*st));
	st->epll_hz = -1;
	st->mpll_hz = -1;
	st->mux_lcd_hz = -1;
	st->div_lcd_hz = -1;

	if (read_text_file(SEEYA_STATUS_PATH, status_buf, sizeof(status_buf)) == 0) {
		st->status_read_ok = true;

		/* Parse both 'key=val' tokens and 'key: val' lines */
		char *copy = strdup(status_buf);
		if (copy) {
			char *save_line = NULL;
			for (char *ln = strtok_r(copy, "\r\n", &save_line);
			     ln != NULL;
			     ln = strtok_r(NULL, "\r\n", &save_line)) {
				if (strchr(ln, '=') != NULL) {
					char *save_tok = NULL;

					for (char *tok = strtok_r(ln, " \t,;|()", &save_tok);
					     tok != NULL;
					     tok = strtok_r(NULL, " \t,;|()", &save_tok)) {
						char *eq = strchr(tok, '=');

						if (eq) {
							*eq = '\0';
							apply_status_kv(st, tok, eq + 1);
						}
					}
				} else {
					char *col = strchr(ln, ':');

					if (col) {
						*col = '\0';
						apply_status_kv(st, ln, col + 1);
					}
				}
			}
			free(copy);
		}
	}

	if (read_text_file(UNDERRUN_PARAM_PATH, undr_buf, sizeof(undr_buf)) == 0) {
		trim_inplace(undr_buf);
		st->has_underrun = true;
		st->underrun_count = strtol(undr_buf, NULL, 10);
	}

	parse_clk_summary(st);

	printf("\n--- [dsi_test telemetry +%ds] ---\n", sec_mark);
	if (st->status_read_ok) {
		printf("%s", status_buf);
		if (status_buf[0] && status_buf[strlen(status_buf) - 1] != '\n')
			putchar('\n');
	} else {
		printf("seeya049/status: UNREADABLE (%s)\n", SEEYA_STATUS_PATH);
	}

	printf("clocks: epll=%ld Hz  mux_lcd=%ld Hz  div_lcd=%ld Hz  (mpll=%ld Hz)\n",
	       st->epll_hz, st->mux_lcd_hz, st->div_lcd_hz, st->mpll_hz);
	if (st->has_underrun)
		printf("soc_fb: tft_underrun_count=%ld\n", st->underrun_count);
	else
		printf("soc_fb: tft_underrun_count=UNREADABLE (%s)\n", UNDERRUN_PARAM_PATH);
	fflush(stdout);
}

static int evaluate_health_gates(const struct seeya_telemetry *st)
{
	if (!st->status_read_ok) {
		fprintf(stderr, "[dsi_test] FAIL: %s could not be read\n", SEEYA_STATUS_PATH);
		return EXIT_LINK_OR_FB_ERR;
	}

	if (st->has_sy049_ack && st->sy049_ack == 0) {
		fprintf(stderr,
			"\n[dsi_test] FAIL (exit %d): SY049WDM01 I2C1 0x4E hardware NACK (tps65132_ack=%d, sy049_ack=0, err=%d).\n"
			"  Hardware check hint (THG02-OLED / MB-TSIN01):\n"
			"    1) Verify 40-pin SY049WDM01 micro-display B2B is firmly seated in THG02-OLED J3.\n"
			"    2) Measure 1.8V OLED_VDDI at C204 (CON7.1,2->CON2.44,45) and ~1.2V core VDD at C203.\n"
			"    3) Measure 1.8V RESX at R5/R7 (J3.29) while PE22=1 (check CON7.6->CON2.35 FPC & desolder MB R148).\n",
			EXIT_HW_I2C_NACK,
			st->has_tps_ack ? st->tps65132_ack : -1,
			st->has_last_err ? st->last_i2c_err : 0);
		return EXIT_HW_I2C_NACK;
	}

	bool ok = true;

	if (!st->has_0a00 || st->r0a00 != 0x009CU) {
		fprintf(stderr, "[dsi_test] FAIL gate: 0A00 (RDDPM) = %s0x%04X (expected 0x009C)\n",
			st->has_0a00 ? "" : "MISSING/", st->r0a00);
		ok = false;
	}
	if (!st->has_0500 || st->r0500 != 0x0000U) {
		fprintf(stderr, "[dsi_test] FAIL gate: 0500 (RDNUMED DSI err) = %s0x%04X (expected 0x0000)\n",
			st->has_0500 ? "" : "MISSING/", st->r0500);
		ok = false;
	}
	bool r6600_softstart_exempt = (st->has_softstart && st->softstart_active != 0 &&
				       st->has_6600 && st->r6600 == 0x0001U &&
				       st->has_6800 && st->r6800 == 0x0000U);

	if (r6600_softstart_exempt) {
		printf("[dsi_test] INFO: 6600=0x0001 transient during <1600ms post-SLPOUT softstart (PASS)\n");
	} else if (!st->has_6600 || st->r6600 != 0x0000U) {
		fprintf(stderr, "[dsi_test] FAIL gate: 6600 = %s0x%04X (expected 0x0000)\n",
			st->has_6600 ? "" : "MISSING/", st->r6600);
		ok = false;
	}
	if (!st->has_6800 || st->r6800 != 0x0000U) {
		fprintf(stderr, "[dsi_test] FAIL gate: 6800 (RDABCSDR) = %s0x%04X (expected 0x0000)\n",
			st->has_6800 ? "" : "MISSING/", st->r6800);
		ok = false;
	}

	if (st->b608_locked || (st->has_softstart && st->softstart_active != 0 && !st->has_b608)) {
		printf("[dsi_test] INFO: B608 deferred by <1600ms post-SLPOUT softstart guard (PASS)\n");
	} else if (!st->has_b608 || st->rb608 < 0x0050U) {
		fprintf(stderr,
			"[dsi_test] FAIL gate: B608 (charge pump) = %s0x%04X (expected >= 0x0050, nominal 0x0088..0x0097)\n",
			st->has_b608 ? "" : "MISSING/", st->rb608);
		ok = false;
	} else if (st->rb608 < 0x0088U || st->rb608 > 0x0097U) {
		printf("[dsi_test] NOTE: B608=0x%04X healthy (>=0x0050, outside nominal 0x0088..0x0097)\n",
		       st->rb608);
	}

	if (!st->has_underrun || st->underrun_count != 0) {
		fprintf(stderr, "[dsi_test] FAIL gate: tft_underrun_count = %ld (expected 0)\n",
			st->has_underrun ? st->underrun_count : -1L);
		ok = false;
	}

	if (!ok)
		return EXIT_LINK_OR_FB_ERR;

	printf("[dsi_test] PASS: sy049_ack=1 0A00=0x%04X 0500=0x%04X 6600=0x%04X%s 6800=0x%04X B608=%s underrun=%ld\n",
	       st->r0a00, st->r0500, st->r6600,
	       r6600_softstart_exempt ? "(SOFTSTART_EXEMPT)" : "",
	       st->r6800,
	       st->has_b608 ? "OK" : "SOFTSTART_GUARDED", st->underrun_count);
	return EXIT_OK;
}

static bool read_seeya_softstart_active(int *active_out)
{
	char status_buf[2048];
	char *p;

	if (read_text_file(SEEYA_STATUS_PATH, status_buf, sizeof(status_buf)) != 0)
		return false;

	p = strstr(status_buf, "softstart_active=");
	if (!p)
		return false;
	*active_out = atoi(p + strlen("softstart_active="));
	return true;
}

static int latch_exit_rc(int cur_rc, int sample_rc)
{
	if (cur_rc == EXIT_HW_I2C_NACK || sample_rc == EXIT_HW_I2C_NACK)
		return EXIT_HW_I2C_NACK;
	if (cur_rc != EXIT_OK)
		return cur_rc;
	return sample_rc;
}

struct health_tracker {
	bool steady_checked;
	bool any_steady_fail;
	int  steady_fail_rc;
	int  softstart_rc;
};

static void record_health_sample(struct health_tracker *ht,
				 const struct seeya_telemetry *st, int rc)
{
	bool in_softstart = (st->has_softstart && st->softstart_active != 0);

	if (in_softstart) {
		ht->softstart_rc = latch_exit_rc(ht->softstart_rc, rc);
	} else {
		ht->steady_checked = true;
		if (rc != EXIT_OK) {
			ht->any_steady_fail = true;
			ht->steady_fail_rc = latch_exit_rc(ht->steady_fail_rc, rc);
		}
	}
}

static int finalize_health_rc(const struct health_tracker *ht)
{
	if (ht->steady_checked && ht->any_steady_fail)
		return latch_exit_rc(ht->softstart_rc, ht->steady_fail_rc);
	return ht->softstart_rc;
}

static void print_fb_inventory(void)
{
	for (int i = 0; i < 4; i++) {
		char path[32];
		struct fb_fix_screeninfo fix;
		struct fb_var_screeninfo var;
		int fd;

		snprintf(path, sizeof(path), "/dev/fb%d", i);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) == 0 &&
		    ioctl(fd, FBIOGET_VSCREENINFO, &var) == 0) {
			printf("fb%d: %ux%u (virt %ux%u) %ubpp smem_len=%u line_length=%u\n",
			       i, var.xres, var.yres, var.xres_virtual, var.yres_virtual,
			       var.bits_per_pixel, fix.smem_len, fix.line_length);
		}
		close(fd);
	}
}

/* --------------------------------------------------------------------------
 * CLI Parsing & Main Entry
 * -------------------------------------------------------------------------- */

static int parse_pattern_arg(const char *arg, enum pattern_id *pat_out, uint32_t *solid_rgb_out)
{
	if (!arg || !arg[0])
		return -1;
	if (!strcasecmp(arg, "stripe") || !strcasecmp(arg, "stripes") || !strcasecmp(arg, "bars")) {
		*pat_out = PAT_STRIPE;
		return 0;
	}
	if (!strcasecmp(arg, "checker") || !strcasecmp(arg, "chess")) {
		*pat_out = PAT_CHECKER;
		return 0;
	}
	if (!strcasecmp(arg, "border") || !strcasecmp(arg, "frame")) {
		*pat_out = PAT_BORDER;
		return 0;
	}
	if (!strcasecmp(arg, "cross") || !strcasecmp(arg, "crosshair")) {
		*pat_out = PAT_CROSS;
		return 0;
	}
	if (!strcasecmp(arg, "colorbar") || !strcasecmp(arg, "vpg")) {
		*pat_out = PAT_COLORBAR;
		return 0;
	}
	if (!strcasecmp(arg, "logo")) {
		*pat_out = PAT_LOGO;
		return 0;
	}
	if (!strcasecmp(arg, "red"))     { *pat_out = PAT_SOLID; *solid_rgb_out = 0xFF0000U; return 0; }
	if (!strcasecmp(arg, "green"))   { *pat_out = PAT_SOLID; *solid_rgb_out = 0x00FF00U; return 0; }
	if (!strcasecmp(arg, "blue"))    { *pat_out = PAT_SOLID; *solid_rgb_out = 0x0000FFU; return 0; }
	if (!strcasecmp(arg, "white"))   { *pat_out = PAT_SOLID; *solid_rgb_out = 0xFFFFFFU; return 0; }
	if (!strcasecmp(arg, "black"))   { *pat_out = PAT_SOLID; *solid_rgb_out = 0x000000U; return 0; }
	if (!strcasecmp(arg, "cyan"))    { *pat_out = PAT_SOLID; *solid_rgb_out = 0x00FFFFU; return 0; }
	if (!strcasecmp(arg, "magenta")) { *pat_out = PAT_SOLID; *solid_rgb_out = 0xFF00FFU; return 0; }
	if (!strcasecmp(arg, "yellow"))  { *pat_out = PAT_SOLID; *solid_rgb_out = 0xFFFF00U; return 0; }

	if (!strncasecmp(arg, "solid", 5)) {
		*pat_out = PAT_SOLID;
		if (arg[5] == '\0')
			return 0;
		if (arg[5] == ':' || arg[5] == '=') {
			const char *hex = arg + 6;
			char *end = NULL;

			if (*hex == '#')
				hex++;
			unsigned long v = strtoul(hex, &end, 16);

			if (end != hex && *end == '\0' && v <= 0xFFFFFFUL) {
				*solid_rgb_out = (uint32_t)v;
				return 0;
			}
		}
		return -1;
	}
	return -1;
}

static void print_usage(const char *prog)
{
	printf("Usage: %s [options]\n\n", prog);
	printf("X2000H Mini-Lite Seeya 0.49\" (SY049WDM01) MIPI-DSI OLED Test & Boot Logo Utility\n\n");
	printf("Options:\n");
	printf("  -m, --mode <name>        Display mode (written to seeya049/mode before opening /dev/fb*):\n");
	for (size_t i = 0; i < sizeof(g_known_modes) / sizeof(g_known_modes[0]); i++) {
		printf("                             %-8s : %s\n",
		       g_known_modes[i].name, g_known_modes[i].summary);
	}
	printf("  -p, --pattern <name>     Test pattern (default: stripe):\n");
	printf("                             stripe         : RGBW+CMYK bars + RGBW ramps + sharpness burst\n");
	printf("                             checker        : checkerboard + 1px white perimeter\n");
	printf("                             border         : 1px white (0,0)-(w-1,h-1) border + corners + crosshair\n");
	printf("                             cross          : center crosshair + concentric reticles\n");
	printf("                             solid[:RRGGBB] : solid fill (or red/green/blue/white/black)\n");
	printf("                             colorbar       : MIPI D-PHY hardware VPG colorbar\n");
	printf("                             logo           : decode & display boot logo JPEG\n");
	printf("      --logo [path]        Decode JPEG from /dev/mmcblk0p3 (0..2MiB, fallback /usr/share/logo.jpg)\n");
	printf("                           or explicit [path], aspect-scale & center onto active framebuffer\n");
	printf("  -t, --time <sec>         Duration in seconds (default: 15 interactive, 0 with --keep/--oneshot)\n");
	printf("  -k, --keep               Keep rendered image/logo lit on exit instead of blanking /dev/fb*\n");
	printf("  -1, --oneshot            Render, verify telemetry once, and exit immediately\n");
	printf("      --no-wait-softstart  Skip post-SLPOUT softstart wait when time=0 (--keep/--oneshot)\n");
	printf("      --no-telemetry       Skip seeya049/status I2C readback (for early boot logo during softstart)\n");
	printf("  -b, --brightness <0..1023> Set panel brightness via seeya049/brightness\n");
	printf("  -r, --rotate <0..3>      Set hardware scan mirror/flip via seeya049/mirror_flip (3=180 deg)\n");
	printf("  -d, --dev </dev/fbN>     Explicit framebuffer device (default: auto-select /dev/fb2)\n");
	printf("  -S, --status             Auto-load modules + dump seeya049 status, clocks, & underrun count\n");
	printf("  -h, --help               Show this help message and exit 0\n\n");
	printf("Exit codes:\n");
	printf("  0 : All panel & DPU health gates passed (0A00=0x009C, 0500/6600/6800=0 [6600=0x0001 ok in softstart], B608>=0x0050, underrun=0)\n");
	printf("  1 : DSI link error, DPU underrun, framebuffer error, or invalid arguments\n");
	printf("  2 : SY049WDM01 I2C1 0x4E hardware NACK (check J3 B2B, 1.8V C204, PE22 RESX FPC / MB R148)\n");
}

enum {
	OPT_LOGO = 1000,
	OPT_ONESHOT,
	OPT_NO_WAIT_SOFTSTART,
	OPT_NO_TELEMETRY,
};

int main(int argc, char **argv)
{
	const char *req_mode = NULL;
	const char *explicit_dev = NULL;
	const char *logo_path = NULL;
	enum pattern_id pat = PAT_STRIPE;
	uint32_t solid_rgb = 0xFFFFFFU;
	int brightness = -1;
	int rotate = -1;
	int run_sec = -1;
	bool time_set = false;
	bool opt_keep = false;
	bool opt_oneshot = false;
	bool opt_no_wait_softstart = false;
	bool opt_no_telemetry = false;
	bool opt_status_only = false;

	static const struct option long_opts[] = {
		{ "mode",              required_argument, NULL, 'm' },
		{ "pattern",           required_argument, NULL, 'p' },
		{ "logo",              optional_argument, NULL, OPT_LOGO },
		{ "time",              required_argument, NULL, 't' },
		{ "keep",              no_argument,       NULL, 'k' },
		{ "hold",              no_argument,       NULL, 'k' },
		{ "oneshot",           no_argument,       NULL, OPT_ONESHOT },
		{ "no-wait-softstart", no_argument,       NULL, OPT_NO_WAIT_SOFTSTART },
		{ "no-telemetry",      no_argument,       NULL, OPT_NO_TELEMETRY },
		{ "brightness",        required_argument, NULL, 'b' },
		{ "rotate",            required_argument, NULL, 'r' },
		{ "dev",               required_argument, NULL, 'd' },
		{ "status",            no_argument,       NULL, 'S' },
		{ "color",             required_argument, NULL, 'c' },
		{ "help",              no_argument,       NULL, 'h' },
		{ NULL,                0,                 NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "m:p:t:k1b:r:d:Sc:h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'm':
			req_mode = normalize_mode_name(optarg);
			if (!req_mode) {
				fprintf(stderr, "[dsi_test] ERROR: unknown mode '%s' (see --help)\n", optarg);
				return EXIT_LINK_OR_FB_ERR;
			}
			break;
		case 'p':
			if (parse_pattern_arg(optarg, &pat, &solid_rgb) != 0) {
				fprintf(stderr, "[dsi_test] ERROR: unknown pattern '%s' (see --help)\n", optarg);
				return EXIT_LINK_OR_FB_ERR;
			}
			break;
		case OPT_LOGO:
			pat = PAT_LOGO;
			if (optarg && optarg[0]) {
				logo_path = optarg;
			} else if (optind < argc && argv[optind] && argv[optind][0] != '-') {
				logo_path = argv[optind++];
			}
			break;
		case 't': {
			char *end = NULL;
			long v = strtol(optarg, &end, 10);

			if (end == optarg || *end != '\0' || v < 0 || v > 86400) {
				fprintf(stderr, "[dsi_test] ERROR: invalid --time '%s'\n", optarg);
				return EXIT_LINK_OR_FB_ERR;
			}
			run_sec = (int)v;
			time_set = true;
			break;
		}
		case 'k':
			opt_keep = true;
			break;
		case '1':
		case OPT_ONESHOT:
			opt_oneshot = true;
			break;
		case OPT_NO_WAIT_SOFTSTART:
			opt_no_wait_softstart = true;
			break;
		case OPT_NO_TELEMETRY:
			opt_no_telemetry = true;
			break;
		case 'b': {
			char *end = NULL;
			long v = strtol(optarg, &end, 10);

			if (end == optarg || *end != '\0' || v < 0 || v > 1023) {
				fprintf(stderr, "[dsi_test] ERROR: --brightness must be 0..1023\n");
				return EXIT_LINK_OR_FB_ERR;
			}
			brightness = (int)v;
			break;
		}
		case 'r': {
			char *end = NULL;
			long v = strtol(optarg, &end, 10);

			if (end == optarg || *end != '\0' || v < 0 || v > 3) {
				fprintf(stderr, "[dsi_test] ERROR: --rotate must be 0..3\n");
				return EXIT_LINK_OR_FB_ERR;
			}
			rotate = (int)v;
			break;
		}
		case 'd':
			explicit_dev = optarg;
			break;
		case 'S':
			opt_status_only = true;
			break;
		case 'c': {
			const char *hex = (*optarg == '#') ? (optarg + 1) : optarg;
			char *end = NULL;
			unsigned long v = strtoul(hex, &end, 16);

			if (end == hex || *end != '\0' || v > 0xFFFFFFUL) {
				fprintf(stderr, "[dsi_test] ERROR: invalid hex color '%s'\n", optarg);
				return EXIT_LINK_OR_FB_ERR;
			}
			pat = PAT_SOLID;
			solid_rgb = (uint32_t)v;
			break;
		}
		case 'h':
			print_usage(argv[0]);
			return EXIT_OK;
		default:
			print_usage(argv[0]);
			return EXIT_LINK_OR_FB_ERR;
		}
	}

	if (!time_set)
		run_sec = (opt_keep || opt_oneshot || opt_status_only) ? 0 : 15;

	install_signals();

	/* 1. Auto-load display stack if /sys/devices/platform/seeya049/status is absent */
	if (ensure_display_modules_loaded(opt_status_only ? NULL : req_mode) != 0)
		return EXIT_LINK_OR_FB_ERR;

	/* 2. Status-only diagnostic mode (-S, --status): zero mode change, zero blank change */
	if (opt_status_only) {
		struct seeya_telemetry st;

		print_fb_inventory();
		collect_and_print_telemetry(0, &st);
		return evaluate_health_gates(&st);
	}

	/* 3. Stop any previous background dsi_test holding /dev/fb* open */
	stop_other_dsi_test_instances();

	/* 4. Apply mode, rotation, brightness, & initial colorbar state BEFORE opening /dev/fb* */
	if (req_mode && apply_panel_mode_pre_open(req_mode) != 0)
		return EXIT_LINK_OR_FB_ERR;

	if (rotate >= 0) {
		char buf[16];

		snprintf(buf, sizeof(buf), "%d", rotate);
		if (write_sysfs_str(SEEYA_ROTATE_PATH, buf) < 0)
			fprintf(stderr, "[dsi_test] WARN: failed writing %s=%s\n", SEEYA_ROTATE_PATH, buf);
	}

	if (brightness >= 0) {
		char buf[16];

		snprintf(buf, sizeof(buf), "%d", brightness);
		if (write_sysfs_str(SEEYA_BRIGHTNESS_PATH, buf) < 0)
			fprintf(stderr, "[dsi_test] WARN: failed writing %s=%s\n", SEEYA_BRIGHTNESS_PATH, buf);
	}

	bool want_colorbar = (pat == PAT_COLORBAR);
	if (access(SEEYA_COLORBAR_PATH, W_OK) == 0) {
		if (want_colorbar) {
			(void)write_sysfs_str(SEEYA_COLORBAR_PATH, "1");
		} else if (!opt_no_telemetry) {
			char cb_cur[16];

			if (read_text_file(SEEYA_COLORBAR_PATH, cb_cur, sizeof(cb_cur)) != 0 ||
			    atoi(cb_cur) != 0)
				(void)write_sysfs_str(SEEYA_COLORBAR_PATH, "0");
		}
	}

	/* 5. Auto-discover /dev/fb2 (first fb with fix.smem_len >= xres * yres * bpp/8) */
	struct fb_ctx fb;
	if (open_and_select_fb(explicit_dev, &fb) != 0)
		return EXIT_LINK_OR_FB_ERR;

	/* 6. Render frame into inactive back-buffer BEFORE unblank/pan so zero tearing occurs */
	int render_rc = 0;
	switch (pat) {
	case PAT_STRIPE:
		render_stripe(&fb);
		break;
	case PAT_CHECKER:
		render_checker(&fb);
		break;
	case PAT_BORDER:
		render_border(&fb);
		break;
	case PAT_CROSS:
		render_cross(&fb);
		break;
	case PAT_SOLID:
		fill_rect(&fb, 0, 0, fb.width, fb.height,
			  (uint8_t)((solid_rgb >> 16) & 0xFFU),
			  (uint8_t)((solid_rgb >> 8) & 0xFFU),
			  (uint8_t)(solid_rgb & 0xFFU));
		break;
	case PAT_COLORBAR:
		render_stripe(&fb);
		break;
	case PAT_LOGO:
		render_rc = render_logo(&fb, logo_path);
		break;
	}

	if (render_rc != 0) {
		close_fb(&fb, opt_keep, false);
		return EXIT_LINK_OR_FB_ERR;
	}

	/* 7. Enable DPU Layer 2 & MIPI-DSI panel via FBIOBLANK(FB_BLANK_UNBLANK) + FBIOPAN_DISPLAY */
	if (ioctl(fb.fd, FBIOBLANK, FB_BLANK_UNBLANK) < 0) {
		fprintf(stderr, "[dsi_test] ERROR: ioctl(%s, FBIOBLANK, FB_BLANK_UNBLANK) failed: %s\n",
			fb.dev_path, strerror(errno));
		close_fb(&fb, false, want_colorbar);
		return EXIT_LINK_OR_FB_ERR;
	}

	if (want_colorbar) {
		int cb_rc = write_sysfs_str(SEEYA_COLORBAR_PATH, "1");

		if (cb_rc < 0) {
			fprintf(stderr, "[dsi_test] WARN: %s write failed (%s); falling back to fb stripe\n",
				SEEYA_COLORBAR_PATH, strerror(-cb_rc));
		}
	}

	fb.var.xoffset = 0;
	fb.var.yoffset = fb.target_yoffset;
	fb.var.activate = FB_ACTIVATE_NOW;
	if (!want_colorbar) {
		if (ioctl(fb.fd, FBIOPAN_DISPLAY, &fb.var) < 0) {
			fprintf(stderr, "[dsi_test] ERROR: ioctl(%s, FBIOPAN_DISPLAY) failed: %s\n",
				fb.dev_path, strerror(errno));
			close_fb(&fb, false, want_colorbar);
			return EXIT_LINK_OR_FB_ERR;
		}
	}

	/* Re-apply brightness if kernel lcd_init reset brightness during FB_BLANK_UNBLANK */
	if (brightness >= 0) {
		char buf[16];

		snprintf(buf, sizeof(buf), "%d", brightness);
		(void)write_sysfs_str(SEEYA_BRIGHTNESS_PATH, buf);
	}

	/* 8. Poll telemetry at +0s, post-softstart (when time=0), every +5s, and at completion
	 *    (skipped completely when --no-telemetry is set so 0 userspace I2C1 transactions
	 *    touch 0x4E during <1600ms post-SLPOUT softstart). */
	int exit_rc = EXIT_OK;

	if (opt_no_telemetry) {
		if (run_sec > 0 && !g_stop) {
			long long start_ms = monotonic_ms();

			while (!g_stop &&
			       (monotonic_ms() - start_ms) < (long long)run_sec * 1000LL)
				usleep(100 * 1000);
		}
	} else {
		struct seeya_telemetry last_st;
		struct health_tracker ht;
		long long t0_ms = monotonic_ms();
		int rc0;

		memset(&ht, 0, sizeof(ht));
		ht.steady_fail_rc = EXIT_OK;
		ht.softstart_rc = EXIT_OK;

		collect_and_print_telemetry(0, &last_st);
		rc0 = evaluate_health_gates(&last_st);
		record_health_sample(&ht, &last_st, rc0);

		if (run_sec == 0 && !opt_no_wait_softstart && !g_stop &&
		    rc0 != EXIT_HW_I2C_NACK &&
		    last_st.has_softstart && last_st.softstart_active != 0) {
			long long wait_start_ms = monotonic_ms();
			int ss_active = 1;

			printf("[dsi_test] waiting passively for <1600ms post-SLPOUT softstart window to clear...\n");
			fflush(stdout);

			/*
			 * Do NOT poll seeya049/status over I2C1 during the <1600ms
			 * post-SLPOUT charge-pump softstart ramp (sy049_post_dsi_enable
			 * already waited ~500ms after SLPOUT, so ~1100ms remains).
			 */
			while (!g_stop && (monotonic_ms() - wait_start_ms) < 1250LL)
				usleep(50 * 1000);

			if (!g_stop && read_seeya_softstart_active(&ss_active) && ss_active != 0) {
				long long extra_start_ms = monotonic_ms();

				while (!g_stop && (monotonic_ms() - extra_start_ms) < 500LL)
					usleep(50 * 1000);
			}

			if (!g_stop) {
				long long total_ms = monotonic_ms() - t0_ms;
				int elapsed_s = (int)((total_ms + 500LL) / 1000LL);

				if (elapsed_s < 1)
					elapsed_s = 1;
				collect_and_print_telemetry(elapsed_s, &last_st);
				int rc = evaluate_health_gates(&last_st);

				record_health_sample(&ht, &last_st, rc);
			}
		} else if (run_sec > 0 && !g_stop && rc0 != EXIT_HW_I2C_NACK) {
			long long start_ms = monotonic_ms();
			int next_mark_sec = 5;
			int last_printed_sec = 0;

			while (!g_stop) {
				long long elapsed_ms = monotonic_ms() - start_ms;

				if (elapsed_ms >= (long long)run_sec * 1000LL)
					break;

				if (next_mark_sec < run_sec &&
				    elapsed_ms >= (long long)next_mark_sec * 1000LL) {
					collect_and_print_telemetry(next_mark_sec, &last_st);
					int rc = evaluate_health_gates(&last_st);

					record_health_sample(&ht, &last_st, rc);
					last_printed_sec = next_mark_sec;
					next_mark_sec += 5;
					if (rc == EXIT_HW_I2C_NACK)
						break;
				}
				usleep(100 * 1000);
			}

			if (finalize_health_rc(&ht) != EXIT_HW_I2C_NACK) {
				int final_mark = g_stop ? (int)((monotonic_ms() - start_ms) / 1000LL) : run_sec;

				if (!g_stop || final_mark > last_printed_sec) {
					collect_and_print_telemetry(final_mark, &last_st);
					int rc = evaluate_health_gates(&last_st);

					record_health_sample(&ht, &last_st, rc);
				}
			}
		}

		exit_rc = finalize_health_rc(&ht);
	}

	/* 9. Clean teardown (or keep image/DSI stream active when --keep is set,
	 * even on 0x4E I2C NACK, so bench DMM/oscilloscope probing sees live rails & HS) */
	bool keep_now = opt_keep && !g_stop;
	close_fb(&fb, keep_now, want_colorbar);

	if (keep_now)
		printf("[dsi_test] --keep active: leaving image displayed on %s\n", fb.dev_path);
	else
		printf("[dsi_test] display blanked and closed cleanly\n");

	return exit_rc;
}
