/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "conv.h"

enum {
	ALSC_MAX_X = IQ_ALSC_COLUMNS,
	ALSC_MAX_Y = IQ_ALSC_ROWS,
	ALSC_CELLS = ALSC_MAX_X * ALSC_MAX_Y,
	ALSC_HALF_X = 13,
	ALSC_HALF_Y = 8,
};

/*
 * Symmetric cell-width presets for the 27x17 ALSC grid (16 modes).
 * Each entry stores the first half of the axis; the second half mirrors it.
 */
struct alsc_spacing_preset {
	u8 half_x[ALSC_HALF_X];
	u8 half_y[ALSC_HALF_Y];
};

static const struct alsc_spacing_preset alsc_presets[16] = {
	[0]  = { { 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 }, { 4, 4, 4, 4, 4, 4, 4, 4 } },
	[1]  = { { 2, 2, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 8 }, { 4, 4, 4, 4, 4, 4, 4, 4 } },
	[2]  = { { 2, 2, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8 }, { 2, 2, 4, 4, 4, 4, 4, 8 } },
	[3]  = { { 2, 2, 2, 2, 2, 2, 4, 4, 4, 4, 8, 8, 8 }, { 2, 2, 4, 4, 4, 4, 4, 8 } },
	[4]  = { { 2, 2, 2, 2, 2, 2, 2, 2, 4, 8, 8, 8, 8 }, { 2, 2, 2, 2, 4, 4, 8, 8 } },
	[5]  = { { 1, 1, 2, 4, 4, 4, 4, 4, 4, 4, 4, 8, 8 }, { 2, 2, 2, 2, 4, 4, 8, 8 } },
	[6]  = { { 1, 1, 2, 2, 2, 4, 4, 4, 4, 4, 8, 8, 8 }, { 1, 1, 2, 4, 4, 4, 8, 8 } },
	[7]  = { { 1, 1, 2, 2, 2, 2, 2, 4, 4, 8, 8, 8, 8 }, { 1, 1, 2, 4, 4, 4, 8, 8 } },
	[8]  = { { 1, 1, 1, 1, 2, 2, 4, 4, 4, 8, 8, 8, 8 }, { 1, 1, 2, 2, 2, 8, 8, 8 } },
	[9]  = { { 1, 1, 1, 1, 4, 4, 4, 4, 4, 4, 8, 8, 8 }, { 1, 1, 2, 2, 2, 8, 8, 8 } },
	[10] = { { 1, 1, 1, 1, 1, 1, 2, 4, 8, 8, 8, 8, 8 }, { 1, 1, 1, 1, 4, 8, 8, 8 } },
	[11] = { { 1, 1, 1, 1, 1, 1, 2, 4, 4, 4, 8, 8, 16 }, { 1, 1, 1, 1, 4, 8, 8, 8 } },
	[12] = { { 1, 1, 1, 1, 1, 1, 1, 1, 4, 8, 8, 8, 16 }, { 1, 1, 1, 1, 4, 4, 4, 16 } },
	[13] = { { 1, 1, 1, 1, 1, 1, 1, 1, 4, 4, 4, 16, 16 }, { 1, 1, 1, 1, 4, 4, 4, 16 } },
	[14] = { { 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 8, 16, 16 }, { 1, 1, 1, 1, 2, 2, 8, 16 } },
	[15] = { { 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 8, 16, 16 }, { 1, 1, 1, 1, 2, 2, 8, 16 } },
};

static void expand_symmetric(u8 *dst, const u8 *half, unsigned int half_len)
{
	unsigned int i;

	for (i = 0; i < half_len; i++) {
		dst[i] = half[i];
		dst[2 * half_len - 1 - i] = half[i];
	}
}

int iq_api_set_lsc(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.lsc;
	unsigned int ct;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_LSC)) {
		conv_clear_byte(ctx, &TBL_LSC, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (ct = 0; ct < CONV_SHADING_ROWS; ct++) {
		u8 *dst = conv_api_row(ctx, &TBL_LSC, ct);
		unsigned int ch;

		dst[0] = 1;
		put_unaligned_le32(get_unaligned_le32(payload + 4), dst + 4);
		put_unaligned_le16(payload[12], dst + 8);
		put_unaligned_le32(get_unaligned_le32(payload + 8), dst + 12);
		for (ch = 0; ch < 3; ch++)
			memcpy(dst + 0x10 + ch * 64, payload + 0x0e + (ch * 3 + ct) * 64, 64);
	}
	return 0;
}

int iq_api_set_alsc(struct iq_ctx *ctx, u32 iso)
{
	u8 *payload = ctx->api_payloads.alsc;
	u32 enable = get_unaligned_le32(payload);
	/* The grid stays within the API rows' tables: a larger one would run past them. */
	u8 grid_x = min_t(u8, payload[4], ALSC_MAX_X);
	u8 grid_y = min_t(u8, payload[5], ALSC_MAX_Y);
	u8 delta_mode = payload[12];
	u32 adv_en = get_unaligned_le32(payload + 16);
	unsigned int ct, ch, line;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_ALSC) || enable == 0) {
		conv_clear_byte(ctx, &TBL_ALSC, 0);
		return 0;
	}
	if (enable != 1)
		return 0;

	if (!adv_en && grid_x == ALSC_MAX_X && grid_y == ALSC_MAX_Y) {
		const struct alsc_spacing_preset *preset =
			&alsc_presets[delta_mode < ARRAY_SIZE(alsc_presets) ? delta_mode : 0];

		expand_symmetric(payload + 20, preset->half_x, ALSC_HALF_X);
		expand_symmetric(payload + 46, preset->half_y, ALSC_HALF_Y);
	}

	ctx->run.alsc_width = grid_x;
	ctx->run.alsc_height = grid_y;

	for (ct = 0; ct < CONV_SHADING_ROWS; ct++) {
		u8 *dst = conv_api_row(ctx, &TBL_ALSC, ct);

		dst[0] = 1;
		dst[0x0a] = (u8)(grid_x - 1);
		dst[0x0c] = (u8)(grid_y - 1);
		memcpy(dst + 0x14, payload + 20, 52);
		put_unaligned_le16(get_unaligned_le16(payload + 6 + 2 * ct), dst + 0x48);

		for (ch = 0; ch < 3; ch++) {
			const u8 *src = payload + 72 + (ch * CONV_SHADING_ROWS + ct) * ALSC_CELLS * 2;
			u8 *out = dst + 0x4a + ch * ALSC_CELLS * 2;

			for (line = 0; line < grid_y; line++)
				memcpy(out + line * grid_x * 2, src + line * ALSC_MAX_X * 2, grid_x * 2);
		}
	}
	return 0;
}
