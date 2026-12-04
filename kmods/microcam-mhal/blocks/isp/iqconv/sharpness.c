/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "conv.h"

static void prepare_yee_pair(struct iq_ctx *ctx, enum iq_api_slot partner_slot,
			     const u8 *partner_payload, u32 iso)
{
	if (conv_bypassed(ctx, partner_slot) || conv_enabled(partner_payload)) {
		if (iso != CONV_NO_CASCADE)
			iq_api_apply(ctx, partner_slot, CONV_NO_CASCADE);
	} else {
		conv_reset_table(ctx, &TBL_YEE);
		iq_api_apply(ctx, IQ_API_DUMMY_EX, CONV_NO_CASCADE);
	}
}

static void fill_yee_row(const u8 *entry, u8 *dst)
{
	static const struct conv_span yee_spans[] = {
		{ 0x0be, 0xba, 16 }, { 0x0f8, 0x4c, 32 }, { 0x118, 0x0c, 32 },
		{ 0x16a, 0xa8, 18 }, { 0x190, 0xca,  9 }, { 0x1a0, 0xd3,  7 },
		{ 0x1b4, 0xe3, 16 }, { 0x1c4, 0xda,  9 }, { 0x1ce, 0xda,  9 },
		{ 0x1f2, 0xfe, 14 }, { 0x200, 0xfe, 34 },
		{ 0x24e, 0x6c, 32 }, { 0x26e, 0x2c, 32 },
	};
	u32 over_gain = entry[0xf3];
	u32 under_gain = entry[0xf4];
	unsigned int k;

	dst[0x56] = 1;
	dst[0x6a] = entry[3];
	dst[0x6c] = entry[0];
	dst[0x6e] = entry[4];
	dst[0x70] = entry[1];
	dst[0x76] = entry[9];
	dst[0x78] = entry[6];
	dst[0x7a] = entry[10];
	dst[0x7c] = entry[7];
	dst[0x7e] = entry[5];
	dst[0x80] = entry[2];
	dst[0x84] = entry[11];
	dst[0x86] = entry[8];

	/* Swap edge states 0 and 1 between API order and register order. */
	put_unaligned_le16(get_unaligned_le16(entry + 0x94), dst + 0x138);
	put_unaligned_le16(get_unaligned_le16(entry + 0x92), dst + 0x13a);
	put_unaligned_le16(get_unaligned_le16(entry + 0x96), dst + 0x13c);
	put_unaligned_le16(get_unaligned_le16(entry + 0x8e), dst + 0x13e);
	put_unaligned_le16(get_unaligned_le16(entry + 0x8c), dst + 0x140);
	put_unaligned_le16(get_unaligned_le16(entry + 0x90), dst + 0x142);

	for (k = 0; k < 16; k++)
		put_unaligned_le16(entry[0x98 + k], dst + 0x14a + 2 * k);

	for (k = 0; k < 9; k++) {
		u32 scale = entry[0xf5 + k];

		dst[0x1d8 + k] = min_t(u32, (scale * over_gain) >> 6, 255U);
		dst[0x1e2 + k] = min_t(u32, (scale * under_gain) >> 6, 255U);
	}

	conv_copy_spans(dst, entry, yee_spans, ARRAY_SIZE(yee_spans));
}

int iq_api_set_yee(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.sharpness;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	prepare_yee_pair(ctx, IQ_API_SHARPNESS_EX, ctx->api_payloads.sharpness_ex, iso);
	if (conv_bypassed(ctx, IQ_API_SHARPNESS)) {
		conv_clear_byte(ctx, &TBL_YEE, 0x56);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++)
		fill_yee_row(conv_pick_iso(payload, 288, row),
			     conv_api_row(ctx, &TBL_YEE, row));
	return 0;
}

int iq_api_set_yee_extra(struct iq_ctx *ctx, u32 iso)
{
	static const struct conv_span yee_ex_spans[] = {
		{ 0x012, 0x40, 26 }, { 0x064, 0x2d,  6 }, { 0x09c, 0x06, 16 },
		{ 0x0ac, 0x1d, 16 }, { 0x0d4, 0x16,  7 }, { 0x0e2, 0x16,  7 },
		{ 0x19a, 0x34,  6 }, { 0x1ec, 0x3a,  6 },
	};
	const u8 *payload = ctx->api_payloads.sharpness_ex;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	prepare_yee_pair(ctx, IQ_API_SHARPNESS, ctx->api_payloads.sharpness, iso);
	if (conv_bypassed(ctx, IQ_API_SHARPNESS)) {
		conv_clear_byte(ctx, &TBL_YEE, 0x56);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 92, row);
		u8 *dst = conv_api_row(ctx, &TBL_YEE, row);

		dst[0x56] = 1;
		dst[0x5a] = entry[0];
		dst[0xea] = entry[4];
		dst[0xec] = entry[4];
		dst[0xee] = entry[4];
		dst[0xf0] = entry[0x33];
		conv_copy_spans(dst, entry, yee_ex_spans, ARRAY_SIZE(yee_ex_spans));
	}
	return 0;
}

