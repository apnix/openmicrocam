/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/kernel.h>
#include <linux/string.h>
#include "iqapi.h"

/* Context offsets of IP tables written by colour/effect converters. */
#define OFF_CCM_SAT_ROWS     offsetof(struct iq_ctx, ccm_percent)
#define OFF_HSV_UNIT_TBL     offsetof(struct iq_ctx, hsv_neutral)
#define OFF_DM_FILE_TBL      offsetof(struct iq_ctx, file.dm)
#define OFF_DM_API_TBL       offsetof(struct iq_ctx, api.dm)
#define OFF_CCM_API_TBL      offsetof(struct iq_ctx, api.ccm)
#define OFF_HSV_API_TBL      offsetof(struct iq_ctx, api.hsv)
#define OFF_R2Y_API_ROW      offsetof(struct iq_ctx, api.r2y)
#define OFF_ADJUV_API_TBL    offsetof(struct iq_ctx, api.adjuv)
#define OFF_YCUVM10_API_TBL  offsetof(struct iq_ctx, api.ycuvm10)
#define OFF_COLORTRANS_ROW   offsetof(struct iq_ctx, api.colortrans)
#define OFF_CTG_FLAG         offsetof(struct iq_ctx, color_to_gray)

#define STRIDE_DM            0x6cu
#define STRIDE_CCM           0x3cu
#define STRIDE_HSV           0x34u
#define STRIDE_ADJUV         0x50u
#define STRIDE_YCUVM10       0x0eu

#define ADJUV_SHIFT_ERROR    256

static void ccm_update_sums(u8 *matrix12)
{
	u32 r;

	for (r = 0; r < 3; r++) {
		u8 *p = matrix12 + r * 8;
		s32 total = iq_sign13(get_unaligned_le16(p)) +
			    iq_sign13(get_unaligned_le16(p + 2)) +
			    iq_sign13(get_unaligned_le16(p + 4));

		put_unaligned_le16((u16)total, p + 6);
	}
}

static void ccm_copy_matrix3x3(u8 *dst9, const u8 *src12, bool identity)
{
	static const u16 eye[9] = { 1024, 0, 0, 0, 1024, 0, 0, 0, 1024 };
	u32 r, c;

	if (identity) {
		for (r = 0; r < 9; r++)
			put_unaligned_le16(eye[r], dst9 + r * 2);
		return;
	}
	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			put_unaligned_le16(get_unaligned_le16(src12 + r * 8 + c * 2),
					   dst9 + (r * 3 + c) * 2);
}

int iq_api_set_ccm(struct iq_ctx *ctx, u32 iso)
{
	u8 *ccm = ctx->api_payloads.ccm;
	u8 *api_tbl = iq_mut(ctx, OFF_CCM_API_TBL);
	u8 *sat_out = iq_mut(ctx, OFF_CCM_SAT_ROWS);
	u32 enable = get_unaligned_le32(ccm);
	u32 manual = get_unaligned_le32(ccm + 4);
	u32 iso_act = get_unaligned_le32(ccm + 8);
	u32 i;

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_CCM] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++)
			api_tbl[i * STRIDE_CCM] = 0;
		return 0;
	}

	/* Refresh the display row-sum columns even when the API is disabled. */
	for (i = 0; i < IQ_ISO_ROWS; i++)
		ccm_update_sums(ccm + 14 + i * 28);
	ccm_update_sums(ccm + 460);

	if (enable != 1)
		return 0;

	for (i = 0; i < IQ_ISO_ROWS; i++) {
		u8 *row = api_tbl + i * STRIDE_CCM;

		row[0] = 1;
		put_unaligned_le16(0x0100, row + 0x18);
		if (manual == 1) {
			ccm_copy_matrix3x3(row + 6, ccm + 460, false);
			sat_out[i] = ccm[484];
		} else {
			const u8 *entry = ccm + 12 + i * 28;
			bool night_unit = (iso_act == 1 && ctx->index.mode == 1);

			ccm_copy_matrix3x3(row + 6, entry + 2, night_unit);
			/* Preserve the 0x3e CCT stride written into the CCM table. */
			put_unaligned_le16(get_unaligned_le16(entry),
					   api_tbl + 0x1a + i * (STRIDE_CCM + 2));
			sat_out[i] = entry[26];
		}
	}
	return 0;
}

static u8 encode_hsv_hue(s16 hue)
{
	s32 clamped = clamp_t(s32, hue, -64, 64);

	return clamped < 0 ? (u8)(0x80 | (-clamped)) : (u8)clamped;
}

