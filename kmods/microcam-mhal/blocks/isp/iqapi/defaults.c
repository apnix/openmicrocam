/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "iqapi.h"


struct field_span {
	u16 dst, src, len;
};

/* The IPs whose API rows start as the IQ file's, so that an API change starts from the file's tuning. */
#define IQ_API_FROM_FILE(X) \
	X(bnr) X(nr3d) X(obc) X(obc_p1) X(lsc) X(alsc) X(hdr) X(dpc) X(antict) X(rgbir) \
	X(wdr_local) X(spike_nr) X(dm) X(ccm) X(hsv) X(gamma_rgb) X(r2y) X(xnr) X(yee) X(siir) \
	X(pfc) X(gnr) X(uvm) X(adjuv) X(mxnr) X(gamma_yuv) X(ycuvm10) X(colortrans)

/* An IP's IQ-file rows, their stride and its output block, as copy_rows17 takes them. */
#define FILE_ROWS(name) ctx->file.name[0], sizeof(ctx->file.name[0]), ctx->out.name

static void copy_spans(u8 *dst, const u8 *src, const struct field_span *spans, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++)
		memcpy(dst + spans[i].dst, src + spans[i].src, spans[i].len);
}

static void copy_rows17(const struct iq_ctx *ctx, u8 *payload, u32 row_stride,
			const u8 *file_rows, u32 file_stride, const u8 *out,
			const struct field_span *spans, u32 count)
{
	u32 i;

	for (i = 0; i < IQ_ISO_ROWS; i++)
		copy_spans(payload + 8 + i * row_stride,
			   file_rows + i * file_stride, spans, count);
	copy_spans(payload + 8 + IQ_ISO_ROWS * row_stride,
		   out, spans, count);
}

