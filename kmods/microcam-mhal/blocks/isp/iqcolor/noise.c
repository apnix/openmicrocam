/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "color.h"

enum {
	NOISE_BINS = 12, NOISE_CHANNELS = 3, AE_CELLS = 32 * 32,
	NOISE_ESTIMATE_STRIDE = 0xa8,
	NR3D_K1 = 0x192, NR3D_K2 = 0x194,
	NR3D_MEAN = 0x72, NR3D_HDR_MEAN = 0x102,
	NR3D_MOTION = 0x196, NOISE_HISTORY = offsetof(struct iq_ctx, run.nr3d.thresholds),
	NR3D_GAIN_BY_LUMA = offsetof(struct iq_ctx, run.nr3d.profile[0]),
	NR3D_THRESHOLD_BY_LUMA = offsetof(struct iq_ctx, run.nr3d.profile[1]),
};

/* Each invocation saves the AE luminance for the next invocation. */
static u8 ae_previous_luma[AE_CELLS];

static u32 noise_divide(u32 numerator, u32 denominator)
{
	return denominator ? numerator / denominator : 0;
}

static int noise_blend(const struct iq_ctx *ctx, unsigned int iso, int lo, int hi)
{
	const u32 *gain = ctx->index.gain_table;

	return iq_param_blend(0, 1, ctx->index.gain, gain[lower_row(iso)], gain[iso], lo, hi);
}

static void noise_fill_missing(u32 values[NOISE_BINS], u16 fallback)
{
	unsigned int first = 0, last = NOISE_BINS - 1, i;

	while (first < NOISE_BINS && !values[first])
		first++;
	if (first == NOISE_BINS) {
		for (i = 0; i < NOISE_BINS; i++)
			values[i] = fallback;
		return;
	}
	while (!values[last])
		last--;
	for (i = 0; i < first; i++)
		values[i] = values[first];
	for (i = last + 1; i < NOISE_BINS; i++)
		values[i] = values[last];
	for (i = first + 1; i < last; i++) {
		unsigned int next;

		if (values[i])
			continue;
		for (next = i + 1; !values[next]; next++)
			;
		values[i] = (values[i - 1] + values[next]) / 2;
	}
}

static void update_noise_state(u8 *state, u32 value, u16 weight)
{
	u16 old = get_unaligned_le16(state);
	s32 delta = value - old;

	put_unaligned_le16(old + ((s32)((u32)delta * weight) / 4), state);
}

static int noise_profile(struct iq_ctx *ctx, u8 *out, u32 pipe)
{
	const u8 *ne = ctx->input->ne;
	const u16 *params = ctx->run.nr3d.dimensions;
	u8 *history = color_bytes(ctx, NOISE_HISTORY);
	unsigned int channel, i;

	if (pipe || !ne)
		return -1;

	for (channel = 0; channel < NOISE_CHANNELS; channel++, ne += NOISE_ESTIMATE_STRIDE) {
		unsigned int first = channel * NOISE_BINS * sizeof(u16);
		u32 mean[NOISE_BINS], spread[NOISE_BINS];
		u16 levels[NOISE_BINS];
		u16 any = 0;

		for (i = 0; i < NOISE_BINS; i++) {
			u16 samples = get_unaligned_le16(ne + 0x48 + 2 * i);
			u16 deviations = get_unaligned_le16(ne + 0x90 + 2 * i);

			levels[i] = get_unaligned_le16(ne + 2 * i);
			any |= levels[i];
			mean[i] = samples > params[0] ?
				  noise_divide(get_unaligned_le32(ne + 0x18 + 4 * i), samples) : 0;
			spread[i] = deviations > params[0] ?
				    noise_divide(get_unaligned_le32(ne + 0x60 + 4 * i), deviations) : 0;
		}
		if (!any)
			return -1;
		noise_fill_missing(mean, params[1]);
		noise_fill_missing(spread, params[2]);
		for (i = 0; i < NOISE_BINS; i++) {
			u8 *state = history + first + 2 * i;
			const size_t plane = NOISE_BINS * NOISE_CHANNELS * sizeof(u16);

			update_noise_state(state, levels[i], params[3]);
			update_noise_state(state + plane, mean[i], params[3]);
			update_noise_state(state + 2 * plane, spread[i], params[3]);
		}
	}
	memcpy(out + NR3D_MEAN, history + 0x48, 0x90);
	return 0;
}

