// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The scene target: by the strategy mode, the BV target moved so that the brightest or the darkest share of the
 * pixels lands on a target of its own, or the tone-balance target, or the BV target as it is (isp-5-3a.md §2.10).
 */
#include <linux/kernel.h>

#include "ae.h"

/* The strategy modes: bright-tone priority, dark-tone priority, auto. */
enum { AE_STRATEGY_BRIGHT, AE_STRATEGY_DARK, AE_STRATEGY_AUTO };

/* The places of a tone strategy's results: the share, its target, the share's mean, the scene target it asks. */
enum { AE_TONE_SHARE = 1, AE_TONE_GOAL, AE_TONE_MEAN, AE_TONE_TARGET };

static bool tracing(const struct isp_ae *ae)
{
	return ae->frame && (ae->debug & 0x4);
}

/* The mean of a share of the 128-bin luminance histogram, measured into the object's query. */
static struct ae_hist_query *measure(struct isp_ae *ae, const struct ae_hist_request *request, u32 permille)
{
	struct ae_hist_query *q = &ae->hist_query;

	ae_hist_ask(q, ae->hist, 128, ae->hist_total, *request, permille);
	ae_hist_measure(ae, q);
	return q;
}

/* The scene target that brings a mean onto a level: the current luminance scaled by level / mean, rounded. */
static u32 scaled_target(const struct isp_ae *ae, u32 level, u32 mean)
{
	return (level * ae->cur_y[ae->set] + mean / 2) / mean;
}

/* A value kept within the strategy's offsets below and above the BV target; the bounds stay in the object. */
static u32 within_strategy(struct isp_ae *ae, u32 value)
{
	s32 high = min_t(s32, ae->target + ae_curve_at(ae->strategy.upper, ae->bv), 2550);
	s32 low = max_t(s32, ae->target - ae_curve_at(ae->strategy.lower, ae->bv), 10);

	ae->target_upper = high;
	ae->target_lower = low;
	return value > (u32)high ? high : max(value, (u32)low);
}

/*
 * The target that brings the share's mean onto its goal, blended with the BV target by the strategy weight. The
 * bright tone can only lower the BV target, the dark tone only raise it.
 */
static void tone_target(struct isp_ae *ae, bool dark)
{
	struct ae_tone_strategy *tone = dark ? &ae->dark : &ae->bright;
	u32 goal = ae->target, weight = ae->strategy.weight, *result = tone->result, mean, wanted;
	struct ae_hist_query *q;

	result[AE_TONE_SHARE] = iq_lerp(0, 1024, ae_curve_at(tone->percent, ae->bv), dark ? 900 : 10, tone->sensitivity);
	result[AE_TONE_GOAL] = iq_lerp(0, 1024, ae_curve_at(tone->target, dark ? ae->bv : ae->range_ratio),
			dark ? 40 : goal, tone->strength);
	q = measure(ae, &tone->request, result[AE_TONE_SHARE]);

	/* The dark end is taken at four times the luminance, unrounded. */
	mean = result[AE_TONE_MEAN] = dark ? q->y4 : q->y;
	wanted = (dark ? 4 : 1) * result[AE_TONE_GOAL] * ae->cur_y[ae->set];
	wanted = result[AE_TONE_TARGET] = (wanted + mean / 2) / max(mean, 1u);
	if (dark ? wanted > goal : wanted < goal)
		ae->strategy_target = (weight * wanted + (1024 - weight) * goal + 512) >> 10;
	else
		ae->strategy_target = goal;
}

/* The tone strategies' target, kept within the strategy's offsets below and above the BV target. */
int ae_tone_target(struct isp_ae *ae)
{
	struct ae_strategy *strategy = &ae->strategy;

	if (strategy->mode == AE_STRATEGY_BRIGHT || strategy->mode == AE_STRATEGY_DARK)
		tone_target(ae, strategy->mode == AE_STRATEGY_DARK);
	ae->strategy_target = within_strategy(ae, ae->strategy_target);
	if (tracing(ae))
		printk("ae: strategy %u target %u within %d..%d\n", strategy->mode, ae->strategy_target, ae->target_lower, ae->target_upper);
	return ae->strategy_target;
}

/*
 * A tone-balance curve with every point moved towards its neutral value by the auto strength or sensitivity, read
 * at the BV. The curve is a copy: the object keeps the curve as read from the IQ file.
 */
static s32 moved_at_bv(const struct isp_ae *ae, struct ae_curve curve, s32 neutral, u32 by)
{
	int i, points = min_t(int, curve.points, ARRAY_SIZE(curve.y));

	for (i = 0; i < points; i++)
		curve.y[i] = iq_lerp(0, 1024, curve.y[i], neutral, by);
	return ae_curve_at(curve, ae->bv);
}

/* The mean of a share and of the sorted cells' share, blended by the weight of the sorted cells; at least 1. */
static u32 blended_mean(u32 sorted, u32 hist, u32 weight)
{
	return max((sorted * weight + hist * (1024 - weight) + 512) >> 10, 1u);
}

/*
 * The bright part: the brightest share onto a level read by the dynamic range. The level is scaled by the BV
 * weight's place between the level curve's last and first point, relative to the last, and is at least the BV target.
 */