static void init_bayer_groups(const struct iq_ctx *ctx, struct iq_api_payloads *p)
{
	static const struct field_span dm_spans[] = {
		{  0, 0x0a, 1 }, {  1, 0x12, 1 }, {  2, 0x14, 1 }, {  4, 0x08, 1 },
		{  8, 0x4c, 1 }, {  9, 0x4e, 1 }, { 12, 0x04, 1 }, { 16, 0x16, 1 },
		{ 20, 0x1a, 1 }, { 21, 0x18, 1 },
	};
	static const struct field_span fc_spans[] = {
		{ 0, 0x0a, 1 }, { 4, 0x50, 1 }, { 5, 0x56, 1 }, { 6, 0x5a, 1 },
	};
	static const struct field_span obc_spans[] = { { 0, 0x04, 8 } };
	static const struct field_span ct_spans[] = {
		{ 1, 0x0e, 15 }, { 16, 0x06, 1 }, { 18, 0x0a, 2 },
	};
	static const struct field_span dpc_spans[] = {
		{  0, 0x06, 1 }, {  8, 0x08, 1 }, { 16, 0x0a, 1 },
		{ 20, 0x42, 10 }, { 32, 0x62, 10 },
	};
	static const struct field_span dpc_cl_spans[] = {
		{  0, 0x04, 1 }, {  4, 0x16, 1 }, {  6, 0x14, 1 },
		{  8, 0x78, 2 }, { 12, 0x7a, 2 }, { 16, 0x7c, 2 },
		{ 20, 0x7e, 2 }, { 24, 0x80, 2 }, { 28, 0x82, 1 },
		{ 32, 0x8a, 36 },
	};
	static const struct field_span rgbir_spans[] = {
		{ 0, 0x02, 1 }, { 4, 0x06, 1 }, { 8, 0x12, 36 },
	};
	static const struct field_span pfc_spans[] = {
		{  0, 0x5c, 1 }, {  1, 0x5e, 1 }, {  2, 0x60, 1 },
		{  3, 0x3e, 8 }, { 11, 0x5a, 1 }, { 12, 0x28, 1 },
		{ 13, 0x24, 1 }, { 14, 0x46, 1 }, { 15, 0x50, 8 },
	};
	static const struct field_span pfc_ex_spans[] = {
		{ 4, 0x06, 1 }, { 8, 0x62, 1 }, { 12, 0x20, 1 },
		{ 16, 0x04, 1 }, { 20, 0x2a, 12 },
	};
	u32 i;

	copy_rows17(ctx, p->demosaic, 24, FILE_ROWS(dm), dm_spans, ARRAY_SIZE(dm_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		u8 *row = p->demosaic + 8 + i * 24;

		row[22] = 4;
		row[23] = 4;
	}

	copy_rows17(ctx, p->antifalsecolor, 8, FILE_ROWS(dm), fc_spans, ARRAY_SIZE(fc_spans));
	copy_rows17(ctx, p->blacklevel, 8, FILE_ROWS(obc), obc_spans, ARRAY_SIZE(obc_spans));
	copy_rows17(ctx, p->blacklevel_p1, 8, FILE_ROWS(obc_p1), obc_spans, ARRAY_SIZE(obc_spans));

	copy_rows17(ctx, p->crosstalk, 20, FILE_ROWS(antict), ct_spans, ARRAY_SIZE(ct_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.antict[i] : ctx->out.antict;

		p->crosstalk[8 + i * 20] = (u8)(31 - src[8]);
	}

	copy_rows17(ctx, p->dynamicdp, 44, FILE_ROWS(dpc), dpc_spans, ARRAY_SIZE(dpc_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.dpc[i] : ctx->out.dpc;
		u8 *row = p->dynamicdp + 8 + i * 44;

		put_unaligned_le16(get_unaligned_le16(src + 0x24) >> 4, row + 4);
		put_unaligned_le16(get_unaligned_le16(src + 0x2e) >> 4, row + 12);
		put_unaligned_le16(get_unaligned_le16(src + 0x0c) >> 4, row + 14);
		put_unaligned_le16(1024, row + 30);
		put_unaligned_le16(200, row + 42);
	}

	copy_rows17(ctx, p->dynamicdp_cluster, 68, FILE_ROWS(dpc),
		    dpc_cl_spans, ARRAY_SIZE(dpc_cl_spans));
	copy_rows17(ctx, p->rgbir, 44, FILE_ROWS(rgbir), rgbir_spans, ARRAY_SIZE(rgbir_spans));
	copy_rows17(ctx, p->pfc, 23, FILE_ROWS(pfc), pfc_spans, ARRAY_SIZE(pfc_spans));
	copy_spans(p->pfc_ex, ctx->out.pfc, pfc_ex_spans, ARRAY_SIZE(pfc_ex_spans));
}

static void init_noise_and_sharpness(const struct iq_ctx *ctx, struct iq_api_payloads *p)
{
	static const struct field_span despike_spans[] = {
		{ 0, 0x04, 1 }, { 1, 0x0c, 1 }, { 2, 0x10, 1 }, { 3, 0x0e, 1 },
		{ 4, 0x08, 1 }, { 5, 0x0a, 1 }, { 6, 0x06, 1 }, { 8, 0x1e, 10 },
		{ 18, 0x36, 15 },
	};
	static const struct field_span nrluma_spans[] = {
		{ 0, 0x08, 1 }, { 1, 0x0a, 1 }, { 2, 0x16, 32 },
	};
	static const struct field_span nrluma_adv_spans[] = {
		{   0, 0x08, 1 }, {   2, 0x46, 32 }, {  34, 0x34, 1 },
		{  36, 0x66, 32 }, {  68, 0x36, 16 }, {  84, 0xae, 16 },
		{ 100, 0x30, 4 }, { 104, 0x86, 26 }, { 130, 0x10, 16 },
	};
	static const struct field_span nr3d_spans[] = {
		{   0, 0x192, 1 }, {   2, 0x194, 2 }, {   4, 0x00a, 1 },
		{   5, 0x00c, 1 }, {  38, 0x014, 16 }, {  54, 0x226, 32 },
		{ 103, 0x028, 16 }, { 120, 0x006, 3 },
	};
	static const struct field_span nr3d_ex_spans[] = {
		{  4, 0x04, 1 }, {  8, 0x02, 1 }, {  9, 0x26, 1 }, { 12, 0x38, 1 },
		{ 16, 0x3c, 2 }, { 18, 0x3a, 2 }, { 20, 0x62, 1 }, { 24, 0x64, 2 },
		{ 26, 0x6e, 4 }, { 30, 0x6a, 2 }, { 32, 0x66, 2 },
	};
	static const struct field_span shp_spans[] = {
		{   0, 0x06c, 1 }, {   1, 0x070, 1 }, {   2, 0x080, 1 }, {   3, 0x06a, 1 },
		{   4, 0x06e, 1 }, {   5, 0x07e, 1 }, {   6, 0x078, 1 }, {   7, 0x07c, 1 },
		{   8, 0x086, 1 }, {   9, 0x076, 1 }, {  10, 0x07a, 1 }, {  11, 0x084, 1 },
		{  12, 0x118, 32 }, {  44, 0x26e, 32 }, {  76, 0x0f8, 32 }, { 108, 0x24e, 32 },
		{ 140, 0x140, 2 }, { 142, 0x13e, 2 }, { 144, 0x142, 2 },
		{ 146, 0x13a, 2 }, { 148, 0x138, 2 }, { 150, 0x13c, 2 },
		{ 168, 0x16a, 18 }, { 186, 0x0be, 16 }, { 202, 0x190, 9 }, { 211, 0x1a0, 7 },
		{ 218, 0x1c4, 9 }, { 227, 0x1b4, 16 }, { 245, 0x1d8, 9 }, { 254, 0x1f2, 14 },
		{ 268, 0x20e, 20 },
	};
	static const struct field_span shp_ex_spans[] = {
		{  0, 0x05a, 1 }, {  4, 0x0ea, 1 }, {  6, 0x09c, 16 }, { 22, 0x0d4, 7 },
		{ 29, 0x0ac, 16 }, { 45, 0x064, 6 }, { 51, 0x0f0, 1 }, { 52, 0x19a, 6 },
		{ 58, 0x1ec, 6 }, { 64, 0x012, 26 },
	};
	static const struct field_span nrchroma_spans[] = { { 2, 0x08, 2 } };
	static const struct field_span nrchroma_adv_spans[] = {
		{  0, 0x1e, 8 }, {  8, 0x16, 8 }, { 16, 0x26, 8 },
		{ 24, 0x08, 1 }, { 41, 0x14, 1 },
	};
	static const struct field_span nrchroma_pre_spans[] = {
		{  6, 0x1c, 1 }, {  7, 0x1e, 1 }, {  8, 0x02, 2 },
		{ 10, 0x0a, 4 }, { 14, 0x10, 4 }, { 18, 0x18, 3 },
	};
	u32 i, k;

	copy_rows17(ctx, p->nrdespike, 34, FILE_ROWS(spike_nr),
		    despike_spans, ARRAY_SIZE(despike_spans));
	copy_rows17(ctx, p->nrluma, 34, FILE_ROWS(bnr),
		    nrluma_spans, ARRAY_SIZE(nrluma_spans));
	copy_rows17(ctx, p->nrluma_adv, 146, FILE_ROWS(gnr),
		    nrluma_adv_spans, ARRAY_SIZE(nrluma_adv_spans));

	copy_rows17(ctx, p->nr3d, 124, FILE_ROWS(nr3d),
		    nr3d_spans, ARRAY_SIZE(nr3d_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.nr3d[i] : ctx->out.nr3d;
		u8 *row = p->nr3d + 8 + i * 124;
		s32 delta = (s32)src[0x52] - (s32)src[0x42];

		memset(row + 6, 0x40, 32);
		for (k = 0; k < 16; k++)
			row[86 + k] = (u8)(16 - src[0x42 + k]);
		row[102] = (u8)clamp_t(s32, delta, 0, 16);
	}
	copy_spans(p->nr3d_ex, ctx->out.nr3d, nr3d_ex_spans, ARRAY_SIZE(nr3d_ex_spans));

	copy_rows17(ctx, p->sharpness, 288, FILE_ROWS(yee),
		    shp_spans, ARRAY_SIZE(shp_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.yee[i] : ctx->out.yee;
		u8 *row = p->sharpness + 8 + i * 288;

		for (k = 0; k < 16; k++)
			row[152 + k] = src[0x14a + k * 2];
		row[243] = 0x40;
		row[244] = 0x40;
	}
	copy_rows17(ctx, p->sharpness_ex, 92, FILE_ROWS(yee),
		    shp_ex_spans, ARRAY_SIZE(shp_ex_spans));

	copy_rows17(ctx, p->nrchroma, 16, FILE_ROWS(mxnr),
		    nrchroma_spans, ARRAY_SIZE(nrchroma_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.mxnr[i] : ctx->out.mxnr;
		u8 *row = p->nrchroma + 8 + i * 16;

		row[0] = (u8)(31 - src[4]);
		for (k = 0; k < 6; k++)
			put_unaligned_le16((u16)(511 - get_unaligned_le16(src + 0x0c + k * 2)),
					   row + 4 + k * 2);
	}

	copy_rows17(ctx, p->nrchroma_adv, 45, FILE_ROWS(siir),
		    nrchroma_adv_spans, ARRAY_SIZE(nrchroma_adv_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *siir = i < IQ_ISO_ROWS ? ctx->file.siir[i] : ctx->out.siir;
		const u8 *uvm = i < IQ_ISO_ROWS ? ctx->file.uvm[i] : ctx->out.uvm;
		u8 *row = p->nrchroma_adv + 8 + i * 45;

		for (k = 0; k < 16; k++)
			row[25 + k] = siir[0x5d - k];
		row[42] = (u8)((255 * (128 - (s32)uvm[4])) / 128);
		row[43] = 0xff;
		row[44] = uvm[0];
	}

	copy_rows17(ctx, p->nrchroma_pre, 24, FILE_ROWS(xnr),
		    nrchroma_pre_spans, ARRAY_SIZE(nrchroma_pre_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.xnr[i] : ctx->out.xnr;
		u8 *row = p->nrchroma_pre + 8 + i * 24;

		put_unaligned_le16((u16)(256 - get_unaligned_le16(src + 0x22)), row + 4);
	}
}

static void ccm_fill_row(u8 *dst12, const u8 *src9)
{
	u32 r;

	for (r = 0; r < 3; r++) {
		u16 c0 = get_unaligned_le16(src9 + (r * 3 + 0) * 2);
		u16 c1 = get_unaligned_le16(src9 + (r * 3 + 1) * 2);
		u16 c2 = get_unaligned_le16(src9 + (r * 3 + 2) * 2);
		s32 sum = iq_sign13(c0) + iq_sign13(c1) + iq_sign13(c2);

		put_unaligned_le16(c0, dst12 + r * 8 + 0);
		put_unaligned_le16(c1, dst12 + r * 8 + 2);
		put_unaligned_le16(c2, dst12 + r * 8 + 4);
		put_unaligned_le16((u16)sum, dst12 + r * 8 + 6);
	}
}

static void init_level_group(struct iq_api_level *lvl)
{
	u32 i;

	for (i = 0; i < IQ_ISO_ROWS; i++)
		lvl->automatic[i] = 50;
	lvl->manual = 50;
}

static void init_color_and_gamma(const struct iq_ctx *ctx, struct iq_api_payloads *p)
{
	static const struct field_span adjuv_spans[] = {
		{ 1, 0x0c, 5 }, { 6, 0x24, 6 }, { 12, 0x12, 5 },
		{ 17, 0x30, 6 }, { 23, 0x48, 1 },
	};
	static const struct field_span gamma_spans[] = { { 0, 0x02, 1536 } };
	static const struct field_span yuvg_spans[] = { { 0, 0x04, 1024 } };
	static const u16 ct_bt601[9] = {
		66, 129, 25, 0x3da, 0x3b6, 112, 112, 0x3a2, 0x3ee,
	};
	u32 i, k;

	/* CCM: auto[0..15] from file rows 0..15; manual from file row 2. */
	for (i = 0; i < IQ_ISO_ROWS; i++) {
		u8 *entry = p->ccm + 12 + i * 28;

		put_unaligned_le16(get_unaligned_le16(ctx->file.ccm[0] + 0x1a + i * 2), entry);
		ccm_fill_row(entry + 2, ctx->file.ccm[i] + 6);
		entry[26] = 100;
	}
	ccm_fill_row(p->ccm + 460, ctx->file.ccm[2] + 0x6);
	p->ccm[484] = 100;

	/* Saturation: AllStr from YCUVM10, remaining 23 B from ADJUV. */
	copy_rows17(ctx, p->saturation, 24, FILE_ROWS(adjuv),
		    adjuv_spans, ARRAY_SIZE(adjuv_spans));
	for (i = 0; i < IQ_ISO_ROWS; i++)
		p->saturation[8 + i * 24] = ctx->file.ycuvm10[i][8];
	p->saturation[392] = ctx->out.ycuvm10[0x8];

	/* HSV: decode sign-magnitude (>128 negative) hue bytes and zero-extend saturation. */
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.hsv[i] : ctx->out.hsv;
		u8 *row = p->hsv + 8 + i * 290;

		for (k = 0; k < 24; k++) {
			u8 raw_h = src[2 + k];
			s16 h = raw_h > 128 ? (s16)(128 - (s32)raw_h) : (s16)raw_h;

			put_unaligned_le16((u16)h, row + k * 2);
			put_unaligned_le16(src[0x1a + k], row + 48 + k * 2);
			put_unaligned_le16(64, row + 144 + k * 2);
			put_unaligned_le16(64, row + 240 + k * 2);
		}
		row[288] = 64;
	}

	init_level_group(&p->brightness);
	init_level_group(&p->lightness);
	init_level_group(&p->contrast);

	copy_rows17(ctx, (u8 *)&p->gamma, 1536, FILE_ROWS(gamma_rgb),
		    gamma_spans, ARRAY_SIZE(gamma_spans));
	copy_rows17(ctx, p->yuvgamma, 1024, FILE_ROWS(gamma_yuv),
		    yuvg_spans, ARRAY_SIZE(yuvg_spans));

	/* AdaptiveGamma defaults both bright and dark curves to file row 0 green gamma. */
	memcpy(p->adaptivegamma + 4, ctx->file.gamma_rgb[0] + 0x202, 512);
	memcpy(p->adaptivegamma + 516, ctx->file.gamma_rgb[0] + 0x202, 512);

	/* R2Y and ColorTrans single-row payloads. */
	memcpy(p->r2y + 4, ctx->file.r2y[0] + 0x2, 19);
	put_unaligned_le16(ctx->out.colortrans[0x18], p->colortrans + 4);
	put_unaligned_le16(ctx->out.colortrans[0x1a], p->colortrans + 6);
	put_unaligned_le16(ctx->out.colortrans[0x1c], p->colortrans + 8);
	for (k = 0; k < 9; k++)
		put_unaligned_le16(ct_bt601[k], p->colortrans + 10 + k * 2);

	/* Effect defaults: style 8 (none), level 50. */
	put_unaligned_le32(8, p->effect + 4);
	p->effect[8] = 50;
}

static void init_tone_and_hdr(const struct iq_ctx *ctx, struct iq_api_payloads *p)
{
	static const struct field_span wdr_spans[] = {
		{  8, 0x03e, 1 }, { 46, 0x048, 16 }, { 62, 0x01a, 1 }, { 63, 0x1de, 33 },
	};
	static const struct field_span hdr_spans[] = {
		{ 0, 0x12, 1 }, { 4, 0x58, 4 }, { 8, 0x60, 32 },
		{ 40, 0x5e, 2 }, { 42, 0x8a, 14 },
	};
	static const struct field_span hdr_ex_spans[] = {
		{  4, 0x0c, 1 }, {  8, 0x0e, 2 }, { 12, 0x22, 2 }, { 16, 0x20, 1 },
		{ 17, 0x4e, 1 }, { 18, 0x54, 1 }, { 19, 0x52, 1 }, { 20, 0x82, 8 },
	};
	/* Default global-tone shift intervals and curve knots. */
	static const u8 wdr_default_sft[31] = {
		5, 4, 5, 4, 4, 5, 4, 5, 5, 5, 6, 6, 7, 7, 8, 8,
		9, 9, 10, 10, 11, 11, 11, 12, 12, 12, 13, 13, 13, 13, 14,
	};
	static const u16 wdr_default_lut[32] = {
		   0,  104,  152,  237,  277,  314,  383,  415,
		 475,  531,  582,  675,  757,  897, 1014, 1202,
		1350, 1577, 1749, 2002, 2188, 2457, 2651, 2804,
		3035, 3209, 3349, 3565, 3731, 3865, 3977,  191,
	};
	u32 i, k;

	copy_rows17(ctx, p->wdr, 96, FILE_ROWS(wdr_local), wdr_spans, ARRAY_SIZE(wdr_spans));
	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		const u8 *src = i < IQ_ISO_ROWS ? ctx->file.wdr_local[i] : ctx->out.wdr_local;
		u8 *row = p->wdr + 8 + i * 96;

		row[0] = 3;
		put_unaligned_le32(1, row + 4);
		for (k = 0; k < 33; k++)
			row[10 + k] = (u8)(get_unaligned_le16(src + 0x118 + k * 2) >> 4);
		row[43] = 0x80;
	}

	for (i = 0; i <= IQ_ISO_ROWS; i++) {
		u8 *row = p->wdrcurvefull + 24 + i * 228;

		memcpy(row, wdr_default_sft, sizeof(wdr_default_sft));
		for (k = 0; k < 32; k++)
			put_unaligned_le16(wdr_default_lut[k], row + 32 + k * 2);
		for (k = 0; k < 33; k++) {
			u16 linear = (u16)(k * 128);

			put_unaligned_le16(linear, row + 96 + k * 2);
			put_unaligned_le16(linear, row + 162 + k * 2);
		}
	}

	memset(p->defog + 8, 50, 17);

	copy_rows17(ctx, p->hdr, 56, FILE_ROWS(hdr), hdr_spans, ARRAY_SIZE(hdr_spans));
	copy_spans(p->hdr_ex, ctx->out.hdr, hdr_ex_spans, ARRAY_SIZE(hdr_ex_spans));
}

static void init_shading_ctrl(u8 *ctrl)
{
	memset(ctrl + 4, 0x80, 9);
	ctrl[16] = 2;
	ctrl[24] = 0x80;
	put_unaligned_le32((u32)-150000, ctrl + 84);
	put_unaligned_le32((u32)-130000, ctrl + 88);
}

static void init_shading_and_misc(const struct iq_ctx *ctx, struct iq_api_payloads *p)
{
	u32 ch, t, i;
	u8 shift_byte = ctx->file.lsc[0][0x8];

	/* LSC: use file centre/shift when shift is non-zero, else derive from image size. */
	if (shift_byte) {
		memcpy(p->lsc + 4, ctx->file.lsc[0] + 0x4, 4);
		p->lsc[12] = shift_byte;
	} else {
		u32 cx = ctx->input->width >> 1;
		u32 cy = ctx->input->height >> 1;
		u32 r2 = cx * cx + cy * cy;
		u32 sh = r2 >= 512 ? min_t(u32, fls(r2) - 9, 31) : 0;

		put_unaligned_le16((u16)cx, p->lsc + 4);
		put_unaligned_le16((u16)cy, p->lsc + 6);
		put_unaligned_le16((u16)sh, p->lsc + 12);
	}
	memcpy(p->lsc + 8, ctx->file.lsc[0] + 0xc, 4);
	for (ch = 0; ch < 3; ch++)
		for (t = 0; t < 3; t++)
			memcpy(p->lsc + 14 + (ch * 3 + t) * 64,
			       ctx->file.lsc[t] + 0x10 + ch * 0x40, 64);

	init_shading_ctrl(p->lsc_ctrl);

	/* ALSC: grid dimensions +1, 3 CCTs, 52 B delta LUTs, 3 channels x 3 CT tables. */
	p->alsc[4] = (u8)(ctx->file.alsc[0][0xa] + 1);
	p->alsc[5] = (u8)(ctx->file.alsc[0][0xc] + 1);
	for (t = 0; t < 3; t++)
		memcpy(p->alsc + 6 + t * 2, ctx->file.alsc[t] + 0x48, 2);
	memcpy(p->alsc + 20, ctx->file.alsc[0] + 0x14, 52);
	for (ch = 0; ch < 3; ch++)
		for (t = 0; t < 3; t++)
			memcpy(p->alsc + 72 + (ch * 3 + t) * 918,
			       ctx->file.alsc[t] + 0x4a + ch * 0x396, 918);

	init_shading_ctrl(p->alsc_ctrl);

	/* Dummy / Dummy_EX unused payload areas are filled with 0xff. */
	memset(p->dummy + 12, 0xff, sizeof(p->dummy) - 12);
	memset(p->dummy_ex + 8, 0xff, sizeof(p->dummy_ex) - 8);

	/* Temperature thresholds 0, 10, ..., 150 and neutral ratios (50) for all 17 rows. */
	for (i = 0; i < IQ_ISO_ROWS; i++)
		p->temperature[4 + i] = (u8)(i * 10);
	for (i = 0; i <= IQ_ISO_ROWS; i++)
		memset(p->temperature + 24 + i * 14 + 2, 50, 12);

	/* ALSC adjustment defaults. */
	for (i = 0; i < 4; i++)
		put_unaligned_le16(256, p->alsc_adj + 6 + i * 2);
	p->alsc_adj[14] = 8;
	p->alsc_adj[15] = 8;
	put_unaligned_le32(1, p->alsc_adj + 20);
	put_unaligned_le32(100, p->alsc_adj + 24);
}

int iq_api_defaults(struct iq_ctx *ctx, struct iq_api_payloads *payloads)
{
	u32 i;

#define API_FROM_FILE(name) memcpy(ctx->api.name, ctx->file.name, sizeof(ctx->api.name));
	IQ_API_FROM_FILE(API_FROM_FILE)
#undef API_FROM_FILE

	memset(ctx->ccm_percent, 100, sizeof(ctx->ccm_percent));
	for (i = 0; i < IQ_ISO_ROWS; i++) {
		u8 *row = ctx->hsv_neutral[i];

		memset(row + 2, 0, 24);
		memset(row + 0x1a, 0x40, 24);
	}

	memset(payloads, 0, sizeof(*payloads));
	init_bayer_groups(ctx, payloads);
	init_noise_and_sharpness(ctx, payloads);
	init_color_and_gamma(ctx, payloads);
	init_tone_and_hdr(ctx, payloads);
	init_shading_and_misc(ctx, payloads);

	memset(ctx->api_dirty, 0, sizeof(ctx->api_dirty));
	memset(ctx->api_bypass, 0, sizeof(ctx->api_bypass));
	ctx->color_to_gray = 0;
	return 0;
}
