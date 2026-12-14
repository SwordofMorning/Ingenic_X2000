#define _GNU_SOURCE
#include "dsi_render.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__mips_msa)
#include <msa.h>
#endif

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

static void init_yuv_luts(struct dsi_ctx *ctx, bool full_range)
{
	ctx->full_range = full_range;

	for (int i = 0; i < 1024; i++) {
		int v = i - 384;
		if (v < 0)
			v = 0;
		else if (v > 255)
			v = 255;
		ctx->clamp_lut[i] = (uint8_t)v;
	}

	if (full_range) {
		/* Full-Range BT.601 (0..255 Y, 128-centered U/V) */
		for (int i = 0; i < 256; i++) {
			int d = i - 128;
			ctx->y_lut[i]  = (int16_t)i;
			ctx->rv_lut[i] = (int16_t)((359 * d + 128) >> 8);
			ctx->gu_lut[i] = (int16_t)((88 * d + 128) >> 8);
			ctx->gv_lut[i] = (int16_t)((183 * d + 128) >> 8);
			ctx->bu_lut[i] = (int16_t)((454 * d + 128) >> 8);
		}
	} else {
		/* Limited-Range BT.601 (16..235 Y, 16..240 U/V) */
		for (int i = 0; i < 256; i++) {
			int c = i - 16;
			int d = i - 128;
			ctx->y_lut[i]  = (int16_t)((298 * c + 128) >> 8);
			ctx->rv_lut[i] = (int16_t)((409 * d + 128) >> 8);
			ctx->gu_lut[i] = (int16_t)((100 * d + 128) >> 8);
			ctx->gv_lut[i] = (int16_t)((208 * d + 128) >> 8);
			ctx->bu_lut[i] = (int16_t)((516 * d + 128) >> 8);
		}
	}
}

static void update_scale_luts(struct dsi_ctx *ctx, uint32_t src_w, uint32_t src_h)
{
	if (ctx->lut_src_w == src_w && ctx->lut_src_h == src_h)
		return;

	uint32_t dw = ctx->width;
	uint32_t dh = ctx->height;
	uint32_t x0 = 0;
	uint32_t y0 = 0;

	if (ctx->fit == DSI_FIT_ASPECT && src_w > 0 && src_h > 0) {
		uint64_t lhs = (uint64_t)src_w * ctx->height;
		uint64_t rhs = (uint64_t)ctx->width * src_h;
		if (lhs < rhs) {
			dw = (uint32_t)((lhs + (src_h / 2U)) / src_h);
			if (dw > ctx->width)
				dw = ctx->width;
			dw &= ~1U;
			x0 = (ctx->width - dw) / 2U;
		} else if (lhs > rhs) {
			dh = (uint32_t)(((uint64_t)src_h * ctx->width + (src_w / 2U)) / src_w);
			if (dh > ctx->height)
				dh = ctx->height;
			dh &= ~1U;
			y0 = (ctx->height - dh) / 2U;
		}
	}

	if (dw > 2048U)
		dw = 2048U;
	if (dh > 2048U)
		dh = 2048U;

	ctx->dst_x0 = x0;
	ctx->dst_y0 = y0;
	ctx->dst_w = dw;
	ctx->dst_h = dh;

	for (uint32_t x = 0; x < dw; x++)
		ctx->src_x_lut[x] = (uint16_t)((x * src_w) / dw);
	for (uint32_t y = 0; y < dh; y++)
		ctx->src_y_lut[y] = (uint16_t)((y * src_h) / dh);

	ctx->lut_src_w = src_w;
	ctx->lut_src_h = src_h;
}

static inline uint32_t pack_px32(const struct dsi_ctx *ctx,
				 uint8_t r, uint8_t g, uint8_t b)
{
	if (ctx->std_bgra32)
		return 0xFF000000U | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;

	uint32_t px = ((uint32_t)r << ctx->var.red.offset) |
		      ((uint32_t)g << ctx->var.green.offset) |
		      ((uint32_t)b << ctx->var.blue.offset);
	if (ctx->var.transp.length > 0)
		px |= (((1U << ctx->var.transp.length) - 1U) << ctx->var.transp.offset);
	else
		px |= 0xFF000000U;
	return px;
}

static inline uint32_t yuv_to_px32(const struct dsi_ctx *ctx,
				   uint8_t yv, uint8_t uv, uint8_t vv)
{
	int y = ctx->y_lut[yv];
	uint8_t r = ctx->clamp_lut[y + ctx->rv_lut[vv] + 384];
	uint8_t g = ctx->clamp_lut[y - ctx->gu_lut[uv] - ctx->gv_lut[vv] + 384];
	uint8_t b = ctx->clamp_lut[y + ctx->bu_lut[uv] + 384];

	return pack_px32(ctx, r, g, b);
}

/* --------------------------------------------------------------------------
 * MIPS 128-bit MSA SIMD Row Kernels (BGRA8888: [B, G, R, 0xFF] in LE memory)
 * -------------------------------------------------------------------------- */
