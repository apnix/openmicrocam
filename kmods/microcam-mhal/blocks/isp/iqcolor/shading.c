/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "color.h"

enum {
	AE_SIDE = 32,
	HALF_LINE = AE_SIDE / 2,
	LINE_SLOTS = AE_SIDE * 2,
	ALSC_NEUTRAL = 1024,
	TRIM_NEUTRAL = 256,
};

enum shading_phase {
	SHADING_CHECK, COMPLEX_PAUSE, COMPLEX_WATCH, STABLE_PAUSE,
	STABLE_WATCH, NO_IMPROVEMENT, SHADING_NO_STATS, SHADING_TEST,
};

u32 iq_noise_power(const u16 *samples, int count, u32 mean);
void iq_shading_ready(struct shading_state *state, int full);

u32 iq_noise_power(const u16 *samples, int count, u32 mean)
{
	u32 energy = 0;
	unsigned int used = 0;
	int i;

	for (i = 0; i < count; i++) {
		u32 difference;

		if (!samples[i])
			continue;
		difference = 4 * (samples[i] - mean);
		energy += difference * difference;
		used++;
	}
	return used ? energy / used : 0;
}

/* A straight line through one half line of chroma samples (red or blue over green). */
struct line_trend {
	s32 intercept, slope;
	int error;
};

/* The least-squares line through the non-zero samples, and its mean distance from them. */
static struct line_trend fit_line(const u16 *samples)
{
	struct line_trend trend = { 0 };
	s32 sum_x = 0, sum_y = 0, sum_xx = 0, sum_xy = 0, used = 0, determinant;
	int i;

	for (i = 0; i < HALF_LINE; i++) {
		s32 x = i + 1, y = samples[i] * 32;

		if (!y)
			continue;
		sum_x += x;
		sum_y += y;
		sum_xx += x * x;
		sum_xy += x * y;
		used++;
	}
	determinant = used * sum_xx - sum_x * sum_x;
	if (determinant) {
		trend.intercept = (s32)((u32)sum_xx * sum_y - (u32)sum_x * sum_xy) / determinant;
		trend.slope = (s32)((u32)used * sum_xy - (u32)sum_x * sum_y) / determinant;
	}
	for (i = 0; i < HALF_LINE; i++)
		if (samples[i])
			trend.error += abs(trend.intercept + trend.slope * (i + 1) - samples[i] * 32);
	if (used)
		trend.error = (u32)trend.error / used;
	return trend;
}

/* The trim one line asks for: its slope, signed by the side of the centre it lies on. */
static u16 line_trim(struct line_trend trend, unsigned int slot)
{
	return (s16)(TRIM_NEUTRAL + (slot < HALF_LINE ? -1 : 1) * ((trend.slope + 4) / 8));
}

/* The lines' trims averaged, the line that fits its samples worst weighted least. */
static u16 average_trim(const u16 *horizontal, const u16 *vertical,
			const u8 *lines, unsigned int count, bool verbose)
{
	struct {
		int error;
		u16 trim;
	} fit[2 * LINE_SLOTS];
	unsigned int weight = 0, sum = 0, i, j;

	for (i = 0; i < count; i++) {
		unsigned int slot = lines[i] % LINE_SLOTS;
		const u16 *line = (lines[i] >= LINE_SLOTS ? vertical : horizontal) + slot * HALF_LINE;
		struct line_trend trend = fit_line(line);

		fit[i].error = trend.error;
		fit[i].trim = line_trim(trend, slot);
		if (verbose)
			pr_info("iq: shading line %u trim %d, line %d + %d x\n",
				lines[i], (s16)fit[i].trim, trend.intercept, trend.slope);
	}
	for (i = 0; i < count; i++) {
		unsigned int worst = i;

		for (j = i + 1; j < count; j++)
			if (fit[j].error > fit[worst].error)
				worst = j;
		swap(fit[i], fit[worst]);
		weight += i + 1;
		sum += (i + 1) * fit[i].trim;
	}
	return weight ? (sum + weight / 2) / weight : 0;
}

