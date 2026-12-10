/*
 * uvc_test.c - X2000H Mini-Lite 960p (960x720) Standalone UVC Gadget Tool
 *
 * Implements a Win11 Camera / Ubuntu uvcvideo compliant USB Video Class 1.1
 * gadget daemon mirroring configs/module_test/dsi_test conventions:
 *   - Strictly 960x720 (960p) output: MJPEG (bFormatIndex=1) and optional
 *     H.264 FRAMEBASED (bFormatIndex=2), hardware-encoded via Ingenic Helix
 *     VPU (/dev/video1) using /dev/rmem_manager SMP-coherent NV12 buffers.
 *   - Default `--source auto`: automatically mirrors the live DSI display
 *     output — hardware DPU composite writeback `/dev/fb3` (VO L0/L1 + UI L2)
 *     when `SRDMA_DISPLAY` is active, or live OLED `/dev/fb2` (tracking
 *     double-buffer `yoffset` flips with SMP cache sync) when `SRDMA` is off,
 *     with zero synthetic HUD clutter and lazy open/close on STREAMON/STREAMOFF
 *     so `seeya049/mode` switching is never blocked while UVC is idle.
 *   - Live `SIGHUP` + `/tmp/run/uvc_source` source hot-switching without
 *     closing g_uvc or dropping the active USB stream, plus animated test
 *     patterns (`colorbar`, `stripe`, `checker`, `border`, `cross`, `solid`)
 *     and boot logo JPEG decode.
 *   - Plug-and-play composite RNDIS+UVC safe: pre-initializes all heavy
 *     resources before open(g_uvc) (which asserts USB D+ pull-up), queries
 *     dynamic VC/VS interface IDs via UVCIOC_GET_INTF_CONTROL_STREAMING,
 *     reads active streaming_maxpacket from ConfigFS, handles full CT/PU/VS
 *     UVC 1.1 requests, and clears UVC_QUEUE_DISCONNECTED on hot unplug
 *     while keeping the UVC fd open.
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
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
#include <time.h>
#include <unistd.h>

#include <linux/fb.h>
#include <linux/ioctl.h>
#include <linux/types.h>
#include <linux/usb/ch9.h>
#include <linux/usb/video.h>
#include <linux/videodev2.h>

#include <jpeglib.h>

#include "msa_csc.h"

/* --------------------------------------------------------------------------
 * Ingenic Linux 5.10 g_uvc UAPI (not shipped in Buildroot staging sysroot;
 * matches vendor/kernel/kernel/include/uapi/linux/usb/g_uvc.h byte-for-byte)
 * -------------------------------------------------------------------------- */
#ifndef UVC_EVENT_FIRST
#define UVC_EVENT_FIRST			(V4L2_EVENT_PRIVATE_START + 0)
#define UVC_EVENT_CONNECT		(V4L2_EVENT_PRIVATE_START + 0)
#define UVC_EVENT_DISCONNECT		(V4L2_EVENT_PRIVATE_START + 1)
#define UVC_EVENT_STREAMON		(V4L2_EVENT_PRIVATE_START + 2)
#define UVC_EVENT_STREAMOFF		(V4L2_EVENT_PRIVATE_START + 3)
#define UVC_EVENT_SETUP			(V4L2_EVENT_PRIVATE_START + 4)
#define UVC_EVENT_DATA			(V4L2_EVENT_PRIVATE_START + 5)
#define UVC_EVENT_SHUTDOWN		(V4L2_EVENT_PRIVATE_START + 6)
#define UVC_EVENT_LAST			(V4L2_EVENT_PRIVATE_START + 6)

struct uvc_request_data {
	__s32 length;
	__u8 data[60];
};

struct uvc_event {
	union {
		enum usb_device_speed speed;
		struct usb_ctrlrequest req;
		struct uvc_request_data data;
	};
};

struct uvc_interface_id {
	__u32 control_intf_id;
	__u32 streaming_intf_id;
};

#define UVCIOC_SEND_RESPONSE		_IOW('U', 1, struct uvc_request_data)
#define UVCIOC_GET_INTF_CONTROL_STREAMING _IOR('U', 2, struct uvc_interface_id)
#endif

/* --------------------------------------------------------------------------
 * Ingenic /dev/rmem_manager UAPI (configs/module_driver/.../rmem_dev.c)
 * -------------------------------------------------------------------------- */
struct rmem_alloc_data {
	unsigned int size;
	void *mem;
};

#define CMD_RMEM_ALLOC		_IOWR('R', 120, struct rmem_alloc_data *)
#define CMD_RMEM_FREE		_IOWR('R', 121, struct rmem_alloc_data *)
#define CMD_RMEM_CACHE		_IOWR('W', 122, void *)

#define RMEM_CACHE_DEV_TO_MEM	0UL
#define RMEM_CACHE_MEM_TO_DEV	1UL

/* --------------------------------------------------------------------------
 * Ingenic soc_fb (jzfb.c) SRDMA Writeback & SMP Cache Sync UAPI
 * -------------------------------------------------------------------------- */
#ifndef CMD_get_wb_index
#define CMD_get_wb_index	_IOR('i', 84, int)
#endif
#ifndef CMD_sync_cache
#define CMD_sync_cache		_IOW('i', 85, unsigned int)
#endif

/* --------------------------------------------------------------------------
 * Fixed 960p Constants & Limits
 * -------------------------------------------------------------------------- */
#define UVC_WIDTH		960U
#define UVC_HEIGHT		720U
#define UVC_STRIDE_RGBA		(UVC_WIDTH * 4U)
#define UVC_FB_BYTES		(UVC_STRIDE_RGBA * UVC_HEIGHT)
#define UVC_Y_SIZE		(UVC_WIDTH * UVC_HEIGHT)
#define UVC_UV_SIZE		(UVC_WIDTH * UVC_HEIGHT / 2U)
#define UVC_NV12_SIZE		(UVC_Y_SIZE + UVC_UV_SIZE)

#define UVC_MJPEG_MAX_FRAME	(UVC_WIDTH * UVC_HEIGHT * 2U) /* 1,382,400 B */
#define UVC_H264_MAX_FRAME	(UVC_WIDTH * UVC_HEIGHT * 3U / 4U) /* 518,400 B */
#define UVC_NUM_BUFS		4U

#define UVC_INTERVAL_30FPS	333333U /* 100 ns units */
#define UVC_INTERVAL_25FPS	400000U /* 100 ns units */
#define UVC_CLOCK_HZ		48000000U

#define LOGO_PART_MAX_BYTES	(2U * 1024U * 1024U)
#define LOGO_FILE_MAX_BYTES	(4U * 1024U * 1024U)
#define LOGO_READ_CHUNK_BYTES	(256U * 1024U)

#define DEFAULT_FB_DEV		"/dev/fb2"
#define DEFAULT_WB_DEV		"/dev/fb3"
#define DEFAULT_VENC_DEV	"/dev/video1"
#define DEFAULT_RMEM_DEV	"/dev/rmem_manager"
#define UVC_SOURCE_FILE		"/tmp/run/uvc_source"
#define UVC_ACTIVE_SOURCE_FILE	"/tmp/run/uvc_active_source"
#define SRDMA_ENABLE_PARAM	"/sys/module/soc_fb/parameters/srdma_enable"
#define SRDMA_FRAMES_PARAM	"/sys/module/soc_fb/parameters/srdma_frames"

#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))

/* --------------------------------------------------------------------------
 * Types
 * -------------------------------------------------------------------------- */
enum source_mode {
	SRC_AUTO = 0,
	SRC_WB,
	SRC_FB2,
	SRC_LOGO,
	SRC_PATTERN,
};

enum pattern_type {
	PAT_COLORBAR = 0,
	PAT_STRIPE,
	PAT_CHECKER,
	PAT_BORDER,
	PAT_CROSS,
	PAT_SOLID,
};

struct app_config {
	enum source_mode source;
	enum pattern_type pattern;
	uint8_t solid_r;
	uint8_t solid_g;
	uint8_t solid_b;
	char logo_file[PATH_MAX];
	char uvc_dev[PATH_MAX];
	char venc_dev[PATH_MAX];
	char fb_dev[PATH_MAX];
	char wb_dev[PATH_MAX];
	uint32_t fps;
	uint32_t bitrate;
	uint32_t quality;
	uint32_t gop;
	uint32_t maxpacket_override;
	uint32_t duration_sec;
	bool quiet;
	bool status_only;
	bool no_hud;
	bool force_hud;
	bool is_static;
	bool hud_set_explicit;
	bool static_set_explicit;
	bool source_set_explicit;
};

struct rmem_buf {
	int fd;
	void *va;
	void *phys;
	size_t alloc_size;
	bool active;
};

struct venc_ctx {
	int fd;
	uint32_t fourcc; /* V4L2_PIX_FMT_JPEG or V4L2_PIX_FMT_H264 */
	bool use_rmem;
	/* Fallback OUTPUT MMAP planes if /dev/rmem_manager unavailable */
	void *out_va[2];
	uint32_t out_len[2];
	/* CAPTURE MMAP buffer (mapped uncached by VB2 overlay) */
	void *cap_va;
	uint32_t cap_len;
	bool streaming;
};

struct uvc_buf {
	void *start;
	size_t length;
};

struct fb_source {
	int fd;
	uint8_t *map;
	size_t map_len;
	size_t frame_bytes;
	uint32_t num_frames;
	uint32_t xres;
	uint32_t yres;
	uint32_t bpp;
	uint32_t line_length;
	bool is_wb;
	bool ready;
	char dev_path[PATH_MAX];
};

struct anim_state {
	int box_x;
	int box_y;
	int box_vx;
	int box_vy;
	int prev_box_x;
	int prev_box_y;
	int prev_sweep_x;
	bool prev_valid;
};

struct uvc_app {
	struct app_config cfg;
	struct rmem_buf rmem;
	struct venc_ctx venc;
	struct fb_source fb;

	/* 960x720 XRGB8888 canvases for pattern / logo modes */
	uint8_t *base_fb;
	uint8_t *work_fb;
	struct anim_state anim;

	/* UVC gadget state */
	int uvc_fd;
	uint32_t ctrl_intf;
	uint32_t stream_intf;
	uint32_t active_maxpacket;
	bool has_h264_fmt;
	uint8_t num_formats;

	/* Negotiated UVC streaming controls */
	struct uvc_streaming_control probe_ctrl;
	struct uvc_streaming_control commit_ctrl;
	uint32_t negotiated_fcc; /* V4L2_PIX_FMT_MJPEG or V4L2_PIX_FMT_H264 */
	uint32_t negotiated_interval; /* 100ns units */

	/* Pending EP0 OUT transaction metadata */
	uint8_t pending_intf;
	uint8_t pending_unit;
	uint8_t pending_cs;
	uint8_t pending_req;

	/* VideoControl unit states */
	uint8_t ae_mode;
	int16_t brightness;
	uint8_t last_vc_err;

	/* UVC output V4L2 buffers */
	struct uvc_buf uvc_bufs[UVC_NUM_BUFS];
	uint32_t uvc_nbufs;
	bool streaming;
	int pending_buf_idx;
	bool force_idr;

	/* Timing & telemetry */
	uint64_t frame_count;
	uint64_t session_frames;
	uint64_t session_bytes;
	uint64_t start_ns;
	uint64_t last_stat_ns;
	uint64_t last_probe_ns;
	uint64_t last_stat_frames;
	uint64_t last_stat_bytes;
	double measured_fps;
	bool logo_loaded;
	char active_source_desc[128];
};

/* --------------------------------------------------------------------------
 * Globals & Signal Handling
 * -------------------------------------------------------------------------- */
static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload_source = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void on_sighup(int sig)
{
	(void)sig;
	g_reload_source = 1;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

/* --------------------------------------------------------------------------
 * Sysfs / ConfigFS Discovery Helpers (Zero-Open for g_uvc!)
 * -------------------------------------------------------------------------- */
static bool read_text_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return false;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
			 buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
		buf[--n] = '\0';
	}
	return n > 0;
}

static void get_first_udc_name(char *out, size_t len)
{
	DIR *dir;
	struct dirent *de;

	out[0] = '\0';
	dir = opendir("/sys/class/udc");
	if (!dir)
		return;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(out, len, "%.*s", (int)(len - 1), de->d_name);
		break;
	}
	closedir(dir);
}

static bool is_uvc_sysfs_node(const char *video_name, const char *udc_name)
{
	char path[PATH_MAX];
	char val[128];

	/* 1) Definitive f_uvc sysfs attribute created by uvc_register_video() */
	snprintf(path, sizeof(path), "/sys/class/video4linux/%s/function_name",
		 video_name);
	if (read_text_file(path, val, sizeof(val))) {
		if (strncmp(val, "uvc", 3) == 0)
			return true;
	}

	/* 2) Fallback: vdev->name == cdev->gadget->name (e.g. "13500000.otg") */
	snprintf(path, sizeof(path), "/sys/class/video4linux/%s/name",
		 video_name);
	if (read_text_file(path, val, sizeof(val))) {
		if (udc_name[0] && strcmp(val, udc_name) == 0)
			return true;
		if (strstr(val, "otg") || strstr(val, "uvc") || strstr(val, "dwc2"))
			return true;
	}
	return false;
}

static bool discover_uvc_dev_sysfs(char *out, size_t out_len)
{
	char udc_name[128];
	char path[PATH_MAX];
	char name_buf[64];

	get_first_udc_name(udc_name, sizeof(udc_name));

	/* Scan video0..video15 in deterministic ascending order */
	for (int i = 0; i < 16; i++) {
		snprintf(name_buf, sizeof(name_buf), "video%d", i);
		snprintf(path, sizeof(path), "/sys/class/video4linux/%s", name_buf);
		if (access(path, F_OK) != 0)
			continue;
		if (is_uvc_sysfs_node(name_buf, udc_name)) {
			snprintf(out, out_len, "/dev/%s", name_buf);
			return true;
		}
	}
	return false;
}

static bool discover_venc_dev(char *out, size_t out_len)
{
	char udc_name[128];
	char sys_path[PATH_MAX];
	char dev_path[PATH_MAX];
	char name_buf[64];
	char vname[128];

	get_first_udc_name(udc_name, sizeof(udc_name));

	/* First pass: inspect /sys/class/video4linux/videoN/name without opening g_uvc */
	for (int i = 0; i < 16; i++) {
		struct v4l2_capability cap;
		int fd;

		snprintf(name_buf, sizeof(name_buf), "video%d", i);
		snprintf(sys_path, sizeof(sys_path), "/sys/class/video4linux/%s",
			 name_buf);
		if (access(sys_path, F_OK) != 0)
			continue;
		if (is_uvc_sysfs_node(name_buf, udc_name))
			continue;

		snprintf(dev_path, sizeof(dev_path), "/dev/%s", name_buf);
		fd = open(dev_path, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(&cap, 0, sizeof(cap));
		if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
			if (strcmp((const char *)cap.driver, "helix-venc") == 0 ||
			    strstr((const char *)cap.card, "helix") != NULL) {
				close(fd);
				snprintf(out, out_len, "%s", dev_path);
				return true;
			}
		}
		close(fd);

		/* Also check sysfs name string just in case */
		snprintf(sys_path, sizeof(sys_path),
			 "/sys/class/video4linux/%s/name", name_buf);
		if (read_text_file(sys_path, vname, sizeof(vname)) &&
		    strstr(vname, "helix") != NULL) {
			snprintf(out, out_len, "%s", dev_path);
			return true;
		}
	}

	snprintf(out, out_len, "%s", DEFAULT_VENC_DEV);
	return access(out, R_OK | W_OK) == 0;
}

