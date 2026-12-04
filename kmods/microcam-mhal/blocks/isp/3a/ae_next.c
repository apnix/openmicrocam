// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The next exposure: the BV the step towards the target asks for, its place between two rows of the exposure
 * table, the exposure mode, then the limits and de-banding; for HDR the short frame from the long one.
 */
#include <linux/kernel.h>
#include <linux/math64.h>

#include "ae.h"

static bool tracing(const struct isp_ae *ae)
{
	return ae->frame && (ae->debug & AE_DEBUG_FLOW);
}

/* value within [low, high], the upper end tested first. */
static s32 within(s32 value, s32 low, s32 high)
{
	if (value > high)
		return high;
	return value < low ? low : value;
}

/* The APEX values at bv, linear between the span's two rows. */
static void interpolate(const struct ae_apex_table *table, const struct ae_span *span, s32 bv,
		struct isp_apex_exposure *out)
{
	const struct isp_apex_exposure *dark = &table->row[span->dark], *bright = &table->row[span->bright];

	out->av = iq_lerp(dark->bv, bright->bv, dark->av, bright->av, bv);
	out->tv = iq_lerp(dark->bv, bright->bv, dark->tv, bright->tv, bv);
	out->sensor_sv = iq_lerp(dark->bv, bright->bv, dark->sensor_sv, bright->sensor_sv, bv);
	out->digital_sv = iq_lerp(dark->bv, bright->bv, dark->digital_sv, bright->digital_sv, bv);
	out->bv = bv;
}

/*
 * The linear variant takes two plain rows of one aperture where the shutter and the sensor gain both stay, or one
 * of them stays and the ISP gain does too.
 */
static bool linear_rows(const struct ae_plain_table *plain, const struct ae_apex_table *apex,
		const struct ae_span *span)
{
	const struct ae_plain_row *dark = &plain->row[span->dark], *bright = &plain->row[span->bright];
	bool same_shutter = dark->shutter == bright->shutter, same_gain = dark->sensor_gain == bright->sensor_gain;

	if (dark->aperture != bright->aperture)
		return false;
	if (same_shutter && same_gain)
		return true;
	if (!same_shutter && !same_gain)
		return false;
	return apex->row[span->dark].digital_sv == apex->row[span->bright].digital_sv;
}

/* The plain aperture, shutter and sensor gain at the linear exposure, between the span's two rows. */
static void plain_at(const struct ae_plain_table *plain, const struct ae_span *span, u64 at, struct ae_exposure *exp)
{
	const struct ae_plain_row *dark = &plain->row[span->dark], *bright = &plain->row[span->bright];
	u64 from = plain->exposure[span->dark], to = plain->exposure[span->bright];

	exp->aperture = iq_lerp_u64(from, to, dark->aperture, bright->aperture, at);
	exp->shutter = iq_lerp_u64(from, to, dark->shutter, bright->shutter, at);
	exp->gain = iq_lerp_u64(from, to, dark->sensor_gain, bright->sensor_gain, at);
}

/* The ISP gain may not fall below the brighter row's. */
static u32 isp_gain_floor(const struct ae_plain_table *plain, const struct ae_span *span, u32 isp_gain)
{
	const struct ae_plain_row *bright = &plain->row[span->bright];
	u64 floor = div64_u64((u64)bright->gain << 10, bright->sensor_gain);

	return floor >= isp_gain ? floor : isp_gain;
}

/* The long frame's APEX exposure at bv, and its plain values: converted, or in the linear variant interpolated. */
int ae_interpolate(struct isp_ae *ae, s32 bv)
{
	struct ae_exposure *exp = &ae->exp;
	struct ae_span *span = &ae->span;
	u64 at = exp->next_exposure;
	u64 product;
	u32 isp_gain;

	span->bv = bv;
	ae_find_span(ae, span);
	interpolate(&ae->apex, span, bv, &ae->next);
	if (!(ae->debug & AE_DEBUG_LINEAR) || !linear_rows(&ae->table, &ae->apex, span)) {
		ae_apex_to_exposure(ae, ae->next, exp);
		return 0;
	}
	plain_at(&ae->table, span, at, exp);
	product = (u64)exp->shutter * exp->gain;
	isp_gain = div64_u64(at * ((u64)exp->aperture * exp->aperture) + (product >> 1), product);
	exp->isp_gain = isp_gain_floor(&ae->table, span, isp_gain);
	return 0;
}

