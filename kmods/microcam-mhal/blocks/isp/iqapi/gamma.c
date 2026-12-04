/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/kernel.h>
#include <linux/string.h>
#include "iqapi.h"

#define OFF_GAMMA_FILE_TBL     offsetof(struct iq_ctx, file.gamma_rgb)
#define OFF_GAMMA_API_TBL      offsetof(struct iq_ctx, api.gamma_rgb)
#define OFF_GAMMA_LEVELS_CACHE offsetof(struct iq_ctx, gamma_levels)
#define OFF_YUVGAMMA_FILE_TBL  offsetof(struct iq_ctx, file.gamma_yuv)
#define OFF_YUVGAMMA_API_TBL   offsetof(struct iq_ctx, api.gamma_yuv)

#define STRIDE_GAMMA           0x608u
#define STRIDE_YUVGAMMA        0x40eu
#define GAMMA_LUT_ENTRIES      256u
#define GAMMA_LUT_BYTES        (GAMMA_LUT_ENTRIES * sizeof(u16))
#define YUV_CHROMA_ENTRIES     128u

static void gamma_blend_adaptive(u8 *row, const u8 *agm, u16 weight_raw)
{
	u16 w = (u16)(weight_raw - 1u);
	const u8 *bt = agm + 4;
	const u8 *dt = agm + 516;
	u32 ch, k;

	if (w == 0x200u)
		return;

	for (ch = 0; ch < 3; ch++) {
		u8 *lut = row + 2 + ch * GAMMA_LUT_BYTES;

		for (k = 0; k < GAMMA_LUT_ENTRIES; k++) {
			s32 v = get_unaligned_le16(lut + k * 2);
			s32 res;

			if (w < 0x200u) {
				s32 b = get_unaligned_le16(bt + k * 2);

				res = ((s32)w * v + (s32)(0x200u - w) * b) >> 9;
			} else {
				s32 d = get_unaligned_le16(dt + k * 2);

				res = ((s32)(0x400u - w) * v + (s32)(w - 0x200u) * d) >> 9;
			}
			put_unaligned_le16((u16)res, lut + k * 2);
		}
	}
}

static u32 resolve_level(const struct iq_api_level *lvl, u32 row)
{
	if (lvl->enable != 1)
		return 50;
	return lvl->mode == 1 ? lvl->manual : lvl->automatic[row];
}

int iq_api_set_gamma_rgb(struct iq_ctx *ctx, u32 iso)
{
	const struct iq_api_payloads *p = &ctx->api_payloads;
	const struct iq_api_gamma *gam = &p->gamma;
	u8 *tbl = iq_mut(ctx, OFF_GAMMA_API_TBL);
	u32 *lvl_cache = (u32 *)iq_mut(ctx, OFF_GAMMA_LEVELS_CACHE);
	bool any_level;
	u16 work[GAMMA_LUT_ENTRIES];
	u32 i;

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_GAMMA] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++)
			tbl[i * STRIDE_GAMMA] = 0;
		return 0;
	}

	if (gam->enable == 1) {
		bool adapt = get_unaligned_le32(p->adaptivegamma) == 1;
		u16 weight = ctx->input->gamma_weight;

		for (i = 0; i < IQ_ISO_ROWS; i++) {
			const struct iq_gamma_row *src =
				gam->mode == 1 ? &gam->manual : &gam->automatic[i];
			u8 *row = tbl + i * STRIDE_GAMMA;

			row[0] = 1;
			memcpy(row + 2, src->r, GAMMA_LUT_BYTES);
			memcpy(row + 0x202, src->g, GAMMA_LUT_BYTES);
			memcpy(row + 0x402, src->b, GAMMA_LUT_BYTES);
			if (adapt)
				gamma_blend_adaptive(row, p->adaptivegamma, weight);
		}
	} else {
		memcpy(tbl, iq_ro(ctx, OFF_GAMMA_FILE_TBL), IQ_ISO_ROWS * STRIDE_GAMMA);
	}

	any_level = p->brightness.enable == 1 || p->lightness.enable == 1 || p->contrast.enable == 1;
	if (any_level) {
		for (i = 0; i < IQ_ISO_ROWS; i++) {
			u32 bri = resolve_level(&p->brightness, i);
			u32 lig = resolve_level(&p->lightness, i);
			u32 con = resolve_level(&p->contrast, i);
			u32 eff_bri = ctx->api_bypass[IQ_API_BRIGHTNESS] == 1 ? 50 : bri;
			u32 eff_lig = ctx->api_bypass[IQ_API_LIGHTNESS] == 1 ? 50 : lig;
			u32 eff_con = ctx->api_bypass[IQ_API_CONTRAST] == 1 ? 50 : con;
			u8 *row = tbl + i * STRIDE_GAMMA;

			lvl_cache[i] = bri;
			lvl_cache[IQ_ISO_ROWS + i] = lig;
			lvl_cache[2 * IQ_ISO_ROWS + i] = con;
			/* iq_gamma_effect_lut takes (brightness, lightness, contrast). */
			iq_gamma_effect_lut(ctx, row + 2, row + 0x202, work, eff_bri, eff_lig, eff_con);
		}
	}

	for (i = 0; i < IQ_ISO_ROWS; i++) {
		u8 *row = tbl + i * STRIDE_GAMMA;

		memcpy(row + 0x202, row + 2, GAMMA_LUT_BYTES);
		memcpy(row + 0x402, row + 2, GAMMA_LUT_BYTES);
	}
	return 0;
}

int iq_api_set_gamma_yuv(struct iq_ctx *ctx, u32 iso)
{
	const u8 *yg = ctx->api_payloads.yuvgamma;
	const u8 *file_tbl = iq_ro(ctx, OFF_YUVGAMMA_FILE_TBL);
	u8 *tbl = iq_mut(ctx, OFF_YUVGAMMA_API_TBL);
	u32 enable = get_unaligned_le32(yg);
	u32 manual = get_unaligned_le32(yg + 4);
	u32 i, k;

	if (iq_api_blocked(ctx))
		return -1;
	if (ctx->api_bypass[IQ_API_GAMMA_YUV] == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++) {
			u8 *row = tbl + i * STRIDE_YUVGAMMA;

			row[0] = 1;
			for (k = 0; k < GAMMA_LUT_ENTRIES; k++)
				put_unaligned_le16((u16)(k * 4), row + 4 + k * 2);
			for (k = 0; k < YUV_CHROMA_ENTRIES; k++) {
				put_unaligned_le16((u16)(k * 4), row + 0x204 + k * 2);
				put_unaligned_le16((u16)(k * 4), row + 0x304 + k * 2);
			}
		}
	} else if (enable == 1) {
		for (i = 0; i < IQ_ISO_ROWS; i++) {
			const u8 *entry = manual == 1 ? (yg + 16392) : (yg + 8 + i * 1024);
			u8 *row = tbl + i * STRIDE_YUVGAMMA;

			row[0] = 1;
			memcpy(row + 4, entry, 1024);
		}
	} else {
		for (i = 0; i < IQ_ISO_ROWS; i++) {
			const u8 *src = file_tbl + i * STRIDE_YUVGAMMA;
			u8 *row = tbl + i * STRIDE_YUVGAMMA;

			memcpy(row + 4, src + 4, 1024);
		}
	}

	if (iso != 0xffu)
		iq_api_set_defog(ctx, 0xffu);
	return 0;
}
