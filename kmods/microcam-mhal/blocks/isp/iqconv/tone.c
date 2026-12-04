/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "conv.h"

int iq_api_set_wdr_local(struct iq_ctx *ctx, u32 iso)
{
	static const struct ae_curve gain_curve_a = {
		.points = 3,
		.y = { 0, 128, 255 },
		.x = { 0, 40, 255 },
	};
	static const struct ae_curve gain_curve_b = {
		.points = 3,
		.y = { 0, 138, 255 },
		.x = { 0, 40, 255 },
	};
	const u8 *payload = ctx->api_payloads.wdr;
	bool full_gt_off = get_unaligned_le32(ctx->api_payloads.wdrcurvefull) == 0;
	bool hdr_pipe = ctx->input->pipe == 1;
	unsigned int row, k;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_WDR)) {
		conv_clear_byte(ctx, &TBL_WDRLOC, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 96, row);
		u8 *dst = conv_api_row(ctx, &TBL_WDRLOC, row);
		u32 strength = entry[43];
		u32 dark_lim = (255U - entry[44]) * 16U + 16U;
		u32 bright_lim = (255U - entry[45]) * 16U + 16U;

		dst[0] = 1;
		dst[2] = entry[0];
		dst[0x0c] = (u8)~entry[4];
		dst[0x1a] = entry[62];
		dst[0x20] = hdr_pipe ? 255 : (u8)ae_curve_at(gain_curve_a, strength);
		dst[0x38] = (u8)ae_curve_at(gain_curve_b, strength);
		put_unaligned_le16((u16)min_t(u32, bright_lim, 0xfffU), dst + 0x3a);
		put_unaligned_le16((u16)min_t(u32, dark_lim, 0xfffU), dst + 0x3c);
		dst[0x3e] = entry[8];
		memcpy(dst + 0x48, entry + 46, 16);

		for (k = 0; k < 33; k++)
			put_unaligned_le16((u16)entry[10 + k] << 4, dst + 0x118 + 2 * k);
		memcpy(dst + 0x1de, entry + 63, 33);

		if (full_gt_off) {
			static const struct conv_span gt_spans[] = {
				{ 0x58, 0x58, 31 }, { 0xb8, 0x58, 31 },
				{ 0x78, 0x78, 64 }, { 0xd8, 0xd8, 64 },
			};
			const u8 *preset = conv_file_row(ctx, &TBL_WDRLOC, entry[9]);

			conv_copy_spans(dst, preset, gt_spans, ARRAY_SIZE(gt_spans));
		}
	}
	return 0;
}

static const u8 *wdr_full_entry(const u8 *payload, bool manual, unsigned int row)
{
	return payload + 24 + (manual ? IQ_ISO_ROWS : row) * 228;
}

static void scale_wdr_curve(const u8 *base_curve, const u8 *api_curve,
			    u8 *dst, s32 limit)
{
	unsigned int k;

	for (k = 0; k < 33; k++) {
		s32 denom = k ? (s32)(k * 128U) : 1;
		s32 prod = (s32)get_unaligned_le16(base_curve + 2 * k) *
			   (s32)get_unaligned_le16(api_curve + 2 * k);
		s32 scaled = clamp(prod / denom, 0, limit);

		put_unaligned_le16((u16)scaled, dst + 2 * k);
	}
}

