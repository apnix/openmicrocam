// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * One running AE frame: how well the sensor followed the last move, the target, whether the luminance has
 * arrived, the step towards the target, and where the new BV falls in the exposure table.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/math64.h>

#include "ae.h"


/* Luminance (x10) is metered up to 255.0. */
#define AE_Y_MAX 2550
/* A metered luminance below this is taken as this for ratios. */
#define AE_Y_FLOOR 10
/* Bright frames the sensor followed well before the AE counts as converged anyway. */
#define AE_BRIGHT_FRAMES 30
/* The IR ratio (x10000) at which the RGB-IR levels no longer have to reach their goals. */
#define AE_IR_RATIO_TOP 9499

static bool tracing(const struct isp_ae *ae)
{
	return ae->frame && (ae->debug & AE_DEBUG_FLOW);
}

static s32 log_y(u32 y)
{
	return isp_apex_log2(min(y, 2560u));
}

static void trace_exposure(const char *what, const struct isp_apex_exposure *apex, const struct ae_exposure *exp)
{
	printk("ae: %s exposure tv %d sv %d+%d av %d bv %d = %u us x %u x %u at f/%u\n", what, apex->tv, apex->sensor_sv, apex->digital_sv, apex->av, apex->bv, exp->shutter, exp->gain, exp->isp_gain, exp->aperture);
}

/* How far, in Q14 stops, the luminance change missed the exposure change that caused it. */
u32 ae_linearity(struct isp_ae *ae, struct isp_apex_exposure prev, struct isp_apex_exposure cur, u32 prev_y,
		u32 y)
{
	s32 asked = ae_bv(&prev) - ae_bv(&cur);
	s32 got = log_y(y) - log_y(prev_y);
	s32 miss = got - asked;
	u32 error = miss < 0 ? -miss : miss;

	if (miss && tracing(ae))
		printk("ae: luminance %u -> %u (smoothed %u) moved %d for an exposure move of %d, off by %u\n", prev_y, y, ae->next_y, got, asked, error);
	return error;
}

static bool in_band(u32 y, u32 target, u32 band)
{
	u32 upper = min(target + band, (u32)AE_Y_MAX);
	u32 lower = target - band;

	if (lower < AE_Y_FLOOR)
		lower = AE_Y_FLOOR;
	return y <= upper && y >= (u16)lower;
}

/* An RGB-IR level is near its goal, or below it with no IR ratio left to raise it. */
static bool ir_level_reached(s32 level, s32 goal, s32 band, u16 ratio)
{
	if (level > goal + band)
		return false;
	return level >= goal - band || ratio > AE_IR_RATIO_TOP;
}

/* The luminance is within the stable band of the target, or the AE holds for another reason. */
int ae_converged(struct isp_ae *ae)
{
	u32 y = ae->cur_y[ae->set];
	bool settled = ae->stable == 1;
	int converged;
	s32 band;
	bool level, sum;

	if (ae->bv >= 8 * AE_EV && ae->linearity <= 30)
		ae->high_bv_frames++;
	else
		ae->high_bv_frames = 0;

	if (in_band(y, ae->target_final, settled ? ae->stable_out : ae->stable_in))
		converged = 1;
	else if (settled && ae->stabilizer == 1 && !ae->motion_state)
		converged = 1;
	else
		converged = ae->high_bv_frames >= AE_BRIGHT_FRAMES;

	if (!ae->rgbir)
		return converged;
	band = settled ? 100 : 50;
	level = ir_level_reached(ae->ir_top, ae->ir_target, band, ae->ir_ratio);
	sum = ir_level_reached(ae->ir_top + ae->visible_top, ae->ir_max_y, band, ae->ir_ratio);
	if (ae->ir_ratio_latched == ae->ir_ratio && ae->ir_min_comp == ae->ir_ratio)
		return converged;
	return level || sum ? converged : 0;
}

/*
 * The luminance this frame aims at: a step towards the target whose size follows the speed curve, at least a
 * few units so the last stretch is not crawled. Sets the exposure ratio and its Q14 stops for the next move.
 */
/* speed / 1024 of the gap, but a step of at least `least` that does not pass the target. */
static s32 step_towards(s32 gap, s32 speed, s32 least)
{
	s32 step = (speed * gap + 512) >> 10;

	if (abs(step) < least && gap)
		step = (gap > 0 ? 1 : -1) * min(abs(gap), least);
	return step;
}

int ae_step_luminance(struct isp_ae *ae)
{
	u32 target = min(ae->target_final, (u32)AE_Y_MAX);
	u32 y = ae->cur_y[ae->set];
	s32 speed, least, step;
	u32 from, to;

	/* The speed curve bends at the target. */
	ae->speed_curve.x[1] = ae->speed_curve.x[2] = target;
	speed = ae_curve_at(ae->speed_curve, y);
	speed = speed > 10 ? (u16)speed : 10;
	ae->speed = speed;

	least = speed * max(ae->stable_out, ae->stable_in) >> 10;
	least = max(least, ae->exp.shutter <= 390 ? 12 : 3);
	step = step_towards(target - y, speed, least);

	ae->next_y = y + step;
	from = max(y, (u32)AE_Y_FLOOR);
	to = max(from + step, ae->next_y);
	ae->ratio = (to << 10) / from;
	ae->delta_ev = log_y(to) - log_y(from);

	if (tracing(ae))
		printk("ae: luminance %u to %u (target %u): speed %d, step %d of at least %d, %d stops x 16384\n", y, ae->next_y, target, speed, step, least, ae->delta_ev);
	return 0;
}