static void probe_configfs_uvc(uint32_t *maxpkt_out, bool *has_h264_out,
			       char *gadget_dir_out, size_t gd_len)
{
	DIR *dir;
	struct dirent *de;
	uint32_t maxpkt = 1024;
	bool has_h264 = false;

	if (gadget_dir_out && gd_len > 0)
		gadget_dir_out[0] = '\0';

	dir = opendir("/sys/kernel/config/usb_gadget");
	if (dir) {
		while ((de = readdir(dir)) != NULL) {
			char base[PATH_MAX];
			char p[PATH_MAX];
			char val[64];
			struct stat st;

			if (de->d_name[0] == '.')
				continue;
			snprintf(base, sizeof(base),
				 "/sys/kernel/config/usb_gadget/%s/functions/uvc.0",
				 de->d_name);
			if (stat(base, &st) != 0 || !S_ISDIR(st.st_mode))
				continue;

			if (gadget_dir_out && gd_len > 0)
				snprintf(gadget_dir_out, gd_len, "%s", base);

			snprintf(p, sizeof(p), "%.*s/streaming_maxpacket",
				 (int)(sizeof(p) - 32), base);
			if (read_text_file(p, val, sizeof(val))) {
				unsigned long v = strtoul(val, NULL, 0);

				if (v >= 64 && v <= 3072)
					maxpkt = (uint32_t)v;
			}

			/* Check whether a framebased (H.264) format is linked in header/h */
			snprintf(p, sizeof(p), "%.*s/streaming/header/h",
				 (int)(sizeof(p) - 32), base);
			DIR *hdir = opendir(p);
			if (hdir) {
				struct dirent *hde;

				while ((hde = readdir(hdir)) != NULL) {
					char link_p[PATH_MAX];
					char target[PATH_MAX];
					ssize_t rlen;

					if (hde->d_name[0] == '.')
						continue;
					snprintf(link_p, sizeof(link_p),
						 "%.*s/%.*s",
						 (int)(sizeof(link_p) / 2 - 2), p,
						 (int)(sizeof(link_p) / 2 - 2), hde->d_name);
					rlen = readlink(link_p, target,
							sizeof(target) - 1);
					if (rlen > 0) {
						target[rlen] = '\0';
						if (strstr(target, "framebased") != NULL) {
							has_h264 = true;
							break;
						}
					}
				}
				closedir(hdir);
			}
			break;
		}
		closedir(dir);
	}

	if (maxpkt_out)
		*maxpkt_out = maxpkt;
	if (has_h264_out)
		*has_h264_out = has_h264;
}

/* --------------------------------------------------------------------------
 * Canvas Drawing Primitives & 5x7 Bitmap Font (XRGB8888, 960x720)
 * -------------------------------------------------------------------------- */