static u16 chroma_over_green(u8 value, u8 green, bool divide)
{
	if (!divide)
		return 255 * value;
	return green ? (255 * value + green / 2) / green : 0;
}

struct line_quality {
	u32 red, blue;
	unsigned int dropped;
};

static void store_sample(u16 *red, u16 *blue, const struct isp_ae_block *cell,
			 bool divide, unsigned int *dropped)
{
	if (cell->y < 10 || cell->y > 128) {
		*red = *blue = 0;
		(*dropped)++;
		return;
	}
	*red = chroma_over_green(cell->r, cell->g, divide);
	*blue = chroma_over_green(cell->b, cell->g, divide);
}

static u32 line_spread(const u16 *values, unsigned int count)
{
	u16 sum = 0;
	unsigned int i;

	for (i = 0; i < HALF_LINE; i++)
		sum += values[i];
	return iq_noise_power(values, HALF_LINE, (sum + count / 2) / count);
}

static struct line_quality measure_line(const u16 *red, const u16 *blue, unsigned int dropped)
{
	struct line_quality quality = { .dropped = dropped };

	if (dropped < HALF_LINE / 2) {
		quality.red = line_spread(red, HALF_LINE - dropped);
		quality.blue = line_spread(blue, HALF_LINE - dropped);
	}
	return quality;
}

static bool uniform_line(struct line_quality quality, u16 limit)
{
	return quality.dropped < HALF_LINE / 2 && quality.red < limit && quality.blue < limit;
}

/* The chroma samples of the centre lines, kept in ctx: [0] red, [1] blue. */
struct shading_samples {
	u16 *horizontal[2], *vertical[2];
};

struct shading_limits {
	u16 spread;
	u8 range, lines;
};

/*
 * Samples the lines through the centre of the AE grid, keeps those whose chroma is even
 * enough, and from them the red and blue trims. False when the picture gives too few.
 */
static bool shading_trims(const struct isp_ae_block *ae, const struct shading_samples *samples,
			  struct shading_limits limits, u8 debug, u32 frame, u16 trim[2])
{
	u8 uniform[2 * LINE_SLOTS];
	u16 luma = 0;
	unsigned int i, half, colour, count = 0;

	if (!ae || limits.range > HALF_LINE)
		return false;
	for (i = 0; i < AE_SIDE * AE_SIDE; i++)
		luma += ae[i].y;

	for (half = 0; half < 2; half++) {
		for (i = HALF_LINE - limits.range; i < HALF_LINE + limits.range; i++) {
			unsigned int slot = i + AE_SIDE * half;
			unsigned int offset = slot * HALF_LINE;
			u16 *hr = samples->horizontal[0] + offset, *hb = samples->horizontal[1] + offset;
			u16 *vr = samples->vertical[0] + offset, *vb = samples->vertical[1] + offset;
			unsigned int drops_h = 0, drops_v = 0, k;
			struct line_quality h, v;

			for (k = 0; k < HALF_LINE; k++) {
				unsigned int j = half * HALF_LINE + k;
				const struct isp_ae_block *row = ae + i * AE_SIDE + j;
				const struct isp_ae_block *col = ae + j * AE_SIDE + i;

				store_sample(hr + k, hb + k, row, row->g, &drops_h);
				store_sample(vr + k, vb + k, col, row->g, &drops_v);
			}
			h = measure_line(hr, hb, drops_h);
			v = measure_line(vr, vb, drops_v);
			if (debug == 4)
				pr_info("iq: shading line %u: H %u/%u (%u dropped), V %u/%u (%u dropped)\n",
					slot, h.red, h.blue, drops_h, v.red, v.blue, drops_v);
			if (uniform_line(h, limits.spread)) {
				uniform[count++] = slot;
				if (debug == 1 && frame % 5 == 0)
					pr_info("iq: uniform line %u: %u/%u\n", slot, h.red, h.blue);
			}
			if (uniform_line(v, limits.spread)) {
				uniform[count++] = slot + LINE_SLOTS;
				if (debug == 1 && frame % 5 == 0)
					pr_info("iq: uniform line %u: %u/%u\n", slot + LINE_SLOTS, v.red, v.blue);
			}
		}
	}
	if (count <= limits.lines || luma < 0x3c00)
		return false;