int iq_api_set_test_pattern(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.dummy;
	bool manual = get_unaligned_le32(payload + 4) != 0;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;

	if (conv_enabled(payload)) {
		if (get_unaligned_le32(payload + 8) == 1)
			pr_info("iq: dummy slot enabled (%s), active fields: 3DNR AE trim and BNR weight count\n",
				manual ? "manual" : "auto");

		for (row = 0; row < IQ_ISO_ROWS; row++) {
			const u8 *entry = payload + 12 + (manual ? IQ_ISO_ROWS : row) * 1540;
			u8 *dst = conv_api_row(ctx, &TBL_BNR, row);
			const u8 *src = conv_file_row(ctx, &TBL_BNR, row);
			s16 weight = (s16)get_unaligned_le16(entry + 1536);

			if (weight == -1) {
				memcpy(dst + 0x0e, src + 0x0e, 4);
			} else {
				u16 value = weight == 255 ? 256 : (u16)clamp_t(int, weight, 0, 256);

				put_unaligned_le16(value, dst + 0x0e);
				put_unaligned_le16(value, dst + 0x10);
			}
		}
	} else {
		for (row = 0; row < IQ_ISO_ROWS; row++) {
			u8 *dst = conv_api_row(ctx, &TBL_BNR, row);
			const u8 *src = conv_file_row(ctx, &TBL_BNR, row);

			memcpy(dst + 0x0e, src + 0x0e, 4);
		}
	}

	ctx->run.methods.trigger(ctx, 4, IQ_BNR);
	return 0;
}

static void restore_yee_state_bytes(struct iq_ctx *ctx)
{
	unsigned int row;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_YEE, row);
		const u8 *src = conv_file_row(ctx, &TBL_YEE, row);

		dst[0xf2] = src[0xf2];
		dst[0xf4] = src[0xf4];
		dst[0xf6] = src[0xf6];
	}
}

int iq_api_set_test_pattern_extra(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.dummy_ex;
	u8 *effect = ctx->api_payloads.effect;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;

	if (conv_enabled(payload)) {
		s16 cor = (s16)get_unaligned_le16(payload + 8);
		s16 gain = (s16)get_unaligned_le16(payload + 10);
		s16 shift = (s16)get_unaligned_le16(payload + 12);
		s16 eff_en = (s16)get_unaligned_le16(payload + 520);
		s16 eff_style = (s16)get_unaligned_le16(payload + 522);
		s16 eff_level = (s16)get_unaligned_le16(payload + 524);

		if (get_unaligned_le32(payload + 4) == 1)
			pr_info("iq: dummy-ex active, overriding sharpness state and effect settings\n");

		if (cor == -1) {
			restore_yee_state_bytes(ctx);
		} else {
			u8 c_val = (u8)clamp_t(int, cor, 0, 255);
			u8 g_val = (u8)clamp_t(int, gain, 0, 7);
			u8 s_val = (u8)clamp_t(int, shift, 0, 3);

			for (row = 0; row < IQ_ISO_ROWS; row++) {
				u8 *dst = conv_api_row(ctx, &TBL_YEE, row);

				dst[0xf2] = c_val;
				dst[0xf4] = g_val;
				dst[0xf6] = s_val;
			}
		}

		if (eff_en == -1) {
			put_unaligned_le32(0, effect);
		} else {
			put_unaligned_le32(eff_en > 0 ? 1 : 0, effect);
			put_unaligned_le32((u32)clamp_t(int, eff_style, 0, 8), effect + 4);
			effect[8] = (u8)clamp_t(int, eff_level, 0, 100);
		}
	} else {
		restore_yee_state_bytes(ctx);
		put_unaligned_le32(0, effect);
	}

	iq_api_set_effect(ctx, iso);
	ctx->run.methods.trigger(ctx, 4, IQ_YEE);
	return 0;
}
