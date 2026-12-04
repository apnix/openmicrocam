/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The AE settings steps. A pending-style setter stages its block in ae->api for the next DoAe and the getter
 * reads that block back; an immediate one writes the live fields and asks for an update (isp-5-3a.md §2.16).
 */
#include <linux/kernel.h>
#include <linux/string.h>

#include "ae.h"

static void stage(struct isp_ae *ae)
{
	ae->api.pending = 1;
}

int ae_set_ev_comp(struct isp_ae *ae, s32 ev, u32 grad)
{
	ae->api.ev_comp = ev;
	ae->api.ev_grad = clamp(grad, 1u, 20u);
	stage(ae);
	return 0;
}

int ae_get_ev_comp(struct isp_ae *ae, s32 *ev, u32 *grad)
{
	*ev = ae->api.ev_comp;
	*grad = ae->api.ev_grad;
	return 0;
}

int ae_set_mode(struct isp_ae *ae, u32 mode)
{
	if (ae->debug & AE_DEBUG)
		printk("ae: exposure mode %u\n", mode);
	ae->api.mode = mode;
	stage(ae);
	ae->update = 1;
	return 0;
}

int ae_get_mode(struct isp_ae *ae, u32 *mode)
{
	*mode = ae->api.mode;
	return 0;
}

/* A manual exposure is taken only inside the sensor's limits; it is kept plain for the getter and as APEX. */
static void set_manual(struct isp_ae *ae, const struct ae_exposure *exp, struct ae_plain_exposure *plain,
		struct isp_apex_exposure *apex, u16 f_number, u32 gain, u32 isp_gain, u32 shutter)
{
	if (gain < exp->sensor_gain_min || gain > exp->sensor_gain_max ||
			shutter < exp->sensor_shutter_min || shutter > exp->sensor_shutter_max) {
		printk("ae: manual exposure F%u gain %u x %u, %u us outside the sensor: gain %u..%u, %u..%u us\n", f_number, gain, isp_gain, shutter, exp->sensor_gain_min, exp->sensor_gain_max, exp->sensor_shutter_min, exp->sensor_shutter_max);
		return;
	}
	plain->aperture = f_number;
	plain->gain = gain;
	plain->isp_gain = isp_gain;
	plain->shutter = shutter;
	apex->tv = isp_apex_usec_to_tv(shutter);
	apex->sensor_sv = isp_apex_gain_to_sv(gain);
	apex->digital_sv = isp_apex_gain_to_sv((gain * isp_gain + 512) >> 10) - apex->sensor_sv;
	apex->av = isp_apex_aperture(f_number);
	stage(ae);
}

int ae_set_manual(struct isp_ae *ae, u16 f_number, u32 gain, u32 isp_gain, u32 shutter)
{
	set_manual(ae, &ae->exp, &ae->api.manual, &ae->api.manual_apex, f_number, gain, isp_gain, shutter);
	return 0;
}

int ae_set_manual_short(struct isp_ae *ae, u16 f_number, u32 gain, u32 isp_gain, u32 shutter)
{
	set_manual(ae, &ae->exp_short, &ae->api.manual_short, &ae->api.manual_apex_short, f_number, gain,
			isp_gain, shutter);
	return 0;
}

static void get_plain(const struct ae_plain_exposure *plain, u16 *f_number, u32 *gain, u32 *isp_gain,
		u32 *shutter)
{
	*f_number = plain->aperture;
	*gain = plain->gain;
	*isp_gain = plain->isp_gain;
	*shutter = plain->shutter;
}

int ae_get_manual(struct isp_ae *ae, u16 *f_number, u32 *gain, u32 *isp_gain, u32 *shutter)
{
	get_plain(&ae->api.manual, f_number, gain, isp_gain, shutter);
	return 0;
}

int ae_get_manual_short(struct isp_ae *ae, u16 *f_number, u32 *gain, u32 *isp_gain, u32 *shutter)
{
	get_plain(&ae->api.manual_short, f_number, gain, isp_gain, shutter);
	return 0;
}

int ae_pause(struct isp_ae *ae)
{
	ae->state = AE_PAUSED;
	return 0;
}

