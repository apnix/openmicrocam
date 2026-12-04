/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include <linux/math64.h>
#include "awb.h"
#include "apex.h"

/* A row's value at this LV: rows hold a point every 10 LV, interpolated between. */
static u16 awb_weight(const u16 *row, u32 lv)
{
	unsigned int step = lv / 10;
	s32 fraction = lv % 10;

	if (step >= AWB_LV_POINTS - 1)
		return row[AWB_LV_POINTS - 1];
	return row[step] + fraction * (row[step + 1] - row[step]) / 10;
}

static void nonzero_totals(struct awb_totals *rgb)
{
	rgb->red = max(rgb->red, 1U);
	rgb->green = max(rgb->green, 1U);
	rgb->blue = max(rgb->blue, 1U);
}

static void rank_lights(struct isp_awb *awb)
{
	unsigned int i, place;

	memset(awb->best, AWB_LIGHTS, sizeof(awb->best));
	for (i = 0; i < AWB_LIGHTS; ++i) {
		u8 candidate = i;

		if (!awb->scan.meter[i].weight)
			continue;
		for (place = 0; place < ARRAY_SIZE(awb->best); ++place) {
			u8 held = awb->best[place];

			if (held == AWB_LIGHTS || awb->scan.meter[candidate].weight > awb->scan.meter[held].weight ||
			    (awb->scan.meter[candidate].weight == awb->scan.meter[held].weight && candidate < held)) {
				awb->best[place] = candidate;
				if (held == AWB_LIGHTS)
					break;
				candidate = held;
			}
		}
	}
}

void awb_find_lights(struct isp_awb *awb)
{
	unsigned int i;

	for (i = 0; i < AWB_LIGHTS; ++i) {
		struct awb_meter *m = &awb->scan.meter[i];
		u16 weight;

		nonzero_totals(&m->rgb);
		if (m->blocks < awb->min_blocks) {
			m->weight = 0;
			m->lv_weight = 0;
			continue;
		}
		weight = awb_weight(awb->light_weight[i], awb->lv);
		m->weight = weight * m->window_sum / 100;
		if (awb->algorithm == AWB_MULTI) {
			unsigned int speed = min_t(u8, awb->speed, 100);
			u16 dynamic = ((100 - speed) * awb->dynamic_weight[i] +
				       speed * awb->target_weight[i]) / 100;

			awb->dynamic_weight[i] = dynamic;
			m->weight = m->weight * dynamic / 100;
		} else {
			m->lv_weight = weight;
		}
	}
	rank_lights(awb);
}

void awb_find_user_lights(struct isp_awb *awb)
{
	u32 best_weight = 0;
	unsigned int i;

	awb->best_extra = AWB_EXTRA_LIGHTS;
	if (awb->advanced != 1 || !awb->extra.enabled)
		return;
	for (i = 0; i < AWB_EXTRA_LIGHTS; ++i) {
		struct awb_meter *m = &awb->scan.extra_meter[i];

		if (!awb->extra_state[i].valid)
			continue;
		nonzero_totals(&m->rgb);
		m->weight = m->blocks >= awb->min_blocks ? m->window_sum : 0;
		if (m->weight > best_weight) {
			best_weight = m->weight;
			awb->best_extra = i;
		}
	}
}

static struct awb_pair gains_from_sums(u64 red, u64 green, u64 blue)
{
	u64 numerator = green * AWB_ONE;

	return (struct awb_pair){
		div64_u64(numerator, red),
		div64_u64(numerator, blue),
	};
}

static struct awb_pair rounded_gains(struct awb_totals rgb, u32 half)
{
	return gains_from_sums(rgb.red + half, rgb.green + half, rgb.blue + half);
}

static struct awb_pair awb_gain_gray_world(struct isp_awb *awb)
{
	struct awb_totals rgb = awb->scan.gray;
	u32 half = awb->scan.samples / 2;

	rgb.red += half;
	rgb.green += half;
	rgb.blue += half;
	nonzero_totals(&rgb);
	return gains_from_sums(rgb.red, rgb.green, rgb.blue);
}

