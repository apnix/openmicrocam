/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "conv.h"

static int convert_black_level(struct iq_ctx *ctx, enum iq_api_slot slot,
			       const u8 *payload, const struct conv_table *tbl)
{
	unsigned int row, ch;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, slot)) {
		conv_clear_byte(ctx, tbl, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 8, row);
		u8 *dst = conv_api_row(ctx, tbl, row);

		dst[0] = 1;
		for (ch = 0; ch < 4; ch++) {
			u16 level = get_unaligned_le16(entry + 2 * ch);
			u32 span = level < 65535U ? 65535U - level : 1U;
			u16 gain = (u16)((1024U * 65535U + span - 1U) / span);

			put_unaligned_le16(level, dst + 4 + 2 * ch);
			put_unaligned_le16(gain, dst + 12 + 2 * ch);
		}
	}
	return 0;
}

int iq_api_set_obc(struct iq_ctx *ctx, u32 iso)
{
	return convert_black_level(ctx, IQ_API_OBC, ctx->api_payloads.blacklevel, &TBL_OBC);
}

int iq_api_set_obc_p1(struct iq_ctx *ctx, u32 iso)
{
	return convert_black_level(ctx, IQ_API_OBC_P1, ctx->api_payloads.blacklevel_p1, &TBL_OBC_P1);
}

int iq_api_set_ge(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.crosstalk;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_CROSSTALK)) {
		conv_clear_byte(ctx, &TBL_ANTICT, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 20, row);
		u8 *dst = conv_api_row(ctx, &TBL_ANTICT, row);

		dst[0] = 1;
		put_unaligned_le16(entry[16], dst + 6);
		dst[8] = (u8)(31 - entry[0]);
		put_unaligned_le16(get_unaligned_le16(entry + 18), dst + 10);
		memcpy(dst + 14, entry + 1, 15);
	}
	return 0;
}

static void fill_u16_span(u8 *dst, u16 value, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		put_unaligned_le16(value, dst + 2 * i);
}

static void compute_piecewise_slopes(const u8 *knots_x, const u8 *knots_y,
				     s32 origin_y, u8 *slopes_out)
{
	unsigned int seg;

	for (seg = 0; seg < 6; seg++) {
		s32 x0 = seg ? get_unaligned_le16(knots_x + 2 * (seg - 1)) : 0;
		s32 x1 = seg < 5 ? get_unaligned_le16(knots_x + 2 * seg) : 4095;
		s32 y0 = seg ? get_unaligned_le16(knots_y + 2 * (seg - 1)) : origin_y;
		s32 y1 = get_unaligned_le16(knots_y + 2 * seg);
		s32 dx = x1 - x0;
		s16 slope = dx ? (s16)(((y1 - y0) * 1024) / dx) : 0;

		put_unaligned_le16((u16)slope, slopes_out + 2 * seg);
	}
}

int iq_api_set_dpc(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.dynamicdp;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_DPC, IQ_API_DPC_CLUSTER,
			  ctx->api_payloads.dynamicdp_cluster, iso);
	if (conv_bypassed(ctx, IQ_API_DPC)) {
		conv_clear_byte(ctx, &TBL_DPC, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 44, row);
		u8 *dst = conv_api_row(ctx, &TBL_DPC, row);
		u16 thd = min_t(u32, get_unaligned_le16(entry + 14) * 16U, 0xfffU);
		u16 hot_comp = min_t(u32, get_unaligned_le16(entry + 4) * 16U, 0xfffU);
		u16 dark_comp = min_t(u32, get_unaligned_le16(entry + 12) * 16U, 0xfffU);

		dst[0] = 1;
		dst[6] = entry[0];
		dst[8] = entry[8];
		dst[10] = entry[16] != 0;
		fill_u16_span(dst + 0x0c, thd, 4);
		fill_u16_span(dst + 0x24, hot_comp, 5);
		fill_u16_span(dst + 0x2e, dark_comp, 5);
		memcpy(dst + 0x42, entry + 20, 10);
		compute_piecewise_slopes(dst + 0x38, entry + 20, 0, dst + 0x4c);
		memcpy(dst + 0x62, entry + 32, 10);
		compute_piecewise_slopes(dst + 0x58, entry + 32, 1024, dst + 0x6c);
	}
	return 0;
}

int iq_api_set_dpc_cluster(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.dynamicdp_cluster;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_DPC, IQ_API_DPC,
			  ctx->api_payloads.dynamicdp, iso);
	if (conv_bypassed(ctx, IQ_API_DPC)) {
		conv_clear_byte(ctx, &TBL_DPC, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 68, row);
		u8 *dst = conv_api_row(ctx, &TBL_DPC, row);

		dst[0] = 1;
		dst[4] = entry[0];
		dst[0x14] = entry[6];
		put_unaligned_le16(get_unaligned_le16(entry + 4), dst + 0x16);
		dst[0x78] = entry[8];
		dst[0x7a] = entry[12];
		dst[0x7c] = entry[16];
		dst[0x7e] = entry[20];
		dst[0x80] = entry[24];
		dst[0x82] = entry[28];
		memcpy(dst + 0x8a, entry + 32, 36);
	}
	return 0;
}

