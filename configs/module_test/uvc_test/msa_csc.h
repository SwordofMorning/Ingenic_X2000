#ifndef UVC_TEST_MSA_CSC_H
#define UVC_TEST_MSA_CSC_H

#include <stdint.h>

/*
 * Convert packed little-endian XRGB8888 / ARGB8888 (memory byte order B, G, R, A)
 * to semi-planar NV12 (Y plane + interleaved UV plane, BT.601 studio swing).
 *
 * Uses 128-bit MIPS MSA SIMD when compiled with -mmsa (fixing the vendor
 * msa_convert.c p0 macro bug so both even and odd rows are loaded properly),
 * with an exact scalar tail and pure-C fallback for non-MSA hosts.
 *
 * width and height must be even.
 */
void csc_xrgb8888_to_nv12(const uint8_t *src, uint32_t src_stride,
			  uint8_t *dst_y, uint32_t y_stride,
			  uint8_t *dst_uv, uint32_t uv_stride,
			  uint32_t width, uint32_t height);

#endif /* UVC_TEST_MSA_CSC_H */