static struct awb_pair awb_gain_balance(struct isp_awb *awb)
{
	u64 total_red = 0, total_green = 0, total_blue = 0;
	unsigned int i;

	for (i = awb->first_light; i <= awb->last_light && i < AWB_LIGHTS; ++i) {
		const struct awb_meter *m = &awb->scan.meter[i];
		u32 half = m->window_sum / 2;

		total_red += (u64)m->lv_weight * (m->rgb.red + half);
		total_green += (u64)m->lv_weight * (m->rgb.green + half);
		total_blue += (u64)m->lv_weight * (m->rgb.blue + half);
	}
	return gains_from_sums(max_t(u64, total_red, 1), max_t(u64, total_green, 1), max_t(u64, total_blue, 1));
}

static struct awb_pair mix_gains(struct awb_pair a, u32 a_weight, struct awb_pair b, u32 b_weight)
{
	u32 sum = a_weight + b_weight;

	return (struct awb_pair){
		awb_div(a.red * a_weight + b.red * b_weight, sum),
		awb_div(a.blue * a_weight + b.blue * b_weight, sum),
	};
}

static struct awb_pair awb_gain_normal(struct isp_awb *awb)
{
	unsigned int first = awb->best[0], next = awb->best[1], third = awb->best[2];
	const struct awb_meter *main = &awb->scan.meter[first];
	struct awb_pair gain = rounded_gains(main->rgb, main->window_sum / 2);

	if (next < AWB_LIGHTS) {
		const struct awb_meter *other = &awb->scan.meter[next];
		u32 sum = main->weight + other->weight;
		struct awb_pair secondary = rounded_gains(other->rgb, other->window_sum / 2);

		gain = mix_gains(gain, main->weight, secondary, other->weight);
		if (first > 0 && first < AWB_LIGHTS - 1 &&
		    ((next == first - 1 && third == first + 1) ||
		     (next == first + 1 && third == first - 1))) {
			const struct awb_meter *m = &awb->scan.meter[third];

			if (other->weight && m->weight &&
			    awb_div(100 * m->weight, other->weight) > awb->third_threshold)
				gain = mix_gains(gain, sum, rounded_gains(m->rgb, m->blocks / 2), m->weight);
		}
	}
	return gain;
}

/* The best user area's own gain, when it saw light in each channel; else the gain given. */
static struct awb_pair awb_user_gain(struct isp_awb *awb, struct awb_pair gain)
{
	const struct awb_meter *m = &awb->scan.extra_meter[awb->best_extra];
	u32 half = m->blocks / 2;

	if (m->rgb.red + half && m->rgb.blue + half && m->rgb.green + half)
		return rounded_gains(m->rgb, half);
	return gain;
}

/* Toward the light's daylight gain, by the light's daylight weight at this LV. */
static struct awb_pair awb_mix_daylight(struct isp_awb *awb, struct awb_pair gain)
{
	const struct awb_light *day = &awb->light[3];
	u16 weight;

	weight = awb_weight(awb->daylight[awb->best[0]], awb->lv);
	gain.red = (gain.red * (100U - weight) + day->red * weight) / 100;
	gain.blue = (gain.blue * (100U - weight) + day->blue * weight) / 100;
	return gain;
}

/* Toward the best user area's gain, by its weight against the two best lights'. */
static struct awb_pair awb_mix_user(struct isp_awb *awb, struct awb_pair gain)
{
	const struct awb_meter *m = &awb->scan.extra_meter[awb->best_extra];
	u16 light, extra;
	u32 light_share, extra_share, sum;
	struct awb_pair user;

	if (!m->rgb.red || !m->rgb.green || !m->rgb.blue)
		return gain;

	light = awb->scan.meter[awb->best[0]].weight;
	if (awb->best[1] < AWB_LIGHTS)
		light += awb->scan.meter[awb->best[1]].weight;
	else
		light += awb->scan.fine[0].weight;
	extra = m->weight;
	sum = light + extra;
	light_share = awb_div(light * 100, sum);
	extra_share = awb_div(extra * 100, sum);
	user = rounded_gains(m->rgb, 0);
	gain.red = (gain.red * light_share + user.red * extra_share) / 100;
	gain.blue = (gain.blue * light_share + user.blue * extra_share) / 100;
	return gain;
}