#if defined(__mips_msa)

static inline bool msa_uv_row_is_all_80(const uint8_t *uv_row, uint32_t len)
{
	const v16u8 k80 = (v16u8)__msa_fill_b((int8_t)-128);
	v16u8 acc = (v16u8)__msa_ldi_b(0);
	uint32_t x = 0;

	for (; x + 16U <= len; x += 16U) {
		v16u8 v = (v16u8)__msa_ld_b((void *)(uintptr_t)(uv_row + x), 0);
		acc = __msa_or_v(acc, __msa_xor_v(v, k80));
	}
	if (!__msa_test_bz_v(acc))
		return false;
	for (; x < len; x++) {
		if (uv_row[x] != 0x80U)
			return false;
	}
	return true;
}

/* Expand 16 grayscale Y bytes -> 16 BGRA8888 pixels (64 bytes) */
static inline void msa_store_gray16_bgra(v16i8 vy, v16i8 vff, uint8_t *dst)
{
	v16i8 yy_lo = __msa_ilvr_b(vy, vy);
	v16i8 yf_lo = __msa_ilvr_b(vff, vy);
	v16i8 p0    = (v16i8)__msa_ilvr_h((v8i16)yf_lo, (v8i16)yy_lo);
	v16i8 p1    = (v16i8)__msa_ilvl_h((v8i16)yf_lo, (v8i16)yy_lo);

	v16i8 yy_hi = __msa_ilvl_b(vy, vy);
	v16i8 yf_hi = __msa_ilvl_b(vff, vy);
	v16i8 p2    = (v16i8)__msa_ilvr_h((v8i16)yf_hi, (v8i16)yy_hi);
	v16i8 p3    = (v16i8)__msa_ilvl_h((v8i16)yf_hi, (v8i16)yy_hi);

	__msa_st_b(p0, dst +  0, 0);
	__msa_st_b(p1, dst + 16, 0);
	__msa_st_b(p2, dst + 32, 0);
	__msa_st_b(p3, dst + 48, 0);
}

/* Expand low 8 grayscale Y bytes -> 8 BGRA8888 pixels (32 bytes) */
static inline void msa_store_gray8_bgra(v16i8 vy, v16i8 vff, uint8_t *dst)
{
	v16i8 yy_lo = __msa_ilvr_b(vy, vy);
	v16i8 yf_lo = __msa_ilvr_b(vff, vy);
	v16i8 p0    = (v16i8)__msa_ilvr_h((v8i16)yf_lo, (v8i16)yy_lo);
	v16i8 p1    = (v16i8)__msa_ilvl_h((v8i16)yf_lo, (v8i16)yy_lo);

	__msa_st_b(p0, dst +  0, 0);
	__msa_st_b(p1, dst + 16, 0);
}

/* Exact 2:3 horizontal stretch (e.g. 640 -> 960): 16 Y -> 24 BGRA8888 pixels (96 B) */
static void msa_row_gray_2to3_bgra(const uint8_t *y_row, uint32_t src_w,
				   uint32_t *dst)
{
	const v16i8 vff  = __msa_ldi_b(-1);
	const v16i8 idx0 = (v16i8){ 0, 0, 1, 2, 2, 3, 4, 4, 5, 6, 6, 7, 8, 8, 9, 10 };
	const v16i8 idx1 = (v16i8){ 10, 11, 12, 12, 13, 14, 14, 15, 0, 0, 0, 0, 0, 0, 0, 0 };

	uint8_t *out = (uint8_t *)dst;
	uint32_t sx = 0;

	for (; sx + 16U <= src_w; sx += 16U) {
		v16i8 vy = __msa_ld_b((void *)(uintptr_t)(y_row + sx), 0);
		v16i8 y0 = __msa_vshf_b(idx0, vy, vy);
		v16i8 y1 = __msa_vshf_b(idx1, vy, vy);

		msa_store_gray16_bgra(y0, vff, out);
		msa_store_gray8_bgra(y1, vff, out + 64);
		out += 96;
	}

	uint32_t *tail = (uint32_t *)out;
	for (; sx + 1U < src_w; sx += 2U) {
		uint32_t y0 = y_row[sx];
		uint32_t y1 = y_row[sx + 1U];
		uint32_t p0 = 0xFF000000U | (y0 << 16) | (y0 << 8) | y0;
		uint32_t p1 = 0xFF000000U | (y1 << 16) | (y1 << 8) | y1;
		*tail++ = p0;
		*tail++ = p0;
		*tail++ = p1;
	}
}

/* 1:1 grayscale row conversion: 16 Y -> 16 BGRA8888 pixels (64 B) */
static void msa_row_gray_1to1_bgra(const uint8_t *y_row, uint32_t src_w,
				   uint32_t *dst)
{
	const v16i8 vff = __msa_ldi_b(-1);
	uint8_t *out = (uint8_t *)dst;
	uint32_t sx = 0;

	for (; sx + 16U <= src_w; sx += 16U) {
		v16i8 vy = __msa_ld_b((void *)(uintptr_t)(y_row + sx), 0);
		msa_store_gray16_bgra(vy, vff, out);
		out += 64;
	}
	uint32_t *tail = (uint32_t *)out;
	for (; sx < src_w; sx++) {
		uint32_t yv = y_row[sx];
		*tail++ = 0xFF000000U | (yv << 16) | (yv << 8) | yv;
	}
}