int ae_interpolate_short(struct isp_ae *ae, s32 bv, u64 exposure)
{
	struct ae_exposure *exp = &ae->exp_short;
	struct ae_span *span = &ae->span_short;
	s32 f_squared;
	u32 isp_gain;

	span->bv = bv;
	ae_find_span_short(ae, span);
	interpolate(&ae->apex_short, span, bv, &ae->next_short);
	if (!(ae->debug & AE_DEBUG_LINEAR) || !linear_rows(&ae->table_short, &ae->apex_short, span)) {
		ae_apex_to_exposure(ae, ae->next_short, exp);
		return 0;
	}
	plain_at(&ae->table_short, span, exposure, exp);
	f_squared = (u32)exp->aperture * exp->aperture;
	isp_gain = div64_u64(exposure, div64_u64((u64)exp->shutter * exp->gain, (s64)f_squared));
	exp->isp_gain = isp_gain_floor(&ae->table_short, span, isp_gain);
	return 0;
}

/* A plain row's values over the exposure's, x1024. */
struct ae_row_ratios {
	u32 f_number, shutter, gain, isp_gain;
};

static void row_ratios(const struct ae_plain_row *row, const struct ae_exposure *exp, struct ae_row_ratios *ratio)
{
	ratio->f_number = (s32)((u32)row->aperture * row->aperture << 10) / (s32)((u32)exp->aperture * exp->aperture);
	ratio->shutter = (row->shutter << 10) / exp->shutter;
	ratio->gain = div64_u64((u64)row->sensor_gain << 10, exp->gain);
	ratio->isp_gain = div64_u64((u64)row->gain << 10, (u64)row->sensor_gain * exp->isp_gain);
}

/*
 * The linear variant's plain value on the way to a row's aperture: the row's own while what is left of the aperture
 * ratio covers the row's ratio, else the present value scaled by what is left (0 when gate is not above 1024).
 */
static u32 walk(u32 *left, u32 ratio, u32 gate, u32 now, u32 own)
{
	if (ratio > *left) {
		if (gate <= 1024)
			return 0;
		own = now * *left >> 10;
		*left = 1024;
		return own;
	}
	*left = (*left << 10) / ratio;
	return own;
}

static u32 walk_isp_gain(u32 left, u32 ratio, u32 now, const struct ae_plain_row *row)
{
	if (ratio > left)
		return ratio > 1024 ? now * left >> 10 : 0;
	return (row->gain << 10) / row->sensor_gain;
}

/* The two rooms the gains have towards the dark row; the ISP gain may go one stop past it. */
struct ae_rooms {
	s32 sensor, digital;
};

/*
 * Auto mode. With a user aperture range the table aperture nearest the interpolated one is taken; within one
 * aperture of the table the interpolation stands. Between two apertures the exposure moves to the bright row's
 * aperture when the dark side has the room, else to the dark row's when the bright side has it.
 */
