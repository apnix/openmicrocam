/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/printk.h>
#include <linux/string.h>
#include "awb.h"
#include <linux/math64.h>

void awb_check_reference_white(struct isp_awb *awb)
{
	static const u16 weights[] = { 200, 100, 20 };
	unsigned int i, best = AWB_LIGHTS, current_ref = awb->reference_white;
	u32 threshold, share;

	for (i = awb->first_light; i <= awb->last_light && i < AWB_LIGHTS; ++i) {
		const struct awb_meter *m = &awb->scan.meter[i];

		awb->white_score[i] = 0;
		if (m->blocks < awb->min_blocks)
			continue;
		awb->white_score[i] = m->blocks * awb->white_weight[i];
		if (best == AWB_LIGHTS || awb->white_score[best] < awb->white_score[i])
			best = i;
	}
	if (best == AWB_LIGHTS || best == current_ref)
		return;

	threshold = best >= 3 && abs((int)best - (int)current_ref) == 1 ? 100 : 800;
	share = awb_div(100 * awb->white_score[best], awb->white_score[current_ref] + 1);
	if (share <= threshold || ++awb->white_frames <= 10)
		return;

	awb->reference_white = best;
	awb->white_frames = 0;
	for (i = 0; i < AWB_LIGHTS; ++i) {
		unsigned int distance = abs((int)i - (int)best);

		awb->target_weight[i] = i >= awb->first_light && i <= awb->last_light &&
				       distance < ARRAY_SIZE(weights) ? weights[distance] : 10;
	}
}

static int awb_multi_smooth(struct isp_awb *awb, u32 *counts)
{
	unsigned int first = 2 * awb->first_light;
	unsigned int last = min_t(unsigned int, 2 * awb->last_light, AWB_FINE_LIGHTS - 1);
	unsigned int i;

	for (i = first; i <= last; ++i) {
		u32 before = i == first ? (i + 1 < AWB_FINE_LIGHTS ? awb->scan.fine[i + 1].blocks : 0) :
			     awb->scan.fine[i - 1].blocks;
		u32 after = i == last ? before : awb->scan.fine[i + 1].blocks;

		counts[i] = (before + 18 * awb->scan.fine[i].blocks + after) / 20;
	}
	return 0;
}

struct awb_peaks { u8 index[2]; u16 count[2]; };

/* The two largest local peaks of the smoothed fine counts; their places stay none (19) unless there are two. */
static unsigned int find_peaks(struct isp_awb *awb, const u32 *counts, struct awb_peaks *peaks)
{
	unsigned int first = 2 * awb->first_light;
	unsigned int last = min_t(unsigned int, 2 * awb->last_light, AWB_FINE_LIGHTS - 1);
	struct awb_peaks found = { { AWB_FINE_LIGHTS, AWB_FINE_LIGHTS } };
	unsigned int i, n = 0;

	for (i = first; i <= last; ++i) {
		u32 value = counts[i];

		if (value < awb->min_blocks || (i > first && value < counts[i - 1]) ||
		    (i < last && value < counts[i + 1]))
			continue;
		++n;
		if (value > found.count[0]) {
			found.index[1] = found.index[0];
			found.count[1] = found.count[0];
			found.index[0] = i;
			found.count[0] = value;
		} else if (value > found.count[1]) {
			found.index[1] = i;
			found.count[1] = value;
		}
	}
	if (n >= 2)
		*peaks = found;
	else
		awb->multi_detected = 0;
	memcpy(awb->peak, peaks->index, sizeof(awb->peak));
	return n;
}

static s8 target_ratio(u16 first, u16 last, u16 one, u16 other, s32 sign, u8 strength)
{
	s32 span = abs(first - last);
	s32 ratio = span ? sign * 100 * abs(one - other) / span : 0;

	return ratio * strength / 100;
}