/* The preferred ratios of the best light at this LV. */
static struct awb_pair awb_preferred(struct isp_awb *awb, struct awb_pair gain)
{
	unsigned int light = awb->best[0];
	u16 weight;

	weight = awb_weight(awb->prefer_red[light], awb->lv);
	if (weight != 100)
		gain.red = gain.red * weight / 100;
	weight = awb_weight(awb->prefer_blue[light], awb->lv);
	if (weight != 100)
		gain.blue = gain.blue * weight / 100;
	return gain;
}

static u8 awb_converged(struct isp_awb *awb)
{
	u32 delta = max(abs((s32)(awb->smooth[AWB_RED] - awb->target_gain.red)),
			abs((s32)(awb->smooth[AWB_BLUE] - awb->target_gain.blue)));

	if (awb->converged != 1) {
		awb->converged = delta <= awb->settle_threshold;
		if (awb->converged)
			awb->held_frames = 0;
	} else if (delta <= awb->release_threshold) {
		awb->held_frames = 0;
	} else if (awb->stabilizer.enabled == 1) {
		u32 gray_delta = max(abs((s32)(awb->gray_gain.red - awb->reference_gray.red)),
				     abs((s32)(awb->gray_gain.blue - awb->reference_gray.blue)));

		if (gray_delta <= awb->stabilizer.gray_delta)
			awb->held_frames = 0;
		else if (min(delta, gray_delta) > awb->stabilizer.gain_delta)
			awb->converged = 0;
		else
			awb->converged = ++awb->held_frames <= awb->stabilizer.frames;
	} else {
		awb->converged = 0;
	}

	return awb->converged;
}

static u16 awb_weighted_ct(struct isp_awb *awb)
{
	u32 total = 0, weighted = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(awb->best); ++i) {
		unsigned int light = awb->best[i];
		u32 weight;

		if (light >= AWB_LIGHTS)
			continue;
		weight = awb->scan.meter[light].weight;
		total += weight;
		weighted += weight * awb->light[light].ct;
	}
	return total && weighted ? weighted / total : awb->ct;
}

/* A step of speed percent from previous to target; a whole step at 100 and above. */
static u32 smooth_towards(u32 speed, u32 previous, u32 target)
{
	u32 next;

	if (speed >= 100)
		return target;
	next = (previous * (100 - speed) + target * speed) / 100;
	/* Advance by one unit if quantization would stop a change. */
	if (next == previous)
		next += (target > previous) - (target < previous);
	return next;
}

static void smooth_gain(struct isp_awb *awb, u8 speed, struct awb_pair next, u16 ct)
{
	awb->smooth[AWB_RED] = smooth_towards(speed, awb->smooth[AWB_RED], next.red);
	awb->smooth[AWB_BLUE] = smooth_towards(speed, awb->smooth[AWB_BLUE], next.blue);
	awb->ct = smooth_towards(speed, awb->ct, ct);
}

void awb_target_gain(struct isp_awb *awb)
{
	struct awb_pair next;
	bool has_extra = awb->advanced == 1 && awb->extra.enabled && awb->best_extra < AWB_EXTRA_LIGHTS;
	unsigned int i;
	u16 ct;

	awb->gray_gain = awb_gain_gray_world(awb);
	if (awb->algorithm == AWB_GRAY) {
		next = awb->gray_gain;
	} else if (awb->best[0] < AWB_LIGHTS) {
		next = awb->algorithm == AWB_BALANCE ? awb_gain_balance(awb) : awb_gain_normal(awb);
		next = awb_preferred(awb, awb_mix_daylight(awb, next));
		if (has_extra)
			next = awb_mix_user(awb, next);
	} else {
		next = awb->history[0].gain;
		if (has_extra)
			next = awb_user_gain(awb, next);
	}

	ct = awb_weighted_ct(awb);
	next.red = clamp_t(u32, next.red, awb->limits[0].low, awb->limits[0].high);
	next.blue = clamp_t(u32, next.blue, awb->limits[1].low, awb->limits[1].high);
	awb->target_gain = next;

	for (i = ARRAY_SIZE(awb->history) - 1; i > 0; --i)
		awb->history[i].gain = awb->history[i - 1].gain;
	awb->history[0].gain = next;

	if (!awb_converged(awb) || awb->jump == 1) {
		u8 speed = (u16)(awb->frame - awb->start_frame) < awb->jump_frames ? 100 : awb->speed;

		smooth_gain(awb, speed, next, ct);
		awb->settle_frames = 0;
		awb->jump = 0;
	} else if (awb->settle_frames < 3) {
		smooth_gain(awb, 50, next, ct);
		awb->settle_frames++;
	} else if (awb->settle_frames == 3) {
		awb->reference_gray = awb->gray_gain;
		awb->settle_frames++;
	}
}