int ae_resume(struct isp_ae *ae)
{
	if (ae->state == AE_PAUSED_RESTART)
		ae->state = AE_START;
	else if (ae->state == AE_PAUSED)
		ae->state = AE_RESUME;
	return 0;
}

u32 ae_get_state(struct isp_ae *ae)
{
	return ae->state;
}

int ae_set_target(struct isp_ae *ae, const struct ae_curve *target)
{
	if (!target) {
		printk("ae: no target curve\n");
		return -1;
	}
	ae->target_curve = *target;
	ae->update = 1;
	return 0;
}

int ae_get_target(struct isp_ae *ae, struct ae_curve *target)
{
	if (!target) {
		printk("ae: no buffer for the target curve\n");
		return -1;
	}
	*target = ae->target_curve;
	return 0;
}

int ae_set_stable_band(struct isp_ae *ae, u32 in, u32 out)
{
	ae->api.stable_in = clamp(in, 1u, 255u);
	ae->api.stable_out = clamp(out, 1u, 255u);
	stage(ae);
	return 0;
}

int ae_get_stable_band(struct isp_ae *ae, u32 *in, u32 *out)
{
	*in = ae->stable_in;
	*out = ae->stable_out;
	return 0;
}

/* Four points of convergence speed against Y; a speed is a ratio of 1024. */
int ae_set_speed(struct isp_ae *ae, const u32 *x, const u32 *y)
{
	struct ae_curve speed = { .points = 4 };
	int i;

	if (!y[0] || !y[3] || !x[3]) {
		printk("ae: convergence speed curve with a zero end\n");
		return -1;
	}
	for (i = 0; i < 4; i++) {
		if (y[i] > 1024) {
			printk("ae: convergence speed %u above 1024\n", y[i]);
			return -1;
		}
		speed.x[i] = x[i];
		speed.y[i] = y[i];
	}
	ae->api.speed = speed;
	stage(ae);
	return 0;
}

int ae_get_speed(struct isp_ae *ae, u32 *x, u32 *y)
{
	int i;

	for (i = 0; i < 4; i++) {
		x[i] = ae->api.speed.x[i];
		y[i] = ae->api.speed.y[i];
	}
	return 0;
}

int ae_set_shutters(struct isp_ae *ae, u16 min, u32 max)
{
	ae->exp.shutter_min = min;
	ae->exp.shutter_max = max;
	ae->update = 1;
	return 0;
}

int ae_get_shutters(struct isp_ae *ae, u16 *min, u32 *max)
{
	*min = ae->exp.shutter_min;
	*max = ae->exp.shutter_max;
	return 0;
}

u32 ae_table_rows(struct isp_ae *ae)
{
	u8 rows = ae->apex.rows;

	return ae->day_night_mode == 4 || ae->day_night_mode == 7 ? rows : (u8)(rows - ae->table_trim);
}

u32 ae_table_rows_short(struct isp_ae *ae)
{
	u8 rows = ae->apex_short.rows;

	return ae->day_night_mode == 4 || ae->day_night_mode == 7 ? rows : (u8)(rows - ae->table_trim);
}

/*
 * An F-number above the table's first row is that row's; one below its last usable row is that row's. With no
 * usable row the first row stands for the last, and the table ends at its 16th row.
 */
static u16 table_f_number(struct isp_ae *ae, u32 f_number, u32 usable)
{
	u16 first = isp_apex_fnumber_x10(ae->apex.row[0].av);

	if (f_number > first)
		return first;
	return max_t(u32, f_number, isp_apex_fnumber_x10(ae->apex.row[clamp(usable, 1u, 16u) - 1].av));
}

int ae_set_f_numbers(struct isp_ae *ae, u32 first, u32 second)
{
	u32 last = ae_table_rows(ae);

	ae->exp.f_number_max = table_f_number(ae, clamp(first, 10u, 220u), last);
	ae->exp.f_number_min = table_f_number(ae, clamp(second, 10u, 220u), last);
	ae->update = 1;
	return 0;
}