/*
 * Full-Range BT.601 YUV -> BGRA8888 for 8 pixels (all signed 16-bit products <= 29056 < 32767):
 *   R = clamp(Y + ((179 * dv + 64) >> 7))
 *   G = clamp(Y - (( 44 * du + 91 * dv + 64) >> 7))
 *   B = clamp(Y + ((227 * du + 64) >> 7))
 */
static inline void msa_yuv8_full_to_bgra(v8i16 y, v8i16 du, v8i16 dv,
					 v8i16 k_rv, v8i16 k_gu, v8i16 k_gv,
					 v8i16 k_bu, v8i16 k_64,
					 v8i16 vzero, v8i16 v255, v16i8 vff,
					 uint8_t *dst)
{
	v8i16 rv  = __msa_srai_h(__msa_addv_h(__msa_mulv_h(dv, k_rv), k_64), 7);
	v8i16 guv = __msa_srai_h(__msa_addv_h(__msa_addv_h(__msa_mulv_h(du, k_gu),
							   __msa_mulv_h(dv, k_gv)),
					      k_64), 7);
	v8i16 bu  = __msa_srai_h(__msa_addv_h(__msa_mulv_h(du, k_bu), k_64), 7);

	v8i16 r16 = __msa_min_s_h(__msa_max_s_h(__msa_addv_h(y, rv), vzero), v255);
	v8i16 g16 = __msa_min_s_h(__msa_max_s_h(__msa_subv_h(y, guv), vzero), v255);
	v8i16 b16 = __msa_min_s_h(__msa_max_s_h(__msa_addv_h(y, bu), vzero), v255);

	/* Pack low 8 bytes from each 16-bit lane (little-endian even bytes) */
	v16i8 r8 = __msa_pckev_b((v16i8)r16, (v16i8)r16);
	v16i8 g8 = __msa_pckev_b((v16i8)g16, (v16i8)g16);
	v16i8 b8 = __msa_pckev_b((v16i8)b16, (v16i8)b16);

	v16i8 bg = __msa_ilvr_b(g8, b8);
	v16i8 ra = __msa_ilvr_b(vff, r8);
	v16i8 p0 = (v16i8)__msa_ilvr_h((v8i16)ra, (v8i16)bg);
	v16i8 p1 = (v16i8)__msa_ilvl_h((v8i16)ra, (v8i16)bg);

	__msa_st_b(p0, dst +  0, 0);
	__msa_st_b(p1, dst + 16, 0);
}

/* Full-color NV12/NV21 2:3 stretch (e.g. 640 -> 960): 16 Y + 16 UV -> 24 BGRA8888 (96 B) */
static void msa_row_nv12_full_2to3_bgra(const uint8_t *y_row,
					const uint8_t *uv_row,
					uint32_t src_w, bool swap_uv,
					uint32_t *dst)
{
	const v16i8 vzero_b = __msa_ldi_b(0);
	const v16i8 vff     = __msa_ldi_b(-1);
	const v8i16 vzero   = __msa_ldi_h(0);
	const v8i16 v255    = __msa_fill_h(255);
	const v8i16 k_128   = __msa_fill_h(128);
	const v8i16 k_64    = __msa_fill_h(64);
	const v8i16 k_rv    = __msa_fill_h(179);
	const v8i16 k_gu    = __msa_fill_h(44);
	const v8i16 k_gv    = __msa_fill_h(91);
	const v8i16 k_bu    = __msa_fill_h(227);

	/* 2:3 pixel map: 16 src pixels -> 24 dst pixels (three 8-pixel groups) */
	const v16i8 y_idx0  = (v16i8){ 0, 0, 1, 2, 2, 3, 4, 4,   0, 0, 0, 0, 0, 0, 0, 0 };
	const v16i8 y_idx1  = (v16i8){ 5, 6, 6, 7, 8, 8, 9, 10,  0, 0, 0, 0, 0, 0, 0, 0 };
	const v16i8 y_idx2  = (v16i8){ 10, 11, 12, 12, 13, 14, 14, 15, 0, 0, 0, 0, 0, 0, 0, 0 };
	/* Chroma pair index (sx >> 1): each pair covers 3 consecutive output pixels */
	const v16i8 c_idx0  = (v16i8){ 0, 0, 0, 1, 1, 1, 2, 2,   0, 0, 0, 0, 0, 0, 0, 0 };
	const v16i8 c_idx1  = (v16i8){ 2, 3, 3, 3, 4, 4, 4, 5,   0, 0, 0, 0, 0, 0, 0, 0 };
	const v16i8 c_idx2  = (v16i8){ 5, 5, 6, 6, 6, 7, 7, 7,   0, 0, 0, 0, 0, 0, 0, 0 };

	uint8_t *out = (uint8_t *)dst;
	uint32_t sx = 0;

	for (; sx + 16U <= src_w; sx += 16U) {
		v16i8 vy  = __msa_ld_b((void *)(uintptr_t)(y_row + sx), 0);
		v16i8 vuv = __msa_ld_b((void *)(uintptr_t)(uv_row + sx), 0);
		v16i8 vu8 = swap_uv ? __msa_pckod_b(vuv, vuv) : __msa_pckev_b(vuv, vuv);
		v16i8 vv8 = swap_uv ? __msa_pckev_b(vuv, vuv) : __msa_pckod_b(vuv, vuv);

		/* Group 0: dst pixels 0..7 */
		v8i16 y0  = (v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(y_idx0, vy, vy));
		v8i16 du0 = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(c_idx0, vu8, vu8)), k_128);
		v8i16 dv0 = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(c_idx0, vv8, vv8)), k_128);
		msa_yuv8_full_to_bgra(y0, du0, dv0, k_rv, k_gu, k_gv, k_bu, k_64, vzero, v255, vff, out + 0);

		/* Group 1: dst pixels 8..15 */
		v8i16 y1  = (v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(y_idx1, vy, vy));
		v8i16 du1 = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(c_idx1, vu8, vu8)), k_128);
		v8i16 dv1 = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(c_idx1, vv8, vv8)), k_128);
		msa_yuv8_full_to_bgra(y1, du1, dv1, k_rv, k_gu, k_gv, k_bu, k_64, vzero, v255, vff, out + 32);

		/* Group 2: dst pixels 16..23 */
		v8i16 y2  = (v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(y_idx2, vy, vy));
		v8i16 du2 = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(c_idx2, vu8, vu8)), k_128);
		v8i16 dv2 = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, __msa_vshf_b(c_idx2, vv8, vv8)), k_128);
		msa_yuv8_full_to_bgra(y2, du2, dv2, k_rv, k_gu, k_gv, k_bu, k_64, vzero, v255, vff, out + 64);

		out += 96;
	}
}