int ae_move_auto(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next, struct ae_exposure *exp)
{
	const struct isp_apex_exposure *d = &ae->apex.row[dark], *b = &ae->apex.row[bright];
	const struct ae_plain_row *plain_d = &ae->table.row[dark], *plain_b = &ae->table.row[bright];
	const struct isp_apex_exposure n = *next;
	bool linear = ae->debug & AE_DEBUG_LINEAR;
	struct ae_row_ratios ratio_d, ratio_b;
	struct ae_rooms room = { d->sensor_sv - n.sensor_sv, d->digital_sv + AE_EV - n.digital_sv };
	struct ae_exposure plain = {};
	s32 tv_room, carry, tv = 0, sensor, digital;
	u32 left;

	if (ae_aperture_limited(ae)) {
		ae_snap_aperture(ae, next, n.av);
		return 0;
	}
	if (b->av == d->av)
		goto done;
	if (linear) {
		row_ratios(plain_d, exp, &ratio_d);
		row_ratios(plain_b, exp, &ratio_b);
	}

	tv_room = n.tv - d->tv;
	if (tv_room + room.sensor + room.digital >= b->av - n.av && room.sensor + room.digital >= AE_EV / 2) {
		/* To the bright row's aperture: the shorter shutter first, then the gains; the carry keeps its sign. */
		carry = n.av - b->av;
		if (abs(carry) < tv_room) {
			tv = carry;
			carry = 0;
		} else {
			tv = -tv_room;
			carry += tv_room;
		}
		if (abs(carry) < room.sensor) {
			sensor = carry;
			carry = 0;
		} else {
			sensor = room.sensor;
			carry -= room.sensor;
		}
		digital = abs(carry) < room.digital ? carry : room.digital;
		next->av = b->av;
		next->tv = n.tv + tv;
		next->sensor_sv = n.sensor_sv + sensor;
		next->digital_sv = n.digital_sv + digital;
		if (linear) {
			left = ratio_b.f_number;
			plain.aperture = plain_b->aperture;
			plain.shutter = walk(&left, ratio_d.shutter, ratio_d.shutter, exp->shutter, plain_d->shutter);
			plain.gain = walk(&left, ratio_d.gain, ratio_d.gain, exp->gain, plain_d->sensor_gain);
			plain.isp_gain = walk_isp_gain(left, ratio_d.isp_gain, exp->isp_gain, plain_d);
		}
	} else if (b->tv - n.tv + n.sensor_sv - b->sensor_sv + n.digital_sv - b->digital_sv >= n.av - d->av &&
			n.sensor_sv - b->sensor_sv + n.digital_sv - b->digital_sv >= AE_EV) {
		/* To the dark row's aperture: the longer shutter first, then the gains, still measured towards the dark row. */
		tv_room = b->tv - n.tv;
		carry = d->av - n.av;
		if (abs(carry) < tv_room) {
			tv = -carry;
			carry = 0;
		} else {
			tv = tv_room;
			carry += tv_room;
		}
		if (abs(carry) < room.sensor) {
			sensor = carry;
			carry = 0;
		} else {
			sensor = room.sensor;
			carry -= room.sensor;
		}
		digital = abs(carry) < room.digital ? carry : room.digital;
		next->av = d->av;
		next->tv = n.tv + tv;
		next->sensor_sv = n.sensor_sv - sensor;
		next->digital_sv = n.digital_sv - digital;
		if (linear) {
			left = ratio_d.f_number;
			plain.aperture = plain_d->aperture;
			/* The shutter's scaling is gated by the dark row's ratio here as well. */
			plain.shutter = walk(&left, ratio_b.shutter, ratio_d.shutter, exp->shutter, plain_b->shutter);
			plain.gain = walk(&left, ratio_b.gain, ratio_b.gain, exp->gain, plain_b->sensor_gain);
			plain.isp_gain = walk_isp_gain(left, ratio_b.isp_gain, exp->isp_gain, plain_b);
		}
	} else {
		goto done;
	}
	if (linear) {
		exp->aperture = plain.aperture;
		exp->shutter = plain.shutter;
		exp->gain = plain.gain;
		exp->isp_gain = plain.isp_gain;
	}
done:
	next->bv = ae_bv(next);
	if (tracing(ae))
		printk("ae: auto: av %d -> %d, tv %d -> %d, sv %d -> %d\n", n.av, next->av, n.tv, next->tv, ae_sv(&n), ae_sv(next));
	return 0;
}

static void to_plain(struct isp_ae *ae)
{
	ae_apex_to_exposure(ae, ae->next, &ae->exp);
}

/*
 * The long frame: the BV moved by the step towards the target (none while it holds, unless an update is forced),
 * within the table, then the exposure mode's choice within the user's limits.
 */
