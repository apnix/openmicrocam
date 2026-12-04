// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Where the AE stands: the histogram tops, the table ends the exposure reached, whether it may rest, and the
 * ISP gain an RGB-IR ratio asks for.
 */
#include <linux/kernel.h>

#include "ae.h"


static u32 distance(s32 a, s32 b)
{
	s32 d = a - b;

	return d < 0 ? -d : d;
}

/* The luminance histogram's total and its brightest occupied bin, in 8-bit luminance. */
void ae_hist_top(struct isp_ae *ae)
{
	u32 total = 0;
	u8 top = 0;
	int bin;

	for (bin = ARRAY_SIZE(ae->hist) - 1; bin >= 0; bin--) {
		if (ae->hist[bin] && !top)
			top = 2 * bin + 1;
		total += ae->hist[bin];
	}
	ae->hist_total = total;
	ae->hist_max = top;
}

/* The IR histogram's total. */
void ae_ir_hist_total(struct isp_ae *ae)
{
	u32 total = 0;
	int bin;

	for (bin = 0; bin < ARRAY_SIZE(ae->ir_hist); bin++)
		total += ae->ir_hist[bin];
	ae->ir_hist_total = total;
}

/*
 * The exposure sits at an end of the table: it did not move since the last frame and its BV is within the
 * tolerance of the darkest or the brightest row.
 */
u8 ae_on_table_end(struct isp_ae *ae)
{
	const struct isp_apex_exposure *prev = &ae->prev, *cur = &ae->cur;
	const struct isp_apex_exposure *first, *last;
	u32 rows = ae_table_rows(ae);
	u32 tolerance;

	if (prev->av != cur->av || prev->tv != cur->tv || ae_sv(prev) != ae_sv(cur))
		return 0;

	first = &ae->apex.row[0];
	last = &ae->apex.row[rows - 1];
	if (!ae->span.bright && !ae->span.dark)
		tolerance = prev->tv + ae_sv(prev) - (first->tv + ae_sv(first));
	else if (ae->span.dark == rows - 1 && ae->span.bright == rows - 1)
		tolerance = last->tv + ae_sv(last) - (prev->tv + ae_sv(prev));
	else if (ae->span.dark == ae->span.bright)
		tolerance = 0;
	else
		tolerance = 16;

	if ((s32)tolerance >= (s32)distance(cur->bv, last->bv))
		return 1;
	return (s32)tolerance >= (s32)distance(cur->bv, first->bv);
}

/* Converged, or held at an end of the table. */
u8 ae_stable_now(struct isp_ae *ae)
{
	ae->at_boundary = ae_on_table_end(ae);
	if (ae_converged(ae))
		return 1;
	return ae->at_boundary != 0;
}

/* The table's apertures do not span the user's F-number range. */
int ae_aperture_limited(struct isp_ae *ae)
{
	u32 rows = ae_table_rows(ae);

	if (ae->apex.row[0].av != isp_apex_aperture(ae->exp.f_number_max))
		return 1;
	return ae->apex.row[rows - 1].av != isp_apex_aperture(ae->exp.f_number_min);
}

/*
 * After convergence the exposure stays while the luminance is within the band around the converged one, until
 * the band's wait has passed. Returns 1 when the AE may move.
 */
int ae_time_buffer_holds(struct isp_ae *ae)
{
	struct ae_time_buffer *hold = &ae->time_buffer;
	u32 y = ae->cur_y[ae->set];
	bool below = y < hold->y;
	u32 band = below ? hold->band_below : hold->band_above;
	u32 wait = below ? hold->wait_below : hold->wait_above;

	if (ae->update != 1 && hold->enable && distance(y, hold->y) < band)
		return hold->frames > wait;
	hold->frames = max(hold->wait_below, hold->wait_above) + 1;
	return 1;
}

/* The ISP gain that gives `gain` at the current IR ratio, within the ISP gain range; the ratio follows a clamp. */
u32 ae_ir_isp_gain(struct isp_ae *ae, u32 gain)
{
	u32 isp_gain = gain * 10000 / ae->ir_ratio;

	if (isp_gain > ae->exp.isp_gain_limit)
		isp_gain = ae->exp.isp_gain_limit;
	else if (isp_gain < ae->exp.isp_gain_min)
		isp_gain = ae->exp.isp_gain_min;
	else
		return isp_gain;
	ae->ir_ratio = gain * 10000 / isp_gain;
	return isp_gain;
}