/* Full-color NV12/NV21 1:1 conversion (for aspect/general widths via row_tmp) */
static void msa_row_nv12_full_1to1_bgra(const uint8_t *y_row,
					const uint8_t *uv_row,
					uint32_t src_w, bool swap_uv,
					uint32_t *dst)
{
	const v16i8 vzero_b = __msa_ldi_b(0);
	const v16i8 vff     = __msa_ldi_b(-1);
	const v8i16 vzero   = __msa_ldi_h(0);
	const v8i16 v255    = __msa_fill_h(255);
	const v8i16 k_128   = __msa_fill_h(128);
	const v8i16 k_64    = __msa_fill_h(64);
	const v8i16 k_rv    = __msa_fill_h(179);
	const v8i16 k_gu    = __msa_fill_h(44);
	const v8i16 k_gv    = __msa_fill_h(91);
	const v8i16 k_bu    = __msa_fill_h(227);

	uint8_t *out = (uint8_t *)dst;
	uint32_t sx = 0;

	for (; sx + 16U <= src_w; sx += 16U) {
		v16i8 vy  = __msa_ld_b((void *)(uintptr_t)(y_row + sx), 0);
		v16i8 vuv = __msa_ld_b((void *)(uintptr_t)(uv_row + sx), 0);
		v16i8 vu8 = swap_uv ? __msa_pckod_b(vuv, vuv) : __msa_pckev_b(vuv, vuv);
		v16i8 vv8 = swap_uv ? __msa_pckev_b(vuv, vuv) : __msa_pckod_b(vuv, vuv);
		/* Duplicate each chroma sample twice for adjacent pairs [0,0,1,1,...,7,7] */
		v16i8 vu16 = __msa_ilvr_b(vu8, vu8);
		v16i8 vv16 = __msa_ilvr_b(vv8, vv8);

		v8i16 y_lo  = (v8i16)__msa_ilvr_b(vzero_b, vy);
		v8i16 du_lo = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, vu16), k_128);
		v8i16 dv_lo = __msa_subv_h((v8i16)__msa_ilvr_b(vzero_b, vv16), k_128);
		msa_yuv8_full_to_bgra(y_lo, du_lo, dv_lo, k_rv, k_gu, k_gv, k_bu, k_64, vzero, v255, vff, out + 0);

		v8i16 y_hi  = (v8i16)__msa_ilvl_b(vzero_b, vy);
		v8i16 du_hi = __msa_subv_h((v8i16)__msa_ilvl_b(vzero_b, vu16), k_128);
		v8i16 dv_hi = __msa_subv_h((v8i16)__msa_ilvl_b(vzero_b, vv16), k_128);
		msa_yuv8_full_to_bgra(y_hi, du_hi, dv_hi, k_rv, k_gu, k_gv, k_bu, k_64, vzero, v255, vff, out + 32);

		out += 64;
	}
}

#endif /* __mips_msa */