int ae_get_f_numbers(struct isp_ae *ae, u16 *first, u16 *second)
{
	*first = ae->exp.f_number_max;
	*second = ae->exp.f_number_min;
	return 0;
}

int ae_set_max_gains(struct isp_ae *ae, u32 isp_gain, u32 gain)
{
	ae->exp.isp_gain_max = min(max(isp_gain, 1024u), ae->exp.isp_gain_limit);
	ae->exp.gain_max = min(max(gain, 1024u), ae->exp.sensor_gain_max);
	ae->update = 1;
	return 0;
}

int ae_get_max_gains(struct isp_ae *ae, u32 *isp_gain, u32 *gain)
{
	*isp_gain = ae->exp.isp_gain_max;
	*gain = ae->exp.gain_max;
	return 0;
}

/* The minima are 16-bit words; a limit above them is cut to its low 16 bits. */
int ae_set_min_gains(struct isp_ae *ae, u32 isp_gain, u32 gain)
{
	ae->exp.isp_gain_min = min(max(isp_gain, 1024u), ae->exp.isp_gain_limit);
	ae->exp.gain_min = min(max(gain, 1024u), ae->exp.sensor_gain_max);
	ae->update = 1;
	return 0;
}

int ae_get_min_gains(struct isp_ae *ae, u16 *isp_gain, u16 *gain)
{
	*isp_gain = ae->exp.isp_gain_min;
	*gain = ae->exp.gain_min;
	return 0;
}

/* The getters return the table as the last setter left it, with its header and exposures filled. */
int ae_get_table(struct isp_ae *ae, struct ae_plain_table *table)
{
	if (table)
		*table = ae->api.table;
	return 0;
}

int ae_get_table_short(struct isp_ae *ae, struct ae_plain_table *table)
{
	if (table)
		*table = ae->api.table_short;
	return 0;
}

/* Metering: 0 average, 1 centre, 2 spot. */
int ae_set_metering(struct isp_ae *ae, u32 metering)
{
	ae->api.metering = min(metering, 2u);
	stage(ae);
	return 0;
}

int ae_get_metering(struct isp_ae *ae, u32 *metering)
{
	*metering = ae->api.metering;
	return 0;
}

int ae_set_weights(struct isp_ae *ae, const u8 *average, const u8 *center, const u8 *spot)
{
	memcpy(ae->api.weights[0], average, sizeof(ae->api.weights[0]));
	memcpy(ae->api.weights[1], center, sizeof(ae->api.weights[1]));
	memcpy(ae->api.weights[2], spot, sizeof(ae->api.weights[2]));
	stage(ae);
	return 0;
}

int ae_get_weights(struct isp_ae *ae, u8 *average, u8 *center, u8 *spot)
{
	u8 *out[] = { average, center, spot };
	int i;

	for (i = 0; i < ARRAY_SIZE(out); i++)
		if (out[i])
			memcpy(out[i], ae->weights[i], sizeof(ae->weights[i]));
	return 0;
}

int ae_set_flicker(struct isp_ae *ae, u32 hz60)
{
	ae->api.flicker = hz60;
	stage(ae);
	return 0;
}

int ae_get_flicker(struct isp_ae *ae, u32 *hz60)
{
	*hz60 = ae->api.flicker;
	return 0;
}

/* Flicker modes: 0 detect, 1 off, 2 fixed frequency. */
int ae_set_flicker_mode(struct isp_ae *ae, u32 mode)
{
	ae->api.flicker_mode = min(mode, 2u);
	stage(ae);
	return 0;
}

int ae_get_flicker_mode(struct isp_ae *ae, u32 *mode)
{
	*mode = ae->api.flicker_mode;
	return 0;
}

int ae_set_flicker_ex(struct isp_ae *ae, const struct ae_flicker_ex *ex)
{
	struct ae_flicker_ex *api = &ae->api.flicker_ex;

	api->enable = !!ex->enable;
	api->op_type = !!ex->op_type;
	api->amplitude = clamp_t(u8, ex->amplitude, 1, 100);
	api->score = clamp_t(u8, ex->score, 1, 100);
	api->refresh = clamp_t(u8, ex->refresh, 1, 10);
	api->valid = clamp_t(u8, ex->valid, 1, 10);
	api->type = !!ex->type;
	stage(ae);
	return 0;
}

