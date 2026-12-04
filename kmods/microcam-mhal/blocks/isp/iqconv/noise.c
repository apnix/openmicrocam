/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "conv.h"

int iq_api_set_spike_nr(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.nrdespike;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_DESPIKE)) {
		conv_clear_byte(ctx, &TBL_SPIKE, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 34, row);
		u8 *dst = conv_api_row(ctx, &TBL_SPIKE, row);

		dst[0] = 1;
		dst[4] = entry[0];
		put_unaligned_le16(entry[6], dst + 6);
		dst[8] = entry[4];
		put_unaligned_le16(entry[5], dst + 10);
		dst[12] = entry[1];
		dst[14] = entry[3];
		dst[16] = entry[2];
		put_unaligned_le16(entry[5], dst + 18);
		memcpy(dst + 0x1e, entry + 8, 10);
		memcpy(dst + 0x36, entry + 18, 15);
	}
	return 0;
}

int iq_api_set_nlm(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.nrluma;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_NR_LUMA)) {
		conv_clear_byte(ctx, &TBL_BNR, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 34, row);
		u8 *dst = conv_api_row(ctx, &TBL_BNR, row);

		dst[0] = 1;
		dst[8] = entry[0];
		dst[10] = entry[1];
		memcpy(dst + 0x16, entry + 2, 32);
	}
	return 0;
}

int iq_api_set_gnr(struct iq_ctx *ctx, u32 iso)
{
	static const struct conv_span gnr_spans[] = {
		{ 0x10, 0x82, 16 }, { 0x30, 0x64,  4 }, { 0x36, 0x44, 16 },
		{ 0x46, 0x02, 32 }, { 0x66, 0x24, 32 }, { 0x86, 0x68, 26 },
		{ 0xae, 0x54, 16 },
	};
	const u8 *payload = ctx->api_payloads.nrluma_adv;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_NR_LUMA_ADV)) {
		for (row = 0; row < IQ_ISO_ROWS; row++) {
			u8 *dst = conv_api_row(ctx, &TBL_GNR, row);

			dst[2] = 0;
			dst[6] = 0;
			dst[10] = 0;
			put_unaligned_le16(0, dst + 0x30);
			put_unaligned_le16(0, dst + 0x32);
		}
		return 0;
	}

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_GNR, row);

		dst[2] = 1;
		dst[6] = 1;
		dst[10] = 1;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 146, row);
		u8 *dst = conv_api_row(ctx, &TBL_GNR, row);

		dst[0] = 1;
		dst[8] = entry[0];
		dst[0x34] = entry[0x22];
		conv_copy_spans(dst, entry, gnr_spans, ARRAY_SIZE(gnr_spans));
	}
	return 0;
}

int iq_api_set_mxnr(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.nrchroma;
	unsigned int row, k;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_NR_CHROMA)) {
		conv_clear_byte(ctx, &TBL_MXNR, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 16, row);
		u8 *dst = conv_api_row(ctx, &TBL_MXNR, row);
		u16 uv_th = get_unaligned_le16(entry + 2);

		dst[0] = 1;
		dst[4] = (u8)(31 - entry[0]);
		put_unaligned_le16(uv_th, dst + 8);
		put_unaligned_le16(uv_th, dst + 10);
		for (k = 0; k < 6; k++) {
			u16 inv = (u16)(0x1ff - get_unaligned_le16(entry + 4 + 2 * k));

			put_unaligned_le16(inv, dst + 12 + 2 * k);
		}
	}
	return 0;
}

static void fill_chroma_adv_row(const u8 *entry, u8 *siir, u8 *uvm)
{
	static const u8 reduce_shape[16] = {
		0, 0, 1, 2, 3, 5, 6, 9, 12, 16, 21, 27, 42, 64, 95, 128,
	};
	static const struct conv_span siir_spans[] = {
		{ 0x16,  8, 8 }, { 0x1e,  0, 8 },
		{ 0x26, 16, 8 }, { 0x2e, 16, 8 },
	};
	u32 reduce = entry[42];
	u32 recover = entry[43];
	u8 reduced[16];
	unsigned int k;

	siir[0] = 1;
	uvm[2] = 1;
	uvm[0] = entry[44];
	siir[8] = entry[24];
	siir[14] = entry[24];
	put_unaligned_le16((u16)((entry[41] * 3U) / 2U), siir + 0x12);
	siir[0x14] = entry[41];
	conv_copy_spans(siir, entry, siir_spans, ARRAY_SIZE(siir_spans));

	siir[0x36] = min_t(u32, entry[8] * 4U, 255U);
	for (k = 1; k < 8; k++)
		siir[0x36 + k] = min_t(u32, (entry[8 + k] * 32U) / 10U, 255U);

	for (k = 0; k < 16; k++) {
		reduced[k] = (u8)(128U - (reduce * (128U - reduce_shape[k])) / 255U);
		uvm[4 + k] = reduced[k];
	}
	for (k = 0; k < 16; k++) {
		u32 denom = max_t(u32, reduced[15 - k], 1U);
		u32 inv = 16384U / denom;
		u32 val = 128U + (recover * (inv - 128U)) / 255U;

		siir[0x3e + k] = min_t(u32, val, 255U);
		siir[0x4e + k] = entry[25 + (15 - k)];
	}
}

int iq_api_set_siir(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.nrchroma_adv;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_NR_CHROMA_ADV)) {
		conv_clear_byte(ctx, &TBL_SIIR, 0);
		conv_clear_byte(ctx, &TBL_UVM, 2);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 45, row);

		fill_chroma_adv_row(entry, conv_api_row(ctx, &TBL_SIIR, row),
				    conv_api_row(ctx, &TBL_UVM, row));
	}
	return 0;
}