int iq_api_set_rgbir(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.rgbir;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_RGBIR)) {
		conv_clear_byte(ctx, &TBL_RGBIR, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 44, row);
		u8 *dst = conv_api_row(ctx, &TBL_RGBIR, row);

		dst[0] = 1;
		dst[2] = entry[0];
		dst[6] = entry[4];
		memcpy(dst + 0x12, entry + 8, 36);
	}
	return 0;
}

int iq_api_set_demosaic(struct iq_ctx *ctx, u32 iso)
{
	static const u8 high_kernel[8] = { 0, 2, 4, 8, 4, 2, 0, 0 };
	static const u8 mid_kernel[8]  = { 0, 12, 16, 16, 12, 8, 4, 0 };
	const u8 *payload = ctx->api_payloads.demosaic;
	unsigned int row, tap;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_DM, IQ_API_FALSE_COLOR,
			  ctx->api_payloads.antifalsecolor, iso);
	if (conv_bypassed(ctx, IQ_API_DEMOSAIC)) {
		conv_clear_byte(ctx, &TBL_DM, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 24, row);
		u8 *dst = conv_api_row(ctx, &TBL_DM, row);

		dst[0] = 1;
		dst[4] = entry[12];
		dst[6] = entry[12];
		dst[8] = entry[4];
		dst[10] = entry[0];
		dst[0x12] = entry[1];
		dst[0x14] = entry[2];
		dst[0x16] = entry[16];
		dst[0x18] = entry[21];
		dst[0x1a] = entry[20];
		dst[0x4c] = entry[8];
		dst[0x4e] = entry[9];
		for (tap = 0; tap < 8; tap++) {
			u8 h_val = min_t(u32, (high_kernel[tap] * entry[22]) >> 2, 63U);
			u8 m_val = min_t(u32, (mid_kernel[tap] * entry[23]) >> 2, 63U);

			dst[0x24 + tap] = h_val;
			dst[0x2c + tap] = h_val;
			dst[0x3c + tap] = m_val;
			dst[0x44 + tap] = m_val;
		}
	}
	return 0;
}

int iq_api_set_pfc(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.pfc;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_PFC, IQ_API_PFC_EX,
			  ctx->api_payloads.pfc_ex, iso);
	if (conv_bypassed(ctx, IQ_API_PFC)) {
		conv_clear_byte(ctx, &TBL_PFC, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 23, row);
		u8 *dst = conv_api_row(ctx, &TBL_PFC, row);
		u32 s0 = entry[12];
		u32 s1 = entry[13];

		dst[0] = 1;
		dst[0x22] = min_t(u32, s1 + 6, 31U);
		dst[0x23] = min_t(u32, s1 + 3, 31U);
		dst[0x24] = min_t(u32, s1, 31U);
		dst[0x26] = min_t(u32, s0 + 4, 31U);
		dst[0x27] = min_t(u32, s0 + 2, 31U);
		dst[0x28] = min_t(u32, s0, 31U);
		memcpy(dst + 0x3e, entry + 3, 8);
		dst[0x46] = entry[14];
		memcpy(dst + 0x50, entry + 15, 8);
		dst[0x5a] = entry[11];
		dst[0x5c] = entry[0];
		dst[0x5e] = entry[1];
		dst[0x60] = entry[2];
	}
	return 0;
}

int iq_api_set_pfc_extra(struct iq_ctx *ctx, u32 iso)
{
	static const u8 sat_curves[4][7] = {
		{ 3, 3, 4, 5, 6, 7, 7 },
		{ 4, 4, 5, 6, 7, 8, 8 },
		{ 2, 2, 3, 4, 5, 6, 7 },
		{ 3, 3, 4, 5, 6, 7, 8 },
	};
	const u8 *payload = ctx->api_payloads.pfc_ex;
	u8 mask_sel = payload[12];
	u32 amp_en = get_unaligned_le32(payload + 16);
	const u8 *curve = sat_curves[0];
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_PFC, IQ_API_PFC,
			  ctx->api_payloads.pfc, iso);
	if (conv_bypassed(ctx, IQ_API_PFC)) {
		conv_clear_byte(ctx, &TBL_PFC, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	if (mask_sel <= 1 && amp_en <= 1)
		curve = sat_curves[mask_sel * 2 + amp_en];

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_PFC, row);

		dst[0] = 1;
		dst[4] = (u8)amp_en;
		dst[6] = payload[4];
		dst[0x20] = mask_sel;
		memcpy(dst + 0x2a, payload + 20, 12);
		memcpy(dst + 0x48, curve, 7);
		dst[0x62] = payload[8];
	}
	return 0;
}
