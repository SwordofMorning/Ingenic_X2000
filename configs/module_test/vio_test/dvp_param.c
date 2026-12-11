#include "dvp_param.h"

#include <string.h>

static inline uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static inline uint64_t rd_be64(const uint8_t *p)
{
	return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static inline uint64_t rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline bool is_prod_magic(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3)
{
	return (b0 == 0xFFU && b1 == 0x00U && b2 == 0x55U && b3 == 0xAAU);
}

static inline bool is_test_magic(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3)
{
	return (b0 == 0x01U && b1 == 0x02U && b2 == 0x03U && b3 == 0x04U);
}

static bool is_packed_16bpp(enum dvp_pix_layout layout)
{
	return (layout == DVP_LAYOUT_UYVY || layout == DVP_LAYOUT_YUYV);
}

static void decode_fields(const uint8_t raw[DVP_PARAM_MIN_BYTES],
			  struct dvp_param_row *out)
{
	memcpy(out->raw_bytes, raw, DVP_PARAM_MIN_BYTES);

	/*
	 * Hardware-verified live FPGA 64-byte packet check:
	 *   sum(raw[0..59]) & 0xFF == raw[60], with trailing bytes [61..66] == 0.
	 *   Multi-byte fields are Big-Endian (frame_seq BE32 @ 4..7, hot_x/hot_y BE16 @ 18..21,
	 *   fpa_temp BE16 @ 34..35, checksum u8 @ 60).
	 * Otherwise fall back to the legacy 67-byte media_vi.c layout.
	 */
	uint32_t sum60 = 0;
	for (uint32_t i = 0; i < 60U; i++)
		sum60 += raw[i];
	bool tail_zero = (raw[61] == 0U && raw[62] == 0U && raw[63] == 0U &&
			  raw[64] == 0U && raw[65] == 0U && raw[66] == 0U);
	bool is_live_64 = ((sum60 & 0xFFU) == raw[60]) && tail_zero;

	out->auto_shutter_en = raw[16];
	out->can_shutter     = raw[17];
	out->hot_x           = rd_be16(raw + 18); /* Big-Endian per reg 0x61 */
	out->hot_y           = rd_be16(raw + 20); /* Big-Endian per reg 0x61 */

	if (is_live_64) {
		out->pkt_format      = 64U;
		out->checksum_valid  = true;
		out->frame_seq       = rd_be32(raw + 4);
		out->sharpness       = rd_be64(raw + 8);
		out->fpa_temp        = (int16_t)rd_be16(raw + 34);
		out->board_temp      = (int16_t)rd_be16(raw + 36);
		out->nuc_mean_before = rd_be16(raw + 38);
		out->nuc_mean_after  = rd_be16(raw + 40);
		out->checksum        = raw[60];
	} else {
		out->pkt_format      = 67U;
		out->checksum_valid  = false;
		out->frame_seq       = rd_le32(raw + 4);
		out->sharpness       = rd_le64(raw + 8);
		out->blind_done      = raw[29];
		out->fpga_upd_state  = raw[30];
		out->optical_w       = rd_le16(raw + 31);
		out->optical_h       = rd_le16(raw + 33);
		out->cold_x          = rd_le16(raw + 35);
		out->cold_y          = rd_le16(raw + 37);
		out->fpa_temp        = (int16_t)rd_le16(raw + 39);
		out->board_temp      = (int16_t)rd_le16(raw + 41);
		out->nuc_mean_before = rd_le16(raw + 43);
		out->nuc_mean_after  = rd_le16(raw + 45);
		out->checksum        = rd_le32(raw + 63);
	}
}

static bool probe_row(const uint8_t *row_ptr, uint32_t stride,
		      enum dvp_pix_layout layout, int row_idx,
		      bool allow_test_magic, struct dvp_param_row *out)
{
	uint8_t raw[DVP_PARAM_MIN_BYTES];

	if (is_packed_16bpp(layout)) {
		if (stride < DVP_PARAM_MIN_BYTES * 2U)
			return false;

		/*
		 * Probe preferred lane first (odd lane 1 for UYVY wire order
		 * [U0, Y0, V0, Y1]; even lane 0 for YUYV), then opposite lane
		 * so a 1-clock FS-to-LS slip or byte-order swap is still caught
		 * and explicitly reported in out->lane!
		 */
		const int lanes[2] = {
			(layout == DVP_LAYOUT_YUYV) ? 0 : 1,
			(layout == DVP_LAYOUT_YUYV) ? 1 : 0,
		};

		for (int li = 0; li < 2; li++) {
			int lane = lanes[li];
			int c_lane = lane ^ 1;
			uint8_t b0 = row_ptr[0 * 2 + lane];
			uint8_t b1 = row_ptr[1 * 2 + lane];
			uint8_t b2 = row_ptr[2 * 2 + lane];
			uint8_t b3 = row_ptr[3 * 2 + lane];
			bool prod = is_prod_magic(b0, b1, b2, b3);
			bool test = allow_test_magic && is_test_magic(b0, b1, b2, b3);

			if (!prod && !test)
				continue;

			for (uint32_t i = 0; i < DVP_PARAM_MIN_BYTES; i++)
				raw[i] = row_ptr[i * 2U + (uint32_t)lane];

			bool all_80 = true;
			for (uint32_t i = 0; i < 16U; i++) {
				uint8_t cb = row_ptr[i * 2U + (uint32_t)c_lane];
				if (i < 4U)
					out->chroma_first4[i] = cb;
				if (cb != 0x80U)
					all_80 = false;
			}

			out->found = true;
			out->row = row_idx;
			out->lane = lane;
			out->is_test_magic = !prod;
			out->chroma_all_80 = all_80;
			decode_fields(raw, out);
			return true;
		}
		return false;
	}

	/* Planar / Semi-Planar (NV12 / NV21 / GREY8): Y bytes are contiguous */
	if (stride < DVP_PARAM_MIN_BYTES)
		return false;

	bool prod = is_prod_magic(row_ptr[0], row_ptr[1], row_ptr[2], row_ptr[3]);
	bool test = allow_test_magic &&
		    is_test_magic(row_ptr[0], row_ptr[1], row_ptr[2], row_ptr[3]);
	if (!prod && !test)
		return false;

	out->found = true;
	out->row = row_idx;
	out->lane = 0;
	out->is_test_magic = !prod;
	out->chroma_all_80 = false;
	decode_fields(row_ptr, out);
	return true;
}

bool dvp_param_extract(const uint8_t *buf, uint32_t width, uint32_t height,
		       uint32_t stride, enum dvp_pix_layout layout,
		       bool scan_all, struct dvp_param_row *out)
{
	(void)width;
	memset(out, 0, sizeof(*out));
	out->row = -1;

	if (!buf || height == 0 || stride == 0)
		return false;

	uint32_t top_rows = (height < DVP_PARAM_TOP_ROWS) ? height : DVP_PARAM_TOP_ROWS;

	/* Pass 1: Production magic FF 00 55 AA in top parameter rows 0..3 */
	for (uint32_t r = 0; r < top_rows; r++) {
		if (probe_row(buf + (size_t)r * stride, stride, layout,
			      (int)r, false, out))
			return true;
	}

	/* Pass 2: Legacy bottom row 512 (mickey_smart compatibility) */
	if (height > DVP_LEGACY_PARAM_ROW) {
		if (probe_row(buf + (size_t)DVP_LEGACY_PARAM_ROW * stride,
			      stride, layout, (int)DVP_LEGACY_PARAM_ROW,
			      false, out))
			return true;
	}

	/* Pass 3: Test magic 01 02 03 04 in top rows 0..3 or row 512 */
	for (uint32_t r = 0; r < top_rows; r++) {
		if (probe_row(buf + (size_t)r * stride, stride, layout,
			      (int)r, true, out))
			return true;
	}
	if (height > DVP_LEGACY_PARAM_ROW) {
		if (probe_row(buf + (size_t)DVP_LEGACY_PARAM_ROW * stride,
			      stride, layout, (int)DVP_LEGACY_PARAM_ROW,
			      true, out))
			return true;
	}

	/* Pass 4: Full-frame scan for production magic (catches vertical shift) */
	for (uint32_t r = top_rows; r < height; r++) {
		if (r == DVP_LEGACY_PARAM_ROW)
			continue;
		if (probe_row(buf + (size_t)r * stride, stride, layout,
			      (int)r, false, out))
			return true;
	}

	/* Pass 5: Optional full-frame test magic scan when --scan-all requested */
	if (scan_all) {
		for (uint32_t r = top_rows; r < height; r++) {
			if (r == DVP_LEGACY_PARAM_ROW)
				continue;
			if (probe_row(buf + (size_t)r * stride, stride, layout,
				      (int)r, true, out))
				return true;
		}
	}

	return false;
}

uint32_t dvp_select_active_row(uint32_t height, const struct dvp_param_row *pr,
			       int explicit_offset)
{
	if (explicit_offset >= 0) {
		uint32_t off = (uint32_t)explicit_offset;
		if (height > DVP_ACTIVE_IMG_H && off <= height - DVP_ACTIVE_IMG_H)
			return off;
		return 0;
	}

	if (height < DVP_ACTIVE_IMG_H + DVP_PARAM_TOP_ROWS)
		return 0;

	/* Legacy bottom-row firmware: parameters live at row 512..515, image at 0..511 */
	if (pr && pr->found && pr->row >= (int)DVP_LEGACY_PARAM_ROW)
		return 0;

	/* Default per DVP输出协议.pdf: 4 parameter rows at 0..3, image at 4..515 */
	return DVP_PARAM_TOP_ROWS;
}

static void dump_one_row(FILE *fp, const uint8_t *row_ptr, uint32_t row_idx,
			 uint32_t nbytes)
{
	fprintf(fp, "  row %3u (%u B):", row_idx, nbytes);
	for (uint32_t i = 0; i < nbytes; i++) {
		if ((i % 16U) == 0U)
			fprintf(fp, "\n    %04x:", i);
		fprintf(fp, " %02x", row_ptr[i]);
	}
	fprintf(fp, "\n");
}

void dvp_param_hexdump(FILE *fp, const uint8_t *buf, uint32_t height,
		       uint32_t stride, enum dvp_pix_layout layout,
		       uint32_t bytes_per_row)
{
	if (!fp || !buf || height == 0 || stride == 0)
		return;

	uint32_t n = (bytes_per_row > stride) ? stride : bytes_per_row;
	uint32_t top = (height < DVP_PARAM_TOP_ROWS) ? height : DVP_PARAM_TOP_ROWS;

	fprintf(fp, "[vio_test] Parameter-area hexdump (layout=%s, stride=%u, height=%u):\n",
		dvp_layout_name(layout), stride, height);
	for (uint32_t r = 0; r < top; r++)
		dump_one_row(fp, buf + (size_t)r * stride, r, n);

	if (height > DVP_LEGACY_PARAM_ROW)
		dump_one_row(fp, buf + (size_t)DVP_LEGACY_PARAM_ROW * stride,
			     DVP_LEGACY_PARAM_ROW, n);
}

const char *dvp_layout_name(enum dvp_pix_layout layout)
{
	switch (layout) {
	case DVP_LAYOUT_NV12:  return "NV12";
	case DVP_LAYOUT_NV21:  return "NV21";
	case DVP_LAYOUT_UYVY:  return "UYVY";
	case DVP_LAYOUT_YUYV:  return "YUYV";
	case DVP_LAYOUT_GREY8: return "GREY8";
	default:               return "UNKNOWN";
	}
}
