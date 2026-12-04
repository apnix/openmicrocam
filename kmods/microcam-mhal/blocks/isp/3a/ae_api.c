/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The AE ids of the ISP API: each handler turns its payload into the settings steps' arguments. */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>

#include "ae.h"

/* The API's "no such algorithm" status. */
#define NO_AE 6

int ae_api_get_weighted_luma(struct isp_ae *ae, struct ae_api_hist_y *y)
{
	if (!ae)
		return NO_AE;
	y->lum_y = ae_lum_y(ae);
	y->avg_y = ae_avg_y(ae);
	return ae_get_hist(ae, y->hist);
}

static void exposure_info(struct ae_api_exposure *info, int (*get)(struct isp_ae *, u16 *, u32 *, u32 *, u32 *),
		struct isp_ae *ae)
{
	u16 aperture;

	get(ae, &aperture, &info->gain, &info->isp_gain, &info->shutter);
	info->aperture = aperture;
}

/* 0x1402: the exposure state, both exposures, the luminance block, LV, BV and the smoothed target. */
int ae_api_read_exposure(struct isp_ae *ae, struct ae_api_info *info)
{
	if (!ae)
		return NO_AE;
	info->stable = ae_stable_now(ae);
	info->at_boundary = ae_on_table_end(ae);
	exposure_info(&info->exposure, ae_get_exposure, ae);
	exposure_info(&info->exposure_short, ae_get_exposure_short, ae);
	ae_api_get_weighted_luma(ae, &info->y);
	info->lv = ae_cur_lv(ae);
	info->bv = ae_cur_bv(ae);
	info->target = ae->target_smooth;
	return 0;
}

int ae_api_set_ev_bias(struct isp_ae *ae, const struct ae_api_ev_comp *ev)
{
	return ae ? ae_set_ev_comp(ae, ev->ev, ev->grad) : NO_AE;
}

int ae_api_get_ev_bias(struct isp_ae *ae, struct ae_api_ev_comp *ev)
{
	return ae ? ae_get_ev_comp(ae, &ev->ev, &ev->grad) : NO_AE;
}

int ae_api_set_mode(struct isp_ae *ae, const u32 *mode)
{
	return ae ? ae_set_mode(ae, *mode) : NO_AE;
}

int ae_api_get_mode(struct isp_ae *ae, u32 *mode)
{
	return ae ? ae_get_mode(ae, mode) : NO_AE;
}

int ae_api_set_manual_long(struct isp_ae *ae, const struct ae_plain_exposure *exposure)
{
	if (!ae)
		return NO_AE;
	return ae_set_manual(ae, exposure->aperture, exposure->gain, exposure->isp_gain, exposure->shutter);
}

int ae_api_get_manual_long(struct isp_ae *ae, struct ae_plain_exposure *exposure)
{
	if (!ae)
		return NO_AE;
	return ae_get_manual(ae, &exposure->aperture, &exposure->gain, &exposure->isp_gain, &exposure->shutter);
}

int ae_api_set_manual_short(struct isp_ae *ae, const struct ae_plain_exposure *exposure)
{
	if (!ae)
		return NO_AE;
	return ae_set_manual_short(ae, exposure->aperture, exposure->gain, exposure->isp_gain,
			exposure->shutter);
}

int ae_api_get_manual_short(struct isp_ae *ae, struct ae_plain_exposure *exposure)
{
	if (!ae)
		return NO_AE;
	return ae_get_manual_short(ae, &exposure->aperture, &exposure->gain, &exposure->isp_gain,
			&exposure->shutter);
}

/* 0x1406: 1 pauses AE, any other value resumes it. */
int ae_api_set_run_state(struct isp_ae *ae, const u32 *paused)
{
	if (!ae)
		return NO_AE;
	return *paused == 1 ? ae_pause(ae) : ae_resume(ae);
}

/* States 0-2 read as running, 3-5 as paused; another value leaves the payload as it is. */
int ae_api_get_run_state(struct isp_ae *ae, u32 *paused)
{
	u32 state;

	if (!ae)
		return NO_AE;
	state = ae_get_state(ae);
	if (state <= 5)
		*paused = state >= 3;
	return 0;
}

int ae_api_set_target(struct isp_ae *ae, const struct ae_curve *target)
{
	return ae ? ae_set_target(ae, target) : NO_AE;
}

int ae_api_get_target(struct isp_ae *ae, struct ae_curve *target)
{
	if (!ae)
		return NO_AE;
	ae_get_target(ae, target);
	return 0;
}

int ae_api_set_convergence(struct isp_ae *ae, const struct ae_api_converge *converge)
{
	if (!ae)
		return NO_AE;
	ae_set_stable_band(ae, converge->stable_in, converge->stable_out);
	return ae_set_speed(ae, converge->speed_x, converge->speed_y);
}