static void awb_multi_target_ratio(struct isp_awb *awb, const struct awb_peaks *peaks)
{
	const struct awb_light *first = &awb->light[awb->first_light];
	const struct awb_light *last = &awb->light[awb->last_light];
	const struct awb_light *one, *other;
	int peak_a = peaks->index[0], peak_b = peaks->index[1];
	int ref = awb->reference_white;
	int da = 2 * ref - peak_a, db = 2 * ref - peak_b;
	int sign;

	awb->target_ratio[0] = 0;
	awb->target_ratio[1] = 0;
	awb->multi_detected = awb_div(peaks->count[0], peaks->count[1]) <= awb->multi_sensitivity;
	if (!awb->multi_detected)
		return;

	if ((da < 0 && db < 0) || (da > 0 && db > 0)) {
		one = &awb->light[peak_a / 2];
		other = &awb->light[peak_b / 2];
		sign = da < 0 ? -1 : 1;
	} else {
		int farther, nearer;

		if (abs(da) == abs(db))
			return;
		farther = abs(da) > abs(db) ? peak_a : peak_b;
		nearer = farther == peak_a ? peak_b : peak_a;
		one = &awb->light[ref];
		other = &awb->light[farther / 2];
		sign = farther > nearer ? -1 : 1;
	}
	awb->target_ratio[0] = target_ratio(first->red, last->red, one->red, other->red,
					    sign, awb->multi_strength);
	awb->target_ratio[1] = target_ratio(first->blue, last->blue, one->blue, other->blue,
					    sign, awb->multi_strength);
}

static int awb_multi_ratio_step(struct isp_awb *awb)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(awb->ratio); ++i) {
		int old = awb->ratio[i];
		int delta = awb->target_ratio[i] - old;

		awb->previous_ratio[i] = old;
		awb->ratio[i] = old + clamp(delta, -3, 3);
	}
	return 0;
}

/* A CCM entry between left at start and right at stop; entries above 0x1000 are 13-bit negatives. The sum is
 * unsigned: a negative entry wraps in it, and the signed division of the sum keeps that. */
static s32 awb_ccm_blend(u32 x, u32 start, u32 stop, u32 left, u32 right)
{
	u32 fraction;
	u64 sum;

	if (left == right || x > stop)
		return right;
	if (x < start)
		return left;
	if (left > 0x1000)
		left -= 0x2000;
	if (right > 0x1000)
		right -= 0x2000;
	fraction = (x - start) * AWB_ONE / (stop - start);
	sum = (u64)left * AWB_ONE + AWB_ONE / 2 + (u64)((s64)right - left) * fraction;
	return div64_s64((s64)sum, AWB_ONE);
}

static void awb_multi_ccm(struct isp_awb *awb)
{
	unsigned int i, col;

	awb->out->ccm_update = 0;
	for (i = 0; i < ARRAY_SIZE(awb->ratio); ++i) {
		int ratio = awb->ratio[i];
		unsigned int row = 2 * i;

		if (awb->ccm_dirty != 1 && ratio == awb->previous_ratio[i])
			continue;
		for (col = 0; col < 3; ++col) {
			unsigned int c = 3 * row + col;
			u16 identity = row == col ? AWB_ONE : 0;

			awb->out->ccm[c] = ratio ? awb_ccm_blend(abs(ratio), 0, 100,
								 identity, awb->reference_ccm[ratio > 0][c]) :
						 identity;
		}
		awb->out->ccm_update = 1;
	}
	awb->ccm_dirty = 0;
}

void awb_multi_check(struct isp_awb *awb)
{
	if (awb->multi_on == 1) {
		u32 counts[AWB_FINE_LIGHTS] = {};
		struct awb_peaks peaks = { { AWB_FINE_LIGHTS, AWB_FINE_LIGHTS } };

		awb_multi_smooth(awb, counts);
		if (find_peaks(awb, counts, &peaks) >= 2)
			awb_multi_target_ratio(awb, &peaks);
		else
			awb->target_ratio[0] = awb->target_ratio[1] = 0;
	} else {
		awb->target_ratio[0] = awb->target_ratio[1] = 0;
	}
	awb_multi_ratio_step(awb);
	awb_multi_ccm(awb);
	if (awb->debug_level == 3)
		pr_info("ISP AWB mixed light: peak %u/%u, ratio %d/%d\n",
			awb->peak[0], awb->peak[1], awb->ratio[0], awb->ratio[1]);
}