static void hsv_pack_entry(u8 *primary_row, u8 *unit_row, const u8 *entry)
{
	u32 k;

	primary_row[0] = 1;
	for (k = 0; k < 24; k++) {
		s16 h1 = (s16)get_unaligned_le16(entry + k * 2);
		u16 s1 = get_unaligned_le16(entry + 48 + k * 2);
		s16 h2 = (s16)get_unaligned_le16(entry + 192 + k * 2);
		u16 s2 = get_unaligned_le16(entry + 240 + k * 2);

		primary_row[2 + k] = encode_hsv_hue(h1);
		primary_row[0x1a + k] = (u8)min_t(u16, s1, 255);
		unit_row[2 + k] = encode_hsv_hue(h2);
		unit_row[0x1a + k] = (u8)min_t(u16, s2, 255);
	}
}

int iq_api_set_hsv(struct iq_ctx *ctx, u32 iso)
{
	const u8 *hsv = ctx->api_payloads.hsv;
	u8 *primary = iq_mut(ctx, OFF_HSV_API_TBL);
	u8 *unit = iq_mut(ctx, OFF_HSV_UNIT_TBL);
	u32 enable = get_unaligned_le32(hsv);
	u32 manual = get_unaligned_le32(hsv + 4);
	u32 i;

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_HSV] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++)
			primary[i * STRIDE_HSV] = 0;
		return 0;
	}
	if (enable != 1)
		return 0;

	for (i = 0; i < IQ_ISO_ROWS; i++) {
		const u8 *entry = manual == 1 ? (hsv + 4648) : (hsv + 8 + i * 290);

		hsv_pack_entry(primary + i * STRIDE_HSV, unit + i * STRIDE_HSV, entry);
	}
	return 0;
}

int iq_api_set_ycuvm10(struct iq_ctx *ctx, u32 iso)
{
	const u8 *sat = ctx->api_payloads.saturation;
	u8 *tbl = iq_mut(ctx, OFF_YCUVM10_API_TBL);
	u32 enable = get_unaligned_le32(sat);
	u32 manual = get_unaligned_le32(sat + 4);
	u32 i;

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_SATURATION] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++)
			tbl[i * STRIDE_YCUVM10] = 0;
		return 0;
	}
	if (enable != 1)
		return 0;

	for (i = 0; i < IQ_ISO_ROWS; i++) {
		u8 *row = tbl + i * STRIDE_YCUVM10;
		u8 gain = manual == 1 ? sat[392] : sat[8 + i * 24];

		row[0] = 1;
		row[8] = gain;
		row[9] = 0;
		row[10] = 0;
		row[11] = gain;
	}
	return 0;
}

static bool adjuv_shifts_valid(const u8 sft[5])
{
	u32 sum4 = (1u << sft[0]) + (1u << sft[1]) + (1u << sft[2]) + (1u << sft[3]);
	u32 sum5 = sum4 + (1u << sft[4]);

	return sum4 <= 255 && sum5 >= 256;
}

static bool adjuv_entry_valid(const u8 *entry)
{
	return adjuv_shifts_valid(entry + 1) && adjuv_shifts_valid(entry + 12);
}

int iq_api_set_adjuv(struct iq_ctx *ctx, u32 iso)
{
	const u8 *sat = ctx->api_payloads.saturation;
	u8 *tbl = iq_mut(ctx, OFF_ADJUV_API_TBL);
	u32 enable = get_unaligned_le32(sat);
	u32 manual = get_unaligned_le32(sat + 4);
	u32 i;

	if (iq_api_blocked(ctx))
		return -1;
	tbl[2] = 0;
	if (ctx->api_bypass[IQ_API_SATURATION] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++) {
			u8 *row = tbl + i * STRIDE_ADJUV;

			row[0] = 0;
			row[4] = 0;
		}
		return 0;
	}
	if (enable != 1)
		return 0;

	for (i = 0; i < IQ_ISO_ROWS; i++)
		if (!adjuv_entry_valid(sat + 8 + i * 24))
			return ADJUV_SHIFT_ERROR;
	if (!adjuv_entry_valid(sat + 392))
		return ADJUV_SHIFT_ERROR;

	for (i = 0; i < IQ_ISO_ROWS; i++) {
		const u8 *entry = manual == 1 ? (sat + 392) : (sat + 8 + i * 24);
		u8 *row = tbl + i * STRIDE_ADJUV;

		row[0] = 1;
		row[4] = 1;
		memcpy(row + 0x0c, entry + 1, 5);
		memcpy(row + 0x12, entry + 12, 5);
		memcpy(row + 0x24, entry + 6, 6);
		memcpy(row + 0x2a, entry + 6, 6);
		memcpy(row + 0x30, entry + 17, 6);
		memcpy(row + 0x36, entry + 17, 6);
		memset(row + 0x48, entry[23], 6);
	}
	return 0;
}