static inline uint32_t pack_xrgb(uint8_t r, uint8_t g, uint8_t b)
{
	return 0xFF000000U | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline void fb_put_px(uint8_t *fb, uint32_t x, uint32_t y,
			     uint8_t r, uint8_t g, uint8_t b)
{
	if (x >= UVC_WIDTH || y >= UVC_HEIGHT)
		return;
	((uint32_t *)(fb + (size_t)y * UVC_STRIDE_RGBA))[x] = pack_xrgb(r, g, b);
}

static void fb_fill_rect(uint8_t *fb, uint32_t x0, uint32_t y0,
			 uint32_t w, uint32_t h,
			 uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t px = pack_xrgb(r, g, b);

	if (x0 >= UVC_WIDTH || y0 >= UVC_HEIGHT)
		return;
	if (x0 + w > UVC_WIDTH)
		w = UVC_WIDTH - x0;
	if (y0 + h > UVC_HEIGHT)
		h = UVC_HEIGHT - y0;

	for (uint32_t y = y0; y < y0 + h; y++) {
		uint32_t *row = (uint32_t *)(fb + (size_t)y * UVC_STRIDE_RGBA) + x0;

		for (uint32_t x = 0; x < w; x++)
			row[x] = px;
	}
}

static void fb_darken_rect(uint8_t *fb, uint32_t x0, uint32_t y0,
			   uint32_t w, uint32_t h)
{
	if (x0 >= UVC_WIDTH || y0 >= UVC_HEIGHT)
		return;
	if (x0 + w > UVC_WIDTH)
		w = UVC_WIDTH - x0;
	if (y0 + h > UVC_HEIGHT)
		h = UVC_HEIGHT - y0;

	for (uint32_t y = y0; y < y0 + h; y++) {
		uint8_t *p = fb + (size_t)y * UVC_STRIDE_RGBA + (size_t)x0 * 4U;

		for (uint32_t x = 0; x < w; x++, p += 4) {
			p[0] >>= 2;
			p[1] >>= 2;
			p[2] >>= 2;
		}
	}
}

static void fb_copy_rect(uint8_t *dst, const uint8_t *src,
			 uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
{
	if (x0 >= UVC_WIDTH || y0 >= UVC_HEIGHT)
		return;
	if (x0 + w > UVC_WIDTH)
		w = UVC_WIDTH - x0;
	if (y0 + h > UVC_HEIGHT)
		h = UVC_HEIGHT - y0;

	size_t bytes = (size_t)w * 4U;

	for (uint32_t y = y0; y < y0 + h; y++) {
		size_t off = (size_t)y * UVC_STRIDE_RGBA + (size_t)x0 * 4U;

		memcpy(dst + off, src + off, bytes);
	}
}

static void fb_draw_hline(uint8_t *fb, uint32_t x0, uint32_t x1, uint32_t y,
			  uint8_t r, uint8_t g, uint8_t b)
{
	if (y >= UVC_HEIGHT || x0 > x1)
		return;
	if (x1 >= UVC_WIDTH)
		x1 = UVC_WIDTH - 1U;
	fb_fill_rect(fb, x0, y, x1 - x0 + 1U, 1U, r, g, b);
}

static void fb_draw_vline(uint8_t *fb, uint32_t x, uint32_t y0, uint32_t y1,
			  uint8_t r, uint8_t g, uint8_t b)
{
	if (x >= UVC_WIDTH || y0 > y1)
		return;
	if (y1 >= UVC_HEIGHT)
		y1 = UVC_HEIGHT - 1U;
	fb_fill_rect(fb, x, y0, 1U, y1 - y0 + 1U, r, g, b);
}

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
	static const uint8_t letters[26][7] = {
		{0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
		{0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
		{0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, /* C */
		{0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, /* D */
		{0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, /* E */
		{0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, /* F */
		{0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E}, /* G */
		{0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* H */
		{0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* I */
		{0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}, /* J */
		{0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
		{0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, /* L */
		{0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
		{0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, /* N */
		{0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* O */
		{0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, /* P */
		{0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, /* Q */
		{0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, /* R */
		{0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E}, /* S */
		{0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
		{0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* U */
		{0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* V */
		{0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, /* W */
		{0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
		{0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
		{0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, /* Z */
	};
	static const uint8_t g_colon[7] = {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00};
	static const uint8_t g_dot[7]   = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
	static const uint8_t g_dash[7]  = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
	static const uint8_t g_slash[7] = {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
	static const uint8_t g_plus[7]  = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};

	if (c >= '0' && c <= '9')
		return digits[c - '0'];
	if (c >= 'A' && c <= 'Z')
		return letters[c - 'A'];
	if (c >= 'a' && c <= 'z')
		return letters[c - 'a'];
	if (c == ':')
		return g_colon;
	if (c == '.')
		return g_dot;
	if (c == '-')
		return g_dash;
	if (c == '/')
		return g_slash;
	if (c == '+')
		return g_plus;
	return NULL;
}

static void fb_draw_text(uint8_t *fb, uint32_t x0, uint32_t y0,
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
						fb_fill_rect(fb,
							     x + col * scale,
							     y0 + row * scale,
							     scale, scale,
							     r, g, b);
					}
				}
			}
		}
		x += 6U * scale;
	}
}

/* --------------------------------------------------------------------------
 * Static Base Pattern Renderers (Mirrors configs/module_test/dsi_test)
 * -------------------------------------------------------------------------- */
static void render_bars_pattern(uint8_t *fb, uint32_t bars_pct, uint32_t ramp_pct)
{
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
	uint32_t w = UVC_WIDTH;
	uint32_t h = UVC_HEIGHT;
	uint32_t y_bars_end = (h * bars_pct) / 100U;
	uint32_t y_ramp_end = (h * ramp_pct) / 100U;
	uint32_t ramp_h = (y_ramp_end - y_bars_end) / 4U;

	for (uint32_t i = 0; i < 8U; i++) {
		uint32_t bx0 = (w * i) / 8U;
		uint32_t bx1 = (w * (i + 1U)) / 8U;

		fb_fill_rect(fb, bx0, 0, bx1 - bx0, y_bars_end,
			     bars[i][0], bars[i][1], bars[i][2]);
	}

	for (uint32_t band = 0; band < 4U; band++) {
		uint32_t by0 = y_bars_end + band * ramp_h;
		uint32_t bh = (band == 3U) ? (y_ramp_end - by0) : ramp_h;

		for (uint32_t x = 0; x < w; x++) {
			uint8_t lv = (uint8_t)((x * 255U) / (w - 1U));
			uint8_t r = (band == 0 || band == 3) ? lv : 0;
			uint8_t g = (band == 1 || band == 3) ? lv : 0;
			uint8_t b = (band == 2 || band == 3) ? lv : 0;

			fb_fill_rect(fb, x, by0, 1, bh, r, g, b);
		}
	}

	for (uint32_t x = 0; x < w; x++) {
		uint32_t zone = (x * 4U) / w;
		uint32_t period = 1U << zone;
		uint8_t v = (((x / period) & 1U) == 0) ? 255 : 0;

		fb_fill_rect(fb, x, y_ramp_end, 1, h - y_ramp_end, v, v, v);
	}

	fb_draw_hline(fb, 0, w - 1, 0, 255, 255, 255);
	fb_draw_hline(fb, 0, w - 1, h - 1, 255, 255, 255);
	fb_draw_vline(fb, 0, 0, h - 1, 255, 255, 255);
	fb_draw_vline(fb, w - 1, 0, h - 1, 255, 255, 255);
}

static void render_checker_pattern(uint8_t *fb)
{
	uint32_t cell = 30U;

	for (uint32_t y = 0; y < UVC_HEIGHT; y++) {
		uint32_t cy = y / cell;

		for (uint32_t x = 0; x < UVC_WIDTH; x++) {
			uint8_t v = (((x / cell) + cy) & 1U) ? 255 : 0;

			fb_put_px(fb, x, y, v, v, v);
		}
	}
	fb_draw_hline(fb, 0, UVC_WIDTH - 1, 0, 255, 255, 255);
	fb_draw_hline(fb, 0, UVC_WIDTH - 1, UVC_HEIGHT - 1, 255, 255, 255);
	fb_draw_vline(fb, 0, 0, UVC_HEIGHT - 1, 255, 255, 255);
	fb_draw_vline(fb, UVC_WIDTH - 1, 0, UVC_HEIGHT - 1, 255, 255, 255);
}

static void render_border_pattern(uint8_t *fb)
{
	uint32_t w = UVC_WIDTH, h = UVC_HEIGHT;
	uint32_t cx = w / 2U, cy = h / 2U, arm = 40U;

	fb_fill_rect(fb, 0, 0, w, h, 0, 0, 0);
	fb_draw_hline(fb, 8, w - 9, 8, 96, 96, 96);
	fb_draw_hline(fb, 8, w - 9, h - 9, 96, 96, 96);
	fb_draw_vline(fb, 8, 8, h - 9, 96, 96, 96);
	fb_draw_vline(fb, w - 9, 8, h - 9, 96, 96, 96);

	fb_draw_hline(fb, 0, w - 1, cy, 255, 255, 255);
	fb_draw_vline(fb, cx, 0, h - 1, 255, 255, 255);
	for (uint32_t off = 64; off < cx; off += 64) {
		fb_draw_vline(fb, cx - off, cy - 5, cy + 5, 180, 180, 180);
		fb_draw_vline(fb, cx + off, cy - 5, cy + 5, 180, 180, 180);
	}
	for (uint32_t off = 64; off < cy; off += 64) {
		fb_draw_hline(fb, cx - 5, cx + 5, cy - off, 180, 180, 180);
		fb_draw_hline(fb, cx - 5, cx + 5, cy + off, 180, 180, 180);
	}

	/* Corner L-brackets: TL Red, TR Green, BL Cyan, BR Yellow */
	fb_fill_rect(fb, 2, 2, arm, 3, 255, 40, 40);
	fb_fill_rect(fb, 2, 2, 3, arm, 255, 40, 40);
	fb_fill_rect(fb, w - 2 - arm, 2, arm, 3, 40, 255, 40);
	fb_fill_rect(fb, w - 5, 2, 3, arm, 40, 255, 40);
	fb_fill_rect(fb, 2, h - 5, arm, 3, 0, 220, 255);
	fb_fill_rect(fb, 2, h - 2 - arm, 3, arm, 0, 220, 255);
	fb_fill_rect(fb, w - 2 - arm, h - 5, arm, 3, 255, 230, 0);
	fb_fill_rect(fb, w - 5, h - 2 - arm, 3, arm, 255, 230, 0);

	fb_draw_hline(fb, 0, w - 1, 0, 255, 255, 255);
	fb_draw_hline(fb, 0, w - 1, h - 1, 255, 255, 255);
	fb_draw_vline(fb, 0, 0, h - 1, 255, 255, 255);
	fb_draw_vline(fb, w - 1, 0, h - 1, 255, 255, 255);

	fb_draw_text(fb, cx + 16, cy - 32, "960X720", 3, 255, 255, 255);
}

static void render_cross_pattern(uint8_t *fb)
{
	uint32_t w = UVC_WIDTH, h = UVC_HEIGHT;
	uint32_t cx = w / 2U, cy = h / 2U;

	fb_fill_rect(fb, 0, 0, w, h, 0, 0, 0);
	fb_draw_hline(fb, 0, w - 1, cy, 255, 255, 255);
	fb_draw_vline(fb, cx, 0, h - 1, 255, 255, 255);
	for (uint32_t r = 40; r < cy; r += 80) {
		fb_draw_hline(fb, cx - r, cx + r, cy - r, 0, 200, 0);
		fb_draw_hline(fb, cx - r, cx + r, cy + r, 0, 200, 0);
		fb_draw_vline(fb, cx - r, cy - r, cy + r, 0, 200, 0);
		fb_draw_vline(fb, cx + r, cy - r, cy + r, 0, 200, 0);
	}
	fb_put_px(fb, 0, 0, 255, 255, 255);
	fb_put_px(fb, w - 1, 0, 255, 255, 255);
	fb_put_px(fb, 0, h - 1, 255, 255, 255);
	fb_put_px(fb, w - 1, h - 1, 255, 255, 255);
}

static void render_base_pattern(struct uvc_app *app)
{
	switch (app->cfg.pattern) {
	case PAT_COLORBAR:
		render_bars_pattern(app->base_fb, 70U, 90U);
		break;
	case PAT_STRIPE:
		render_bars_pattern(app->base_fb, 60U, 88U);
		break;
	case PAT_CHECKER:
		render_checker_pattern(app->base_fb);
		break;
	case PAT_BORDER:
		render_border_pattern(app->base_fb);
		break;
	case PAT_CROSS:
		render_cross_pattern(app->base_fb);
		break;
	case PAT_SOLID:
		fb_fill_rect(app->base_fb, 0, 0, UVC_WIDTH, UVC_HEIGHT,
			     app->cfg.solid_r, app->cfg.solid_g, app->cfg.solid_b);
		break;
	}
}

/* --------------------------------------------------------------------------
 * Boot Logo JPEG Loader & Decoder (Reuses dsi_test partition scan logic)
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
		if (marker == 0xD9) {
			*soi_out = soi;
			*jlen_out = p - soi;
			return true;
		}
		if (marker == 0x00 || marker == 0x01 ||
		    (marker >= 0xD0 && marker <= 0xD8))
			continue;
		if (p + 2 > len)
			break;

		uint16_t seg_len = ((uint16_t)buf[p] << 8) | (uint16_t)buf[p + 1];
		if (seg_len < 2 || p + seg_len > len)
			break;
		p += seg_len;
		if (p + 2 > min_tail_pos)
			min_tail_pos = p + 2;

		if (marker == 0xDA) {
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
					p += 2;
					continue;
				}
				if (next == 0xFF) {
					p++;
					continue;
				}
				break;
			}
		}
	}

	if (!allow_tail_fallback)
		return false;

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
				      size_t *jpeg_len_out)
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
	return raw;
}

static bool decode_jpeg_to_fb(const uint8_t *jpg, size_t jpg_len, uint8_t *fb)
{
	struct jpeg_decompress_struct cinfo;
	struct jpeg_jmp_err jerr;
	uint8_t *rgb = NULL;
	uint32_t img_w = 0, img_h = 0;

	memset(&cinfo, 0, sizeof(cinfo));
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpeg_err_exit_cb;

	if (setjmp(jerr.env)) {
		fprintf(stderr, "[uvc_test] JPEG decode error: %s\n", jerr.msg);
		jpeg_destroy_decompress(&cinfo);
		free(rgb);
		return false;
	}

	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, jpg, (unsigned long)jpg_len);
	jpeg_read_header(&cinfo, TRUE);
	cinfo.out_color_space = JCS_RGB;
	jpeg_start_decompress(&cinfo);

	img_w = cinfo.output_width;
	img_h = cinfo.output_height;
	if (img_w == 0 || img_h == 0 || cinfo.output_components != 3) {
		jpeg_destroy_decompress(&cinfo);
		return false;
	}

	size_t row_stride = (size_t)img_w * 3U;
	rgb = malloc(row_stride * img_h);
	if (!rgb) {
		jpeg_destroy_decompress(&cinfo);
		return false;
	}

	while (cinfo.output_scanline < img_h) {
		JSAMPROW row = rgb + (size_t)cinfo.output_scanline * row_stride;

		jpeg_read_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);

	fb_fill_rect(fb, 0, 0, UVC_WIDTH, UVC_HEIGHT, 0, 0, 0);

	if (img_w == UVC_WIDTH && img_h == UVC_HEIGHT) {
		/* Exact 1:1 960x720 zero-scale copy */
		for (uint32_t y = 0; y < UVC_HEIGHT; y++) {
			const uint8_t *s = rgb + (size_t)y * row_stride;
			uint32_t *d = (uint32_t *)(fb + (size_t)y * UVC_STRIDE_RGBA);

			for (uint32_t x = 0; x < UVC_WIDTH; x++, s += 3)
				d[x] = pack_xrgb(s[0], s[1], s[2]);
		}
	} else {
		/* Aspect-preserving centered fit */
		uint32_t dst_w, dst_h, off_x, off_y;

		if ((uint64_t)img_w * UVC_HEIGHT >= (uint64_t)UVC_WIDTH * img_h) {
			dst_w = UVC_WIDTH;
			dst_h = (uint32_t)(((uint64_t)img_h * UVC_WIDTH + img_w / 2U) / img_w);
		} else {
			dst_h = UVC_HEIGHT;
			dst_w = (uint32_t)(((uint64_t)img_w * UVC_HEIGHT + img_h / 2U) / img_h);
		}
		if (dst_w == 0)
			dst_w = 1;
		if (dst_h == 0)
			dst_h = 1;
		off_x = (UVC_WIDTH - dst_w) / 2U;
		off_y = (UVC_HEIGHT - dst_h) / 2U;

		for (uint32_t dy = 0; dy < dst_h; dy++) {
			uint32_t sy = (uint32_t)(((uint64_t)dy * img_h) / dst_h);
			const uint8_t *srow = rgb + (size_t)sy * row_stride;
			uint32_t *drow = (uint32_t *)(fb + (size_t)(off_y + dy) * UVC_STRIDE_RGBA) + off_x;

			for (uint32_t dx = 0; dx < dst_w; dx++) {
				uint32_t sx = (uint32_t)(((uint64_t)dx * img_w) / dst_w);
				const uint8_t *sp = srow + (size_t)sx * 3U;

				drow[dx] = pack_xrgb(sp[0], sp[1], sp[2]);
			}
		}
	}

	free(rgb);
	return true;
}

static bool load_logo_into_fb(struct uvc_app *app)
{
	const char *candidates[5];
	int ncand = 0;

	if (app->cfg.logo_file[0]) {
		candidates[ncand++] = app->cfg.logo_file;
	} else {
		candidates[ncand++] = "/dev/disk/by-partlabel/logo";
		candidates[ncand++] = "/dev/mmcblk0p3";
		candidates[ncand++] = "/usr/share/logo.jpg";
		candidates[ncand++] = "/logo.jpg";
	}

	for (int i = 0; i < ncand; i++) {
		size_t jlen = 0;
		uint8_t *jpg = load_jpeg_from_source(candidates[i],
						     LOGO_PART_MAX_BYTES, &jlen);

		if (!jpg)
			continue;
		if (decode_jpeg_to_fb(jpg, jlen, app->base_fb)) {
			if (!app->cfg.quiet) {
				fprintf(stderr,
					"[uvc_test] Loaded boot logo from %s (%zu B)\n",
					candidates[i], jlen);
			}
			free(jpg);
			return true;
		}
		free(jpg);
	}
	return false;
}

/* --------------------------------------------------------------------------
 * /dev/fb3 (SRDMA Writeback) & /dev/fb2 Live Framebuffer Mirror Source
 * -------------------------------------------------------------------------- */
static bool srdma_is_enabled(void)
{
	char val[64];

	if (!read_text_file(SRDMA_ENABLE_PARAM, val, sizeof(val)))
		return false;
	if (strcmp(val, "1") != 0)
		return false;
	if (read_text_file(SRDMA_FRAMES_PARAM, val, sizeof(val))) {
		if (strtoul(val, NULL, 0) == 0)
			return false;
	}
	return true;
}

static bool discover_srdma_fb_dev(char *out, size_t out_len)
{
	char path[PATH_MAX];
	char val[128];

	/* 1) Primary: match fb_fix_screeninfo.id ("jzfb-srdma") in sysfs */
	for (int i = 0; i < 8; i++) {
		snprintf(path, sizeof(path), "/sys/class/graphics/fb%d/name", i);
		if (read_text_file(path, val, sizeof(val)) &&
		    strstr(val, "srdma") != NULL) {
			snprintf(path, sizeof(path), "/dev/fb%d", i);
			if (access(path, R_OK) == 0) {
				snprintf(out, out_len, "%s", path);
				return true;
			}
		}
	}

	/* 2) Fallback: match S10ko srdma_fb_dev() count of enabled layers 0..3 */
	int idx = 0;
	for (int l = 0; l < 4; l++) {
		snprintf(path, sizeof(path),
			 "/sys/module/soc_fb/parameters/layer%d_enable", l);
		if (read_text_file(path, val, sizeof(val)) &&
		    strcmp(val, "1") == 0)
			idx++;
	}
	if (idx <= 0)
		idx = 3;
	snprintf(path, sizeof(path), "/dev/fb%d", idx);
	if (access(path, R_OK) == 0) {
		snprintf(out, out_len, "%s", path);
		return true;
	}
	if (access(DEFAULT_WB_DEV, R_OK) == 0) {
		snprintf(out, out_len, "%s", DEFAULT_WB_DEV);
		return true;
	}
	return false;
}

static void write_active_source_file(struct uvc_app *app, const char *desc)
{
	FILE *fp;

	if (!desc)
		return;
	if (strcmp(app->active_source_desc, desc) == 0)
		return;
	snprintf(app->active_source_desc, sizeof(app->active_source_desc),
		 "%s", desc);
	fp = fopen(UVC_ACTIVE_SOURCE_FILE, "w");
	if (fp) {
		fprintf(fp, "%s\n", desc);
		fclose(fp);
	}
}

static const char *pattern_name_str(enum pattern_type pat)
{
	switch (pat) {
	case PAT_COLORBAR: return "colorbar";
	case PAT_STRIPE:   return "stripe";
	case PAT_CHECKER:  return "checker";
	case PAT_BORDER:   return "border";
	case PAT_CROSS:    return "cross";
	case PAT_SOLID:    return "solid";
	default:           return "colorbar";
	}
}

static void fb_source_close(struct fb_source *fb)
{
	if (fb->map) {
		munmap(fb->map, fb->map_len);
		fb->map = NULL;
	}
	if (fb->fd >= 0) {
		close(fb->fd);
		fb->fd = -1;
	}
	fb->map_len = 0;
	fb->frame_bytes = 0;
	fb->num_frames = 0;
	fb->is_wb = false;
	fb->ready = false;
	fb->dev_path[0] = '\0';
}

static bool fb_source_open(struct fb_source *fb, const char *dev_path, bool is_wb)
{
	struct fb_fix_screeninfo finfo;
	struct fb_var_screeninfo vinfo;
	size_t frame_bytes;

	fb_source_close(fb);

	fb->fd = open(dev_path, O_RDONLY);
	if (fb->fd < 0)
		return false;

	if (xioctl(fb->fd, FBIOGET_FSCREENINFO, &finfo) < 0 ||
	    xioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
		close(fb->fd);
		fb->fd = -1;
		return false;
	}

	frame_bytes = (size_t)vinfo.yres * (size_t)finfo.line_length;
	if (vinfo.bits_per_pixel != 32 || vinfo.xres < 32 || vinfo.yres < 32 ||
	    finfo.line_length < vinfo.xres * 4U || frame_bytes == 0 ||
	    finfo.smem_len < frame_bytes) {
		fprintf(stderr,
			"[uvc_test] Unsupported fb %s geometry (%ux%u %ubpp stride=%u smem=%u)\n",
			dev_path, vinfo.xres, vinfo.yres, vinfo.bits_per_pixel,
			finfo.line_length, finfo.smem_len);
		close(fb->fd);
		fb->fd = -1;
		return false;
	}

	fb->map = mmap(NULL, finfo.smem_len, PROT_READ, MAP_SHARED, fb->fd, 0);
	if (fb->map == MAP_FAILED) {
		fb->map = NULL;
		close(fb->fd);
		fb->fd = -1;
		return false;
	}

	fb->map_len = finfo.smem_len;
	fb->frame_bytes = frame_bytes;
	fb->num_frames = (uint32_t)(finfo.smem_len / frame_bytes);
	fb->xres = vinfo.xres;
	fb->yres = vinfo.yres;
	fb->bpp = vinfo.bits_per_pixel;
	fb->line_length = finfo.line_length;
	fb->is_wb = is_wb;
	fb->ready = true;
	snprintf(fb->dev_path, sizeof(fb->dev_path), "%s", dev_path);
	return true;
}

static const uint8_t *fb_source_active_ptr(struct fb_source *fb,
					   uint32_t *stride_out,
					   bool *io_err_out)
{
	size_t off = 0;

	if (io_err_out)
		*io_err_out = false;
	if (!fb->ready || fb->fd < 0 || !fb->map) {
		if (io_err_out)
			*io_err_out = true;
		return NULL;
	}

	if (fb->is_wb) {
		int wb_idx = 0;

		if (xioctl(fb->fd, CMD_get_wb_index, &wb_idx) < 0) {
			if (errno == ENODEV || errno == EBADF) {
				if (io_err_out)
					*io_err_out = true;
				return NULL;
			}
			wb_idx = 0;
		}
		if (wb_idx >= 0) {
			size_t cand = (size_t)wb_idx * fb->frame_bytes;

			if (cand + fb->frame_bytes <= fb->map_len)
				off = cand;
		}
	} else {
		struct fb_var_screeninfo vinfo;
		unsigned int frm_idx = 0;

		if (xioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
			if (errno == ENODEV || errno == EBADF) {
				if (io_err_out)
					*io_err_out = true;
				return NULL;
			}
		} else {
			if (vinfo.xres != fb->xres || vinfo.yres != fb->yres) {
				if (io_err_out)
					*io_err_out = true;
				return NULL;
			}
			size_t cand = (size_t)vinfo.yoffset * fb->line_length;

			if (cand + fb->frame_bytes <= fb->map_len)
				off = cand;
			if (fb->yres > 0)
				frm_idx = vinfo.yoffset / fb->yres;
		}
		/* SMP L1D sync across dual-core XBurst2 (<10 us); ignore on older kernels */
		(void)xioctl(fb->fd, CMD_sync_cache, &frm_idx);
	}

	*stride_out = fb->line_length;
	return fb->map + off;
}

static void uvc_attach_live_source(struct uvc_app *app)
{
	char want_dev[PATH_MAX] = "";
	bool want_wb = false;
	char desc[128];

	if (app->cfg.source == SRC_PATTERN) {
		fb_source_close(&app->fb);
		snprintf(desc, sizeof(desc), "pattern:%s",
			 pattern_name_str(app->cfg.pattern));
		write_active_source_file(app, desc);
		return;
	}

	if (app->cfg.source == SRC_LOGO) {
		fb_source_close(&app->fb);
		write_active_source_file(app, app->logo_loaded ? "logo" : "pattern:colorbar");
		return;
	}

	if (app->cfg.source == SRC_AUTO) {
		if (srdma_is_enabled()) {
			if (app->cfg.wb_dev[0] && access(app->cfg.wb_dev, R_OK) == 0) {
				snprintf(want_dev, sizeof(want_dev), "%s", app->cfg.wb_dev);
				want_wb = true;
			} else if (discover_srdma_fb_dev(want_dev, sizeof(want_dev))) {
				want_wb = true;
			}
		}
		if (!want_wb) {
			snprintf(want_dev, sizeof(want_dev), "%s", app->cfg.fb_dev);
			want_wb = false;
		}
	} else if (app->cfg.source == SRC_WB) {
		if (app->cfg.wb_dev[0]) {
			snprintf(want_dev, sizeof(want_dev), "%s", app->cfg.wb_dev);
			want_wb = true;
		} else if (discover_srdma_fb_dev(want_dev, sizeof(want_dev))) {
			want_wb = true;
		} else {
			snprintf(want_dev, sizeof(want_dev), "%s", app->cfg.fb_dev);
			want_wb = false;
		}
	} else { /* SRC_FB2 */
		snprintf(want_dev, sizeof(want_dev), "%s", app->cfg.fb_dev);
		want_wb = false;
	}

	if (app->fb.ready && app->fb.is_wb == want_wb &&
	    strcmp(app->fb.dev_path, want_dev) == 0) {
		return;
	}

	if (fb_source_open(&app->fb, want_dev, want_wb)) {
		snprintf(desc, sizeof(desc), "%s:%.*s",
			 want_wb ? "wb" : "fb2",
			 (int)(sizeof(desc) - 8), want_dev);
		if (!app->cfg.quiet) {
			fprintf(stderr,
				"[uvc_test] Mirroring live %s %s (%ux%u %ubpp, %u bufs)\n",
				want_wb ? "SRDMA writeback" : "DSI framebuffer",
				want_dev, app->fb.xres, app->fb.yres,
				app->fb.bpp, app->fb.num_frames);
		}
		write_active_source_file(app, desc);
		return;
	}

	/* If SRDMA writeback failed in auto/wb mode, fall back cleanly to /dev/fb2 */
	if (want_wb && strcmp(want_dev, app->cfg.fb_dev) != 0 &&
	    fb_source_open(&app->fb, app->cfg.fb_dev, false)) {
		snprintf(desc, sizeof(desc), "fb2:%.*s",
			 (int)(sizeof(desc) - 8), app->cfg.fb_dev);
		if (!app->cfg.quiet) {
			fprintf(stderr,
				"[uvc_test] SRDMA %s unavailable; mirroring %s (%ux%u %ubpp)\n",
				want_dev, app->cfg.fb_dev, app->fb.xres,
				app->fb.yres, app->fb.bpp);
		}
		write_active_source_file(app, desc);
		return;
	}

	/* Final fallback: render colorbar pattern without failing the UVC stream */
	fb_source_close(&app->fb);
	if (!app->cfg.quiet) {
		fprintf(stderr,
			"[uvc_test] WARN: cannot open %s (%s); falling back to colorbar\n",
			want_dev, strerror(errno));
	}
	write_active_source_file(app, "pattern:colorbar(fallback)");
}

/* --------------------------------------------------------------------------
 * /dev/rmem_manager Allocation & SMP Cache Sync
 * -------------------------------------------------------------------------- */
static bool rmem_init(struct rmem_buf *rb, size_t size)
{
	struct rmem_alloc_data data;
	long pg = sysconf(_SC_PAGESIZE);
	size_t page_sz = (pg > 0) ? (size_t)pg : 4096U;

	memset(rb, 0, sizeof(*rb));
	rb->fd = -1;

	rb->fd = open(DEFAULT_RMEM_DEV, O_RDWR);
	if (rb->fd < 0)
		return false;

	rb->alloc_size = (size + page_sz - 1U) & ~(page_sz - 1U);
	memset(&data, 0, sizeof(data));
	data.size = (unsigned int)rb->alloc_size;

	if (xioctl(rb->fd, CMD_RMEM_ALLOC, &data) < 0 || !data.mem) {
		close(rb->fd);
		rb->fd = -1;
		return false;
	}

	rb->phys = data.mem;
	rb->va = mmap(NULL, rb->alloc_size, PROT_READ | PROT_WRITE, MAP_SHARED,
		      rb->fd, (off_t)(uintptr_t)rb->phys);
	if (rb->va == MAP_FAILED) {
		rb->va = NULL;
		xioctl(rb->fd, CMD_RMEM_FREE, &data);
		close(rb->fd);
		rb->fd = -1;
		return false;
	}

	rb->active = true;
	return true;
}

static void rmem_sync_mem_to_dev(struct rmem_buf *rb, size_t size)
{
	unsigned long args[3];

	if (!rb->active)
		return;
	args[0] = (unsigned long)(uintptr_t)rb->va;
	args[1] = (unsigned long)size;
	args[2] = RMEM_CACHE_MEM_TO_DEV;
	(void)xioctl(rb->fd, CMD_RMEM_CACHE, args);
}

static void rmem_destroy(struct rmem_buf *rb)
{
	if (!rb->active)
		return;
	if (rb->va) {
		munmap(rb->va, rb->alloc_size);
		rb->va = NULL;
	}
	if (rb->fd >= 0) {
		if (rb->phys) {
			struct rmem_alloc_data data;

			data.size = (unsigned int)rb->alloc_size;
			data.mem = rb->phys;
			(void)xioctl(rb->fd, CMD_RMEM_FREE, &data);
			rb->phys = NULL;
		}
		close(rb->fd);
		rb->fd = -1;
	}
	rb->active = false;
}

/* --------------------------------------------------------------------------
 * Ingenic Helix VPU M2M Encoder (/dev/video1: NV12 -> JPEG or H.264)
 * -------------------------------------------------------------------------- */
static void venc_stop(struct venc_ctx *v)
{
	if (v->fd < 0)
		return;

	if (v->streaming) {
		enum v4l2_buf_type t;

		t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		(void)xioctl(v->fd, VIDIOC_STREAMOFF, &t);
		t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		(void)xioctl(v->fd, VIDIOC_STREAMOFF, &t);
		v->streaming = false;
	}

	for (int i = 0; i < 2; i++) {
		if (v->out_va[i]) {
			munmap(v->out_va[i], v->out_len[i]);
			v->out_va[i] = NULL;
			v->out_len[i] = 0;
		}
	}
	if (v->cap_va) {
		munmap(v->cap_va, v->cap_len);
		v->cap_va = NULL;
		v->cap_len = 0;
	}

	struct v4l2_requestbuffers req;

	memset(&req, 0, sizeof(req));
	req.count = 0;
	req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	req.memory = v->use_rmem ? V4L2_MEMORY_USERPTR : V4L2_MEMORY_MMAP;
	(void)xioctl(v->fd, VIDIOC_REQBUFS, &req);

	memset(&req, 0, sizeof(req));
	req.count = 0;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	req.memory = V4L2_MEMORY_MMAP;
	(void)xioctl(v->fd, VIDIOC_REQBUFS, &req);

	close(v->fd);
	v->fd = -1;
}

static bool venc_start(struct uvc_app *app, uint32_t uvc_fcc)
{
	struct venc_ctx *v = &app->venc;
	struct v4l2_format fmt;
	struct v4l2_requestbuffers req;
	struct v4l2_buffer buf;
	struct v4l2_plane planes[2];
	enum v4l2_buf_type type;
	uint32_t cap_fcc = (uvc_fcc == V4L2_PIX_FMT_H264) ?
			   V4L2_PIX_FMT_H264 : V4L2_PIX_FMT_JPEG;

	venc_stop(v);

	v->fd = open(app->cfg.venc_dev, O_RDWR);
	if (v->fd < 0) {
		fprintf(stderr, "[uvc_test] Failed to open Helix %s: %s\n",
			app->cfg.venc_dev, strerror(errno));
		return false;
	}
	v->fourcc = cap_fcc;
	v->use_rmem = app->rmem.active;

	/* 1) OUTPUT_MPLANE: 960x720 NV12 (2 planes: Y + UV) */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	fmt.fmt.pix_mp.width = UVC_WIDTH;
	fmt.fmt.pix_mp.height = UVC_HEIGHT;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	fmt.fmt.pix_mp.num_planes = 2;
	if (xioctl(v->fd, VIDIOC_S_FMT, &fmt) < 0) {
		fprintf(stderr, "[uvc_test] Helix OUTPUT S_FMT(NV12) failed: %s\n",
			strerror(errno));
		goto fail;
	}

	/* 2) CAPTURE_MPLANE: 960x720 JPEG or H264 (1 plane) */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	fmt.fmt.pix_mp.width = UVC_WIDTH;
	fmt.fmt.pix_mp.height = UVC_HEIGHT;
	fmt.fmt.pix_mp.pixelformat = cap_fcc;
	fmt.fmt.pix_mp.num_planes = 1;
	fmt.fmt.pix_mp.plane_fmt[0].sizeimage = UVC_H264_MAX_FRAME;
	if (xioctl(v->fd, VIDIOC_S_FMT, &fmt) < 0) {
		fprintf(stderr, "[uvc_test] Helix CAPTURE S_FMT(0x%08x) failed: %s\n",
			cap_fcc, strerror(errno));
		goto fail;
	}

	/* 3) Codec controls */
	if (cap_fcc == V4L2_PIX_FMT_JPEG) {
		struct v4l2_control ctrl;

		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.id = V4L2_CID_JPEG_COMPRESSION_QUALITY;
		ctrl.value = (int32_t)app->cfg.quality;
		if (xioctl(v->fd, VIDIOC_S_CTRL, &ctrl) < 0) {
			fprintf(stderr, "[uvc_test] WARN: JPEG quality ctrl failed: %s\n",
				strerror(errno));
		}
	} else {
		struct v4l2_ext_controls ctrls;
		struct v4l2_ext_control c[12];

		memset(&ctrls, 0, sizeof(ctrls));
		memset(c, 0, sizeof(c));
		ctrls.ctrl_class = V4L2_CTRL_CLASS_MPEG;
		ctrls.controls = c;
		ctrls.count = 12;

		c[0].id = V4L2_CID_MPEG_VIDEO_BITRATE;
		c[0].value = (int32_t)app->cfg.bitrate;
		c[1].id = V4L2_CID_MPEG_VIDEO_GOP_SIZE;
		c[1].value = (int32_t)app->cfg.gop;
		c[2].id = V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP;
		c[2].value = 28;
		c[3].id = V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP;
		c[3].value = 30;
		c[4].id = V4L2_CID_MPEG_VIDEO_H264_MAX_QP;
		c[4].value = 42;
		c[5].id = V4L2_CID_MPEG_VIDEO_H264_MIN_QP;
		c[5].value = 12;
		c[6].id = V4L2_CID_MPEG_VIDEO_HEADER_MODE;
		c[6].value = V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME;
		c[7].id = V4L2_CID_MPEG_VIDEO_H264_PROFILE;
		c[7].value = V4L2_MPEG_VIDEO_H264_PROFILE_MAIN;
		c[8].id = V4L2_CID_MPEG_VIDEO_H264_LEVEL;
		c[8].value = V4L2_MPEG_VIDEO_H264_LEVEL_4_0;
		c[9].id = V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE;
		c[9].value = 1;
		c[10].id = V4L2_CID_MPEG_VIDEO_MB_RC_ENABLE;
		c[10].value = 0;
		c[11].id = V4L2_CID_MPEG_VIDEO_BITRATE_MODE;
		c[11].value = V4L2_MPEG_VIDEO_BITRATE_MODE_CBR;

		if (xioctl(v->fd, VIDIOC_S_EXT_CTRLS, &ctrls) < 0) {
			fprintf(stderr, "[uvc_test] WARN: H.264 ext ctrls failed: %s\n",
				strerror(errno));
		}
	}

	/* 4) Request OUTPUT_MPLANE buffer (USERPTR rmem or fallback MMAP) */
	memset(&req, 0, sizeof(req));
	req.count = 1;
	req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	req.memory = v->use_rmem ? V4L2_MEMORY_USERPTR : V4L2_MEMORY_MMAP;
	if (xioctl(v->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
		if (v->use_rmem) {
			v->use_rmem = false;
			req.count = 1;
			req.memory = V4L2_MEMORY_MMAP;
			if (xioctl(v->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
				fprintf(stderr, "[uvc_test] Helix OUTPUT REQBUFS failed: %s\n",
					strerror(errno));
				goto fail;
			}
		} else {
			fprintf(stderr, "[uvc_test] Helix OUTPUT REQBUFS failed: %s\n",
				strerror(errno));
			goto fail;
		}
	}

	if (!v->use_rmem) {
		memset(&buf, 0, sizeof(buf));
		memset(planes, 0, sizeof(planes));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = 0;
		buf.length = 2;
		buf.m.planes = planes;
		if (xioctl(v->fd, VIDIOC_QUERYBUF, &buf) < 0) {
			fprintf(stderr, "[uvc_test] Helix OUTPUT QUERYBUF failed: %s\n",
				strerror(errno));
			goto fail;
		}
		for (int i = 0; i < 2; i++) {
			v->out_len[i] = planes[i].length;
			v->out_va[i] = mmap(NULL, planes[i].length,
					    PROT_READ | PROT_WRITE, MAP_SHARED,
					    v->fd, planes[i].m.mem_offset);
			if (v->out_va[i] == MAP_FAILED) {
				v->out_va[i] = NULL;
				goto fail;
			}
		}
	}

	/* 5) Request CAPTURE_MPLANE MMAP buffer (mapped uncached for SMP safety) */
	memset(&req, 0, sizeof(req));
	req.count = 1;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(v->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
		fprintf(stderr, "[uvc_test] Helix CAPTURE REQBUFS failed: %s\n",
			strerror(errno));
		goto fail;
	}

	memset(&buf, 0, sizeof(buf));
	memset(planes, 0, sizeof(planes));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = 0;
	buf.length = 1;
	buf.m.planes = planes;
	if (xioctl(v->fd, VIDIOC_QUERYBUF, &buf) < 0) {
		fprintf(stderr, "[uvc_test] Helix CAPTURE QUERYBUF failed: %s\n",
			strerror(errno));
		goto fail;
	}
	v->cap_len = planes[0].length;
	v->cap_va = mmap(NULL, v->cap_len, PROT_READ | PROT_WRITE, MAP_SHARED,
			 v->fd, planes[0].m.mem_offset);
	if (v->cap_va == MAP_FAILED) {
		v->cap_va = NULL;
		goto fail;
	}

	/* 6) STREAMON both queues */
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(v->fd, VIDIOC_STREAMON, &type) < 0) {
		fprintf(stderr, "[uvc_test] Helix OUTPUT STREAMON failed: %s\n",
			strerror(errno));
		goto fail;
	}
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(v->fd, VIDIOC_STREAMON, &type) < 0) {
		fprintf(stderr, "[uvc_test] Helix CAPTURE STREAMON failed: %s\n",
			strerror(errno));
		type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		(void)xioctl(v->fd, VIDIOC_STREAMOFF, &type);
		goto fail;
	}

	v->streaming = true;
	return true;

fail:
	venc_stop(v);
	return false;
}

static bool venc_encode_nv12(struct uvc_app *app, bool force_idr,
			     const uint8_t **bs_out, uint32_t *bs_len_out)
{
	struct venc_ctx *v = &app->venc;
	struct v4l2_buffer out_buf, cap_buf;
	struct v4l2_plane out_planes[2], cap_planes[1];
	struct pollfd pfd;

	if (!v->streaming)
		return false;

	if (v->use_rmem)
		rmem_sync_mem_to_dev(&app->rmem, UVC_NV12_SIZE);

	/* Queue OUTPUT_MPLANE (NV12) */
	memset(&out_buf, 0, sizeof(out_buf));
	memset(out_planes, 0, sizeof(out_planes));
	out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	out_buf.memory = v->use_rmem ? V4L2_MEMORY_USERPTR : V4L2_MEMORY_MMAP;
	out_buf.index = 0;
	out_buf.length = 2;
	out_buf.m.planes = out_planes;
	if (force_idr && v->fourcc == V4L2_PIX_FMT_H264)
		out_buf.flags = V4L2_BUF_FLAG_KEYFRAME;

	out_planes[0].bytesused = UVC_Y_SIZE;
	out_planes[0].length = UVC_Y_SIZE;
	out_planes[1].bytesused = UVC_UV_SIZE;
	out_planes[1].length = UVC_UV_SIZE;
	if (v->use_rmem) {
		uint8_t *base = (uint8_t *)app->rmem.va;

		out_planes[0].m.userptr = (unsigned long)(uintptr_t)base;
		out_planes[1].m.userptr = (unsigned long)(uintptr_t)(base + UVC_Y_SIZE);
	}

	if (xioctl(v->fd, VIDIOC_QBUF, &out_buf) < 0) {
		fprintf(stderr, "[uvc_test] Helix OUTPUT QBUF failed: %s\n",
			strerror(errno));
		return false;
	}

	/* Queue CAPTURE_MPLANE (bitstream) */
	memset(&cap_buf, 0, sizeof(cap_buf));
	memset(cap_planes, 0, sizeof(cap_planes));
	cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	cap_buf.memory = V4L2_MEMORY_MMAP;
	cap_buf.index = 0;
	cap_buf.length = 1;
	cap_buf.m.planes = cap_planes;
	cap_planes[0].length = v->cap_len;

	if (xioctl(v->fd, VIDIOC_QBUF, &cap_buf) < 0) {
		fprintf(stderr, "[uvc_test] Helix CAPTURE QBUF failed: %s\n",
			strerror(errno));
		return false;
	}

	/* Wait for Helix encode completion */
	pfd.fd = v->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	int pr = poll(&pfd, 1, 500);
	if (pr <= 0) {
		fprintf(stderr, "[uvc_test] Helix encode poll timeout/err (%d: %s)\n",
			pr, strerror(errno));
		return false;
	}

	memset(&cap_buf, 0, sizeof(cap_buf));
	memset(cap_planes, 0, sizeof(cap_planes));
	cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	cap_buf.memory = V4L2_MEMORY_MMAP;
	cap_buf.length = 1;
	cap_buf.m.planes = cap_planes;
	if (xioctl(v->fd, VIDIOC_DQBUF, &cap_buf) < 0) {
		fprintf(stderr, "[uvc_test] Helix CAPTURE DQBUF failed: %s\n",
			strerror(errno));
		return false;
	}

	memset(&out_buf, 0, sizeof(out_buf));
	memset(out_planes, 0, sizeof(out_planes));
	out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	out_buf.memory = v->use_rmem ? V4L2_MEMORY_USERPTR : V4L2_MEMORY_MMAP;
	out_buf.length = 2;
	out_buf.m.planes = out_planes;
	if (xioctl(v->fd, VIDIOC_DQBUF, &out_buf) < 0) {
		fprintf(stderr, "[uvc_test] Helix OUTPUT DQBUF failed: %s\n",
			strerror(errno));
		return false;
	}

	*bs_out = (const uint8_t *)v->cap_va;
	*bs_len_out = cap_planes[0].bytesused;
	if (*bs_len_out == 0 || *bs_len_out > v->cap_len)
		return false;
	if (v->fourcc == V4L2_PIX_FMT_JPEG) {
		const uint8_t *jp = *bs_out;
		uint32_t jl = *bs_len_out;

		if (jl < 4 || jp[0] != 0xFF || jp[1] != 0xD8 ||
		    jp[jl - 2] != 0xFF || jp[jl - 1] != 0xD9) {
			fprintf(stderr,
				"[uvc_test] WARN: malformed Helix JPEG (len=%u head=%02x%02x tail=%02x%02x)\n",
				jl, jl >= 2 ? jp[0] : 0, jl >= 2 ? jp[1] : 0,
				jl >= 2 ? jp[jl - 2] : 0, jl >= 2 ? jp[jl - 1] : 0);
			return false;
		}
	}
	return true;
}

/* --------------------------------------------------------------------------
 * Frame Composition (Live DSI /dev/fb3 & /dev/fb2 Mirror / Logo / Pattern -> NV12)
 * -------------------------------------------------------------------------- */
#define ANIM_BOX_SIZE		48
#define ANIM_MIN_X		24
#define ANIM_MAX_X		((int)UVC_WIDTH - 24 - ANIM_BOX_SIZE)
#define ANIM_MIN_Y		280
#define ANIM_MAX_Y		(620 - ANIM_BOX_SIZE)
#define SWEEP_Y			628U
#define SWEEP_H			22U
#define SWEEP_W			12U
#define HUD_X			16U
#define HUD_Y			660U
#define HUD_W			(UVC_WIDTH - 32U)
#define HUD_H			36U

static void scale_xrgb_to_uvc(const uint8_t *src, uint32_t src_w,
			      uint32_t src_h, uint32_t src_stride,
			      uint8_t *dst)
{
	if (src_w == UVC_WIDTH && src_h == UVC_HEIGHT) {
		for (uint32_t y = 0; y < UVC_HEIGHT; y++) {
			memcpy(dst + (size_t)y * UVC_STRIDE_RGBA,
			       src + (size_t)y * src_stride,
			       UVC_STRIDE_RGBA);
		}
		return;
	}

	for (uint32_t dy = 0; dy < UVC_HEIGHT; dy++) {
		uint32_t sy = (uint32_t)(((uint64_t)dy * src_h) / UVC_HEIGHT);
		const uint32_t *srow = (const uint32_t *)(src + (size_t)sy * src_stride);
		uint32_t *drow = (uint32_t *)(dst + (size_t)dy * UVC_STRIDE_RGBA);

		for (uint32_t dx = 0; dx < UVC_WIDTH; dx++) {
			uint32_t sx = (uint32_t)(((uint64_t)dx * src_w) / UVC_WIDTH);

			drow[dx] = srow[sx];
		}
	}
}

static void draw_hud_overlay(struct uvc_app *app, const char *tag)
{
	char hud[128];
	const char *codec = (app->negotiated_fcc == V4L2_PIX_FMT_H264) ?
			    "H264" : "MJPEG";
	double disp_fps = (app->measured_fps > 0.5) ? app->measured_fps :
			  (10000000.0 / (double)app->negotiated_interval);

	snprintf(hud, sizeof(hud),
		 "X2000 %s 960X720 %s %4.1fFPS F:%06" PRIu64,
		 tag, codec, disp_fps, app->frame_count);
	fb_darken_rect(app->work_fb, HUD_X, HUD_Y, HUD_W, HUD_H);
	fb_draw_hline(app->work_fb, HUD_X, HUD_X + HUD_W - 1, HUD_Y,
		      120, 220, 255);
	fb_draw_text(app->work_fb, HUD_X + 14U, HUD_Y + 11U, hud, 2U,
		     255, 255, 255);
}

static void render_frame_to_nv12(struct uvc_app *app, uint8_t *dst_y, uint8_t *dst_uv)
{
	if ((app->cfg.source == SRC_AUTO || app->cfg.source == SRC_WB ||
	     app->cfg.source == SRC_FB2) && app->fb.ready) {
		uint32_t fb_stride = 0;
		bool io_err = false;
		const uint8_t *fb_ptr = fb_source_active_ptr(&app->fb, &fb_stride, &io_err);

		if (io_err || !fb_ptr) {
			/* FB device disappeared or re-inited; re-probe cleanly */
			fb_source_close(&app->fb);
			uvc_attach_live_source(app);
			if (app->fb.ready)
				fb_ptr = fb_source_active_ptr(&app->fb, &fb_stride, &io_err);
		}

		if (app->fb.ready && fb_ptr && !io_err) {
			if (!app->cfg.force_hud &&
			    app->fb.xres == UVC_WIDTH &&
			    app->fb.yres == UVC_HEIGHT) {
				/* Zero-copy clean mirror fast path (no HUD / animation) */
				csc_xrgb8888_to_nv12(fb_ptr, fb_stride,
						     dst_y, UVC_WIDTH,
						     dst_uv, UVC_WIDTH,
						     UVC_WIDTH, UVC_HEIGHT);
				return;
			}
			scale_xrgb_to_uvc(fb_ptr, app->fb.xres, app->fb.yres,
					  fb_stride, app->work_fb);
			if (app->cfg.force_hud)
				draw_hud_overlay(app, app->fb.is_wb ? "WB" : "FB2");
			app->anim.prev_valid = false;
			csc_xrgb8888_to_nv12(app->work_fb, UVC_STRIDE_RGBA,
					     dst_y, UVC_WIDTH,
					     dst_uv, UVC_WIDTH,
					     UVC_WIDTH, UVC_HEIGHT);
			return;
		}
	}

	/* Pattern or Logo mode (or fallback pattern) on work_fb */
	if (app->anim.prev_valid) {
		fb_copy_rect(app->work_fb, app->base_fb,
			     (uint32_t)app->anim.prev_box_x,
			     (uint32_t)app->anim.prev_box_y,
			     ANIM_BOX_SIZE, ANIM_BOX_SIZE);
		fb_copy_rect(app->work_fb, app->base_fb,
			     (uint32_t)app->anim.prev_sweep_x, SWEEP_Y,
			     SWEEP_W, SWEEP_H);
		fb_copy_rect(app->work_fb, app->base_fb,
			     HUD_X, HUD_Y, HUD_W, HUD_H);
	}

	if (!app->cfg.is_static) {
		int bx = app->anim.box_x;
		int by = app->anim.box_y;
		int sx = (int)(((app->frame_count * 12ULL) % (UVC_WIDTH - 40U - SWEEP_W)) + 20U);

		/* High-contrast bouncing target box (stays below y=280 so top colorbars stay pure) */
		fb_fill_rect(app->work_fb, (uint32_t)bx, (uint32_t)by,
			     ANIM_BOX_SIZE, ANIM_BOX_SIZE, 20, 220, 255);
		fb_fill_rect(app->work_fb, (uint32_t)(bx + 4), (uint32_t)(by + 4),
			     ANIM_BOX_SIZE - 8, ANIM_BOX_SIZE - 8, 240, 40, 140);
		fb_draw_hline(app->work_fb, (uint32_t)bx,
			      (uint32_t)(bx + ANIM_BOX_SIZE - 1),
			      (uint32_t)(by + ANIM_BOX_SIZE / 2), 255, 255, 255);
		fb_draw_vline(app->work_fb, (uint32_t)(bx + ANIM_BOX_SIZE / 2),
			      (uint32_t)by, (uint32_t)(by + ANIM_BOX_SIZE - 1),
			      255, 255, 255);
		/* White outer frame on bouncing box */
		fb_draw_hline(app->work_fb, (uint32_t)bx,
			      (uint32_t)(bx + ANIM_BOX_SIZE - 1),
			      (uint32_t)by, 255, 255, 255);
		fb_draw_hline(app->work_fb, (uint32_t)bx,
			      (uint32_t)(bx + ANIM_BOX_SIZE - 1),
			      (uint32_t)(by + ANIM_BOX_SIZE - 1), 255, 255, 255);
		fb_draw_vline(app->work_fb, (uint32_t)bx, (uint32_t)by,
			      (uint32_t)(by + ANIM_BOX_SIZE - 1), 255, 255, 255);
		fb_draw_vline(app->work_fb, (uint32_t)(bx + ANIM_BOX_SIZE - 1),
			      (uint32_t)by, (uint32_t)(by + ANIM_BOX_SIZE - 1),
			      255, 255, 255);

		/* Smooth horizontal sweep marker */
		fb_fill_rect(app->work_fb, (uint32_t)sx, SWEEP_Y,
			     SWEEP_W, SWEEP_H, 255, 230, 0);

		app->anim.prev_box_x = bx;
		app->anim.prev_box_y = by;
		app->anim.prev_sweep_x = sx;
		app->anim.prev_valid = true;

		/* Advance box physics */
		bx += app->anim.box_vx;
		by += app->anim.box_vy;
		if (bx <= ANIM_MIN_X) {
			bx = ANIM_MIN_X;
			app->anim.box_vx = abs(app->anim.box_vx);
		} else if (bx >= ANIM_MAX_X) {
			bx = ANIM_MAX_X;
			app->anim.box_vx = -abs(app->anim.box_vx);
		}
		if (by <= ANIM_MIN_Y) {
			by = ANIM_MIN_Y;
			app->anim.box_vy = abs(app->anim.box_vy);
		} else if (by >= ANIM_MAX_Y) {
			by = ANIM_MAX_Y;
			app->anim.box_vy = -abs(app->anim.box_vy);
		}
		app->anim.box_x = bx;
		app->anim.box_y = by;
	}

	if (!app->cfg.no_hud) {
		draw_hud_overlay(app, "UVC");
		app->anim.prev_valid = true;
	}

	csc_xrgb8888_to_nv12(app->work_fb, UVC_STRIDE_RGBA,
			     dst_y, UVC_WIDTH,
			     dst_uv, UVC_WIDTH,
			     UVC_WIDTH, UVC_HEIGHT);
}

/* --------------------------------------------------------------------------
 * UVC Streaming Control Helpers (UVC 1.1 Compliant, Strictly 960x720)
 * -------------------------------------------------------------------------- */
static uint32_t snap_interval_100ns(uint32_t req_iv)
{
	if (req_iv == 0)
		return UVC_INTERVAL_25FPS;
	/* Supported discrete intervals: 333333 (30fps) and 400000 (25fps) */
	return (req_iv <= 366666U) ? UVC_INTERVAL_30FPS : UVC_INTERVAL_25FPS;
}

static void fill_streaming_ctrl(struct uvc_app *app,
				struct uvc_streaming_control *ctrl,
				uint8_t fmt_idx, uint32_t interval_100ns)
{
	if (fmt_idx < 1U || fmt_idx > app->num_formats)
		fmt_idx = 1U;

	memset(ctrl, 0, sizeof(*ctrl));
	ctrl->bmHint = 1; /* dwFrameInterval fixed */
	ctrl->bFormatIndex = fmt_idx;
	ctrl->bFrameIndex = 1; /* Strictly 960x720 ONLY */
	ctrl->dwFrameInterval = snap_interval_100ns(interval_100ns);
	ctrl->dwMaxVideoFrameSize = (fmt_idx == 2U) ?
				    UVC_H264_MAX_FRAME : UVC_MJPEG_MAX_FRAME;
	/* MUST match ConfigFS streaming_maxpacket so Win11 usbvideo.sys picks alt=1 */
	ctrl->dwMaxPayloadTransferSize = app->active_maxpacket;
	ctrl->dwClockFrequency = UVC_CLOCK_HZ;
	ctrl->bmFramingInfo = 3; /* FID + EOF */
	ctrl->bPreferedVersion = 1;
	ctrl->bMinVersion = 1;
	ctrl->bMaxVersion = 1;
}

static uint32_t fmt_idx_to_fourcc(struct uvc_app *app, uint8_t fmt_idx)
{
	if (fmt_idx == 2U && app->has_h264_fmt)
		return V4L2_PIX_FMT_H264;
	return V4L2_PIX_FMT_MJPEG;
}

/* --------------------------------------------------------------------------
 * UVC Video Queue Start / Frame Encode+Queue / Stop
 * -------------------------------------------------------------------------- */
static bool uvc_fill_and_qbuf(struct uvc_app *app, uint32_t buf_idx)
{
	uint8_t *dst_y, *dst_uv;
	const uint8_t *bs = NULL;
	uint32_t bs_len = 0;
	struct v4l2_buffer vbuf;

	if (buf_idx >= app->uvc_nbufs)
		return false;

	if (app->venc.use_rmem) {
		dst_y = (uint8_t *)app->rmem.va;
		dst_uv = dst_y + UVC_Y_SIZE;
	} else {
		dst_y = (uint8_t *)app->venc.out_va[0];
		dst_uv = (uint8_t *)app->venc.out_va[1];
	}

	render_frame_to_nv12(app, dst_y, dst_uv);

	if (!venc_encode_nv12(app, app->force_idr, &bs, &bs_len)) {
		fprintf(stderr, "[uvc_test] Encode failed on frame %" PRIu64 "\n",
			app->frame_count);
		return false;
	}
	app->force_idr = false;

	if (bs_len > app->uvc_bufs[buf_idx].length) {
		fprintf(stderr,
			"[uvc_test] WARN: encoded frame %u B > UVC buf %zu B, clamping\n",
			bs_len, app->uvc_bufs[buf_idx].length);
		bs_len = (uint32_t)app->uvc_bufs[buf_idx].length;
	}

	memcpy(app->uvc_bufs[buf_idx].start, bs, bs_len);

	memset(&vbuf, 0, sizeof(vbuf));
	vbuf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	vbuf.memory = V4L2_MEMORY_MMAP;
	vbuf.index = buf_idx;
	vbuf.bytesused = bs_len;

	if (xioctl(app->uvc_fd, VIDIOC_QBUF, &vbuf) < 0) {
		if (errno != ENODEV && errno != ESHUTDOWN && errno != EINVAL) {
			fprintf(stderr, "[uvc_test] UVC QBUF(%u) failed: %s\n",
				buf_idx, strerror(errno));
		}
		return false;
	}

	app->frame_count++;
	app->session_frames++;
	app->session_bytes += bs_len;
	return true;
}

static void uvc_stream_stop(struct uvc_app *app)
{
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	struct v4l2_requestbuffers req;

	if (app->uvc_fd >= 0) {
		/*
		 * Always issue VIDIOC_STREAMOFF even if not streaming: on
		 * UVC_EVENT_DISCONNECT, uvcg_queue_enable(queue, 0) clears the
		 * sticky UVC_QUEUE_DISCONNECTED flag so subsequent replugs work!
		 */
		(void)xioctl(app->uvc_fd, VIDIOC_STREAMOFF, &type);
	}

	for (uint32_t i = 0; i < app->uvc_nbufs; i++) {
		if (app->uvc_bufs[i].start) {
			munmap(app->uvc_bufs[i].start, app->uvc_bufs[i].length);
			app->uvc_bufs[i].start = NULL;
			app->uvc_bufs[i].length = 0;
		}
	}
	app->uvc_nbufs = 0;

	if (app->uvc_fd >= 0) {
		memset(&req, 0, sizeof(req));
		req.count = 0;
		req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		req.memory = V4L2_MEMORY_MMAP;
		(void)xioctl(app->uvc_fd, VIDIOC_REQBUFS, &req);
	}

	venc_stop(&app->venc);

	/*
	 * Non-intrusive display sharing: immediately close /dev/fb2 or /dev/fb3
	 * whenever UVC is idle so jzfb_get_open_count() returns to 0 and
	 * seeya049/mode or S10ko switch-srdma can reinit display modes freely!
	 */
	fb_source_close(&app->fb);

	if (app->streaming && !app->cfg.quiet) {
		fprintf(stderr,
			"[uvc_test] Stream stopped (sent %" PRIu64 " frames, %" PRIu64 " KiB)\n",
			app->session_frames, app->session_bytes / 1024ULL);
	}
	app->streaming = false;
	app->pending_buf_idx = -1;
	write_active_source_file(app, "idle");
}

static bool uvc_stream_start(struct uvc_app *app)
{
	struct v4l2_format fmt;
	struct v4l2_requestbuffers req;
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	uint32_t fcc = app->negotiated_fcc;
	uint32_t max_sz = (fcc == V4L2_PIX_FMT_H264) ?
			  UVC_H264_MAX_FRAME : UVC_MJPEG_MAX_FRAME;

	if (app->streaming)
		uvc_stream_stop(app);

	/* 0) Attach live DSI framebuffer (/dev/fb3 SRDMA or /dev/fb2) on demand */
	uvc_attach_live_source(app);
	app->last_probe_ns = mono_ns();

	/* 1) Configure UVC V4L2 OUTPUT format */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt.fmt.pix.width = UVC_WIDTH;
	fmt.fmt.pix.height = UVC_HEIGHT;
	fmt.fmt.pix.pixelformat = fcc;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	fmt.fmt.pix.sizeimage = max_sz;
	if (xioctl(app->uvc_fd, VIDIOC_S_FMT, &fmt) < 0) {
		fprintf(stderr, "[uvc_test] UVC S_FMT(0x%08x) failed: %s\n",
			fcc, strerror(errno));
		return false;
	}

	/* 2) Allocate & mmap UVC MMAP buffers */
	memset(&req, 0, sizeof(req));
	req.count = UVC_NUM_BUFS;
	req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(app->uvc_fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
		fprintf(stderr, "[uvc_test] UVC REQBUFS failed (count=%u): %s\n",
			req.count, strerror(errno));
		return false;
	}
	if (req.count > UVC_NUM_BUFS)
		req.count = UVC_NUM_BUFS;

	for (uint32_t i = 0; i < req.count; i++) {
		struct v4l2_buffer buf;

		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (xioctl(app->uvc_fd, VIDIOC_QUERYBUF, &buf) < 0) {
			fprintf(stderr, "[uvc_test] UVC QUERYBUF(%u) failed: %s\n",
				i, strerror(errno));
			uvc_stream_stop(app);
			return false;
		}
		app->uvc_bufs[i].start = mmap(NULL, buf.length,
					      PROT_READ | PROT_WRITE, MAP_SHARED,
					      app->uvc_fd, buf.m.offset);
		if (app->uvc_bufs[i].start == MAP_FAILED) {
			app->uvc_bufs[i].start = NULL;
			uvc_stream_stop(app);
			return false;
		}
		app->uvc_bufs[i].length = buf.length;
		app->uvc_nbufs = i + 1U;
	}

	/* 3) Start Helix VPU encoder */
	if (!venc_start(app, fcc)) {
		uvc_stream_stop(app);
		return false;
	}

	/* 4) Pre-encode & queue >=2 frames BEFORE VIDIOC_STREAMON (<100ms Win11 target) */
	app->session_frames = 0;
	app->session_bytes = 0;
	app->force_idr = true;
	app->last_stat_ns = mono_ns();
	app->last_stat_frames = 0;
	app->last_stat_bytes = 0;
	app->measured_fps = 0.0;

	for (uint32_t i = 0; i < app->uvc_nbufs; i++) {
		if (!uvc_fill_and_qbuf(app, i)) {
			uvc_stream_stop(app);
			return false;
		}
	}

	/* 5) Issue VIDIOC_STREAMON to complete SET_INTERFACE(alt=1) delayed status */
	if (xioctl(app->uvc_fd, VIDIOC_STREAMON, &type) < 0) {
		fprintf(stderr, "[uvc_test] UVC STREAMON failed: %s\n", strerror(errno));
		uvc_stream_stop(app);
		return false;
	}

	app->streaming = true;
	app->pending_buf_idx = -1;

	if (!app->cfg.quiet) {
		fprintf(stderr,
			"[uvc_test] Streaming %ux%u %s @ %.1f fps (maxpkt=%u, rmem=%s)\n",
			UVC_WIDTH, UVC_HEIGHT,
			(fcc == V4L2_PIX_FMT_H264) ? "H.264" : "MJPEG",
			10000000.0 / (double)app->negotiated_interval,
			app->active_maxpacket,
			app->venc.use_rmem ? "yes" : "mmap");
	}
	return true;
}

/* --------------------------------------------------------------------------
 * UVC 1.1 EP0 Class Control & Streaming Request Handlers
 * -------------------------------------------------------------------------- */
static void handle_vc_setup(struct uvc_app *app, uint8_t req, uint8_t cs,
			    uint8_t unit, uint16_t len,
			    struct uvc_request_data *resp)
{
	switch (unit) {
	case 0: /* VideoControl Interface Controls */
		if (cs == UVC_VC_REQUEST_ERROR_CODE_CONTROL) {
			switch (req) {
			case UVC_GET_CUR:
				resp->data[0] = app->last_vc_err;
				resp->length = 1;
				app->last_vc_err = 0x00;
				return;
			case UVC_GET_INFO:
				resp->data[0] = UVC_CONTROL_CAP_GET;
				resp->length = 1;
				return;
			case UVC_GET_LEN:
				resp->data[0] = 1;
				resp->data[1] = 0;
				resp->length = 2;
				return;
			default:
				break;
			}
		} else if (cs == UVC_VC_VIDEO_POWER_MODE_CONTROL) {
			switch (req) {
			case UVC_GET_CUR:
			case UVC_GET_DEF:
				resp->data[0] = 0x00;
				resp->length = 1;
				return;
			case UVC_GET_INFO:
				resp->data[0] = UVC_CONTROL_CAP_GET;
				resp->length = 1;
				return;
			case UVC_GET_LEN:
				resp->data[0] = 1;
				resp->data[1] = 0;
				resp->length = 2;
				return;
			default:
				break;
			}
		}
		app->last_vc_err = 0x06; /* Invalid Control */
		resp->length = -EL2HLT;
		return;

	case 1: /* Camera Terminal (f_uvc.c advertises CT_AE_MODE_CONTROL) */
		if (cs == UVC_CT_AE_MODE_CONTROL) {
			switch (req) {
			case UVC_SET_CUR:
				resp->length = (len > 0 && len <= 1) ? len : 1;
				return;
			case UVC_GET_CUR:
				resp->data[0] = app->ae_mode;
				resp->length = 1;
				return;
			case UVC_GET_MIN:
			case UVC_GET_MAX:
			case UVC_GET_RES:
			case UVC_GET_DEF:
				resp->data[0] = 0x02; /* Auto Mode */
				resp->length = 1;
				return;
			case UVC_GET_INFO:
				resp->data[0] = UVC_CONTROL_CAP_GET | UVC_CONTROL_CAP_SET;
				resp->length = 1;
				return;
			case UVC_GET_LEN:
				resp->data[0] = 1;
				resp->data[1] = 0;
				resp->length = 2;
				return;
			default:
				app->last_vc_err = 0x07; /* Invalid Request */
				resp->length = -EL2HLT;
				return;
			}
		}
		app->last_vc_err = 0x06;
		resp->length = -EL2HLT;
		return;

	case 2: /* Processing Unit (f_uvc.c advertises PU_BRIGHTNESS_CONTROL) */
		if (cs == UVC_PU_BRIGHTNESS_CONTROL) {
			int16_t val = 0;

			switch (req) {
			case UVC_SET_CUR:
				resp->length = (len > 0 && len <= 2) ? len : 2;
				return;
			case UVC_GET_CUR:
				val = app->brightness;
				break;
			case UVC_GET_MIN:
				val = -64;
				break;
			case UVC_GET_MAX:
				val = 64;
				break;
			case UVC_GET_RES:
				val = 1;
				break;
			case UVC_GET_DEF:
				val = 0;
				break;
			case UVC_GET_INFO:
				resp->data[0] = UVC_CONTROL_CAP_GET | UVC_CONTROL_CAP_SET;
				resp->length = 1;
				return;
			case UVC_GET_LEN:
				resp->data[0] = 2;
				resp->data[1] = 0;
				resp->length = 2;
				return;
			default:
				app->last_vc_err = 0x07;
				resp->length = -EL2HLT;
				return;
			}
			resp->data[0] = (uint8_t)(val & 0xFF);
			resp->data[1] = (uint8_t)(((uint16_t)val >> 8) & 0xFF);
			resp->length = 2;
			return;
		}
		app->last_vc_err = 0x06;
		resp->length = -EL2HLT;
		return;

	default:
		app->last_vc_err = 0x05; /* Invalid Unit */
		resp->length = -EL2HLT;
		return;
	}
}

static void handle_vs_setup(struct uvc_app *app, uint8_t req, uint8_t cs,
			    uint16_t len, struct uvc_request_data *resp)
{
	struct uvc_streaming_control ctrl;
	uint32_t ctrl_len = (uint32_t)sizeof(ctrl); /* 34 bytes */

	if (cs == UVC_VS_PROBE_CONTROL || cs == UVC_VS_COMMIT_CONTROL) {
		switch (req) {
		case UVC_SET_CUR:
			/* Accept both UVC 1.0 (26 B) and UVC 1.1 (34 B) */
			resp->length = (len > 0 && len <= ctrl_len) ?
				       (int32_t)len : (int32_t)ctrl_len;
			return;

		case UVC_GET_CUR:
			if (cs == UVC_VS_PROBE_CONTROL)
				memcpy(&ctrl, &app->probe_ctrl, ctrl_len);
			else
				memcpy(&ctrl, &app->commit_ctrl, ctrl_len);
			resp->length = (len > 0 && len <= ctrl_len) ?
				       (int32_t)len : (int32_t)ctrl_len;
			memcpy(resp->data, &ctrl, (size_t)resp->length);
			return;

		case UVC_GET_MIN:
			fill_streaming_ctrl(app, &ctrl, app->probe_ctrl.bFormatIndex,
					    UVC_INTERVAL_30FPS);
			resp->length = (len > 0 && len <= ctrl_len) ?
				       (int32_t)len : (int32_t)ctrl_len;
			memcpy(resp->data, &ctrl, (size_t)resp->length);
			return;

		case UVC_GET_MAX:
			fill_streaming_ctrl(app, &ctrl, app->probe_ctrl.bFormatIndex,
					    UVC_INTERVAL_25FPS);
			resp->length = (len > 0 && len <= ctrl_len) ?
				       (int32_t)len : (int32_t)ctrl_len;
			memcpy(resp->data, &ctrl, (size_t)resp->length);
			return;

		case UVC_GET_DEF: {
			uint32_t def_iv = (app->cfg.fps == 25U) ?
					  UVC_INTERVAL_25FPS : UVC_INTERVAL_30FPS;
			fill_streaming_ctrl(app, &ctrl, app->probe_ctrl.bFormatIndex,
					    def_iv);
			resp->length = (len > 0 && len <= ctrl_len) ?
				       (int32_t)len : (int32_t)ctrl_len;
			memcpy(resp->data, &ctrl, (size_t)resp->length);
			return;
		}

		case UVC_GET_RES:
			memset(&ctrl, 0, ctrl_len);
			resp->length = (len > 0 && len <= ctrl_len) ?
				       (int32_t)len : (int32_t)ctrl_len;
			memcpy(resp->data, &ctrl, (size_t)resp->length);
			return;

		case UVC_GET_LEN:
			/* Little-endian 2-byte length = {34, 0} */
			resp->data[0] = (uint8_t)(ctrl_len & 0xFF);
			resp->data[1] = (uint8_t)((ctrl_len >> 8) & 0xFF);
			resp->length = 2;
			return;

		case UVC_GET_INFO:
			resp->data[0] = UVC_CONTROL_CAP_GET | UVC_CONTROL_CAP_SET;
			resp->length = 1;
			return;

		default:
			resp->length = -EL2HLT;
			return;
		}
	}

	if (cs == UVC_VS_GENERATE_KEY_FRAME_CONTROL) {
		if (req == UVC_SET_CUR) {
			resp->length = 1;
			return;
		}
		if (req == UVC_GET_INFO) {
			resp->data[0] = UVC_CONTROL_CAP_SET;
			resp->length = 1;
			return;
		}
		if (req == UVC_GET_LEN) {
			resp->data[0] = 1;
			resp->data[1] = 0;
			resp->length = 2;
			return;
		}
	}

	if (cs == UVC_VS_STREAM_ERROR_CODE_CONTROL) {
		if (req == UVC_GET_CUR) {
			resp->data[0] = 0x00;
			resp->length = 1;
			return;
		}
		if (req == UVC_GET_INFO) {
			resp->data[0] = UVC_CONTROL_CAP_GET;
			resp->length = 1;
			return;
		}
		if (req == UVC_GET_LEN) {
			resp->data[0] = 1;
			resp->data[1] = 0;
			resp->length = 2;
			return;
		}
	}

	resp->length = -EL2HLT;
}

static void handle_uvc_setup(struct uvc_app *app,
			     const struct usb_ctrlrequest *ctrl)
{
	struct uvc_request_data resp;
	uint8_t type = ctrl->bRequestType & USB_TYPE_MASK;
	uint8_t recip = ctrl->bRequestType & USB_RECIP_MASK;
	uint8_t intf = (uint8_t)(ctrl->wIndex & 0xFF);
	uint8_t unit = (uint8_t)((ctrl->wIndex >> 8) & 0xFF);
	uint8_t cs = (uint8_t)((ctrl->wValue >> 8) & 0xFF);

	memset(&resp, 0, sizeof(resp));
	resp.length = -EL2HLT;

	app->pending_intf = intf;
	app->pending_unit = unit;
	app->pending_cs = cs;
	app->pending_req = ctrl->bRequest;

	if (type == USB_TYPE_CLASS && recip == USB_RECIP_INTERFACE) {
		if (intf == app->ctrl_intf) {
			handle_vc_setup(app, ctrl->bRequest, cs, unit,
					ctrl->wLength, &resp);
		} else if (intf == app->stream_intf) {
			handle_vs_setup(app, ctrl->bRequest, cs,
					ctrl->wLength, &resp);
		}
	}

	if (xioctl(app->uvc_fd, UVCIOC_SEND_RESPONSE, &resp) < 0) {
		if (errno != ESHUTDOWN && errno != ENODEV) {
			fprintf(stderr,
				"[uvc_test] UVCIOC_SEND_RESPONSE(len=%d) failed: %s\n",
				resp.length, strerror(errno));
		}
	}
}

static void handle_uvc_data(struct uvc_app *app,
			    const struct uvc_request_data *data)
{
	if (app->pending_intf == app->ctrl_intf) {
		if (app->pending_unit == 1 &&
		    app->pending_cs == UVC_CT_AE_MODE_CONTROL &&
		    data->length >= 1) {
			uint8_t m = data->data[0];

			if (m == 0x01 || m == 0x02)
				app->ae_mode = m;
			app->last_vc_err = 0x00;
		} else if (app->pending_unit == 2 &&
			   app->pending_cs == UVC_PU_BRIGHTNESS_CONTROL &&
			   data->length >= 2) {
			int16_t v = (int16_t)((uint16_t)data->data[0] |
					      ((uint16_t)data->data[1] << 8));
			if (v < -64)
				v = -64;
			else if (v > 64)
				v = 64;
			app->brightness = v;
			app->last_vc_err = 0x00;
		}
		return;
	}

	if (app->pending_intf == app->stream_intf) {
		if (app->pending_cs == UVC_VS_GENERATE_KEY_FRAME_CONTROL) {
			app->force_idr = true;
			return;
		}

		if ((app->pending_cs == UVC_VS_PROBE_CONTROL ||
		     app->pending_cs == UVC_VS_COMMIT_CONTROL) &&
		    data->length >= 8) {
			struct uvc_streaming_control incoming;
			struct uvc_streaming_control out;
			size_t copy_len = (size_t)data->length;

			memset(&incoming, 0, sizeof(incoming));
			if (copy_len > sizeof(incoming))
				copy_len = sizeof(incoming);
			memcpy(&incoming, data->data, copy_len);

			fill_streaming_ctrl(app, &out, incoming.bFormatIndex,
					    incoming.dwFrameInterval);

			if (app->pending_cs == UVC_VS_PROBE_CONTROL) {
				app->probe_ctrl = out;
			} else {
				app->probe_ctrl = out;
				app->commit_ctrl = out;
				app->negotiated_fcc = fmt_idx_to_fourcc(app, out.bFormatIndex);
				app->negotiated_interval = out.dwFrameInterval;
				app->force_idr = true;
			}
		}
	}
}

static bool handle_uvc_event(struct uvc_app *app)
{
	struct v4l2_event v4l2_ev;
	struct uvc_event *uvc_ev = (struct uvc_event *)&v4l2_ev.u.data;

	memset(&v4l2_ev, 0, sizeof(v4l2_ev));
	if (xioctl(app->uvc_fd, VIDIOC_DQEVENT, &v4l2_ev) < 0) {
		if (errno != EAGAIN && errno != ENOENT) {
			fprintf(stderr, "[uvc_test] VIDIOC_DQEVENT failed: %s\n",
				strerror(errno));
		}
		return true;
	}

	switch (v4l2_ev.type) {
	case UVC_EVENT_CONNECT:
		if (!app->cfg.quiet)
			fprintf(stderr, "[uvc_test] USB connected (speed=%d)\n",
				(int)uvc_ev->speed);
		return true;

	case UVC_EVENT_DISCONNECT:
		if (!app->cfg.quiet)
			fprintf(stderr, "[uvc_test] USB disconnected; resetting stream queue\n");
		/* Clear UVC_QUEUE_DISCONNECTED while keeping uvc_fd OPEN */
		uvc_stream_stop(app);
		return true;

	case UVC_EVENT_SETUP:
		handle_uvc_setup(app, &uvc_ev->req);
		return true;

	case UVC_EVENT_DATA:
		handle_uvc_data(app, &uvc_ev->data);
		return true;

	case UVC_EVENT_STREAMON:
		if (!uvc_stream_start(app))
			fprintf(stderr, "[uvc_test] ERROR: uvc_stream_start failed\n");
		return true;

	case UVC_EVENT_STREAMOFF:
		uvc_stream_stop(app);
		return true;

	case UVC_EVENT_SHUTDOWN:
		if (!app->cfg.quiet)
			fprintf(stderr, "[uvc_test] UVC_EVENT_SHUTDOWN received; exiting cleanly\n");
		uvc_stream_stop(app);
		return false;

	default:
		return true;
	}
}

/* --------------------------------------------------------------------------
 * Read-Only Diagnostics (-S / --status) — Never Opens g_uvc!
 * -------------------------------------------------------------------------- */
static int run_status(struct app_config *cfg)
{
	char uvc_dev[PATH_MAX] = "";
	char venc_dev[PATH_MAX] = "";
	char gadget_dir[PATH_MAX] = "";
	char wb_dev[PATH_MAX] = "";
	char src_cfg[128] = "";
	char src_act[128] = "";
	uint32_t maxpkt = 1024;
	bool has_h264 = false;
	bool srdma_on = srdma_is_enabled();

	if (cfg->uvc_dev[0])
		snprintf(uvc_dev, sizeof(uvc_dev), "%s", cfg->uvc_dev);
	else
		discover_uvc_dev_sysfs(uvc_dev, sizeof(uvc_dev));

	if (cfg->venc_dev[0])
		snprintf(venc_dev, sizeof(venc_dev), "%s", cfg->venc_dev);
	else
		discover_venc_dev(venc_dev, sizeof(venc_dev));

	if (cfg->wb_dev[0])
		snprintf(wb_dev, sizeof(wb_dev), "%s", cfg->wb_dev);
	else
		discover_srdma_fb_dev(wb_dev, sizeof(wb_dev));

	probe_configfs_uvc(&maxpkt, &has_h264, gadget_dir, sizeof(gadget_dir));
	(void)read_text_file(UVC_SOURCE_FILE, src_cfg, sizeof(src_cfg));
	(void)read_text_file(UVC_ACTIVE_SOURCE_FILE, src_act, sizeof(src_act));

	printf("uvc_test status (960x720 only):\n");
	printf("  UVC gadget node : %s\n", uvc_dev[0] ? uvc_dev : "(not bound)");
	printf("  ConfigFS uvc.0  : %s\n", gadget_dir[0] ? gadget_dir : "(none)");
	printf("  streaming_maxpkt: %u bytes\n", maxpkt);
	printf("  Formats         : bFormatIndex=1 MJPEG (960x720@25/30)%s\n",
	       has_h264 ? ", bFormatIndex=2 H.264 FRAMEBASED (960x720@25/30)" : "");
	printf("  Helix VPU node  : %s (%s)\n", venc_dev,
	       access(venc_dev, R_OK | W_OK) == 0 ? "ready" : "missing");
	printf("  rmem_manager    : %s (%s)\n", DEFAULT_RMEM_DEV,
	       access(DEFAULT_RMEM_DEV, R_OK | W_OK) == 0 ? "ready" : "missing");
	printf("  SRDMA writeback : %s (srdma_enable=%d, node=%s)\n",
	       (srdma_on && wb_dev[0]) ? "ACTIVE" : "inactive",
	       srdma_on ? 1 : 0, wb_dev[0] ? wb_dev : "absent");
	printf("  OLED fb2 node   : %s (%s)\n", cfg->fb_dev,
	       access(cfg->fb_dev, R_OK) == 0 ? "ready" : "missing");
	printf("  Source file     : %s (%s)\n", UVC_SOURCE_FILE,
	       src_cfg[0] ? src_cfg : "default=auto");
	printf("  Active source   : %s\n", src_act[0] ? src_act : "(not running)");
	return 0;
}

/* --------------------------------------------------------------------------
 * CLI Argument & Live Source Spec Parsing
 * -------------------------------------------------------------------------- */
static void print_usage(const char *prog)
{
	printf("Usage: %s [OPTIONS]\n"
	       "\n"
	       "X2000H Mini-Lite standalone 960p (960x720) UVC gadget daemon & test tool.\n"
	       "\n"
	       "Source & Pattern Options:\n"
	       "  --source <spec>               Frame source (default: auto):\n"
	       "                                auto (SRDMA /dev/fb3 if active, else /dev/fb2),\n"
	       "                                wb (/dev/fb3 DPU writeback), fb2 (/dev/fb2),\n"
	       "                                logo, pattern[:colorbar|stripe|checker|border|cross|solid[:RRGGBB]]\n"
	       "  -p, --pattern <name>          Pattern: colorbar, stripe, checker,\n"
	       "                                border, cross, solid[:RRGGBB], logo\n"
	       "  --logo-file <path>            Explicit JPEG path for --source logo\n"
	       "  --hud                         Overlay 5x7 telemetry HUD even on live fb2/wb mirror\n"
	       "  --no-hud                      Disable bottom 5x7 telemetry HUD overlay\n"
	       "  --static                      Disable bouncing target & sweep animation\n"
	       "\n"
	       "Device & Encoder Options (Strictly 960x720):\n"
	       "  --uvc-dev <path>              UVC gadget V4L2 node (default: auto g_uvc)\n"
	       "  --venc-dev <path>             Helix VPU node (default: auto /dev/video1)\n"
	       "  --fb-dev <path>               Framebuffer path for fb2 mirror (default: /dev/fb2)\n"
	       "  --wb-dev <path>               SRDMA writeback fb path (default: auto /dev/fb3)\n"
	       "  --fps <25|30>                 Preferred default FPS (default: 30; honors host)\n"
	       "  --bitrate <bps>               H.264 target bitrate 100000..4000000 (default: 3000000)\n"
	       "  --quality <0..2>              Helix JPEG quality 0=low 1=med 2=high (default: 2)\n"
	       "  --gop <1..120>                H.264 GOP size in frames (default: 25)\n"
	       "  --maxpacket <bytes>           Override ConfigFS streaming_maxpacket\n"
	       "\n"
	       "Runtime Options:\n"
	       "  -t, --time <sec>              Run duration in seconds (default: 0 = forever)\n"
	       "  -q, --quiet                   Quiet mode (suppress periodic FPS telemetry)\n"
	       "  -S, --status                  Print UVC/Helix/ConfigFS/SRDMA status and exit\n"
	       "  -h, --help                    Show this help message\n"
	       "\n"
	       "Live Hot-Switch:\n"
	       "  Write a source spec into /tmp/run/uvc_source and send SIGHUP to switch\n"
	       "  sources seamlessly without dropping the active USB UVC stream.\n",
	       prog);
}

static bool parse_solid_color(const char *s, uint8_t *r, uint8_t *g, uint8_t *b)
{
	unsigned int val = 0;

	if (!s || !*s) {
		*r = *g = *b = 255;
		return true;
	}
	if (strlen(s) != 6 || sscanf(s, "%6x", &val) != 1)
		return false;
	*r = (uint8_t)((val >> 16) & 0xFF);
	*g = (uint8_t)((val >> 8) & 0xFF);
	*b = (uint8_t)(val & 0xFF);
	return true;
}

static bool parse_pattern_name(const char *name, enum source_mode *src_out,
			       enum pattern_type *pat_out,
			       uint8_t *r, uint8_t *g, uint8_t *b)
{
	if (!name || !*name)
		return false;
	if (strcasecmp(name, "colorbar") == 0 || strcasecmp(name, "bars") == 0) {
		*src_out = SRC_PATTERN;
		*pat_out = PAT_COLORBAR;
		return true;
	}
	if (strcasecmp(name, "stripe") == 0) {
		*src_out = SRC_PATTERN;
		*pat_out = PAT_STRIPE;
		return true;
	}
	if (strcasecmp(name, "checker") == 0) {
		*src_out = SRC_PATTERN;
		*pat_out = PAT_CHECKER;
		return true;
	}
	if (strcasecmp(name, "border") == 0) {
		*src_out = SRC_PATTERN;
		*pat_out = PAT_BORDER;
		return true;
	}
	if (strcasecmp(name, "cross") == 0) {
		*src_out = SRC_PATTERN;
		*pat_out = PAT_CROSS;
		return true;
	}
	if (strcasecmp(name, "logo") == 0) {
		*src_out = SRC_LOGO;
		return true;
	}
	if (strncasecmp(name, "solid", 5) == 0 &&
	    (name[5] == '\0' || name[5] == ':')) {
		const char *hex = (name[5] == ':') ? name + 6 : "";

		if (!parse_solid_color(hex, r, g, b))
			return false;
		*src_out = SRC_PATTERN;
		*pat_out = PAT_SOLID;
		return true;
	}
	return false;
}

static bool parse_source_spec(const char *spec, enum source_mode *src_out,
			      enum pattern_type *pat_out,
			      uint8_t *r, uint8_t *g, uint8_t *b)
{
	char buf[128];
	size_t len;

	if (!spec)
		return false;
	while (*spec && isspace((unsigned char)*spec))
		spec++;
	snprintf(buf, sizeof(buf), "%s", spec);
	len = strlen(buf);
	while (len > 0 && isspace((unsigned char)buf[len - 1]))
		buf[--len] = '\0';
	if (len == 0)
		return false;

	if (strcasecmp(buf, "auto") == 0) {
		*src_out = SRC_AUTO;
		return true;
	}
	if (strcasecmp(buf, "wb") == 0 || strcasecmp(buf, "srdma") == 0 ||
	    strcasecmp(buf, "fb3") == 0) {
		*src_out = SRC_WB;
		return true;
	}
	if (strcasecmp(buf, "fb2") == 0 || strcasecmp(buf, "fb") == 0) {
		*src_out = SRC_FB2;
		return true;
	}
	if (strcasecmp(buf, "logo") == 0) {
		*src_out = SRC_LOGO;
		return true;
	}
	if (strcasecmp(buf, "pattern") == 0) {
		*src_out = SRC_PATTERN;
		*pat_out = PAT_COLORBAR;
		return true;
	}
	if (strncasecmp(buf, "pattern:", 8) == 0) {
		return parse_pattern_name(buf + 8, src_out, pat_out, r, g, b);
	}
	/* Also allow bare pattern names (colorbar, stripe, checker, etc.) */
	return parse_pattern_name(buf, src_out, pat_out, r, g, b);
}

static void prepare_canvas_for_source(struct uvc_app *app)
{
	if (app->cfg.source == SRC_LOGO) {
		app->logo_loaded = load_logo_into_fb(app);
		if (!app->logo_loaded) {
			fprintf(stderr,
				"[uvc_test] WARN: boot logo not found, falling back to colorbar\n");
			app->cfg.pattern = PAT_COLORBAR;
			render_base_pattern(app);
		}
	} else {
		/* Always keep pattern rendered in base_fb (used directly or as fallback) */
		render_base_pattern(app);
	}
	memcpy(app->work_fb, app->base_fb, UVC_FB_BYTES);
	app->anim.prev_valid = false;
}

static void apply_source_reload(struct uvc_app *app)
{
	char spec[128] = "";
	enum source_mode new_src = SRC_AUTO;
	enum pattern_type new_pat = PAT_COLORBAR;
	uint8_t nr = app->cfg.solid_r;
	uint8_t ng = app->cfg.solid_g;
	uint8_t nb = app->cfg.solid_b;

	if (!read_text_file(UVC_SOURCE_FILE, spec, sizeof(spec))) {
		snprintf(spec, sizeof(spec), "auto");
	}
	if (!parse_source_spec(spec, &new_src, &new_pat, &nr, &ng, &nb)) {
		fprintf(stderr,
			"[uvc_test] WARN: ignoring invalid %s spec '%s'\n",
			UVC_SOURCE_FILE, spec);
		return;
	}

	app->cfg.source = new_src;
	app->cfg.pattern = new_pat;
	app->cfg.solid_r = nr;
	app->cfg.solid_g = ng;
	app->cfg.solid_b = nb;

	prepare_canvas_for_source(app);

	if (app->streaming) {
		uvc_attach_live_source(app);
		app->last_probe_ns = mono_ns();
		if (app->negotiated_fcc == V4L2_PIX_FMT_H264)
			app->force_idr = true;
	} else {
		fb_source_close(&app->fb);
	}

	if (!app->cfg.quiet) {
		fprintf(stderr, "[uvc_test] Reloaded source -> '%s' (streaming=%s)\n",
			spec, app->streaming ? "yes" : "no");
	}
}

static bool parse_args(int argc, char **argv, struct app_config *cfg)
{
	enum {
		OPT_SOURCE = 256,
		OPT_LOGO_FILE,
		OPT_HUD,
		OPT_NO_HUD,
		OPT_STATIC,
		OPT_UVC_DEV,
		OPT_VENC_DEV,
		OPT_FB_DEV,
		OPT_WB_DEV,
		OPT_FPS,
		OPT_BITRATE,
		OPT_QUALITY,
		OPT_GOP,
		OPT_MAXPACKET,
	};

	static const struct option long_opts[] = {
		{"source",    required_argument, NULL, OPT_SOURCE},
		{"pattern",   required_argument, NULL, 'p'},
		{"logo-file", required_argument, NULL, OPT_LOGO_FILE},
		{"hud",       no_argument,       NULL, OPT_HUD},
		{"no-hud",    no_argument,       NULL, OPT_NO_HUD},
		{"static",    no_argument,       NULL, OPT_STATIC},
		{"uvc-dev",   required_argument, NULL, OPT_UVC_DEV},
		{"venc-dev",  required_argument, NULL, OPT_VENC_DEV},
		{"fb-dev",    required_argument, NULL, OPT_FB_DEV},
		{"wb-dev",    required_argument, NULL, OPT_WB_DEV},
		{"fps",       required_argument, NULL, OPT_FPS},
		{"bitrate",   required_argument, NULL, OPT_BITRATE},
		{"quality",   required_argument, NULL, OPT_QUALITY},
		{"gop",       required_argument, NULL, OPT_GOP},
		{"maxpacket", required_argument, NULL, OPT_MAXPACKET},
		{"time",      required_argument, NULL, 't'},
		{"quiet",     no_argument,       NULL, 'q'},
		{"status",    no_argument,       NULL, 'S'},
		{"help",      no_argument,       NULL, 'h'},
		{NULL, 0, NULL, 0}
	};

	memset(cfg, 0, sizeof(*cfg));
	cfg->source = SRC_AUTO;
	cfg->pattern = PAT_COLORBAR;
	cfg->solid_r = cfg->solid_g = cfg->solid_b = 255;
	snprintf(cfg->fb_dev, sizeof(cfg->fb_dev), "%s", DEFAULT_FB_DEV);
	cfg->fps = 30;
	cfg->bitrate = 3000000;
	cfg->quality = 2;
	cfg->gop = 25;

	int opt;
	while ((opt = getopt_long(argc, argv, "p:t:qSh", long_opts, NULL)) != -1) {
		switch (opt) {
		case OPT_SOURCE:
			if (!parse_source_spec(optarg, &cfg->source, &cfg->pattern,
					       &cfg->solid_r, &cfg->solid_g,
					       &cfg->solid_b)) {
				fprintf(stderr,
					"Invalid --source '%s' (use auto|wb|fb2|logo|pattern[:name])\n",
					optarg);
				return false;
			}
			cfg->source_set_explicit = true;
			break;

		case 'p':
			if (!parse_pattern_name(optarg, &cfg->source, &cfg->pattern,
						&cfg->solid_r, &cfg->solid_g,
						&cfg->solid_b)) {
				fprintf(stderr, "Invalid pattern '%s'\n", optarg);
				return false;
			}
			cfg->source_set_explicit = true;
			break;

		case OPT_LOGO_FILE:
			snprintf(cfg->logo_file, sizeof(cfg->logo_file), "%s", optarg);
			break;

		case OPT_HUD:
			cfg->force_hud = true;
			cfg->no_hud = false;
			cfg->hud_set_explicit = true;
			break;

		case OPT_NO_HUD:
			cfg->no_hud = true;
			cfg->force_hud = false;
			cfg->hud_set_explicit = true;
			break;

		case OPT_STATIC:
			cfg->is_static = true;
			cfg->static_set_explicit = true;
			break;

		case OPT_UVC_DEV:
			snprintf(cfg->uvc_dev, sizeof(cfg->uvc_dev), "%s", optarg);
			break;

		case OPT_VENC_DEV:
			snprintf(cfg->venc_dev, sizeof(cfg->venc_dev), "%s", optarg);
			break;

		case OPT_FB_DEV:
			snprintf(cfg->fb_dev, sizeof(cfg->fb_dev), "%s", optarg);
			break;

		case OPT_WB_DEV:
			snprintf(cfg->wb_dev, sizeof(cfg->wb_dev), "%s", optarg);
			break;

		case OPT_FPS: {
			unsigned long v = strtoul(optarg, NULL, 10);

			if (v != 25 && v != 30) {
				fprintf(stderr, "Invalid --fps '%s' (supported: 25 or 30)\n",
					optarg);
				return false;
			}
			cfg->fps = (uint32_t)v;
			break;
		}

		case OPT_BITRATE: {
			unsigned long v = strtoul(optarg, NULL, 10);

			if (v < 100000UL)
				v = 100000UL;
			if (v > 4000000UL)
				v = 4000000UL;
			cfg->bitrate = (uint32_t)v;
			break;
		}

		case OPT_QUALITY: {
			unsigned long v = strtoul(optarg, NULL, 10);

			if (v > 2UL)
				v = 2UL;
			cfg->quality = (uint32_t)v;
			break;
		}

		case OPT_GOP: {
			unsigned long v = strtoul(optarg, NULL, 10);

			if (v < 1UL)
				v = 1UL;
			if (v > 120UL)
				v = 120UL;
			cfg->gop = (uint32_t)v;
			break;
		}

		case OPT_MAXPACKET: {
			unsigned long v = strtoul(optarg, NULL, 10);

			if (v < 64UL || v > 3072UL) {
				fprintf(stderr, "Invalid --maxpacket '%s' (64..3072)\n",
					optarg);
				return false;
			}
			cfg->maxpacket_override = (uint32_t)v;
			break;
		}

		case 't':
			cfg->duration_sec = (uint32_t)strtoul(optarg, NULL, 10);
			break;

		case 'q':
			cfg->quiet = true;
			break;

		case 'S':
			cfg->status_only = true;
			break;

		case 'h':
			print_usage(argv[0]);
			exit(0);

		default:
			return false;
		}
	}

	return true;
}

/* --------------------------------------------------------------------------
 * Main Event & Paced Frame Loop
 * -------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
	struct uvc_app app;
	struct v4l2_capability cap;
	struct uvc_interface_id intf_id;
	int ret = 0;

	memset(&app, 0, sizeof(app));
	app.uvc_fd = -1;
	app.venc.fd = -1;
	app.rmem.fd = -1;
	app.fb.fd = -1;
	app.pending_buf_idx = -1;
	app.ae_mode = 0x02; /* Auto exposure */
	app.brightness = 0;

	if (!parse_args(argc, argv, &app.cfg)) {
		print_usage(argv[0]);
		return 1;
	}

	if (app.cfg.status_only)
		return run_status(&app.cfg);

	{
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sa.sa_handler = on_signal;
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);
		sa.sa_handler = on_sighup;
		sigaction(SIGHUP, &sa, NULL);
		signal(SIGPIPE, SIG_IGN);
	}

	/*
	 * CRITICAL ORDERING: Perform ALL heavy initialization BEFORE open(uvc_dev)!
	 * f_uvc sets bind_deactivated=true, so open(uvc_dev) immediately pulls USB
	 * D+ HIGH and starts host enumeration; we must subscribe to UVC events
	 * within <1 ms of open().
	 */
	probe_configfs_uvc(&app.active_maxpacket, &app.has_h264_fmt, NULL, 0);
	if (app.cfg.maxpacket_override)
		app.active_maxpacket = app.cfg.maxpacket_override;
	app.num_formats = app.has_h264_fmt ? 2U : 1U;

	if (!app.cfg.venc_dev[0]) {
		if (!discover_venc_dev(app.cfg.venc_dev, sizeof(app.cfg.venc_dev))) {
			fprintf(stderr, "[uvc_test] ERROR: Helix VPU encoder not found\n");
			return 1;
		}
	}

	if (!app.cfg.uvc_dev[0]) {
		/* Wait up to 5 seconds for g_uvc node if launched concurrently with S85USB */
		for (int tries = 0; tries < 50 && !g_stop; tries++) {
			if (discover_uvc_dev_sysfs(app.cfg.uvc_dev, sizeof(app.cfg.uvc_dev)))
				break;
			usleep(100000);
		}
		if (!app.cfg.uvc_dev[0]) {
			fprintf(stderr, "[uvc_test] ERROR: no g_uvc V4L2 node found\n");
			return 1;
		}
	}

	/* Allocate SMP-coherent NV12 buffer in /dev/rmem_manager (fallback to MMAP) */
	if (!rmem_init(&app.rmem, UVC_NV12_SIZE) && !app.cfg.quiet) {
		fprintf(stderr,
			"[uvc_test] NOTE: /dev/rmem_manager unavailable, using Helix MMAP OUTPUT\n");
	}

	/* Initialize 960x720 canvases; honor /tmp/run/uvc_source if no CLI source given */
	app.base_fb = malloc(UVC_FB_BYTES);
	app.work_fb = malloc(UVC_FB_BYTES);
	if (!app.base_fb || !app.work_fb) {
		fprintf(stderr, "[uvc_test] Out of memory allocating 960x720 canvases\n");
		ret = 1;
		goto cleanup;
	}

	if (!app.cfg.source_set_explicit) {
		char spec[128] = "";

		if (read_text_file(UVC_SOURCE_FILE, spec, sizeof(spec))) {
			enum source_mode file_src = app.cfg.source;
			enum pattern_type file_pat = app.cfg.pattern;
			uint8_t fr = app.cfg.solid_r;
			uint8_t fg = app.cfg.solid_g;
			uint8_t fb = app.cfg.solid_b;

			if (parse_source_spec(spec, &file_src, &file_pat, &fr, &fg, &fb)) {
				app.cfg.source = file_src;
				app.cfg.pattern = file_pat;
				app.cfg.solid_r = fr;
				app.cfg.solid_g = fg;
				app.cfg.solid_b = fb;
			}
		}
	}

	/*
	 * Keep /dev/fb* CLOSED while idle (opened lazily in uvc_stream_start()
	 * and closed in uvc_stream_stop()) so seeya049/mode & S10ko switch-srdma
	 * see jzfb_get_open_count() == 0 whenever no PC host is actively viewing UVC!
	 */
	prepare_canvas_for_source(&app);
	write_active_source_file(&app, "idle");
	app.anim.box_x = 80;
	app.anim.box_y = 340;
	app.anim.box_vx = 7;
	app.anim.box_vy = 5;
	app.anim.prev_valid = false;

	/* Initialize default negotiated streaming controls (960x720 MJPEG) */
	uint32_t def_iv = (app.cfg.fps == 25U) ? UVC_INTERVAL_25FPS : UVC_INTERVAL_30FPS;
	fill_streaming_ctrl(&app, &app.probe_ctrl, 1, def_iv);
	app.commit_ctrl = app.probe_ctrl;
	app.negotiated_fcc = V4L2_PIX_FMT_MJPEG;
	app.negotiated_interval = def_iv;

	/* Open UVC gadget device (pulls USB D+ HIGH!) and immediately subscribe events */
	app.uvc_fd = open(app.cfg.uvc_dev, O_RDWR | O_NONBLOCK);
	if (app.uvc_fd < 0) {
		fprintf(stderr, "[uvc_test] ERROR: open(%s) failed: %s\n",
			app.cfg.uvc_dev, strerror(errno));
		ret = 1;
		goto cleanup;
	}

	memset(&cap, 0, sizeof(cap));
	if (xioctl(app.uvc_fd, VIDIOC_QUERYCAP, &cap) < 0 ||
	    strcmp((const char *)cap.driver, "g_uvc") != 0) {
		fprintf(stderr, "[uvc_test] ERROR: %s is not g_uvc (driver='%s')\n",
			app.cfg.uvc_dev, (const char *)cap.driver);
		ret = 1;
		goto cleanup;
	}

	memset(&intf_id, 0, sizeof(intf_id));
	if (xioctl(app.uvc_fd, UVCIOC_GET_INTF_CONTROL_STREAMING, &intf_id) == 0) {
		app.ctrl_intf = intf_id.control_intf_id;
		app.stream_intf = intf_id.streaming_intf_id;
	} else {
		app.ctrl_intf = 0;
		app.stream_intf = 1;
	}

	for (uint32_t ev = UVC_EVENT_FIRST; ev <= UVC_EVENT_LAST; ev++) {
		struct v4l2_event_subscription sub;

		memset(&sub, 0, sizeof(sub));
		sub.type = ev;
		if (xioctl(app.uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) {
			fprintf(stderr,
				"[uvc_test] ERROR: VIDIOC_SUBSCRIBE_EVENT(0x%x) failed: %s\n",
				ev, strerror(errno));
			ret = 1;
			goto cleanup;
		}
	}

	if (!app.cfg.quiet) {
		fprintf(stderr,
			"[uvc_test] Ready on %s (ctrl_intf=%u stream_intf=%u maxpkt=%u h264=%s venc=%s)\n",
			app.cfg.uvc_dev, app.ctrl_intf, app.stream_intf,
			app.active_maxpacket, app.has_h264_fmt ? "yes" : "no",
			app.cfg.venc_dev);
	}

	app.start_ns = mono_ns();
	uint64_t next_frame_ns = app.start_ns;

	while (!g_stop) {
		if (g_reload_source) {
			g_reload_source = 0;
			apply_source_reload(&app);
		}

		uint64_t now = mono_ns();

		if (app.cfg.duration_sec > 0 &&
		    now - app.start_ns >= (uint64_t)app.cfg.duration_sec * 1000000000ULL) {
			break;
		}

		/* Re-check SRDMA / live framebuffer availability once per second while streaming */
		if (app.streaming &&
		    (app.cfg.source == SRC_AUTO || app.cfg.source == SRC_WB ||
		     (app.cfg.source == SRC_FB2 && !app.fb.ready)) &&
		    now - app.last_probe_ns >= 1000000000ULL) {
			uvc_attach_live_source(&app);
			app.last_probe_ns = now;
		}

		/* Periodic FPS telemetry while streaming */
		if (app.streaming && now - app.last_stat_ns >= 2000000000ULL) {
			double dt = (double)(now - app.last_stat_ns) / 1e9;
			uint64_t df = app.session_frames - app.last_stat_frames;
			uint64_t db = app.session_bytes - app.last_stat_bytes;

			app.measured_fps = (dt > 0.0) ? ((double)df / dt) : 0.0;
			if (!app.cfg.quiet) {
				fprintf(stderr,
					"[uvc_test] %s 960x720: %.1f fps, %.0f KB/s (frames=%" PRIu64 ")\n",
					(app.negotiated_fcc == V4L2_PIX_FMT_H264) ? "H.264" : "MJPEG",
					app.measured_fps,
					(dt > 0.0) ? ((double)db / 1024.0 / dt) : 0.0,
					app.session_frames);
			}
			app.last_stat_ns = now;
			app.last_stat_frames = app.session_frames;
			app.last_stat_bytes = app.session_bytes;
		}

		/* If holding a dequeued UVC buffer and deadline reached, encode & requeue */
		if (app.streaming && app.pending_buf_idx >= 0 && now >= next_frame_ns) {
			uint64_t iv_ns = (uint64_t)app.negotiated_interval * 100ULL;

			if (uvc_fill_and_qbuf(&app, (uint32_t)app.pending_buf_idx)) {
				app.pending_buf_idx = -1;
				next_frame_ns += iv_ns;
				if (now > next_frame_ns + iv_ns * 2ULL)
					next_frame_ns = now + iv_ns;
			} else {
				/* Host likely disconnected; wait for POLLPRI event */
				app.pending_buf_idx = -1;
			}
			continue;
		}

		/* Poll uvc_fd for EP0 events (POLLPRI) and completed UVC buffers (POLLOUT) */
		struct pollfd pfd;
		int timeout_ms = 200;

		pfd.fd = app.uvc_fd;
		pfd.revents = 0;
		if (app.streaming && app.pending_buf_idx >= 0) {
			/* Pacing sleep while staying immediately responsive to EP0 events */
			uint64_t rem_ns = (next_frame_ns > now) ? (next_frame_ns - now) : 0;

			timeout_ms = (int)((rem_ns + 999999ULL) / 1000000ULL);
			if (timeout_ms < 1)
				timeout_ms = 1;
			if (timeout_ms > 100)
				timeout_ms = 100;
			pfd.events = POLLPRI;
		} else {
			pfd.events = POLLPRI | (app.streaming ? POLLOUT : 0);
		}

		int pr = poll(&pfd, 1, timeout_ms);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "[uvc_test] poll(uvc_fd) error: %s\n",
				strerror(errno));
			ret = 1;
			break;
		}
		if (pr == 0)
			continue;

		/* Always service control/state events before video buffers */
		if (pfd.revents & POLLPRI) {
			bool was_streaming = app.streaming;

			if (!handle_uvc_event(&app))
				break;
			if (!was_streaming && app.streaming)
				next_frame_ns = mono_ns() +
						(uint64_t)app.negotiated_interval * 100ULL;
			continue;
		}

		if (app.streaming && (pfd.revents & POLLOUT)) {
			struct v4l2_buffer vbuf;

			memset(&vbuf, 0, sizeof(vbuf));
			vbuf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
			vbuf.memory = V4L2_MEMORY_MMAP;
			if (xioctl(app.uvc_fd, VIDIOC_DQBUF, &vbuf) == 0) {
				app.pending_buf_idx = (int)vbuf.index;
			} else if (errno != EAGAIN && errno != ENODEV &&
				   errno != ESHUTDOWN && errno != EINVAL) {
				fprintf(stderr, "[uvc_test] UVC DQBUF failed: %s\n",
					strerror(errno));
			}
		}
	}

cleanup:
	uvc_stream_stop(&app);
	if (app.uvc_fd >= 0) {
		close(app.uvc_fd);
		app.uvc_fd = -1;
	}
	fb_source_close(&app.fb);
	rmem_destroy(&app.rmem);
	free(app.work_fb);
	free(app.base_fb);
	return ret;
}
