#ifndef VIO_TEST_DVP_PARAM_H
#define VIO_TEST_DVP_PARAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Embedded 67-byte FPGA parameter row layout (Planck640 640x516 8-bit DVP):
 *   - Protocol spec: docs/board/DVP输出协议.pdf (4 parameter rows at top: rows 0..3,
 *     512 active IR image rows at rows 4..515; legacy firmware placed params at row 512).
 *   - Each parameter byte i (0..66) is carried in the 8-bit Y (Luma) component of pixel i:
 *       * Semi-planar NV12/NV21 / GREY8 : y_plane[row * stride + i]
 *       * Packed 16bpp UYVY wire order  : row_ptr[2 * i + 1] (with row_ptr[2 * i] == 0x80)
 *       * Packed 16bpp YUYV / 1-clk slip: row_ptr[2 * i]
 *   - Multi-byte fields are Little-Endian EXCEPT hot_x [18..19] and hot_y [20..21],
 *     which are Big-Endian (hardware-verified against Planck640 reg 0x61).
 */

#define DVP_PARAM_MIN_BYTES     67U
#define DVP_PARAM_TOP_ROWS      4U
#define DVP_LEGACY_PARAM_ROW    512U
#define DVP_ACTIVE_IMG_H        512U

enum dvp_pix_layout {
	DVP_LAYOUT_NV12 = 0,
	DVP_LAYOUT_NV21,
	DVP_LAYOUT_UYVY,
	DVP_LAYOUT_YUYV,
	DVP_LAYOUT_GREY8,
};

struct dvp_param_row {
	bool     found;
	int      row;             /* Row index where sync magic matched (-1 if none) */
	int      lane;            /* 0=contiguous/even byte lane, 1=odd byte lane (UYVY) */
	bool     is_test_magic;   /* true if 01 02 03 04, false if production FF 00 55 AA */
	bool     chroma_all_80;   /* For packed 16bpp: true if paired chroma bytes [0..15] are 0x80 */
	uint8_t  chroma_first4[4];
	uint8_t  raw_bytes[DVP_PARAM_MIN_BYTES];
	uint8_t  pkt_format;      /* 64 = live 64B BE+sum8@60 packet, 67 = legacy 67B LE packet */
	bool     checksum_valid;  /* true when sum(raw[0..59]) & 0xFF == raw[60] */

	/* Decoded FPGA parameter row fields */
	uint32_t frame_seq;       /* [4..7]   u32 BE (64B live FPGA) or LE (67B legacy) */
	uint64_t sharpness;       /* [8..15]  u64 */
	uint8_t  auto_shutter_en; /* [16]     u8  */
	uint8_t  can_shutter;     /* [17]     u8  */
	uint16_t hot_x;           /* [18..19] u16 BE (hardware-verified Big-Endian) */
	uint16_t hot_y;           /* [20..21] u16 BE (hardware-verified Big-Endian) */
	uint8_t  blind_done;      /* [29]     u8  (67B legacy) */
	uint8_t  fpga_upd_state;  /* [30]     u8  (67B legacy) */
	uint16_t optical_w;       /* [31..32] u16 LE (67B legacy) */
	uint16_t optical_h;       /* [33..34] u16 LE (67B legacy) */
	uint16_t cold_x;          /* [35..36] u16 LE (67B legacy) */
	uint16_t cold_y;          /* [37..38] u16 LE (67B legacy) */
	int16_t  fpa_temp;        /* [34..35] s16 BE (64B live FPGA) or [39..40] s16 LE (67B) */
	int16_t  board_temp;      /* [41..42] s16 LE (degC * 10) */
	uint16_t nuc_mean_before; /* [43..44] u16 LE */
	uint16_t nuc_mean_after;  /* [45..46] u16 LE */
	uint32_t checksum;        /* [60] sum8 (64B live FPGA) or [63..66] u32 LE (67B legacy) */
};

/*
 * Search frame for embedded 67-byte FPGA parameter row and decode fields.
 * Checks top 4 lines (rows 0..3) first per DVP输出协议.pdf, then falls back
 * to row 512 and remaining rows if scan_fallback is true (or always on miss).
 */
bool dvp_param_extract(const uint8_t *buf, uint32_t width, uint32_t height,
		       uint32_t stride, enum dvp_pix_layout layout,
		       bool scan_all, struct dvp_param_row *out);

/*
 * Determine active 640x512 image start row:
 *   explicit_offset >= 0 : honor caller's override (clamped safely)
 *   explicit_offset < 0  : auto — 4 if height >= 516 and param is in top rows (or absent),
 *                          0 if param was found at legacy bottom row (>= 512), or height <= 512.
 */
uint32_t dvp_select_active_row(uint32_t height, const struct dvp_param_row *pr,
			       int explicit_offset);

/* Format-aware diagnostic hex dump of rows 0..3 (and row 512 if height >= 516). */
void dvp_param_hexdump(FILE *fp, const uint8_t *buf, uint32_t height,
		       uint32_t stride, enum dvp_pix_layout layout,
		       uint32_t bytes_per_row);

const char *dvp_layout_name(enum dvp_pix_layout layout);

#endif /* VIO_TEST_DVP_PARAM_H */