int iq_api_set_ctg(struct iq_ctx *ctx, u32 iso)
{
	u8 *flag = iq_mut(ctx, OFF_CTG_FLAG);

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_GRAY] == 1) {
		*flag = 0;
		return 0;
	}
	*flag = (ctx->api_payloads.colortogray == 1) ? 1 : 0;
	return 0;
}

int iq_api_set_r2y(struct iq_ctx *ctx, u32 iso)
{
	const u8 *r2y = ctx->api_payloads.r2y;
	u8 *row = iq_mut(ctx, OFF_R2Y_API_ROW);
	u32 enable = get_unaligned_le32(r2y);

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_R2Y] == 1) {
		row[0] = 0;
		return 0;
	}
	if (enable != 1)
		return 0;

	row[0] = 1;
	memcpy(row + 2, r2y + 4, 18);
	put_unaligned_le16(r2y[22], row + 0x14);
	return 0;
}

int iq_api_set_colortrans(struct iq_ctx *ctx, u32 iso)
{
	/* Full-range BT.601 YUV-to-RGB matrix (Q8), prepended to the RGB-to-YUV input. */
	static const s32 yuv_to_rgb[3][3] = {
		{ 256,   0,  359 },
		{ 256, -88, -183 },
		{ 256, 453,    0 },
	};
	const u8 *ct = ctx->api_payloads.colortrans;
	u8 *row = iq_mut(ctx, OFF_COLORTRANS_ROW);
	u32 enable = get_unaligned_le32(ct);
	s32 m[3][3];
	u32 r, c, k;

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_COLORTRANS] == 1) {
		row[0] = 0;
		return 0;
	}
	if (enable != 1)
		return 0;

	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			m[r][c] = iq_sign_extend_10(get_unaligned_le16(ct + 10 + (r * 3 + c) * 2), 0x1ff);

	row[0] = 1;
	for (r = 0; r < 3; r++) {
		for (c = 0; c < 3; c++) {
			s64 sum = 0;
			s32 coeff;

			for (k = 0; k < 3; k++)
				sum += iq_round_shift((s64)m[r][k] * yuv_to_rgb[k][c], 8);
			coeff = iq_to_s13((s32)sum);
			put_unaligned_le16((u16)coeff, row + 6 + (r * 3 + c) * 2);
		}
	}
	put_unaligned_le16(get_unaligned_le16(ct + 4), row + 0x18);
	put_unaligned_le16(get_unaligned_le16(ct + 6), row + 0x1a);
	put_unaligned_le16(get_unaligned_le16(ct + 8), row + 0x1c);
	return 0;
}

int iq_api_set_effect(struct iq_ctx *ctx, u32 iso)
{
	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_EFFECT] == 1)
		put_unaligned_le32(0, ctx->api_payloads.effect);
	ctx->run.methods.trigger(ctx, 1, IQ_IP_COUNT);
	return 0;
}

int iq_api_set_temperature(struct iq_ctx *ctx, u32 iso)
{
	ctx->run.methods.trigger(ctx, 1, IQ_IP_COUNT);
	return 0;
}

int iq_api_set_false_color(struct iq_ctx *ctx, u32 iso)
{
	const u8 *fc = ctx->api_payloads.antifalsecolor;
	u8 *tbl = iq_mut(ctx, OFF_DM_API_TBL);
	u32 enable = get_unaligned_le32(fc);
	u32 manual = get_unaligned_le32(fc + 4);
	u32 dm_active = get_unaligned_le32(ctx->api_payloads.demosaic) == 1 ||
			ctx->api_bypass[IQ_API_DEMOSAIC] == 1;
	u32 i;

	if (iq_api_blocked(ctx))
		return -1;

	if (dm_active) {
		if (iso != 0xffu)
			iq_api_set_demosaic(ctx, 0xffu);
	} else {
		memcpy(tbl, iq_ro(ctx, OFF_DM_FILE_TBL), IQ_ISO_ROWS * STRIDE_DM);
	}

	if (ctx->api_bypass[IQ_API_FALSE_COLOR] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++)
			tbl[i * STRIDE_DM + 2] = 0;
		return 0;
	}
	if (enable != 1)
		return 0;

	for (i = 0; i < IQ_ISO_ROWS; i++) {
		const u8 *entry = manual == 1 ? (fc + 136) : (fc + 8 + i * 8);
		u8 *row = tbl + i * STRIDE_DM;

		row[2] = 1;
		row[0x0a] = get_unaligned_le32(entry) ? 3 : 0;
		row[0x50] = entry[4];
		row[0x56] = entry[5];
		row[0x5a] = entry[6];
	}
	return 0;
}