int ae_api_get_convergence(struct isp_ae *ae, struct ae_api_converge *converge)
{
	if (!ae)
		return NO_AE;
	ae_get_stable_band(ae, &converge->stable_in, &converge->stable_out);
	return ae_get_speed(ae, converge->speed_x, converge->speed_y);
}

/*
 * 0x1409: the limits are clamped in the caller's payload first — shutters to the sensor's longest, F-numbers to
 * 1.0-22, gains to at least 1× — then set; the minimum shutter and minimum gains go as 16-bit words.
 */
int ae_api_set_limits(struct isp_ae *ae, struct ae_api_limits *limits)
{
	u32 longest;

	if (!ae)
		return NO_AE;
	longest = ae->exp.sensor_shutter_max;
	limits->shutter_min = min(max(limits->shutter_min, 1u), longest);
	limits->shutter_max = min(max(limits->shutter_max, 1u), longest);
	limits->f_number_min = clamp(limits->f_number_min, 10u, 220u);
	limits->f_number_max = clamp(limits->f_number_max, 10u, 220u);
	limits->sensor_gain_min = max(limits->sensor_gain_min, 1024u);
	limits->isp_gain_min = max(limits->isp_gain_min, 1024u);
	limits->sensor_gain_max = max(limits->sensor_gain_max, 1024u);
	limits->isp_gain_max = max(limits->isp_gain_max, 1024u);

	ae_set_shutters(ae, limits->shutter_min, limits->shutter_max);
	ae_set_f_numbers(ae, limits->f_number_min, limits->f_number_max);
	ae_set_min_gains(ae, (u16)limits->isp_gain_min, (u16)limits->sensor_gain_min);
	return ae_set_max_gains(ae, limits->isp_gain_max, limits->sensor_gain_max);
}

int ae_api_get_limits(struct isp_ae *ae, struct ae_api_limits *limits)
{
	if (!ae)
		return NO_AE;
	/* The getters fill the low half words of the payload's 32-bit fields. */
	ae_get_shutters(ae, (u16 *)&limits->shutter_min, &limits->shutter_max);
	ae_get_f_numbers(ae, (u16 *)&limits->f_number_min, (u16 *)&limits->f_number_max);
	ae_get_min_gains(ae, (u16 *)&limits->isp_gain_min, (u16 *)&limits->sensor_gain_min);
	return ae_get_max_gains(ae, &limits->isp_gain_max, &limits->sensor_gain_max);
}

/* The API carries a table as its row count and rows; the setter fills the header and the exposures. */
static int set_table(struct isp_ae *ae, const struct ae_api_table *api, bool hdr_short)
{
	struct ae_plain_table table = { .rows = api->rows };

	memcpy(table.row, api->row, sizeof(table.row));
	return ae_set_table(ae, &table, hdr_short);
}

static int get_table(struct isp_ae *ae, struct ae_api_table *api, bool hdr_short)
{
	struct ae_plain_table table;
	int status = hdr_short ? ae_get_table_short(ae, &table) : ae_get_table(ae, &table);

	if (!status) {
		memcpy(api->row, table.row, sizeof(api->row));
		api->rows = table.rows;
	}
	return status;
}

int ae_api_set_exposure_table(struct isp_ae *ae, const struct ae_api_table *table)
{
	return ae ? set_table(ae, table, false) : NO_AE;
}

int ae_api_get_exposure_table(struct isp_ae *ae, struct ae_api_table *table)
{
	return ae ? get_table(ae, table, false) : NO_AE;
}

int ae_api_set_short_exposure_table(struct isp_ae *ae, const struct ae_api_table *table)
{
	return ae ? set_table(ae, table, true) : NO_AE;
}

int ae_api_get_short_exposure_table(struct isp_ae *ae, struct ae_api_table *table)
{
	return ae ? get_table(ae, table, true) : NO_AE;
}

int ae_api_set_weight_mode(struct isp_ae *ae, const u32 *metering)
{
	return ae ? ae_set_metering(ae, *metering) : NO_AE;
}

int ae_api_get_weight_mode(struct isp_ae *ae, u32 *metering)
{
	return ae ? ae_get_metering(ae, metering) : NO_AE;
}

int ae_api_set_weights(struct isp_ae *ae, const struct ae_api_weights *weights)
{
	if (!ae)
		return NO_AE;
	ae_set_metering(ae, weights->metering);
	return ae_set_weights(ae, weights->table[0], weights->table[1], weights->table[2]);
}

int ae_api_get_weights(struct isp_ae *ae, struct ae_api_weights *weights)
{
	if (!ae)
		return NO_AE;
	ae_get_metering(ae, &weights->metering);
	return ae_get_weights(ae, weights->table[0], weights->table[1], weights->table[2]);
}

