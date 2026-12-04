/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "color.h"

struct temperature_api {
	u32 enable;
	u8 threshold[IQ_ISO_ROWS];
	u32 mode;
	u8 row[IQ_ISO_ROWS + 1][14];
};

int iq_temperature_step(struct iq_ctx *ctx, u8 *mode)
{
	const struct temperature_api *api = (void *)ctx->api_payloads.temperature;
	struct iq_temperature *index = &ctx->run.temperature;
	s32 temperature = ctx->input->sensor_temp;
	unsigned int i;

	index->now = temperature;
	if (api->enable != 1)
		return 0;

	if (abs(temperature - index->previous) > 1) {
		*mode = 1;
		index->previous = temperature;
	}
	for (i = 0; i < ARRAY_SIZE(api->threshold); i++) {
		if (temperature <= api->threshold[i]) {
			index->upper = i;
			break;
		}
	}
	index->lower = lower_row(index->upper);
	return 0;
}

int iq_blend_temperature(struct iq_ctx *ctx, int lo, int hi, int manual, int neutral);

int iq_blend_temperature(struct iq_ctx *ctx, int lo, int hi, int manual, int neutral)
{
	const struct temperature_api *api = (void *)ctx->api_payloads.temperature;
	const struct iq_temperature *index = &ctx->run.temperature;

	if (api->enable != 1)
		return neutral;
	if (api->mode)
		return manual;
	return iq_param_blend(0, 1, ctx->input->sensor_temp << 24,
			    (u32)api->threshold[index->lower] << 24,
			    (u32)api->threshold[index->upper] << 24, lo, hi);
}

static int temperature_field(const u8 *row, enum temperature_field field)
{
	if (field == TEMP_OBC)
		return (s16)get_unaligned_le16(row);
	return row[field];
}

int iq_temperature_value(struct iq_ctx *ctx, enum temperature_field field)
{
	const struct temperature_api *api = (void *)ctx->api_payloads.temperature;
	const struct iq_temperature *index = &ctx->run.temperature;

	return iq_blend_temperature(ctx, temperature_field(api->row[index->lower], field),
			      temperature_field(api->row[index->upper], field),
			      temperature_field(api->row[IQ_ISO_ROWS], field),
			      field == TEMP_OBC ? 0 : 50);
}

static void scale_temperature(u8 *value, int ratio, unsigned int max_value)
{
	*value = min(*value * ratio / 50, (int)max_value);
}

static void patch_obc(struct iq_ctx *ctx, u8 *out)
{
	int delta = iq_temperature_value(ctx, TEMP_OBC);
	unsigned int channel;

	for (channel = 0; channel < 4; channel++) {
		u8 *value = out + 4 + 2 * channel;

		put_unaligned_le16(clamp(get_unaligned_le16(value) + delta, 0, 65535), value);
	}
}

static void patch_lsc(struct iq_ctx *ctx, u8 *out)
{
	const u8 *api = ctx->api_payloads.lsc_ctrl;
	u8 *gains = out + 0x10;
	struct ae_curve curve;
	unsigned int channel, i;
	u8 ratio;

	if (get_unaligned_le32(api) != 1)
		return;

	memcpy(&curve, api + 16, sizeof(curve));
	ratio = ae_curve_at(curve, ctx->input->bv);
	for (channel = 0; channel < 3; channel++) {
		unsigned int scale = ratio * api[4 + 3 * channel + ctx->index.alsc_target] >> 7;

		for (i = 0; i < 32; i++, gains += 2)
			put_unaligned_le16((scale * get_unaligned_le16(gains) + 64) >> 7, gains);
	}
}

static void patch_dpc(struct iq_ctx *ctx, u8 *value)
{
	int ratio = iq_temperature_value(ctx, TEMP_DPC);
	unsigned int channel;

	for (channel = 0; channel < 4; channel++, value += 2) {
		int gap = 4095 - get_unaligned_le16(value);

		put_unaligned_le16(clamp(4095 - gap * ratio / 50, 0, 4095), value);
	}
}