int ae_next_long(struct isp_ae *ae)
{
	struct isp_apex_exposure *next = &ae->next;
	struct ae_exposure *exp = &ae->exp;
	u32 last = ae_table_rows(ae) - 1;
	s32 bv;

	if (!ae->rgbir)
		ae_step_luminance(ae);
	else if (ae->rgbir_live)
		ae_rgbir_step(ae);
	else
		ae->delta_ev = 0;

	if ((!ae->delta_ev || ae->ratio == 1024) && !ae->update) {
		*next = ae->cur;
		return 0;
	}
	if (ae->flicker_strict == 1) {
		ae->delta_ev = 0;
		ae->ratio = 1024;
	}
	ae->prev = ae->cur;
	bv = min(ae->cur.bv - ae->delta_ev, ae->apex.row[0].bv);
	bv = max(bv, ae->apex.row[last].bv);
	if (tracing(ae))
		printk("ae: bv %d - %d -> %d (speed %u)\n", ae->cur.bv, ae->delta_ev, bv, ae->speed);
	if (ae->debug & AE_DEBUG_LINEAR) {
		u64 at = div64_u64(exp->exposure * ae->ratio, 1024);

		at = max(at, ae->table.exposure[0]);
		exp->next_exposure = min(at, ae->table.exposure[last]);
	}
	ae_interpolate(ae, bv);

	switch (ae->mode) {
	case 0:
		ae_move_auto(ae, ae->span.dark, ae->span.bright, next, exp);
		if (ae_aperture_limited(ae))
			to_plain(ae);
		break;
	case 1:
		ae_move_aperture_priority(ae, ae->span.dark, ae->span.bright, next);
		to_plain(ae);
		break;
	case 2:
		ae_move_gain_priority(ae, ae->span.dark, ae->span.bright, next);
		to_plain(ae);
		break;
	case 3:
		ae_move_shutter_priority(ae, ae->span.dark, ae->span.bright, next);
		to_plain(ae);
		ae_limit(ae, next, exp);
		return 0;
	case 4:
		*next = ae->manual;
		next->bv = ae_bv(next);
		to_plain(ae);
		ae_limit(ae, next, exp);
		return 0;
	default:
		return 0;
	}
	ae_limit(ae, next, exp);
	ae_deband(ae, next, exp);
	return 0;
}

/*
 * HDR short frame, gain priority and HDR 2: the long frame's gains (HDR 2) or the user's, the shutter keeping
 * the exposure within the short table.
 */
int ae_hdr_short_sv(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp)
{
	u32 last = ae_table_rows_short(ae) - 1;
	const struct isp_apex_exposure *first = &ae->apex_short.row[0], *end = &ae->apex_short.row[last];
	u32 gain = exp->gain, isp_gain = exp->isp_gain, shutter = exp->shutter, first_shutter;
	u64 gains, kept;
	s32 move, tv;

	if (ae->in->hdr == 2) {
		move = ae_sv(&ae->next) - ae_sv(apex);
		apex->sensor_sv = ae->next.sensor_sv;
		apex->digital_sv = ae->next.digital_sv;
		exp->gain = ae->exp.gain;
	} else {
		s32 sensor = within(ae->manual_short.sensor_sv, first->sensor_sv, end->sensor_sv);

		ae->manual_short.sensor_sv = sensor;
		move = sensor + ae->manual_short.digital_sv - ae_sv(apex);
		apex->sensor_sv = sensor;
		apex->digital_sv = within(ae->next.digital_sv, first->digital_sv, end->digital_sv);
		exp->gain = ae->api.manual_short.gain;
	}
	exp->isp_gain = ae->exp.isp_gain;

	tv = apex->tv + move;
	first_shutter = ae->table_short.row[0].shutter;
	if (tv < end->tv) {
		apex->tv = end->tv;
		exp->shutter = ae->table_short.row[last].shutter;
	} else if (tv > first->tv) {
		apex->tv = first->tv;
		exp->shutter = first_shutter;
	} else {
		apex->tv = tv;
		gains = max((u64)exp->gain * exp->isp_gain, 1024ull);
		kept = div64_u64((u64)gain * shutter * isp_gain, gains);
		exp->shutter = first_shutter >= kept ? first_shutter : kept;
	}
	apex->bv = ae_bv(apex);
	return 0;
}

