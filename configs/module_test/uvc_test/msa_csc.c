#include "msa_csc.h"

#include <stddef.h>

static inline uint8_t bt601_y(uint32_t r, uint32_t g, uint32_t b)
{
	return (uint8_t)(((66U * r + 129U * g + 25U * b + 128U) >> 8) + 16U);
}

static inline uint8_t bt601_u(int32_t r, int32_t g, int32_t b)
{
	int32_t u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;

	if (u < 0)
		u = 0;
	else if (u > 255)
		u = 255;
	return (uint8_t)u;
}

static inline uint8_t bt601_v(int32_t r, int32_t g, int32_t b)
{
	int32_t v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;

	if (v < 0)
		v = 0;
	else if (v > 255)
		v = 255;
	return (uint8_t)v;
}

static inline void convert_2x2_scalar(const uint8_t *p0, const uint8_t *p1,
				      uint8_t *y0, uint8_t *y1, uint8_t *uv)
{
	uint32_t b00 = p0[0], g00 = p0[1], r00 = p0[2];
	uint32_t b01 = p0[4], g01 = p0[5], r01 = p0[6];
	uint32_t b10 = p1[0], g10 = p1[1], r10 = p1[2];
	uint32_t b11 = p1[4], g11 = p1[5], r11 = p1[6];

	y0[0] = bt601_y(r00, g00, b00);
	y0[1] = bt601_y(r01, g01, b01);
	y1[0] = bt601_y(r10, g10, b10);
	y1[1] = bt601_y(r11, g11, b11);

	int32_t ra = (int32_t)((r00 + r01 + r10 + r11 + 2U) >> 2);
	int32_t ga = (int32_t)((g00 + g01 + g10 + g11 + 2U) >> 2);
	int32_t ba = (int32_t)((b00 + b01 + b10 + b11 + 2U) >> 2);

	uv[0] = bt601_u(ra, ga, ba);
	uv[1] = bt601_v(ra, ga, ba);
}

#if defined(__mips_msa)
#include <msa.h>

/*
 * Load 16 packed BGRA/BGRX pixels (64 bytes) from `ptr` and de-interleave
 * into 16-byte B, G, R vectors. Unlike vendor msa_convert.c, uses `ptr`
 * directly rather than hardcoding `p0`.
 */
#define MSA_LD_BGRA_16(ptr, b_out, g_out, r_out) do {			\
	const uint8_t *_p = (const uint8_t *)(ptr);			\
	v16i8 _d0  = __msa_ld_b((const void *)(_p +  0), 0);		\
	v16i8 _d1  = __msa_ld_b((const void *)(_p + 16), 0);		\
	v16i8 _d2  = __msa_ld_b((const void *)(_p + 32), 0);		\
	v16i8 _d3  = __msa_ld_b((const void *)(_p + 48), 0);		\
	v16i8 _br0 = __msa_pckev_b(_d1, _d0);				\
	v16i8 _br1 = __msa_pckev_b(_d3, _d2);				\
	v16i8 _ga0 = __msa_pckod_b(_d1, _d0);				\
	v16i8 _ga1 = __msa_pckod_b(_d3, _d2);				\
	(b_out) = __msa_pckev_b(_br1, _br0);				\
	(g_out) = __msa_pckev_b(_ga1, _ga0);				\
	(r_out) = __msa_pckod_b(_br1, _br0);				\
} while (0)