static void balance_bright(struct isp_ae *ae)
{
	const struct ae_curve *level = &ae->balance_target;
	u32 *result = ae->balance_result, scale, goal;
	s32 last = level->points ? level->y[min_t(int, level->points, ARRAY_SIZE(level->y)) - 1] : 0;
	struct ae_hist_query *q;

	result[AE_TONE_SHARE] = moved_at_bv(ae, ae->balance_percent, 10, ae->auto_sensitivity);
	q = measure(ae, &ae->balance_request, result[AE_TONE_SHARE]);

	ae->balance_scale_weight = ae_curve_at(ae->balance_scale, ae->bv);
	scale = ((u32)iq_lerp(0, 1024, last, level->y[0], ae->balance_scale_weight) << 10) / max(last, 1);
	goal = (ae_curve_at(*level, ae->range_ratio) * min(scale, 1024u) + 512) >> 10;
	goal = iq_lerp(0, 1024, max(goal, ae->target), ae->target, ae->auto_strength);
	result[AE_TONE_GOAL] = goal;

	ae->balance_sorted = ae_sorted_mean(ae, 0, 1, result[AE_TONE_SHARE]);
	ae->balance_weight = ae_curve_at(ae->balance_sort_weight, ae->bv);
	result[AE_TONE_MEAN] = q->y;
	ae->balance_y = blended_mean(ae->balance_sorted, q->y, ae->balance_weight);
	ae->balance_bright = scaled_target(ae, goal, ae->balance_y);
}

/* The mid tone: the share from the bright end with half of the rest excluded, so a band in the middle. */
static void balance_mid(struct isp_ae *ae)
{
	struct ae_balance_part *mid = &ae->balance_mid;
	u32 *result = mid->result;
	struct ae_hist_query *q;

	result[AE_TONE_SHARE] = moved_at_bv(ae, mid->percent, 900, ae->auto_sensitivity);
	result[AE_TONE_GOAL] = moved_at_bv(ae, mid->target, 40, ae->auto_strength);
	ae->hist_query.exclude_permille = (1000 - result[AE_TONE_SHARE]) / 2;
	q = measure(ae, &mid->request, result[AE_TONE_SHARE]);
	q->y = max(q->y, 1u);

	result[0] = q->exclude_permille;
	result[AE_TONE_MEAN] = q->y;
	result[AE_TONE_TARGET] = scaled_target(ae, result[AE_TONE_GOAL], q->y);
}

/*
 * The dark part: the darkest share at four times the luminance, blended with the sorted cells' share; its target is
 * smoothed over frames, or taken at once while the start-up flicker detection converges at once.
 */
static void balance_dark(struct isp_ae *ae)
{
	struct ae_balance_part *dark = &ae->balance_dark;
	u32 *result = dark->result, target;
	struct ae_hist_query *q;

	result[AE_TONE_SHARE] = moved_at_bv(ae, dark->percent, 900, ae->auto_sensitivity);
	result[AE_TONE_GOAL] = moved_at_bv(ae, dark->target, 40, ae->auto_strength);
	q = measure(ae, &dark->request, result[AE_TONE_SHARE]);

	ae->balance_dark_sorted = ae_sorted_mean(ae, 0, 0, result[AE_TONE_SHARE]);
	ae->balance_dark_y = blended_mean(4 * ae->balance_dark_sorted, q->y4, ae->balance_dark_weight);
	result[AE_TONE_MEAN] = q->y;
	target = result[AE_TONE_TARGET] = min(scaled_target(ae, 4 * result[AE_TONE_GOAL], ae->balance_dark_y), 2550u);
	ae->balance_dark_smooth = (3 * ae->balance_dark_smooth + target + 2) >> 2;
}

/* The highlight limit: the brightest share onto its level, or the BV target when the share is black; 100..2000. */
static void balance_highlight(struct isp_ae *ae)
{
	struct ae_balance_part *highlight = &ae->balance_highlight;
	u32 *result = highlight->result, target = ae->target;
	struct ae_hist_query *q;

	result[AE_TONE_SHARE] = ae_curve_at(highlight->percent, ae->bv);
	result[AE_TONE_GOAL] = ae_curve_at(highlight->target, ae->bv);
	q = measure(ae, &highlight->request, result[AE_TONE_SHARE]);
	result[AE_TONE_MEAN] = q->y;
	if (q->y)
		target = scaled_target(ae, result[AE_TONE_GOAL], q->y);
	result[AE_TONE_TARGET] = clamp_t(u32, target, 100, 2000);
}

/*
 * The tone-balance target: the highest of the dark and mid targets and the dark level, held under the highlight
 * limit, but not below the bright target; then kept within the strategy's offsets.
 */
int ae_balance_target(struct isp_ae *ae)
{
	u32 floor, target;

	balance_bright(ae);
	balance_mid(ae);
	balance_dark(ae);
	balance_highlight(ae);
	floor = max3(ae->balance_dark_smooth, ae->balance_mid.result[AE_TONE_TARGET],
		     ae->balance_dark.result[AE_TONE_GOAL]);
	target = max(min(ae->balance_highlight.result[AE_TONE_TARGET], floor), ae->balance_bright);
	ae->balance_value = within_strategy(ae, target);
	if (tracing(ae))
		printk("ae: tone balance bright %u mid %u dark %u highlight %u -> %u within %d..%d\n", ae->balance_bright, ae->balance_mid.result[AE_TONE_TARGET], ae->balance_dark_smooth, ae->balance_highlight.result[AE_TONE_TARGET], ae->balance_value, ae->target_lower, ae->target_upper);
	return 0;
}

int ae_scene_target(struct isp_ae *ae)
{
	u32 target = ae->target;

	ae_dynamic_range(ae);
	if (ae->strategy.mode != AE_STRATEGY_AUTO) {
		target = ae_tone_target(ae);
	} else if (ae->stretch == 1) {
		ae_balance_target(ae);
		target = ae->balance_value;
	}
	if (tracing(ae))
		printk("ae: scene target %u at bv %d\n", target, ae->bv);
	return target;
}