/* HDR short frame, shutter priority: the user's short shutter, the change taken by the sensor gain. */
int ae_hdr_short_tv(struct isp_ae *ae, struct isp_apex_exposure *apex)
{
	/* The long table's row count indexes the short table here. */
	u32 last = ae_table_rows(ae) - 1;
	const struct isp_apex_exposure *first = &ae->apex_short.row[0], *end = &ae->apex_short.row[last];
	s32 sv_first = ae_sv(first), sv_last = ae_sv(end);
	s32 top = first->bv + sv_first, bottom = end->bv + sv_last;
	s32 manual = within(ae->manual_short.tv, end->tv, first->tv);
	s32 move, sv, sensor, rest = 0;

	ae->manual_short.tv = manual;
	if (manual + apex->av > top)
		move = top - (apex->tv + apex->av);
	else
		move = manual - apex->tv;
	if (apex->tv + apex->av + move < bottom)
		move = bottom - (apex->tv + apex->av);
	sv = ae_sv(apex) + move;
	apex->tv += move;

	if (sv < sv_first) {
		rest = sv - sv_first;
		apex->sensor_sv = first->sensor_sv;
	} else if (sv > sv_last) {
		rest = sv - sv_last;
		apex->sensor_sv = end->sensor_sv;
	} else {
		sensor = apex->sensor_sv + move;
		if (sensor < first->sensor_sv || sensor > end->sensor_sv)
			rest = move;
		apex->sensor_sv = sensor < first->sensor_sv ? first->sensor_sv : min(sensor, end->sensor_sv);
	}
	if (ae->in->hdr == 2) {
		apex->sensor_sv = within(ae->next.sensor_sv, first->sensor_sv, end->sensor_sv);
		apex->digital_sv = within(ae->next.digital_sv, first->digital_sv, end->digital_sv);
	}
	apex->bv = ae_bv(apex);
	if (rest && (ae->debug & AE_DEBUG_FLOW))
		printk("ae: short shutter priority: %d of the exposure does not fit the table\n", rest);
	return 0;
}

static void to_plain_short(struct isp_ae *ae)
{
	ae_apex_to_exposure(ae, ae->next_short, &ae->exp_short);
}

/*
 * The HDR short frame: the long frame's BV raised by the HDR ratio at its total gain, then the short table and
 * the mode; HDR 2 takes the long frame's gains.
 */
int ae_next_short(struct isp_ae *ae)
{
	struct isp_apex_exposure *next = &ae->next_short;
	struct ae_exposure *exp = &ae->exp_short;
	s32 ratio = ae_curve_at(ae->hdr_ratio, ae->exp.total_gain);
	s32 bv = ae->next.bv + isp_apex_log2(within(ratio / 1024, 0, 2560));

	ae_interpolate_short(ae, bv, div64_u64(ae->exp.next_exposure << 10, (s64)ratio));
	if (tracing(ae))
		printk("ae: short frame bv %d at the HDR ratio %d\n", bv, ratio);

	switch (ae->mode) {
	case 0:
	case 1:
		next->bv = ae_bv(next);
		if (ae->in->hdr == 2)
			ae_hdr_short_sv(ae, next, exp);
		break;
	case 2:
		ae_hdr_short_sv(ae, next, exp);
		to_plain_short(ae);
		break;
	case 3:
		ae_hdr_short_tv(ae, next);
		to_plain_short(ae);
		ae_limit(ae, next, exp);
		return 0;
	case 4:
		*next = ae->manual_short;
		if (ae->in->hdr == 2) {
			next->sensor_sv = ae->next.sensor_sv;
			next->digital_sv = ae->next.digital_sv;
		}
		next->bv = ae_bv(next);
		to_plain_short(ae);
		ae_limit(ae, next, exp);
		return 0;
	default:
		return 0;
	}
	ae_limit(ae, next, exp);
	if (!ae->flicker_strict)
		ae_deband(ae, next, exp);
	return 0;
}