	for (colour = 0; colour < 2; colour++)
		trim[colour] = average_trim(samples->horizontal[colour], samples->vertical[colour],
					    uniform, count, debug == 255);
	return true;
}

void iq_shading_ready(struct shading_state *state, int full)
{
	state->window = 30;
	state->converged = state->failed = 0;
	if (full) {
		state->direction[0] = state->direction[1] = 0;
		state->previous[0] = state->previous[1] = 0xffff;
		state->retries = 0;
	}
}

static void correct_shading(struct iq_ctx *ctx, u16 *gain[3], unsigned int points)
{
	const u8 *api = ctx->api_payloads.alsc_ctrl;
	struct ae_curve curve;
	unsigned int scale[3], channel, i;
	u8 strength;

	if (get_unaligned_le32(api) != 1)
		return;

	memcpy(&curve, api + 16, sizeof(curve));
	strength = ae_curve_at(curve, ctx->input->bv);
	for (channel = 0; channel < 3; channel++)
		scale[channel] = strength * api[4 + channel * 3 + ctx->index.alsc_target] >> 7;

	for (i = 0; i < points; i++) {
		int minimum = min3(gain[0][i], gain[1][i], gain[2][i]);

		for (channel = 0; channel < 3; channel++) {
			int value = gain[channel][i];
			int chroma = minimum ? (u16)(value * ALSC_NEUTRAL / minimum) : 0;
			int factor = scale[channel];

			if (factor < 28)
				gain[channel][i] = ALSC_NEUTRAL + factor * (chroma - ALSC_NEUTRAL) / 28;
			else
				gain[channel][i] = chroma + ((factor - 28) * (value - chroma) + 64) / 100;
		}
	}
}

static void relax_trim(struct shading_state *state)
{
	state->gain[0] = (9 * state->gain[0] + TRIM_NEUTRAL) / 10;
	state->gain[1] = (9 * state->gain[1] + TRIM_NEUTRAL) / 10;
}

static void track_ratio(struct shading_state *state, unsigned int channel, u16 ratio)
{
	u16 before = state->previous[channel];

	if (before != 0xffff) {
		if (ratio < TRIM_NEUTRAL) {
			if (state->direction[channel] != 2 || ratio >= before)
				state->gain[channel]++;
			state->direction[channel] = 2;
		} else if (ratio > TRIM_NEUTRAL) {
			if (state->direction[channel] != 1 || ratio <= before)
				state->gain[channel]--;
			state->direction[channel] = 1;
		} else {
			state->converged++;
		}
	}
	state->previous[channel] = ratio;
}

static void enter_check(struct shading_state *state)
{
	state->phase = SHADING_CHECK;
	iq_shading_ready(state, 1);
}

static void pause_shading(struct shading_state *state, enum shading_phase phase, u8 count)
{
	state->phase = phase;
	state->pause = count;
}

