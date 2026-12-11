#ifndef VIO_TEST_DSI_RENDER_H
#define VIO_TEST_DSI_RENDER_H

#include <stdbool.h>
#include <stdint.h>
#include <linux/fb.h>

#include "dvp_param.h"

/*
 * Direct /dev/fb2 double-buffered DSI renderer for X2000H Mini-Lite (960x720 ARGB8888):
 *   - Draws stripped 640x512 active IR image onto /dev/fb2 back-buffer and atomically
 *     flips via FBIOPAN_DISPLAY + CMD_sync_cache (SMP dual-core coherent).
 *   - Automatically mirrored to PC by running uvc_test (--source auto) whether
 *     SRDMA_DISPLAY is OFF (uvc_test mirrors /dev/fb2) or ON (DPU composites /dev/fb2
 *     into /dev/fb3 SRDMA writeback).
 */

enum dsi_fit_mode {
	DSI_FIT_STRETCH = 0, /* 640x512 -> 960x720 full-screen fill */
	DSI_FIT_ASPECT,      /* 640x512 -> 900x720 centered with 30px black pillars */
};

struct dsi_ctx {
	int      fd;
	char     dev_path[64];
	struct fb_fix_screeninfo fix;
	struct fb_var_screeninfo var;
	uint8_t *map;
	size_t   map_len;
	size_t   frame_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t bpp;
	uint32_t num_bufs;
	uint32_t cur_buf;
	bool     double_buffered;
	bool     std_bgra32; /* true if ARGB8888 (B=0,G=8,R=16,A=24) */
	bool     full_range;
	enum dsi_fit_mode fit;
	bool     osd_enable;

	/* Active destination rect inside [0..width) x [0..height) */
	uint32_t dst_x0;
	uint32_t dst_y0;
	uint32_t dst_w;
	uint32_t dst_h;

	/* Cached source dimensions for scaling LUTs */
	uint32_t lut_src_w;
	uint32_t lut_src_h;
	uint16_t src_x_lut[2048];
	uint16_t src_y_lut[2048];

	/* Precomputed BT.601 YUV->RGB integer LUTs */
	int16_t  y_lut[256];
	int16_t  rv_lut[256];
	int16_t  gu_lut[256];
	int16_t  gv_lut[256];
	int16_t  bu_lut[256];
	uint8_t  clamp_lut[1024]; /* indexed by (val + 384) */

	uint64_t frames_presented;
};

int dsi_open(struct dsi_ctx *ctx, const char *fb_dev, enum dsi_fit_mode fit,
	     bool full_range, bool osd_enable);

void dsi_close(struct dsi_ctx *ctx, bool blank_on_exit);

/*
 * Render active 640x512 camera frame (already stripped of parameter rows)
 * into the inactive /dev/fb2 buffer, flip with FBIOPAN_DISPLAY, and sync SMP cache.
 *   y_ptr   : pointer to row 0 of active image (packed buffer for UYVY/YUYV, Y plane for NV12/NV21/GREY8)
 *   uv_ptr  : pointer to row 0 of active UV plane for NV12/NV21 (NULL for packed/GREY8)
 *   lane    : for packed 16bpp, 1 = UYVY (Y at odd byte), 0 = YUYV (Y at even byte)
 */
int dsi_present_frame(struct dsi_ctx *ctx,
		      const uint8_t *y_ptr, uint32_t y_stride,
		      const uint8_t *uv_ptr, uint32_t uv_stride,
		      uint32_t src_w, uint32_t src_h,
		      enum dvp_pix_layout layout, int lane,
		      const struct dvp_param_row *pr, double fps);

#endif /* VIO_TEST_DSI_RENDER_H */