static inline v16i8 msa_rgb_to_y16(v16i8 b, v16i8 g, v16i8 r,
				   v16i8 vzero,
				   v8i16 k_yr, v8i16 k_yg, v8i16 k_yb,
				   v8i16 k_128)
{
	/* Zero-extend low/high 8 unsigned bytes into 16-bit lanes (little-endian) */
	v8i16 b_lo = (v8i16)__msa_ilvr_b(vzero, b);
	v8i16 b_hi = (v8i16)__msa_ilvl_b(vzero, b);
	v8i16 g_lo = (v8i16)__msa_ilvr_b(vzero, g);
	v8i16 g_hi = (v8i16)__msa_ilvl_b(vzero, g);
	v8i16 r_lo = (v8i16)__msa_ilvr_b(vzero, r);
	v8i16 r_hi = (v8i16)__msa_ilvl_b(vzero, r);

	/* Max sum = 255*(66+129+25)+128 = 56228 <= 65535 (unsigned mod 2^16) */
	v8i16 y_lo = __msa_addv_h(__msa_mulv_h(r_lo, k_yr),
				  __msa_mulv_h(g_lo, k_yg));
	y_lo = __msa_addv_h(y_lo, __msa_mulv_h(b_lo, k_yb));
	y_lo = __msa_addv_h(y_lo, k_128);

	v8i16 y_hi = __msa_addv_h(__msa_mulv_h(r_hi, k_yr),
				  __msa_mulv_h(g_hi, k_yg));
	y_hi = __msa_addv_h(y_hi, __msa_mulv_h(b_hi, k_yb));
	y_hi = __msa_addv_h(y_hi, k_128);

	/* High byte of each 16-bit lane gives >> 8; then +16 */
	v16i8 y = __msa_pckod_b((v16i8)y_hi, (v16i8)y_lo);
	return __msa_addvi_b(y, 16);
}

static inline v16i8 msa_rgb_to_uv8(v16i8 b0, v16i8 g0, v16i8 r0,
				   v16i8 b1, v16i8 g1, v16i8 r1,
				   v8i16 k_ur, v8i16 k_ug, v8i16 k_ub,
				   v8i16 k_vr, v8i16 k_vg, v8i16 k_vb,
				   v8i16 k_128, v16i8 k_128_b)
{
	/* 2x2 rounded box average: (p00 + p01 + p10 + p11 + 2) >> 2 */
	v8i16 bh = __msa_addv_h((v8i16)__msa_hadd_u_h((v16u8)b0, (v16u8)b0),
				(v8i16)__msa_hadd_u_h((v16u8)b1, (v16u8)b1));
	v8i16 gh = __msa_addv_h((v8i16)__msa_hadd_u_h((v16u8)g0, (v16u8)g0),
				(v8i16)__msa_hadd_u_h((v16u8)g1, (v16u8)g1));
	v8i16 rh = __msa_addv_h((v8i16)__msa_hadd_u_h((v16u8)r0, (v16u8)r0),
				(v8i16)__msa_hadd_u_h((v16u8)r1, (v16u8)r1));

	bh = __msa_srai_h(__msa_addvi_h(bh, 2), 2);
	gh = __msa_srai_h(__msa_addvi_h(gh, 2), 2);
	rh = __msa_srai_h(__msa_addvi_h(rh, 2), 2);

	/* U = (112*B - (38*R + 74*G) + 128) >> 8 + 128, range [-28432, +28688] */
	v8i16 u_pos = __msa_mulv_h(bh, k_ub);
	v8i16 u_neg = __msa_addv_h(__msa_mulv_h(rh, k_ur),
				   __msa_mulv_h(gh, k_ug));
	v8i16 u16 = __msa_addv_h(__msa_subv_h(u_pos, u_neg), k_128);

	/* V = (112*R - (94*G + 18*B) + 128) >> 8 + 128, range [-28432, +28688] */
	v8i16 v_pos = __msa_mulv_h(rh, k_vr);
	v8i16 v_neg = __msa_addv_h(__msa_mulv_h(gh, k_vg),
				   __msa_mulv_h(bh, k_vb));
	v8i16 v16 = __msa_addv_h(__msa_subv_h(v_pos, v_neg), k_128);

	/* Odd bytes of signed 16-bit LE lanes equal arithmetic >> 8 */
	v16i8 uv = __msa_ilvod_b((v16i8)v16, (v16i8)u16);
	return __msa_addv_b(uv, k_128_b);
}