int ae_get_flicker_ex(struct isp_ae *ae, struct ae_flicker_ex *ex)
{
	*ex = ae->api.flicker_ex;
	return 0;
}

int ae_set_strategy(struct isp_ae *ae, const struct ae_strategy *strategy)
{
	if (!strategy->upper.points || !strategy->lower.points) {
		printk("ae: exposure strategy with an empty curve\n");
		return -1;
	}
	ae->api.strategy = *strategy;
	stage(ae);
	return 0;
}

/* The live strategy, with the strengths and sensitivities the three tone strategies use now. */
int ae_get_strategy(struct isp_ae *ae, struct ae_strategy *strategy)
{
	*strategy = ae->strategy;
	strategy->tone[0][0] = ae->bright.strength;
	strategy->tone[0][1] = ae->bright.sensitivity;
	strategy->tone[1][0] = ae->dark.strength;
	strategy->tone[1][1] = ae->dark.sensitivity;
	strategy->tone[2][0] = ae->auto_strength;
	strategy->tone[2][1] = ae->auto_sensitivity;
	return 0;
}

static u16 largest(const s32 *y, u16 points)
{
	u32 top = 0;
	int i;

	for (i = 0; i < min_t(u16, points, 16); i++)
		top = max(top, (u32)y[i]);
	return top;
}

/* Curves 0-3 share the bright BV axis and 4-7 the dark one; the largest last targets apply at once. */
int ae_set_strategy_ex(struct isp_ae *ae, const struct ae_api_strategy_ex *ex)
{
	struct ae_strategy_ex *api = &ae->api.strategy_ex;
	int i;

	api->enable = ex->enable;
	api->mode = ex->mode;
	api->priority = ex->priority;
	for (i = 0; i < 4; i++) {
		struct ae_curve *bright = &api->curve[i], *dark = &api->curve[4 + i];

		bright->points = ex->bright_points;
		memcpy(bright->x, ex->bright_x, sizeof(bright->x));
		memcpy(bright->y, ex->bright_y[i], sizeof(bright->y));
		dark->points = ex->dark_points;
		memcpy(dark->x, ex->dark_x, sizeof(dark->x));
		memcpy(dark->y, ex->dark_y[i], sizeof(dark->y));
	}
	ae->strategy_ex_bright_max = largest(ex->bright_y[3], ex->bright_points);
	ae->strategy_ex_dark_max = largest(ex->dark_y[3], ex->dark_points);
	stage(ae);
	return 0;
}

int ae_get_strategy_ex(struct isp_ae *ae, struct ae_api_strategy_ex *ex)
{
	const struct ae_strategy_ex *api = &ae->api.strategy_ex;
	int i;

	ex->enable = api->enable;
	ex->mode = api->mode;
	ex->priority = api->priority;
	ex->bright_points = api->curve[0].points;
	memcpy(ex->bright_x, api->curve[0].x, sizeof(ex->bright_x));
	ex->dark_points = api->curve[4].points;
	memcpy(ex->dark_x, api->curve[4].x, sizeof(ex->dark_x));
	for (i = 0; i < 4; i++) {
		memcpy(ex->bright_y[i], api->curve[i].y, sizeof(ex->bright_y[i]));
		memcpy(ex->dark_y[i], api->curve[4 + i].y, sizeof(ex->dark_y[i]));
	}
	return 0;
}

int ae_set_rgbir(struct isp_ae *ae, const struct ae_api_rgbir *rgbir)
{
	ae->api.rgbir = rgbir->enable;
	ae->api.rgbir_max_y = rgbir->max_y;
	ae->api.rgbir_min_comp = rgbir->min_comp;
	stage(ae);
	return 0;
}

int ae_get_rgbir(struct isp_ae *ae, struct ae_api_rgbir *rgbir)
{
	rgbir->enable = ae->rgbir;
	rgbir->max_y = ae->ir_max_y;
	rgbir->min_comp = ae->ir_min_comp;
	return 0;
}