/*
 * With RGB-IR: the IR ratio that keeps the IR level and the visible-plus-IR level within their limits lowers the
 * target, the luminance steps towards that, and the ratio follows the step (isp-5-3a.md §2.14). Ratios x10000.
 */
void ae_rgbir_step(struct isp_ae *ae)
{
	u32 target = min(ae->target_final, (u32)AE_Y_MAX);
	u32 y = ae->cur_y[ae->set], seen = max(y, 1u);
	u32 latched = ae->ir_ratio_latched, wanted = target * 10000 / seen, allowed, target_ir, from, to, ir;
	s32 visible_limit = ae->ir_max_y * 10000 / max(ae->ir_top + ae->visible_top, 1);
	s32 ir_limit = ae->ir_target * 10000 / (ae->ir_top ?: 1);
	s32 speed, least, step;
	u64 ratio;

	allowed = min_t(u64, div64_u64(wanted * 10000ULL, latched), max(visible_limit, ir_limit));
	ratio = div64_u64(div64_u64(allowed * 10000ULL, wanted) * latched, 10000);
	ae->ir_ratio = min_t(u64, max_t(u64, ratio, ae->ir_min_comp), 10000);
	target_ir = (u32)div64_u64((u64)ae->ir_ratio * wanted, latched) * seen / 10000;

	ae->speed_curve.x[1] = ae->speed_curve.x[2] = target_ir;
	speed = ae_curve_at(ae->speed_curve, y);
	speed = speed > 10 ? min_t(u32, (u16)speed, 1024) : 10;
	ae->speed = speed;
	least = max((s32)(speed * max(ae->stable_out, ae->stable_in) + 512) >> 10, 1);
	step = step_towards(target_ir - y, speed, least);

	ae->next_y = y + step;
	from = max(y, (u32)AE_Y_FLOOR);
	ir = ae->ir_ratio * ae->next_y;
	if (ir < target_ir)
		ir = 1;
	else
		ir = min(target_ir ? ir / target_ir : 0, 10000u);
	ae->ir_ratio = max_t(u32, ir, ae->ir_min_comp);

	to = max(from + step, ae->next_y);
	ae->ratio = (to << 10) / max(from, 1u);
	ae->delta_ev = log_y(to) - log_y(from);
	if (tracing(ae))
		printk("ae: rgb-ir target %u, ratio %u, luminance %u to %u\n", target_ir, ae->ir_ratio, y, ae->next_y);
}

static void find_span(const struct ae_apex_table *table, u32 rows, struct ae_span *span)
{
	const struct isp_apex_exposure *row = table->row;
	s32 bv = span->bv;
	u8 i;

	if (bv >= row[0].bv) {
		span->bright = span->dark = 0;
		return;
	}
	if (bv <= row[rows - 1].bv) {
		span->bright = span->dark = rows - 1;
		return;
	}
	for (i = 0; i < rows; i++)
		if (bv < row[i].bv && bv >= row[i + 1].bv) {
			span->bright = i;
			span->dark = i + 1;
			return;
		}
}

static void trace_span(const struct isp_ae *ae, const struct ae_apex_table *table, const struct ae_span *span)
{
	if (tracing(ae))
		printk("ae: bv %d between rows %u (bv %d) and %u (bv %d) of %u\n", span->bv, span->bright, table->row[span->bright].bv, span->dark, table->row[span->dark].bv, table->rows);
}

/* The two rows of the long-frame table whose BVs enclose span->bv; both the end row outside the table. */
int ae_find_span(struct isp_ae *ae, struct ae_span *span)
{
	find_span(&ae->apex, ae_table_rows(ae), span);
	trace_span(ae, &ae->apex, span);
	return 0;
}

int ae_find_span_short(struct isp_ae *ae, struct ae_span *span)
{
	find_span(&ae->apex_short, ae_table_rows_short(ae), span);
	trace_span(ae, &ae->apex_short, span);
	return 0;
}

/*
 * A table aperture for av: direction 0 the nth row from the bright end at or below it, 1 the nth row from the
 * dark end at or above it, 2 the nearest one. The result stays within the user's F-number limits.
 */
