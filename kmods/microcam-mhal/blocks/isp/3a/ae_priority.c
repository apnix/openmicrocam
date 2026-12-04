// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The priority exposure modes: the user fixes the aperture, the gain or the shutter, and the BV the table
 * interpolation found is kept by moving the other quantities within the exposure table's ranges.
 */
#include <linux/kernel.h>

#include "ae.h"

/* The table's two ends: the first row is the brightest (highest BV, shortest shutter, least gain). */
struct ae_ends {
	const struct isp_apex_exposure *first, *last;
};

static struct ae_ends table_ends(struct isp_ae *ae)
{
	return (struct ae_ends){ &ae->apex.row[0], &ae->apex.row[ae_table_rows(ae) - 1] };
}

/* value within [low, high], the upper end tested first. */
static s32 limit(s32 value, s32 low, s32 high)
{
	if (value > high)
		return high;
	return value < low ? low : value;
}

/* Store value within [low, high] and return the part that did not fit, with its sign. */
static s32 fit(s32 value, s32 low, s32 high, s32 *out)
{
	if (value < low) {
		*out = low;
		return value - low;
	}
	if (value > high) {
		*out = high;
		return value - high;
	}
	*out = value;
	return 0;
}

static void report_rest(const char *mode, s32 rest, const struct isp_apex_exposure *from,
		const struct isp_apex_exposure *to)
{
	printk("ae: %s priority: %d of the exposure does not fit the table; av %d tv %d sv %d -> av %d tv %d sv %d\n", mode, rest, from->av, from->tv, ae_sv(from), to->av, to->tv, ae_sv(to));
}

/*
 * The table aperture nearest av, the BV kept: the change goes to the shutter, then the gains; the ISP gain may go
 * one stop past the table's last row.
 */
void ae_snap_aperture(struct isp_ae *ae, struct isp_apex_exposure *next, s32 av)
{
	struct ae_ends end = table_ends(ae);
	struct isp_apex_exposure was = *next;
	s32 rest;

	next->av = ae_closest_av(ae, av, 2, 0);
	rest = fit(was.tv + was.av - next->av, end.last->tv, end.first->tv, &next->tv);
	rest = fit(was.sensor_sv - rest, end.first->sensor_sv, end.last->sensor_sv, &next->sensor_sv);
	rest = fit(was.digital_sv + rest, end.first->digital_sv, end.last->digital_sv + AE_EV, &next->digital_sv);
	next->bv = ae_bv(next);
	if (rest)
		report_rest("aperture", rest, &was, next);
}

/* Aperture priority: the user's aperture within the table's. */
int ae_move_aperture_priority(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next)
{
	struct ae_ends end = table_ends(ae);

	ae->manual.av = limit(ae->manual.av, end.last->av, end.first->av);
	ae_snap_aperture(ae, next, ae->manual.av);
	return 0;
}

/*
 * Gain priority: the user's sensor and ISP gains, the BV kept by the shutter; past the shutter's range the
 * aperture moves one table stop the way the gain moved.
 */
int ae_move_gain_priority(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next)
{
	struct ae_ends end = table_ends(ae);
	const struct isp_apex_exposure *first = end.first, *last = end.last;
	struct isp_apex_exposure was = *next;
	s32 move, top, bottom, tv, rest, wanted;
	u32 direction;

	ae->manual.sensor_sv = limit(ae->manual.sensor_sv, first->sensor_sv, last->sensor_sv);
	ae->manual.digital_sv = limit(ae->manual.digital_sv, first->digital_sv, last->digital_sv);
	move = ae_sv(&ae->manual) - ae_sv(&was);
	next->sensor_sv = limit(ae->manual.sensor_sv, first->sensor_sv, last->sensor_sv);
	next->digital_sv = limit(ae->manual.digital_sv, first->digital_sv, last->digital_sv);

	/* AV + TV must stay between the table's ends. */
	top = first->bv + ae_sv(first);
	bottom = last->bv + ae_sv(last);
	if (was.tv + was.av + move > top)
		move = top - (was.tv + was.av);
	if (was.tv + was.av + move < bottom)
		move = bottom - (was.tv + was.av);

	tv = was.tv + move;
	if (tv < last->tv || tv > first->tv) {
		direction = move >= 0;
		wanted = was.av + move;
	} else {
		direction = 2;
		wanted = was.av;
	}
	next->av = ae_closest_av(ae, wanted, direction, 0);
	/* The aperture's move is added to the shutter's, not taken from it: the BV holds only while the aperture stays. */
	rest = fit(was.tv + move + (next->av - was.av), last->tv, first->tv, &next->tv);
	next->bv = ae_bv(next);
	if (ae->debug & AE_DEBUG_FLOW)
		report_rest("gain", rest, &was, next);
	return 0;
}

/*
 * Shutter priority: the user's shutter, the BV kept by the gains; past their range the aperture moves one
 * table stop against the shutter.
 */
int ae_move_shutter_priority(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next)
{
	struct ae_ends end = table_ends(ae);
	const struct isp_apex_exposure *first = end.first, *last = end.last;
	struct isp_apex_exposure was = *next;
	s32 sv_first = ae_sv(first), sv_last = ae_sv(last);
	s32 top = first->bv + sv_first, bottom = last->bv + sv_last;
	s32 move, sv, wanted, rest;
	u32 direction;

	ae->manual.tv = limit(ae->manual.tv, last->tv, first->tv);
	/* AV + TV must stay between the table's ends. */
	if (ae->manual.tv + was.av > top)
		move = top - (was.tv + was.av);
	else
		move = ae->manual.tv - was.tv;
	if (was.tv + was.av + move < bottom)
		move = bottom - (was.tv + was.av);
	next->tv = was.tv + move;

	sv = ae_sv(&was) + move;
	if (sv < sv_first || sv > sv_last) {
		direction = move <= 0;
		wanted = was.av - move;
	} else {
		direction = 2;
		wanted = was.av;
	}
	next->av = ae_closest_av(ae, wanted, direction, 0);
	move += next->av - was.av;

	sv = ae_sv(&was) + move;
	if (sv < sv_first) {
		rest = sv - sv_first;
		next->sensor_sv = first->sensor_sv;
		next->digital_sv = first->digital_sv;
	} else if (sv > sv_last) {
		rest = sv - sv_last;
		next->sensor_sv = last->sensor_sv;
		next->digital_sv = last->digital_sv;
	} else {
		/* The sensor gain first, what it cannot take to the ISP gain. */
		next->digital_sv += fit(was.sensor_sv + move, first->sensor_sv, last->sensor_sv, &next->sensor_sv);
		rest = 0;
	}
	next->bv = ae_bv(next);
	if (rest)
		report_rest("shutter", rest, &was, next);
	return 0;
}
