#ifndef VIO_TEST_DSI_RENDER_H
#define VIO_TEST_DSI_RENDER_H

#include <stdbool.h>
#include <stdint.h>
#include <linux/fb.h>

#include "dvp_param.h"

/*
 * Direct /dev/fb2 double-buffered DSI renderer for X2000H Mini-Lite (960x720 ARGB8888):
 *   - Uses MIPS 128-bit MSA SIMD (-mmsa) with automatic UV==0x80 grayscale fast path
 *     and full-color BT.601 NV12/NV21 -> BGRA8888 vector path (~2-4 ms/frame).
 *   - Split into dsi_render_backbuf() + dsi_flip_backbuf() so the caller can return
 *     the VIC0 DMA buffer via CMD_qbuf BEFORE FBIOPAN_DISPLAY sleeps on DPU VSYNC.
 *   - Skips redundant post-pan CMD_sync_cache (jzfb runs fast_iob() before DPU scanout
 *     and uvc_test runs CMD_sync_cache right before reading /dev/fb2).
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

	/* L1D-resident intermediate 1:1 row buffer for general aspect/non-2:3 widths */
	uint32_t row_tmp[2048];

	/* Precomputed BT.601 YUV->RGB integer LUTs (scalar fallback & limited range) */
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
 * Step 1: Convert & scale active camera image into the inactive /dev/fb2 back-buffer.
 * Returns 0 on success and stores the rendered buffer index in *next_buf_out.
 * Caller should immediately requeue the capture DMA buffer after this returns,
 * BEFORE calling dsi_flip_backbuf().
 */
int dsi_render_backbuf(struct dsi_ctx *ctx,
		       const uint8_t *y_ptr, uint32_t y_stride,
		       const uint8_t *uv_ptr, uint32_t uv_stride,
		       uint32_t src_w, uint32_t src_h,
		       enum dvp_pix_layout layout, int lane,
		       const struct dvp_param_row *pr, double fps,
		       uint32_t *next_buf_out);

/*
 * Step 2: Atomically flip the rendered back-buffer via FBIOPAN_DISPLAY (waits for VSYNC).
 */
int dsi_flip_backbuf(struct dsi_ctx *ctx, uint32_t next_buf);

/* Convenience wrapper: render + flip. */
int dsi_present_frame(struct dsi_ctx *ctx,
		      const uint8_t *y_ptr, uint32_t y_stride,
		      const uint8_t *uv_ptr, uint32_t uv_stride,
		      uint32_t src_w, uint32_t src_h,
		      enum dvp_pix_layout layout, int lane,
		      const struct dvp_param_row *pr, double fps);

#endif /* VIO_TEST_DSI_RENDER_H */