/* --------------------------------------------------------------------------
 * Minimal 5x7 uppercase/digit/symbol font & optional --osd telemetry bar
 * -------------------------------------------------------------------------- */
static void glyph_5x7(char ch, uint8_t rows[7])
{
	static const uint8_t space[7] = { 0, 0, 0, 0, 0, 0, 0 };
	static const uint8_t digits[10][7] = {
		{ 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, /* 0 */
		{ 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* 1 */
		{ 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F }, /* 2 */
		{ 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E }, /* 3 */
		{ 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, /* 4 */
		{ 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E }, /* 5 */
		{ 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, /* 6 */
		{ 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 }, /* 7 */
		{ 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, /* 8 */
		{ 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C }, /* 9 */
	};
	static const uint8_t letters[26][7] = {
		{ 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* A */
		{ 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E }, /* B */
		{ 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E }, /* C */
		{ 0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C }, /* D */
		{ 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, /* E */
		{ 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 }, /* F */
		{ 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, /* G */
		{ 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* H */
		{ 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* I */
		{ 0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C }, /* J */
		{ 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 }, /* K */
		{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, /* L */
		{ 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 }, /* M */
		{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, /* N */
		{ 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* O */
		{ 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 }, /* P */
		{ 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D }, /* Q */
		{ 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 }, /* R */
		{ 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, /* S */
		{ 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 }, /* T */
		{ 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* U */
		{ 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 }, /* V */
		{ 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 }, /* W */
		{ 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 }, /* X */
		{ 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 }, /* Y */
		{ 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F }, /* Z */
	};

	if (ch >= 'a' && ch <= 'z')
		ch = (char)(ch - 'a' + 'A');
	if (ch >= '0' && ch <= '9') {
		memcpy(rows, digits[ch - '0'], 7);
		return;
	}
	if (ch >= 'A' && ch <= 'Z') {
		memcpy(rows, letters[ch - 'A'], 7);
		return;
	}
	switch (ch) {
	case ':': { static const uint8_t g[7] = { 0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00 }; memcpy(rows, g, 7); return; }
	case '.': { static const uint8_t g[7] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C }; memcpy(rows, g, 7); return; }
	case ',': { static const uint8_t g[7] = { 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08 }; memcpy(rows, g, 7); return; }
	case '-': { static const uint8_t g[7] = { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 }; memcpy(rows, g, 7); return; }
	case '=': { static const uint8_t g[7] = { 0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00 }; memcpy(rows, g, 7); return; }
	case '/': { static const uint8_t g[7] = { 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 }; memcpy(rows, g, 7); return; }
	case '(': { static const uint8_t g[7] = { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 }; memcpy(rows, g, 7); return; }
	case ')': { static const uint8_t g[7] = { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 }; memcpy(rows, g, 7); return; }
	default:  memcpy(rows, space, 7); return;
	}
}

static void draw_text_2x(struct dsi_ctx *ctx, uint8_t *fb_base,
			 uint32_t x0, uint32_t y0, const char *text,
			 uint32_t fg, uint32_t bg)
{
	uint32_t x = x0;
	for (const char *p = text; *p; p++) {
		uint8_t g[7];
		glyph_5x7(*p, g);
		for (uint32_t r = 0; r < 7U; r++) {
			for (uint32_t sy = 0; sy < 2U; sy++) {
				uint32_t py = y0 + r * 2U + sy;
				if (py >= ctx->height)
					continue;
				uint32_t *row = (uint32_t *)(fb_base + (size_t)py * ctx->stride);
				for (uint32_t c = 0; c < 6U; c++) {
					bool on = (c < 5U) && ((g[r] & (1U << (4U - c))) != 0U);
					uint32_t col = on ? fg : bg;
					for (uint32_t sx = 0; sx < 2U; sx++) {
						uint32_t px = x + c * 2U + sx;
						if (px < ctx->width)
							row[px] = col;
					}
				}
			}
		}
		x += 12U;
	}
}

static void draw_crosshair(struct dsi_ctx *ctx, uint8_t *fb_base,
			   uint32_t cx, uint32_t cy, uint32_t arm, uint32_t color)
{
	if (cx >= ctx->width || cy >= ctx->height)
		return;

	uint32_t x_min = (cx > arm) ? (cx - arm) : 0U;
	uint32_t x_max = (cx + arm < ctx->width) ? (cx + arm) : (ctx->width - 1U);
	uint32_t y_min = (cy > arm) ? (cy - arm) : 0U;
	uint32_t y_max = (cy + arm < ctx->height) ? (cy + arm) : (ctx->height - 1U);

	for (uint32_t y = (cy > 0 ? cy - 1U : 0U); y <= (cy + 1U < ctx->height ? cy + 1U : cy); y++) {
		uint32_t *row = (uint32_t *)(fb_base + (size_t)y * ctx->stride);
		for (uint32_t x = x_min; x <= x_max; x++)
			row[x] = color;
	}
	for (uint32_t y = y_min; y <= y_max; y++) {
		uint32_t *row = (uint32_t *)(fb_base + (size_t)y * ctx->stride);
		for (uint32_t x = (cx > 0 ? cx - 1U : 0U); x <= (cx + 1U < ctx->width ? cx + 1U : cx); x++)
			row[x] = color;
	}
}

static void draw_osd(struct dsi_ctx *ctx, uint8_t *fb_base,
		     uint32_t src_w, uint32_t src_h,
		     const struct dvp_param_row *pr, double fps)
{
	uint32_t fg = pack_px32(ctx, 255, 255, 0);
	uint32_t bg = pack_px32(ctx, 0, 0, 0);
	char line[96];

	if (pr && pr->found) {
		snprintf(line, sizeof(line),
			 "SEQ:%u FPS:%.1f HOT:%u,%u FPA:%d ROW:%d",
			 pr->frame_seq, fps, pr->hot_x, pr->hot_y,
			 (int)pr->fpa_temp, pr->row);
		if (pr->hot_x < src_w && pr->hot_y < src_h) {
			uint32_t hx = ctx->dst_x0 + (uint32_t)(((uint64_t)pr->hot_x * ctx->dst_w) / src_w);
			uint32_t hy = ctx->dst_y0 + (uint32_t)(((uint64_t)pr->hot_y * ctx->dst_h) / src_h);
			draw_crosshair(ctx, fb_base, hx, hy, 14U, pack_px32(ctx, 255, 48, 48));
		}
		if (pr->cold_x < src_w && pr->cold_y < src_h &&
		    (pr->cold_x != 0U || pr->cold_y != 0U)) {
			uint32_t cx = ctx->dst_x0 + (uint32_t)(((uint64_t)pr->cold_x * ctx->dst_w) / src_w);
			uint32_t cy = ctx->dst_y0 + (uint32_t)(((uint64_t)pr->cold_y * ctx->dst_h) / src_h);
			draw_crosshair(ctx, fb_base, cx, cy, 10U, pack_px32(ctx, 64, 180, 255));
		}
	} else {
		snprintf(line, sizeof(line), "LIVE DVP %ux%u FPS:%.1f PARAM:NONE",
			 src_w, src_h, fps);
	}

	draw_text_2x(ctx, fb_base, 12U, 10U, line, fg, bg);
}

int dsi_open(struct dsi_ctx *ctx, const char *fb_dev, enum dsi_fit_mode fit,
	     bool full_range, bool osd_enable)
{
	const char *path = (fb_dev && fb_dev[0]) ? fb_dev : "/dev/fb2";

	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = -1;
	ctx->fit = fit;
	ctx->osd_enable = osd_enable;
	init_yuv_luts(ctx, full_range);

	ctx->fd = open(path, O_RDWR);
	if (ctx->fd < 0) {
		fprintf(stderr, "[vio_test] DSI: failed to open %s: %s\n",
			path, strerror(errno));
		return -1;
	}

	if (xioctl(ctx->fd, FBIOGET_FSCREENINFO, &ctx->fix) < 0 ||
	    xioctl(ctx->fd, FBIOGET_VSCREENINFO, &ctx->var) < 0) {
		fprintf(stderr, "[vio_test] DSI: FBIOGET_*SCREENINFO failed on %s: %s\n",
			path, strerror(errno));
		close(ctx->fd);
		ctx->fd = -1;
		return -1;
	}

	ctx->width = ctx->var.xres;
	ctx->height = ctx->var.yres;
	ctx->bpp = ctx->var.bits_per_pixel;
	ctx->stride = ctx->fix.line_length;
	ctx->frame_bytes = (size_t)ctx->height * (size_t)ctx->stride;
	ctx->map_len = ctx->fix.smem_len;

	if (ctx->bpp != 32U || ctx->width < 64U || ctx->height < 64U ||
	    ctx->stride < ctx->width * 4U || ctx->map_len < ctx->frame_bytes) {
		fprintf(stderr,
			"[vio_test] DSI: unsupported fb %s (%ux%u %ubpp stride=%u smem=%zu)\n",
			path, ctx->width, ctx->height, ctx->bpp, ctx->stride, ctx->map_len);
		close(ctx->fd);
		ctx->fd = -1;
		return -1;
	}

	ctx->map = mmap(NULL, ctx->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->fd, 0);
	if (ctx->map == MAP_FAILED) {
		fprintf(stderr, "[vio_test] DSI: mmap(%s, %zu) failed: %s\n",
			path, ctx->map_len, strerror(errno));
		ctx->map = NULL;
		close(ctx->fd);
		ctx->fd = -1;
		return -1;
	}

	ctx->num_bufs = (uint32_t)(ctx->map_len / ctx->frame_bytes);
	ctx->double_buffered = (ctx->num_bufs >= 2U &&
				ctx->var.yres_virtual >= 2U * ctx->height &&
				ctx->fix.ypanstep > 0U &&
				(ctx->height % ctx->fix.ypanstep) == 0U);
	ctx->cur_buf = (ctx->double_buffered && ctx->var.yoffset >= ctx->height) ? 1U : 0U;
	ctx->std_bgra32 = (ctx->var.blue.offset == 0U && ctx->var.green.offset == 8U &&
			   ctx->var.red.offset == 16U);
	snprintf(ctx->dev_path, sizeof(ctx->dev_path), "%s", path);

	/* Ensure OLED layer is unblanked without resetting panel mode */
	(void)xioctl(ctx->fd, FBIOBLANK, (void *)(uintptr_t)FB_BLANK_UNBLANK);

	/* Pre-clear margins in both buffers if aspect pillarbox is requested */
	if (ctx->fit == DSI_FIT_ASPECT)
		memset(ctx->map, 0, ctx->map_len);

	return 0;
}

void dsi_close(struct dsi_ctx *ctx, bool blank_on_exit)
{
	if (!ctx)
		return;

	if (blank_on_exit && ctx->fd >= 0)
		(void)xioctl(ctx->fd, FBIOBLANK, (void *)(uintptr_t)FB_BLANK_POWERDOWN);

	if (ctx->map && ctx->map != MAP_FAILED) {
		munmap(ctx->map, ctx->map_len);
		ctx->map = NULL;
	}
	if (ctx->fd >= 0) {
		close(ctx->fd);
		ctx->fd = -1;
	}
}

int dsi_render_backbuf(struct dsi_ctx *ctx,
		       const uint8_t *y_ptr, uint32_t y_stride,
		       const uint8_t *uv_ptr, uint32_t uv_stride,
		       uint32_t src_w, uint32_t src_h,
		       enum dvp_pix_layout layout, int lane,
		       const struct dvp_param_row *pr, double fps,
		       uint32_t *next_buf_out)
{
	if (!ctx || ctx->fd < 0 || !ctx->map || !y_ptr || src_w == 0 || src_h == 0)
		return -1;

	update_scale_luts(ctx, src_w, src_h);

	uint32_t next_buf = ctx->double_buffered ? (ctx->cur_buf ^ 1U) : 0U;
	uint8_t *fb_base = ctx->map + (size_t)next_buf * ctx->frame_bytes;
	uint32_t dst_row_bytes = ctx->dst_w * 4U;

#if defined(__mips_msa)
	const bool msa_eligible = ctx->std_bgra32 && ctx->full_range &&
				  (src_w <= 2048U) && ((src_w & 15U) == 0U);
	const bool exact_2to3   = msa_eligible && (src_w * 3U == ctx->dst_w * 2U);
	const bool exact_1to1   = msa_eligible && (src_w == ctx->dst_w);
	int cached_uv_sy = -1;
	bool cached_uv_gray = false;
#endif

	int prev_sy = -1;
	uint8_t *prev_dst = NULL;

	for (uint32_t dy = 0; dy < ctx->dst_h; dy++) {
		uint32_t sy = ctx->src_y_lut[dy];
		uint32_t *dst = (uint32_t *)(fb_base +
				(size_t)(ctx->dst_y0 + dy) * ctx->stride) + ctx->dst_x0;

		/* Fast path: duplicate previously converted row when scaling vertically */
		if ((int)sy == prev_sy && prev_dst) {
			memcpy(dst, prev_dst, dst_row_bytes);
			continue;
		}

		if (layout == DVP_LAYOUT_NV12 || layout == DVP_LAYOUT_NV21) {
			const uint8_t *y_row = y_ptr + (size_t)sy * y_stride;
			const uint8_t *uv_row = uv_ptr ? (uv_ptr + (size_t)(sy >> 1) * uv_stride) : NULL;
			bool swap_uv = (layout == DVP_LAYOUT_NV21);

#if defined(__mips_msa)
			if (msa_eligible) {
				bool is_gray = true;
				if (uv_row) {
					int uv_sy = (int)(sy >> 1);
					if (uv_sy != cached_uv_sy) {
						cached_uv_gray = msa_uv_row_is_all_80(uv_row, src_w);
						cached_uv_sy = uv_sy;
					}
					is_gray = cached_uv_gray;
				}

				if (exact_2to3) {
					if (is_gray)
						msa_row_gray_2to3_bgra(y_row, src_w, dst);
					else
						msa_row_nv12_full_2to3_bgra(y_row, uv_row, src_w, swap_uv, dst);
				} else if (exact_1to1) {
					if (is_gray)
						msa_row_gray_1to1_bgra(y_row, src_w, dst);
					else
						msa_row_nv12_full_1to1_bgra(y_row, uv_row, src_w, swap_uv, dst);
				} else {
					/* MSA 1:1 into L1D-resident row_tmp, then fast LUT expand */
					if (is_gray)
						msa_row_gray_1to1_bgra(y_row, src_w, ctx->row_tmp);
					else
						msa_row_nv12_full_1to1_bgra(y_row, uv_row, src_w, swap_uv, ctx->row_tmp);
					for (uint32_t dx = 0; dx < ctx->dst_w; dx++)
						dst[dx] = ctx->row_tmp[ctx->src_x_lut[dx]];
				}
				prev_sy = (int)sy;
				prev_dst = (uint8_t *)dst;
				continue;
			}
#endif
			if (uv_row) {
				for (uint32_t dx = 0; dx < ctx->dst_w; dx++) {
					uint32_t sx = ctx->src_x_lut[dx];
					uint32_t uv_i = sx & ~1U;
					uint8_t u = uv_row[uv_i + (swap_uv ? 1U : 0U)];
					uint8_t v = uv_row[uv_i + (swap_uv ? 0U : 1U)];
					dst[dx] = yuv_to_px32(ctx, y_row[sx], u, v);
				}
			} else {
				for (uint32_t dx = 0; dx < ctx->dst_w; dx++) {
					uint8_t yv = y_row[ctx->src_x_lut[dx]];
					dst[dx] = pack_px32(ctx, yv, yv, yv);
				}
			}
		} else if (layout == DVP_LAYOUT_UYVY || layout == DVP_LAYOUT_YUYV) {
			const uint8_t *p_row = y_ptr + (size_t)sy * y_stride;
			uint32_t y_off = (lane == 0) ? 0U : 1U;
			uint32_t u_off = (lane == 0) ? 1U : 0U;
			uint32_t v_off = (lane == 0) ? 3U : 2U;

			for (uint32_t dx = 0; dx < ctx->dst_w; dx++) {
				uint32_t sx = ctx->src_x_lut[dx];
				uint32_t pair = (sx & ~1U) * 2U;
				uint8_t yv = p_row[sx * 2U + y_off];
				uint8_t u  = p_row[pair + u_off];
				uint8_t v  = p_row[pair + v_off];
				dst[dx] = yuv_to_px32(ctx, yv, u, v);
			}
		} else {
			/* GREY8 */
			const uint8_t *y_row = y_ptr + (size_t)sy * y_stride;
#if defined(__mips_msa)
			if (exact_2to3) {
				msa_row_gray_2to3_bgra(y_row, src_w, dst);
				prev_sy = (int)sy;
				prev_dst = (uint8_t *)dst;
				continue;
			} else if (exact_1to1) {
				msa_row_gray_1to1_bgra(y_row, src_w, dst);
				prev_sy = (int)sy;
				prev_dst = (uint8_t *)dst;
				continue;
			} else if (msa_eligible) {
				msa_row_gray_1to1_bgra(y_row, src_w, ctx->row_tmp);
				for (uint32_t dx = 0; dx < ctx->dst_w; dx++)
					dst[dx] = ctx->row_tmp[ctx->src_x_lut[dx]];
				prev_sy = (int)sy;
				prev_dst = (uint8_t *)dst;
				continue;
			}
#endif
			for (uint32_t dx = 0; dx < ctx->dst_w; dx++) {
				uint8_t yv = y_row[ctx->src_x_lut[dx]];
				dst[dx] = pack_px32(ctx, yv, yv, yv);
			}
		}

		prev_sy = (int)sy;
		prev_dst = (uint8_t *)dst;
	}

	if (ctx->osd_enable)
		draw_osd(ctx, fb_base, src_w, src_h, pr, fps);

	if (next_buf_out)
		*next_buf_out = next_buf;
	return 0;
}

int dsi_flip_backbuf(struct dsi_ctx *ctx, uint32_t next_buf)
{
	if (!ctx || ctx->fd < 0)
		return -1;

	if (ctx->double_buffered) {
		struct fb_var_screeninfo v = ctx->var;
		v.xoffset = 0;
		v.yoffset = next_buf * ctx->height;
		if (xioctl(ctx->fd, FBIOPAN_DISPLAY, &v) < 0) {
			fprintf(stderr, "[vio_test] DSI: FBIOPAN_DISPLAY(yoff=%u) failed: %s\n",
				v.yoffset, strerror(errno));
			return -1;
		}
		ctx->var.yoffset = v.yoffset;
		ctx->cur_buf = next_buf;
	}

	/*
	 * No redundant post-pan CMD_sync_cache here:
	 *  - jzfb_pan_display() already runs fast_iob() on CCA=0 write-through DDR
	 *    before DPU scanout;
	 *  - uvc_test already calls CMD_sync_cache right before reading /dev/fb2
	 *    when UVC is actively streaming (avoiding 50/sec wasted dual-core L1D flushes).
	 */
	ctx->frames_presented++;
	return 0;
}

int dsi_present_frame(struct dsi_ctx *ctx,
		      const uint8_t *y_ptr, uint32_t y_stride,
		      const uint8_t *uv_ptr, uint32_t uv_stride,
		      uint32_t src_w, uint32_t src_h,
		      enum dvp_pix_layout layout, int lane,
		      const struct dvp_param_row *pr, double fps)
{
	uint32_t next_buf = 0;

	if (dsi_render_backbuf(ctx, y_ptr, y_stride, uv_ptr, uv_stride,
			       src_w, src_h, layout, lane, pr, fps, &next_buf) < 0)
		return -1;
	return dsi_flip_backbuf(ctx, next_buf);
}