/* 0x140e: 0 turns flicker handling off, 1 is 60 Hz, 2 is 50 Hz, 3 detects; other values turn it off. */
int DrvAlgo_IF_AE_SetFlicker(struct isp_ae *ae, const u32 *flicker)
{
	if (!ae)
		return NO_AE;
	switch (*flicker) {
	case 1:
	case 2:
		ae_set_flicker_mode(ae, 2);
		return ae_set_flicker(ae, *flicker == 1);
	case 3:
		return ae_set_flicker_mode(ae, 0);
	default:
		return ae_set_flicker_mode(ae, 1);
	}
}
EXPORT_SYMBOL(DrvAlgo_IF_AE_SetFlicker);

/* A fixed frequency reads back as 1 (60 Hz) or 2 (50 Hz); detection and off both read as 0. */
int ae_api_get_flicker_mode(struct isp_ae *ae, u32 *flicker)
{
	u32 mode, hz60;

	if (!ae)
		return NO_AE;
	ae_get_flicker_mode(ae, &mode);
	if (mode != 2) {
		*flicker = 0;
		return 0;
	}
	ae_get_flicker(ae, &hz60);
	if (hz60 > 1)
		return 5;
	*flicker = hz60 ? 1 : 2;
	return 0;
}

int ae_api_set_flicker_ranges(struct isp_ae *ae, const struct ae_flicker_ex *ex)
{
	if (!ae)
		return NO_AE;
	ae_set_flicker_ex(ae, ex);
	return 0;
}

int ae_api_get_flicker_ranges(struct isp_ae *ae, struct ae_flicker_ex *ex)
{
	if (!ae)
		return NO_AE;
	ae_get_flicker_ex(ae, ex);
	return 0;
}

/* 0x1414: what the flicker detector found. */
int ae_api_get_flicker_state(struct isp_ae *ae, struct ae_api_flicker_info *info)
{
	if (!ae)
		return NO_AE;
	info->effective = ae->detect_effective;
	info->type = ae->flicker_ex.type;
	info->score = ae->detect_score;
	return 0;
}

int ae_api_set_strategy(struct isp_ae *ae, const struct ae_strategy *strategy)
{
	return ae ? ae_set_strategy(ae, strategy) : NO_AE;
}

int ae_api_get_strategy(struct isp_ae *ae, struct ae_strategy *strategy)
{
	return ae ? ae_get_strategy(ae, strategy) : NO_AE;
}

int ae_api_set_strategy_extra(struct isp_ae *ae, const struct ae_api_strategy_ex *ex)
{
	return ae ? ae_set_strategy_ex(ae, ex) : NO_AE;
}

int ae_api_get_strategy_extra(struct isp_ae *ae, struct ae_api_strategy_ex *ex)
{
	return ae ? ae_get_strategy_ex(ae, ex) : NO_AE;
}

/* 0x1417: the Strategy-EX status block. */
int ae_api_get_strategy_state(struct isp_ae *ae, u16 *info)
{
	if (!ae)
		return NO_AE;
	memcpy(info, ae->strategy_ex_info, sizeof(ae->strategy_ex_info));
	return 0;
}

int ae_api_set_rgbir(struct isp_ae *ae, const struct ae_api_rgbir *rgbir)
{
	return ae ? ae_set_rgbir(ae, rgbir) : NO_AE;
}

int ae_api_get_rgbir(struct isp_ae *ae, struct ae_api_rgbir *rgbir)
{
	return ae ? ae_get_rgbir(ae, rgbir) : NO_AE;
}

int ae_api_set_hdr(struct isp_ae *ae, const struct ae_curve *ratio)
{
	return ae ? ae_set_hdr_ratio(ae, ratio) : NO_AE;
}

int ae_api_get_hdr(struct isp_ae *ae, struct ae_curve *ratio)
{
	return ae ? ae_get_hdr_ratio(ae, ratio) : NO_AE;
}

int ae_api_set_stabilizer(struct isp_ae *ae, const struct ae_api_stabilizer *stabilizer)
{
	return ae ? ae_set_stabilizer(ae, stabilizer) : NO_AE;
}

int ae_api_get_stabilizer(struct isp_ae *ae, struct ae_api_stabilizer *stabilizer)
{
	return ae ? ae_get_stabilizer(ae, stabilizer) : NO_AE;
}

int ae_api_set_day_night(struct isp_ae *ae, const u32 *words)
{
	return ae ? ae_set_day_night(ae, words) : NO_AE;
}

int ae_api_get_day_night(struct isp_ae *ae, u32 *words)
{
	return ae ? ae_get_day_night(ae, words) : NO_AE;
}

/* 0x1419: 1 when the scene is below the night threshold. */
int ae_api_get_day_night_state(struct isp_ae *ae, u32 *night)
{
	if (!ae)
		return NO_AE;
	*night = ae->day_night_flag;
	return 0;
}
