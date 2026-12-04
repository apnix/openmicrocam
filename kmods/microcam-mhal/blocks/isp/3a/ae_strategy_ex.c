// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Strategy-EX: a target that brings the mean, or the edge, of the brightest and the darkest share of the pixels to
 * their own targets, within offsets of the BV target; and the gamma blend ratio that follows how far it went.
 */
#include <linux/kernel.h>

#include "ae.h"


/* The fixed pixel count the counted shares are taken of. */
#define AE_EX_PIXELS 33909
/* The blend ratio with the target on the BV target: no blend either way. */
#define AE_EX_NO_BLEND 512

static bool tracing(const struct isp_ae *ae)
{
	return ae->debug & 0x800;
}

static s32 at_bv(const struct isp_ae *ae, int curve)
{
	return ae_curve_at(ae->strategy_ex.curve[curve], ae->bv);
}

/* Bring a luminance to its goal: the target that scales the current luminance by goal / now. */
static u32 scale(u32 y, u16 goal, u32 now, u32 least)
{
	now = max(now, least);
	return (y * goal + now / 2) / now;
}

int ae_ex_target(struct isp_ae *ae)
{
	u16 *info = ae->strategy_ex_info;
	u32 goal = ae->target, y = ae->cur_y[ae->set];
	u32 bright, dark, target;

	info[AE_EX_UPPER] = min_t(s32, goal + at_bv(ae, AE_EX_DARK_UP), 2550);
	info[AE_EX_LOWER] = max_t(s32, goal - at_bv(ae, AE_EX_BRIGHT_DOWN), 10);
	ae_ex_tone_y(ae);
	ae_ex_counts(ae);

	if (ae->strategy_ex.mode == 1) {
		/* The mean of each share onto its target. */
		bright = scale(y, at_bv(ae, AE_EX_BRIGHT_TARGET), info[AE_EX_BRIGHT_Y], 10);
		dark = scale(y, at_bv(ae, AE_EX_DARK_TARGET), info[AE_EX_DARK_Y], 10);
	} else {
		/* The luminance where each share is reached onto its level. */
		bright = scale(y, at_bv(ae, AE_EX_BRIGHT_LEVEL), ae->strategy_ex_reached[0], 1);
		dark = scale(y, at_bv(ae, AE_EX_DARK_LEVEL), ae->strategy_ex_reached[1], 1);
	}

	if (ae->strategy_ex.priority == 1)
		target = dark >= goal || dark > bright ? dark : min(goal, bright);
	else
		target = bright <= goal || bright < dark ? bright : max(goal, dark);
	ae->target_smooth = target > info[AE_EX_UPPER] ? info[AE_EX_UPPER] : max_t(u32, info[AE_EX_LOWER], target);
	if (tracing(ae))
		printk("ae: strategy ex target %u (bright %u, dark %u)\n", ae->target_smooth, bright, dark);
	return 0;
}

/* The mean luminance x10 of the bright and the dark share, and the luminance at which each is reached. */
int ae_ex_tone_y(struct isp_ae *ae)
{
	struct ae_hist_query *q = &ae->hist_query;
	int side;

	for (side = 0; side < 2; side++) {
		ae_hist_ask(q, ae->hist, 128, ae->hist_total, (struct ae_hist_request){ .direction = side },
				at_bv(ae, side ? AE_EX_DARK_SHARE : AE_EX_BRIGHT_SHARE));
		ae_hist_measure(ae, q);
		ae->strategy_ex_info[side ? AE_EX_DARK_Y : AE_EX_BRIGHT_Y] = q->y;
		ae->strategy_ex_reached[side] = q->reached;
	}
	return 0;
}

/* For the status only: the share of pixels at or above the bright level and at or below the dark level. */
int ae_ex_counts(struct isp_ae *ae)
{
	const u16 *hist = ae->hist_query.hist;
	s32 from = (u16)at_bv(ae, AE_EX_BRIGHT_LEVEL) >> 1;
	s32 to = (at_bv(ae, AE_EX_DARK_LEVEL) >> 1) & 0x7fff;
	u16 bright = 0, dark = 0;
	s32 bin;

	for (bin = AE_HIST_BINS - 1; bin >= from; bin--)
		bright += hist[bin];
	/* A dark level past the histogram's end counts all of it (the vendor's code reads past it). */
	for (bin = 0; bin <= min_t(s32, to, AE_HIST_BINS - 1); bin++)
		dark += hist[bin];
	ae->strategy_ex_info[AE_EX_BRIGHT_COUNT] = 1000 * bright / AE_EX_PIXELS;
	ae->strategy_ex_info[AE_EX_DARK_COUNT] = 1000 * dark / AE_EX_PIXELS;
	if (tracing(ae))
		printk("ae: strategy ex bins %d.. hold %u per mille, ..%d hold %u\n", from, ae->strategy_ex_info[AE_EX_BRIGHT_COUNT], to, ae->strategy_ex_info[AE_EX_DARK_COUNT]);
	return 0;
}

/*
 * How far the Strategy-EX target moved off the BV target, as a share of the largest offset allowed that way:
 * 0 all the way down, 512 none, 1024 all the way up. The status shows it three frames late.
 */
int ae_ex_gamma_blend(struct isp_ae *ae)
{
	u16 *blend = ae->strategy_ex_blend;
	u16 *info = ae->strategy_ex_info;
	u32 goal = ae->target, target = ae->target_smooth;
	u32 up = ae->strategy_ex_dark_max, down = ae->strategy_ex_bright_max;

	blend[3] = blend[2];
	blend[2] = blend[1];
	blend[1] = blend[0];
	if (ae->strategy_ex.enable != 1) {
		info[AE_EX_UPPER] = info[AE_EX_LOWER] = 0;
		info[AE_EX_BRIGHT_COUNT] = info[AE_EX_DARK_COUNT] = 0;
		info[AE_EX_BRIGHT_Y] = info[AE_EX_DARK_Y] = 0;
		blend[0] = AE_EX_NO_BLEND;
	} else {
		if (target > goal)
			blend[0] = AE_EX_NO_BLEND + (((target - goal) << 9) + up / 2) / up;
		else if (target < goal)
			blend[0] = AE_EX_NO_BLEND - (((goal - target) << 9) + down / 2) / down;
		else
			blend[0] = AE_EX_NO_BLEND;
		if (tracing(ae))
			printk("ae: gamma blend %u for target %u against %u (offsets up %u, down %u)\n", blend[0], target, goal, up, down);
	}
	info[AE_EX_BLEND] = blend[3];
	return 0;
}