static void noise_motion(struct iq_ctx *ctx, u8 *out, u32 pipe, u32 iso)
{
	const u8 *ne = ctx->input->ne;
	u8 *motion = out + NR3D_MOTION;
	u8 *noise, *th_by_luma, *gain_by_luma;
	unsigned int bin, channel, lo = lower_row(iso);
	u16 k1, k2;

	if (pipe)
		return;
	if (!ctx->run.bayer_path)
		noise = color_bytes(ctx, NOISE_HISTORY + 0x48);
	else
		noise = out + (ctx->input->pipe == 1 ? NR3D_HDR_MEAN : NR3D_MEAN);

	k1 = get_unaligned_le16((out + NR3D_K1));
	k2 = get_unaligned_le16((out + NR3D_K2));
	if (ne && get_unaligned_le16(ne + 0x1f8) == 0xdb01) {
		k1 = ne[0x1fb];
		k2 = ne[0x1fa];
	} else if (ne && get_unaligned_le16(ne + 0x1f8) == 0xdb02) {
		pr_info("iq: motion threshold factor %u, gain factor %u\n", k1, k2);
	}

	th_by_luma = color_bytes(ctx, NR3D_THRESHOLD_BY_LUMA);
	gain_by_luma = color_bytes(ctx, NR3D_GAIN_BY_LUMA);
	for (bin = 0; bin < NOISE_BINS; bin++) {
		u8 th = noise_blend(ctx, iso, th_by_luma[lo * NOISE_BINS + bin],
				    th_by_luma[iso * NOISE_BINS + bin]);
		u8 gain = noise_blend(ctx, iso, gain_by_luma[lo * NOISE_BINS + bin],
				      gain_by_luma[iso * NOISE_BINS + bin]);

		for (channel = 0; channel < NOISE_CHANNELS; channel++) {
			unsigned int at = 2 * (channel * NOISE_BINS + bin);
			const size_t plane = NOISE_BINS * NOISE_CHANNELS * sizeof(u16);
			u32 limit = (u32)k1 * th * get_unaligned_le16(noise + at) >> 11;
			u32 factor = (u32)k2 * gain * get_unaligned_le16(noise + plane + at) >> 11;

			put_unaligned_le16(min(limit, 0x3fffU), motion + at);
			put_unaligned_le16(4096 / clamp(factor, 1U, 4096U), motion + plane + at);
		}
	}
}

static bool ae_controls(struct iq_ctx *ctx, u8 *controls)
{
	const u8 *api = ctx->api_payloads.dummy;
	unsigned int iso = (u8)ctx->index.index, lo = lower_row(iso), i;
	unsigned int first = 12, stride = 0x604;
	bool manual = get_unaligned_le32(api + 4) != 0;

	if (get_unaligned_le32(api) != 1)
		return false;
	if (manual)
		iso = lo = IQ_ISO_ROWS;
	for (i = 0; i < 4; i++) {
		s16 a = get_unaligned_le16(api + first + lo * stride + 2 * i);
		s16 b = get_unaligned_le16(api + first + iso * stride + 2 * i);

		if (a == -1 || b == -1)
			return false;
		if (controls)
			controls[i] = manual ? a : noise_blend(ctx, iso, a, b);
	}
	return true;
}

static void ae_noise_adjustment(struct iq_ctx *ctx, u8 *out)
{
	const struct isp_ae_block *ae = ctx->input->ae;
	unsigned int i, change = 0;
	u8 *k1 = out + NR3D_K1, *k2 = out + NR3D_K2;
	u8 control[4];

	if (ae) {
		for (i = 0; i < AE_CELLS; i++) {
			unsigned int distance = abs((int)ae[i].y - ae_previous_luma[i]);

			change = max(change, distance);
			ae_previous_luma[i] = ae[i].y;
		}
	}

	if (!ae_controls(ctx, control))
		return;
	if (change < control[0]) {
		put_unaligned_le16(min(get_unaligned_le16(k1) * control[1] / 64, 255), k1);
		put_unaligned_le16(min(get_unaligned_le16(k2) * control[2] / 64, 0x27f6), k2);
	}
	if (control[3])
		pr_info("iq: luminance change %u, limit %u, motion factors %u/%u\n",
			change, control[0], get_unaligned_le16(k1), get_unaligned_le16(k2));
}

int iq_nr3d_ae_rerun(struct iq_ctx *ctx)
{
	if (ae_controls(ctx, NULL))
		iq_run_ip(ctx, IQ_NR3D, (u8)ctx->index.index, (u8)ctx->run.mode[IQ_NR3D]);
	return 0;
}

void iq_patch_nr3d(struct iq_ctx *ctx, u8 *out)
{
	u8 *k1 = out + NR3D_K1, *k2 = out + NR3D_K2;

	ae_noise_adjustment(ctx, out);
	k1[0] = min(k1[0] * iq_temperature_value(ctx, TEMP_NR3D_K1) / 50, 255);
	put_unaligned_le16(min(get_unaligned_le16(k2) * iq_temperature_value(ctx, TEMP_NR3D_K2) / 50,
			       0x27f6), k2);
	if (ctx->run.bayer_path || !noise_profile(ctx, out, 0))
		noise_motion(ctx, out, 0, (u8)ctx->index.index);
}