s32 ae_closest_av(struct isp_ae *ae, s32 av, u32 direction, u32 nth)
{
	const struct isp_apex_exposure *row = ae->apex.row;
	s32 last = (s32)ae_table_rows(ae) - 1;
	s32 i = 0, nearest = 0;
	u32 best, distance, picked, wide, narrow;
	u8 seen = 0;

	switch (direction) {
	case 0:
		for (i = 0; i <= last; i++)
			if (row[i].av <= av && ++seen >= nth)
				break;
		break;
	case 1:
		for (i = last; i >= 0; i--)
			if (row[i].av >= av && ++seen >= nth)
				break;
		break;
	case 2:
		/* The first distance competes with the first row's AV itself, not with a large start. */
		best = row[0].av;
		for (i = 0; i <= last; i++) {
			distance = abs(row[i].av - av);
			if (distance < best) {
				best = distance;
				nearest = i;
			}
		}
		i = nearest;
		break;
	}
	if (i > last)
		i = last;
	else if (i < 0)
		i = 0;

	picked = row[i].av;
	narrow = isp_apex_aperture(ae->exp.f_number_max);
	if (picked > narrow)
		return narrow;
	wide = isp_apex_aperture(ae->exp.f_number_min);
	return max(picked, wide);
}

/* The APEX exposure in plain values; the ones it replaces move to the words beside them. */
int ae_apex_to_exposure(struct isp_ae *ae, struct isp_apex_exposure apex, struct ae_exposure *exp)
{
	u32 shutter = isp_apex_tv_to_usec(apex.tv);
	u16 f_number = isp_apex_fnumber_x10(apex.av);
	u32 gain = isp_apex_sv_to_gain(apex.sensor_sv);
	u32 total = isp_apex_sv_to_gain(apex.sensor_sv + apex.digital_sv);
	u64 isp_gain = div64_u64((u32)(total << 10), max(gain, 1024u));

	if (isp_gain <= 1024)
		isp_gain = 1024;
	exp->gain = gain;
	exp->isp_gain = isp_gain;
	exp->shutter = shutter;
	exp->aperture = f_number;

	if (tracing(ae))
		printk("ae: tv %d sv %d+%d av %d is %u us x %u x %u at f/%u\n", apex.tv, apex.sensor_sv, apex.digital_sv, apex.av, shutter, gain, exp->isp_gain, f_number);
	return 0;
}

/* The target the scene asks for, smoothed by how well the sensor followed the last move. */
static void update_target(struct isp_ae *ae)
{
	s32 weight;
	u32 scene;

	if (ae->strategy_ex.enable == 1) {
		ae_ex_target(ae);
		return;
	}
	weight = ae_curve_at(ae->smooth_curve, ae->linearity);
	scene = ae_scene_target(ae);
	ae->target_smooth = (weight * scene + (1024 - weight) * ae->target_smooth + 512) >> 10;
}

/* The target after the user's EV compensation. */
static void compensate(struct isp_ae *ae)
{
	ae->target_final = ae->target_smooth;
	if (!ae->ev_comp)
		return;
	ae->ev_ratio = ae_curve_at(ae->ev_curve, (ae->ev_comp << 14) / (s32)ae->ev_grad);
	ae->target_final = (ae->ev_ratio * ae->target_smooth + 50) / 100;
}

/* Find the next exposure, apply it, and for HDR the short frame's too. */
static void move(struct isp_ae *ae)
{
	const struct isp_ae_in *in = ae->in;

	if (tracing(ae))
		trace_exposure("now", &ae->cur, &ae->exp);
	ae_next_long(ae);
	ae_apply(ae, &ae->next, &ae->exp);
	if (in->hdr) {
		ae_next_short(ae);
		if (ae->mode != 4 && in->hdr == 2) {
			/* HDR 2: the short frame takes the long one's gains and a shutter shorter by the HDR ratio. */
			ae->exp_short.gain = ae->exp.gain;
			ae->exp_short.isp_gain = ae->exp.isp_gain;
			ae->exp_short.shutter = (ae->exp.shutter << 10) / (u32)ae_curve_at(ae->hdr_ratio, ae->exp.total_gain);
		}
		ae_apply(ae, &ae->next_short, &ae->exp_short);
	}
	if (tracing(ae))
		trace_exposure("next", &ae->next, &ae->exp);
	ae->cur = ae->next;
	ae->settled = 0;
}

/* Converged: keep the exposure, remember the level, and now and then the block averages for motion detection. */
static void settle(struct isp_ae *ae)
{
	const struct isp_ae_in *in = ae->in;

	ae->prev = ae->cur;
	ae->time_buffer.y = ae->cur_y[ae->set];
	ae->time_buffer.frames = 0;
	if (!ae->settled) {
		ae->settled = 1;
		ae->settled_frames = 0;
		return;
	}
	if (ae->settled_frames % ae->motion_period == 2)
		memcpy(ae->motion_prev, in->avg, in->blocks_x * in->blocks_y * 4);
	ae->settled_frames++;
}

int ae_run_frame(struct isp_ae *ae)
{
	ae->linearity = ae_linearity(ae, ae->prev, ae->cur, ae->in->previous_y, ae->cur_y[ae->set]);
	update_target(ae);
	ae_ex_gamma_blend(ae);
	compensate(ae);

	if (ae_time_buffer_holds(ae) != 1) {
		ae->time_buffer.frames++;
		return 0;
	}
	if (!ae_converged(ae) || ae->update)
		move(ae);
	else
		settle(ae);
	return 0;
}