static void patch_yee(struct iq_ctx *ctx)
{
	u8 *row = ctx->api.yee[0] + 0x1d8;
	int positive = iq_temperature_value(ctx, TEMP_SHARP_POS);
	int negative = iq_temperature_value(ctx, TEMP_SHARP_NEG);
	unsigned int i;

	for (i = 0; i < 9; i++, row += 0x291) {
		scale_temperature(row, positive, 255);
		scale_temperature(row + 10, negative, 255);
	}
}

static void patch_ycuvm(struct iq_ctx *ctx, u8 *out)
{
	int ratio = iq_temperature_value(ctx, TEMP_UV_SAT);

	scale_temperature(out + 8, ratio, 127);
	scale_temperature(out + 11, ratio, 127);
	if (ctx->color_to_gray == 1) {
		memset(out + 8, 0, 4);
		out[0] = 1;
	}
}

static void iq_patch_ip(struct iq_ctx *ctx, enum iq_ip ip, void *output)
{
	u8 *out = output;

	switch (ip) {
	case IQ_BNR:
		scale_temperature(out + 8, iq_temperature_value(ctx, TEMP_NRLUMA), 63);
		break;
	case IQ_NR3D:
		iq_patch_nr3d(ctx, out);
		break;
	case IQ_OBC:
	case IQ_OBC_P1:
		patch_obc(ctx, out);
		break;
	case IQ_LSC:
		patch_lsc(ctx, out);
		break;
	case IQ_ALSC:
		iq_patch_alsc(ctx, out);
		break;
	case IQ_DPC:
		patch_dpc(ctx, out + 0xc);
		break;
	case IQ_ANTICT:
		out[8] = clamp(31 - (31 - out[8]) * iq_temperature_value(ctx, TEMP_CROSSTALK) / 50, 0, 31);
		break;
	case IQ_RGBIR:
		if (ctx->index.mode == 1 && out[0])
			memset(out + 0x12, 0, 0x24);
		break;
	case IQ_WDR_LOCAL:
		if (ctx->input->pipe == 1 && ctx->run.mode[IQ_WDR_LOCAL] != 3) {
			out[0] = 1;
			memcpy(out + 0xd8, ctx->file.wdr_local[12] + 0xd8, 0x40);
		}
		break;
	case IQ_SPIKE_NR:
		scale_temperature(out + 4, iq_temperature_value(ctx, TEMP_DESPIKE), 15);
		break;
	case IQ_YEE:
		patch_yee(ctx);
		break;
	case IQ_YCUVM10:
		patch_ycuvm(ctx, out);
		break;
	default:
		break;
	}
}

/* These entry points also serve callers that use the fixed output slots. */
#define IQ_COLOR_PATCH(name, ip, slot)					\
	int iq_adjust_##name(struct iq_ctx *ctx);				\
	int iq_adjust_##name(struct iq_ctx *ctx)				\
	{								\
		iq_patch_ip(ctx, ip, color_bytes(ctx, slot));		\
		return 0;						\
	}

IQ_COLOR_PATCH(bnr, IQ_BNR, BNR_OUT)
IQ_COLOR_PATCH(nr3d, IQ_NR3D, NR3D_OUT)
IQ_COLOR_PATCH(obc, IQ_OBC, OBC_OUT)
IQ_COLOR_PATCH(obc_p1, IQ_OBC_P1, OBC_P1_OUT)
IQ_COLOR_PATCH(lsc, IQ_LSC, LSC_OUT)
IQ_COLOR_PATCH(alsc, IQ_ALSC, ALSC_OUT)
IQ_COLOR_PATCH(dpc, IQ_DPC, DPC_OUT)
IQ_COLOR_PATCH(antict, IQ_ANTICT, ANTICT_OUT)
IQ_COLOR_PATCH(rgbir, IQ_RGBIR, RGBIR_OUT)
IQ_COLOR_PATCH(wdr_local, IQ_WDR_LOCAL, WDRLOC_OUT)
IQ_COLOR_PATCH(spike_nr, IQ_SPIKE_NR, SPIKE_OUT)
IQ_COLOR_PATCH(yee, IQ_YEE, YEE_OUT)
IQ_COLOR_PATCH(ycuvm10, IQ_YCUVM10, YCUVM10_OUT)