void csc_xrgb8888_to_nv12(const uint8_t *src, uint32_t src_stride,
			  uint8_t *dst_y, uint32_t y_stride,
			  uint8_t *dst_uv, uint32_t uv_stride,
			  uint32_t width, uint32_t height)
{
	const v16i8 vzero   = __msa_ldi_b(0);
	const v8i16 k_yr    = __msa_fill_h(66);
	const v8i16 k_yg    = __msa_fill_h(129);
	const v8i16 k_yb    = __msa_fill_h(25);
	const v8i16 k_ur    = __msa_fill_h(38);
	const v8i16 k_ug    = __msa_fill_h(74);
	const v8i16 k_ub    = __msa_fill_h(112);
	const v8i16 k_vr    = __msa_fill_h(112);
	const v8i16 k_vg    = __msa_fill_h(94);
	const v8i16 k_vb    = __msa_fill_h(18);
	const v8i16 k_128   = __msa_fill_h(128);
	const v16i8 k_128_b = __msa_fill_b((int8_t)-128);

	uint32_t w_msa = width & ~15U;

	for (uint32_t row = 0; row + 1U < height; row += 2U) {
		const uint8_t *p0 = src + (size_t)row * src_stride;
		const uint8_t *p1 = p0 + src_stride;
		uint8_t *y0 = dst_y + (size_t)row * y_stride;
		uint8_t *y1 = y0 + y_stride;
		uint8_t *uv = dst_uv + (size_t)(row >> 1) * uv_stride;

		for (uint32_t x = 0; x < w_msa; x += 16U) {
			v16i8 b0, g0, r0;
			v16i8 b1, g1, r1;

			MSA_LD_BGRA_16(p0, b0, g0, r0);
			MSA_LD_BGRA_16(p1, b1, g1, r1);

			v16i8 vy0 = msa_rgb_to_y16(b0, g0, r0, vzero,
						   k_yr, k_yg, k_yb, k_128);
			v16i8 vy1 = msa_rgb_to_y16(b1, g1, r1, vzero,
						   k_yr, k_yg, k_yb, k_128);
			v16i8 vuv = msa_rgb_to_uv8(b0, g0, r0, b1, g1, r1,
						   k_ur, k_ug, k_ub,
						   k_vr, k_vg, k_vb,
						   k_128, k_128_b);

			__msa_st_b(vy0, y0, 0);
			__msa_st_b(vy1, y1, 0);
			__msa_st_b(vuv, uv, 0);

			p0 += 64;
			p1 += 64;
			y0 += 16;
			y1 += 16;
			uv += 16;
		}

		for (uint32_t x = w_msa; x + 1U < width; x += 2U) {
			convert_2x2_scalar(p0, p1, y0, y1, uv);
			p0 += 8;
			p1 += 8;
			y0 += 2;
			y1 += 2;
			uv += 2;
		}
	}
}

#else /* !__mips_msa */

void csc_xrgb8888_to_nv12(const uint8_t *src, uint32_t src_stride,
			  uint8_t *dst_y, uint32_t y_stride,
			  uint8_t *dst_uv, uint32_t uv_stride,
			  uint32_t width, uint32_t height)
{
	for (uint32_t row = 0; row + 1U < height; row += 2U) {
		const uint8_t *p0 = src + (size_t)row * src_stride;
		const uint8_t *p1 = p0 + src_stride;
		uint8_t *y0 = dst_y + (size_t)row * y_stride;
		uint8_t *y1 = y0 + y_stride;
		uint8_t *uv = dst_uv + (size_t)(row >> 1) * uv_stride;

		for (uint32_t x = 0; x + 1U < width; x += 2U) {
			convert_2x2_scalar(p0, p1, y0, y1, uv);
			p0 += 8;
			p1 += 8;
			y0 += 2;
			y1 += 2;
			uv += 2;
		}
	}
}

#endif /* __mips_msa */