/* The HDR ratio curve is live at once; its reserved half word stays. */
int ae_set_hdr_ratio(struct isp_ae *ae, const struct ae_curve *ratio)
{
	ae->hdr_ratio.points = ratio->points;
	memcpy(ae->hdr_ratio.y, ratio->y, sizeof(ratio->y));
	memcpy(ae->hdr_ratio.x, ratio->x, sizeof(ratio->x));
	return 0;
}

int ae_get_hdr_ratio(struct isp_ae *ae, struct ae_curve *ratio)
{
	ratio->points = ae->hdr_ratio.points;
	memcpy(ratio->y, ae->hdr_ratio.y, sizeof(ratio->y));
	memcpy(ratio->x, ae->hdr_ratio.x, sizeof(ratio->x));
	return 0;
}

int ae_set_stabilizer(struct isp_ae *ae, const struct ae_api_stabilizer *stabilizer)
{
	ae->api.stabilizer = !!stabilizer->enable;
	ae->api.stabilizer_diff = min_t(u16, stabilizer->diff, 20);
	ae->api.stabilizer_percent = min_t(u16, stabilizer->percent, 100);
	stage(ae);
	ae->update = 1;
	return 0;
}

int ae_get_stabilizer(struct isp_ae *ae, struct ae_api_stabilizer *stabilizer)
{
	stabilizer->enable = ae->api.stabilizer;
	stabilizer->diff = ae->api.stabilizer_diff;
	stabilizer->percent = ae->api.stabilizer_percent;
	return 0;
}

int ae_set_day_night(struct isp_ae *ae, const u32 *words)
{
	memcpy(ae->api.day_night, words, sizeof(ae->api.day_night));
	stage(ae);
	ae->update = 1;
	return 0;
}

int ae_get_day_night(struct isp_ae *ae, u32 *words)
{
	memcpy(words, ae->api.day_night, sizeof(ae->api.day_night));
	return 0;
}

u32 ae_lum_y(struct isp_ae *ae)
{
	return ae->cur_y[ae->set];
}

u32 ae_avg_y(struct isp_ae *ae)
{
	return ae->avg_y;
}

int ae_get_hist(struct isp_ae *ae, u32 *hist)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ae->hist); i++)
		hist[i] = ae->hist[i];
	return 0;
}

/* BV of the current exposure and mean Y; below the day/night threshold the night flag is raised. */
s32 ae_scene_bv(struct isp_ae *ae)
{
	const struct isp_apex_exposure *cur = &ae->cur;
	s32 bv = isp_apex_log2(min(ae->avg_y, 2560u)) - 145433 + cur->tv + cur->av - cur->sensor_sv -
		cur->digital_sv;

	ae->day_night_flag = ae->day_night == 1 && bv < ae->day_night_bv;
	return bv;
}

/* LV ×10 of the BV, from 0 to 200. */
s32 ae_scene_lv(struct isp_ae *ae)
{
	s32 lv = ae_scene_bv(ae) * 10 + 827392;

	if (lv >= 3293184)
		return 200;
	if (lv <= -16384)
		return 0;
	return lv / 16384;
}

s32 ae_cur_bv(struct isp_ae *ae)
{
	return ae_scene_bv(ae);
}

s32 ae_cur_lv(struct isp_ae *ae)
{
	return ae_scene_lv(ae);
}

static void get_exposure(const struct ae_exposure *exp, u16 *aperture, u32 *gain, u32 *isp_gain, u32 *shutter)
{
	*aperture = exp->aperture;
	*gain = exp->gain;
	*isp_gain = exp->isp_gain;
	*shutter = exp->shutter;
}

int ae_get_exposure(struct isp_ae *ae, u16 *aperture, u32 *gain, u32 *isp_gain, u32 *shutter)
{
	get_exposure(&ae->exp, aperture, gain, isp_gain, shutter);
	return 0;
}

int ae_get_exposure_short(struct isp_ae *ae, u16 *aperture, u32 *gain, u32 *isp_gain, u32 *shutter)
{
	get_exposure(&ae->exp_short, aperture, gain, isp_gain, shutter);
	return 0;
}