int iq_api_set_xnr(struct iq_ctx *ctx, u32 iso)
{
	const u8 *payload = ctx->api_payloads.nrchroma_pre;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	if (conv_bypassed(ctx, IQ_API_NR_CHROMA_PRE)) {
		conv_clear_byte(ctx, &TBL_XNR, 0);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 24, row);
		u8 *dst = conv_api_row(ctx, &TBL_XNR, row);
		u16 mask_th = get_unaligned_le16(entry + 8);
		u16 mean0 = get_unaligned_le16(entry + 10);
		u16 mean1 = get_unaligned_le16(entry + 12);
		u16 med0 = get_unaligned_le16(entry + 14);
		u16 med1 = get_unaligned_le16(entry + 16);
		u16 str = get_unaligned_le16(entry + 4);

		dst[0] = 1;
		put_unaligned_le16(mask_th, dst + 2);
		put_unaligned_le16(mask_th, dst + 4);
		put_unaligned_le16(mask_th, dst + 6);
		put_unaligned_le16(mask_th, dst + 8);
		put_unaligned_le16(mean0, dst + 10);
		put_unaligned_le16(mean1, dst + 12);
		put_unaligned_le16(mean1, dst + 14);
		put_unaligned_le16(med0, dst + 16);
		put_unaligned_le16(med1, dst + 18);
		put_unaligned_le16(med1, dst + 20);
		dst[0x16] = get_unaligned_le32(entry + 0) ? 3 : 2;
		put_unaligned_le16(get_unaligned_le16(entry + 18), dst + 0x18);
		dst[0x1a] = entry[20];
		dst[0x1c] = entry[6];
		dst[0x1e] = entry[7];
		dst[0x20] = entry[7];
		put_unaligned_le16((u16)(256 - str), dst + 0x22);
	}
	return 0;
}

static void clear_nr3d_temporal(struct iq_ctx *ctx)
{
	unsigned int row;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_NR3D, row);

		dst[0x0a] = 0;
		dst[0x0c] = 0;
	}
}

int iq_api_set_nr3d(struct iq_ctx *ctx, u32 iso)
{
	static const struct conv_span nr3d_spans[] = {
		{ 0x014, 0x26, 16 }, { 0x028, 0x67, 16 }, { 0x226, 0x36, 32 },
	};
	const u8 *payload = ctx->api_payloads.nr3d;
	unsigned int row, k;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_NR3D, IQ_API_NR3D_EX,
			  ctx->api_payloads.nr3d_ex, iso);
	if (conv_bypassed(ctx, IQ_API_NR3D)) {
		clear_nr3d_temporal(ctx);
		ctx->run.ran[IQ_NR3D] = 0;
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		const u8 *entry = conv_pick_iso(payload, 124, row);
		u8 *dst = conv_api_row(ctx, &TBL_NR3D, row);
		int blend_off = entry[0x66];

		dst[0] = 1;
		put_unaligned_le16(get_unaligned_le16(entry + 0x78), dst + 6);
		dst[8] = entry[0x7a];
		dst[0x0a] = entry[4];
		dst[0x0c] = entry[5];
		conv_copy_spans(dst, entry, nr3d_spans, ARRAY_SIZE(nr3d_spans));
		for (k = 0; k < 16; k++) {
			int inv = 16 - (int)entry[0x56 + k];

			dst[0x42 + k] = (u8)max(inv, 0);
			dst[0x52 + k] = (u8)clamp(inv + blend_off, 0, 16);
		}
		put_unaligned_le16(entry[0], dst + 0x192);
		put_unaligned_le16(get_unaligned_le16(entry + 2), dst + 0x194);

		/*
		 * 16-byte rows at a 12-byte stride: a row's last four bytes run into
		 * the next row, the last gain row's into the threshold table. The
		 * last threshold row's four have no reader and are not written.
		 */
		memcpy(conv_bytes(ctx, CONV_NR3D_GAIN_OFF + 12 * row), entry + 0x16, 16);
		memcpy(conv_bytes(ctx, CONV_NR3D_THD_OFF + 12 * row), entry + 0x06,
		       min_t(u32, 16, sizeof(ctx->run.nr3d.profile[1]) - 12 * row));
	}
	return 0;
}

int iq_api_set_nr3d_extra(struct iq_ctx *ctx, u32 iso)
{
	static const struct conv_span nr3d_ex_spans[] = {
		{ 0x3a, 18, 2 }, { 0x3c, 16, 2 },
		{ 0x66, 32, 2 }, { 0x6a, 30, 2 }, { 0x6e, 26, 4 },
	};
	const u8 *payload = ctx->api_payloads.nr3d_ex;
	unsigned int row;

	if (conv_blocked(ctx))
		return -1;
	conv_prepare_pair(ctx, &TBL_NR3D, IQ_API_NR3D,
			  ctx->api_payloads.nr3d, iso);
	if (conv_bypassed(ctx, IQ_API_NR3D)) {
		clear_nr3d_temporal(ctx);
		return 0;
	}
	if (!conv_enabled(payload))
		return 0;

	for (row = 0; row < IQ_ISO_ROWS; row++) {
		u8 *dst = conv_api_row(ctx, &TBL_NR3D, row);

		dst[0] = 1;
		dst[2] = payload[8];
		dst[4] = payload[4];
		dst[0x26] = payload[9];
		dst[0x38] = payload[12];
		dst[0x62] = payload[20];
		put_unaligned_le16(get_unaligned_le16(payload + 24), dst + 0x64);
		conv_copy_spans(dst, payload, nr3d_ex_spans, ARRAY_SIZE(nr3d_ex_spans));
	}
	return 0;
}