void awb_apply_strength(struct isp_awb *awb)
{
	u32 red = awb->smooth[AWB_RED], blue = awb->smooth[AWB_BLUE];

	awb->output[AWB_RED] = awb->strength_red == 128 ? red : (red * awb->strength_red) >> 7;
	awb->output[AWB_BLUE] = awb->strength_blue == 128 ? blue : (blue * awb->strength_blue) >> 7;
}

void awb_check_gain(struct isp_awb *awb)
{
	u16 red = awb->output[AWB_RED], blue = awb->output[AWB_BLUE];
	u16 green = AWB_ONE;

	if (red < AWB_ONE && red < blue) {
		u32 scale = AWB_ONE * AWB_ONE / (red + 1);

		red = AWB_ONE;
		blue = (blue * scale) >> 10;
		green = scale;
	} else if (blue < AWB_ONE && blue < red) {
		u32 scale = AWB_ONE * AWB_ONE / (blue + 1);

		blue = AWB_ONE;
		red = (red * scale) >> 10;
		green = scale;
	}

	awb->output[AWB_RED] = clamp_t(u16, red, AWB_ONE, AWB_MAX_GAIN);
	awb->output[AWB_BLUE] = clamp_t(u16, blue, AWB_ONE, AWB_MAX_GAIN);
	awb->output[AWB_GREEN_RED] = clamp_t(u16, green, AWB_ONE, AWB_MAX_GAIN);
	awb->output[AWB_GREEN_BLUE] = awb->output[AWB_GREEN_RED];
}

void awb_apply_gain(struct isp_awb *awb)
{
	unsigned int i;

	for (i = 0; i < AWB_CHANNELS; ++i) {
		awb->out->gains[i] = awb->output[i];
		awb->applied[i] = (u16)awb->output[i];
	}
	awb->out->ct = awb->ct;
}

int awb_ct_to_gain(struct isp_awb *awb, u32 ct, u32 *red, u32 *blue)
{
	unsigned int i;

	for (i = 0; i < AWB_LIGHTS; ++i) {
		const struct awb_light *low = &awb->light[i];
		const struct awb_light *high;
		s32 span, position;

		if (ct < low->ct)
			continue;
		if (i == 0) {
			*red = low->red;
			*blue = low->blue;
			return 0;
		}
		high = low - 1;
		span = high->ct - low->ct;
		if (span <= 0)
			break;
		position = ct - low->ct;
		*red = max(1, low->red + position * (high->red - low->red) / span);
		*blue = max(1, low->blue + position * (high->blue - low->blue) / span);
		return 0;
	}
	*red = 1;
	*blue = 1;
	return -1;
}

void awb_manual_gain(struct isp_awb *awb)
{
	unsigned int i;

	for (i = 0; i < AWB_CHANNELS; ++i)
		if (awb->manual[i] > AWB_MAX_GAIN)
			return;
	for (i = 0; i < AWB_CHANNELS; ++i)
		awb->output[i] = awb->manual[i];
	awb_apply_gain(awb);
}

void awb_manual_ct_gain(struct isp_awb *awb)
{
	awb_ct_to_gain(awb, awb->manual_ct, &awb->output[AWB_RED], &awb->output[AWB_BLUE]);
	awb->ct = awb->manual_ct;
	awb_check_gain(awb);
	awb_apply_gain(awb);
}