static void update_shading(struct iq_ctx *ctx, struct shading_state *state, const u8 *api)
{
	const struct isp_ae_block *ae = ctx->input->ae;
	u8 debug = api[16];
	const struct shading_samples samples = {
		.vertical = { ctx->run.alsc_lines[0], ctx->run.alsc_lines[1] },
		.horizontal = { ctx->run.alsc_lines[2], ctx->run.alsc_lines[3] },
	};
	const struct shading_limits limits = {
		get_unaligned_le16(api + 4), clamp_t(u8, api[14], 8, 16), api[15],
	};
	u16 trim[2];
	bool valid;

	if (!state->started) {
		enter_check(state);
		state->gain[0] = state->gain[1] = TRIM_NEUTRAL;
		state->started = 1;
	}
	if (debug == 1)
		state->phase = SHADING_TEST;
	else if (!ae)
		state->phase = SHADING_NO_STATS;

	switch (state->phase) {
	case COMPLEX_PAUSE:
	case STABLE_PAUSE:
		if (--state->pause == 0)
			state->phase++;
		return;
	case NO_IMPROVEMENT:
		if (--state->pause == 0)
			enter_check(state);
		return;
	case SHADING_NO_STATS:
		if (ae)
			enter_check(state);
		else
			relax_trim(state);
		return;
	case SHADING_TEST:
		if (debug != 1) {
			enter_check(state);
			return;
		}
		break;
	case SHADING_CHECK:
	case COMPLEX_WATCH:
	case STABLE_WATCH:
		break;
	default:
		return;
	}

	valid = shading_trims(ae, &samples, limits, debug, ctx->run.frame, trim);

	switch (state->phase) {
	case SHADING_TEST:
		state->gain[0] = state->gain[1] = TRIM_NEUTRAL;
		break;
	case SHADING_CHECK:
		if (valid) {
			track_ratio(state, 0, trim[0]);
			track_ratio(state, 1, trim[1]);
		} else {
			state->previous[0] = state->previous[1] = 0xffff;
			state->direction[0] = state->direction[1] = 0;
			relax_trim(state);
			state->failed++;
		}
		if (!state->window) {
			if (state->converged >= 32)
				pause_shading(state, STABLE_PAUSE, 15);
			else if (state->failed > 14)
				pause_shading(state, COMPLEX_PAUSE, 15);
			else if (++state->retries >= 5)
				pause_shading(state, NO_IMPROVEMENT, 45);
			else
				iq_shading_ready(state, 0);
		}
		state->window--;
		break;
	case COMPLEX_WATCH:
	case STABLE_WATCH:
		if (!valid)
			pause_shading(state, COMPLEX_PAUSE, 15);
		else if (state->phase == STABLE_WATCH && abs(trim[0] - TRIM_NEUTRAL) <= 1 &&
			 abs(trim[1] - TRIM_NEUTRAL) <= 1)
			pause_shading(state, STABLE_PAUSE, 15);
		else
			enter_check(state);
		break;
	default:
		break;
	}
}

void iq_patch_alsc(struct iq_ctx *ctx, u8 *out)
{
	const u8 *api = ctx->api_payloads.alsc_adj;
	struct shading_state *state = &ctx->run.alsc_adj;
	u16 *gains[3] = { (void *)(out + 0x4a), (void *)(out + 0x3e0), (void *)(out + 0x776) };
	unsigned int points, channel, i;
	struct ae_curve curve;
	u8 strength;

	/* The grid stays within the gain tables: a larger one would run past them in every user of the grid. */
	ctx->run.alsc_width = min(out[10] + 1, IQ_ALSC_COLUMNS);
	ctx->run.alsc_height = min(out[12] + 1, IQ_ALSC_ROWS);
	points = ctx->run.alsc_width * ctx->run.alsc_height;
	correct_shading(ctx, gains, points);
	if (get_unaligned_le32(api) != 1) {
		state->started = 0;
		return;
	}

	update_shading(ctx, state, api);
	memcpy(&curve, api + 20, sizeof(curve));
	strength = ae_curve_at(curve, ctx->input->bv);
	for (channel = 0; channel < 2; channel++) {
		const u8 *limits = api + 6 + 4 * channel;
		u16 maximum = clamp_t(int, get_unaligned_le16(limits), 256, 512);
		u16 minimum = clamp_t(int, get_unaligned_le16(limits + 2), 128, 256);
		u16 *gain = gains[channel * 2];

		maximum = (maximum * strength + (100 - strength) * TRIM_NEUTRAL) / 100;
		minimum = (minimum * strength + (100 - strength) * TRIM_NEUTRAL) / 100;
		state->gain[channel] = clamp_t(u16, state->gain[channel], minimum, maximum);
		for (i = 0; i < points; i++)
			gain[i] = ALSC_NEUTRAL + (((gain[i] - ALSC_NEUTRAL) * state->gain[channel]) >> 8);
	}
	if (api[16] == 2)
		pr_info("iq: shading state %u, red %u/%u, blue %u/%u\n", state->phase,
			state->gain[0], state->previous[0], state->gain[1], state->previous[1]);
}