int iq_api_set_wdr_curve(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.wdrcurvefull;
	const u8 *file_row0 = conv_file_row(ctx, &TBL_WDRLOC, 0);
	bool gt_en = get_unaligned_le32(payload + 0) == 1;
	bool c1_en = get_unaligned_le32(payload + 4) == 1;
	bool c2_en = get_unaligned_le32(payload + 8) == 1;
	bool gt_man = get_unaligned_le32(payload + 12) != 0;
	bool c1_man = get_unaligned_le32(payload + 16) != 0;
	bool c2_man = get_unaligned_le32(payload + 20) != 0;
	unsigned int row, k;

	if (conv_blocked(ctx))
		return -1;

	conv_reset_table(ctx, &TBL_WDRLOC);
	iq_api_apply(ctx, IQ_API_WDR, CONV_NO_CASCADE);

	if (gt_en) {
		for (row = 0; row < IQ_ISO_ROWS; row++) {
			const u8 *entry = wdr_full_entry(payload, gt_man, row);
			u8 *dst = conv_api_row(ctx, &TBL_WDRLOC, row);

			memcpy(dst + 0x58, entry, 31);
			memcpy(dst + 0xb8, entry, 31);
			for (k = 0; k < 32; k++) {
				u16 val = min_t(u16, get_unaligned_le16(entry + 0x20 + 2 * k), 0xfffU);

				put_unaligned_le16(val, dst + 0x78 + 2 * k);
				put_unaligned_le16(val, dst + 0xd8 + 2 * k);
			}
		}
	}
	if (c1_en) {
		for (row = 0; row < IQ_ISO_ROWS; row++) {
			const u8 *entry = wdr_full_entry(payload, c1_man, row);
			u8 *dst = conv_api_row(ctx, &TBL_WDRLOC, row);

			scale_wdr_curve(file_row0 + 0x19c, entry + 0x60, dst + 0x19c, 0xfff);
		}
	}
	if (c2_en) {
		for (row = 0; row < IQ_ISO_ROWS; row++) {
			const u8 *entry = wdr_full_entry(payload, c2_man, row);
			u8 *dst = conv_api_row(ctx, &TBL_WDRLOC, row);

			scale_wdr_curve(file_row0 + 0x15a, entry + 0xa2, dst + 0x15a, 0xffff);
		}
	}
	return 0;
}

int iq_api_set_defog(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.defog;
	bool manual = get_unaligned_le32(payload + 4) != 0;
	u8 *scratch_src = ctx->run.defog_source;
	u8 *scratch_work = ctx->run.defog_work;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (iso != CONV_NO_CASCADE)
		iq_api_apply(ctx, IQ_API_GAMMA_YUV, CONV_NO_CASCADE);
	if (conv_bypassed(ctx, IQ_API_DEFOG) || !conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_YUVGAMA, row);
		u32 strength = payload[8 + (manual ? IQ_ISO_ROWS : row)];

		memcpy(scratch_src, dst + 4, 512);
		iq_gamma_effect_lut(ctx, dst + 4, scratch_src, scratch_work, strength, 50, 50);
		dst[0] = 1;
	}
	return 0;
}

int iq_api_set_hdr(struct iq_ctx *ctx, u32 iso)
{
	static const struct conv_span hdr_spans[] = {
		{ 0x58,  4,  4 }, { 0x60,  8, 32 },
		{ 0x8a, 42, 14 }, { 0x9e, 42, 14 },
	};
	const u8 *payload = ctx->api_payloads.hdr;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_HDR, IQ_API_HDR_EX,
			  ctx->api_payloads.hdr_ex, iso);
	if (conv_bypassed(ctx, IQ_API_HDR)) {
		conv_clear_byte(ctx, &TBL_HDR, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 56, row);
		u8 *dst = conv_api_row(ctx, &TBL_HDR, row);

		dst[0] = 1;
		dst[0x12] = entry[0];
		put_unaligned_le16(get_unaligned_le16(entry + 40), dst + 0x5e);
		conv_copy_spans(dst, entry, hdr_spans, ARRAY_SIZE(hdr_spans));
	}
	return 0;
}

int iq_api_set_hdr_extra(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.hdr_ex;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_HDR, IQ_API_HDR,
			  ctx->api_payloads.hdr, iso);
	if (conv_bypassed(ctx, IQ_API_HDR)) {
		conv_clear_byte(ctx, &TBL_HDR, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_HDR, row);

		dst[0] = 1;
		dst[0x0c] = payload[4];
		put_unaligned_le16(get_unaligned_le16(payload + 8), dst + 0x0e);
		dst[0x20] = payload[16];
		dst[0x22] = payload[12];
		dst[0x4e] = payload[17];
		dst[0x52] = payload[19];
		dst[0x54] = payload[18];
		put_unaligned_le16(get_unaligned_le16(payload + 20), dst + 0x82);
		memcpy(dst + 0x84, payload + 22, 6);
		memcpy(dst + 0x98, payload + 22, 6);
	}
	return 0;
}
