/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* AE start-up: the built-in tuning, the IQ file's items, the exposure tables and the first exposure. */
#include <linux/module.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>

#include "ae.h"

#define EV(n) ((n) * 16384)

static const struct ae_curve target_by_bv = {
	.points = 5,
	.y = { 400, 400, 400, 400, 400 },
	.x = { -98702, -85810, -58278, -20248, 8333 },
};

/* EV compensation in percent for −6 … +6 EV. */
static const struct ae_curve ev_percent = {
	.points = 13,
	.y = { 1, 3, 6, 12, 25, 50, 100, 135, 160, 200, 232, 265, 300 },
	.x = { EV(-6), EV(-5), EV(-4), EV(-3), EV(-2), EV(-1), 0, EV(1), EV(2), EV(3), EV(4), EV(5), EV(6) },
};

static const struct ae_curve speed_by_y = {
	.points = 4,
	.y = { 200, 120, 120, 200 },
	.x = { 100, 470, 470, 2000 },
};

static const struct ae_curve smoothing_by_linearity = {
	.points = 4,
	.y = { 1024, 1024, 1024, 1024 },
	.x = { 0, 1024, 2048, 4096 },
};

static const struct ae_curve hdr_ratio_by_gain = {
	.points = 5,
	.y = { 10240, 10240, 10240, 10240, 10240 },
	.x = { 1024, 2048, 4096, 8192, 16384 },
};

static const struct ae_curve bright_end = { .points = 2, .y = { 100, 120 }, .x = { 0, EV(4) } };
static const struct ae_curve dark_end = { .points = 3, .y = { 250, 200, 150 }, .x = { EV(-5), EV(-1), EV(4) } };
static const struct ae_curve highlight_share = { .points = 3, .y = { 500, 500, 500 }, .x = { EV(-2), EV(4), EV(7) } };
static const struct ae_curve highlight_level = {
	.points = 3,
	.y = { 1440, 1500, 1550 },
	.x = { EV(-2), EV(4), EV(8) },
};

/* Strategy-EX: one point per curve, at BV 0. */
static const s32 strategy_ex_levels[8] = { 140, 70, 1600, 0, 5, 50, 10, 0 };

static void set_limits(struct ae_exposure *exp)
{
	exp->gain = 1024;
	exp->isp_gain = 1024;
	exp->aperture = 16;
	exp->quantum = 1024;
	exp->f_number_max = 16;
	exp->f_number_min = 16;
	exp->isp_gain_min = 1024;
	exp->gain_min = 1024;
	exp->shutter_min = 1;
	exp->isp_gain_max = 0x3fff;
	exp->gain_max = 0x100000;
	exp->shutter_max = 250000;
	exp->sensor_shutter_min = 1;
	exp->sensor_gain_min = 1024;
	exp->sensor_shutter_max = 1000000000;
	exp->sensor_gain_max = 0x4e2000;
	exp->isp_gain_limit = 0x3ffff;
}

static void set_tuning(struct isp_ae *ae)
{
	int i;

	ae->target_curve = target_by_bv;
	ae->target = ae->target_smooth = ae->target_upper = ae->target_lower = 470;
	ae->ev_curve = ev_percent;
	ae->target_final = 470;
	ae->ev_grad = 3;
	ae->ev_ratio = 100;
	ae->stable_in = 10;
	ae->stable_out = 20;
	ae->speed = 80;
	ae->speed_curve = speed_by_y;

	ae->flicker = 1;
	ae->flicker_mode = 2;
	ae->flicker_ex.op_type = 1;
	ae->flicker_ex.amplitude = 30;
	ae->flicker_ex.score = 50;
	ae->flicker_ex.refresh = 3;
	ae->flicker_ex.valid = 2;
	ae->detect_score = 50;
	ae->detect_period = 5;

	set_limits(&ae->exp);
	set_limits(&ae->exp_short);
	ae->exp.shutter = ae->exp_short.shutter = 33333;
	ae->bv = EV(5);
	ae->next_y = ae->target;
	ae->hdr_ratio = hdr_ratio_by_gain;

	ae->ratio = 1024;
	ae->smooth_curve = smoothing_by_linearity;
	ae->time_buffer = (struct ae_time_buffer){
		.y = 470, .frames = 9, .band_above = 470, .wait_above = 6, .band_below = 470, .wait_below = 8,
	};
	ae->dark.request.direction = 1;

	ae->strategy_ex.mode = 1;
	for (i = 0; i < ARRAY_SIZE(strategy_ex_levels); i++) {
		ae->strategy_ex.curve[i].points = 1;
		ae->strategy_ex.curve[i].y[0] = strategy_ex_levels[i];
	}
	ae->strategy_ex_info[AE_EX_BLEND] = 512;
	for (i = 0; i < ARRAY_SIZE(ae->strategy_ex_blend); i++)
		ae->strategy_ex_blend[i] = 512;

	ae->range_bright = bright_end;
	ae->range_bright_weight = 384;
	ae->range_dark = dark_end;
	ae->range_dark_weight = 512;
	ae->balance_highlight.percent = highlight_share;
	ae->balance_highlight.target = highlight_level;
	ae->balance_mid.request.exclude = 1;
	ae->balance_dark.request.direction = 1;
	ae->grid[0].cols = ae->grid[0].rows = 16;
	ae->grid[1].cols = ae->grid[1].rows = 1;

	ae->fps = ae->deband_fps = 30000;

	ae->ir_ratio = ae->ir_ratio_latched = 10000;
	ae->ir_min_comp = 2500;
	ae->ir_target = 1800;
	ae->ir_max_y = 2400;
	ae->ir_top = ae->visible_top = 2550;
	ae->stabilizer_diff = 2;
	ae->stabilizer_percent = 25;
	ae->motion_state = 2;
	ae->motion_blocks = 1024;
	ae->motion_period = 300;
	ae->day_night_bv = -30000;
	ae->day_night_word = 600;
}

/* One IQ item: its id and where it lands in the object. A curve is three items: points, Y, X. */
struct iq_item {
	u16 id, offset;
};

#define ITEM(id, field) { id, offsetof(struct isp_ae, field) }
#define CURVE(id, field) ITEM(id, field.points), ITEM((id) + 1, field.y), ITEM((id) + 2, field.x)

/* Items 0x06..0x0a and 0x19..0x1b (the histogram type, the APEX offsets, the first exposure) are not used. */
static const struct iq_item iq_fields[] = {
	ITEM(0x15, target), CURVE(0x16, target_curve), ITEM(0x1c, fps), ITEM(0x1e, shutter_comp), ITEM(0x21, metering),
	ITEM(0x22, flicker_mode), ITEM(0x23, flicker), ITEM(0x24, ev_grad), ITEM(0x25, ev_comp),
	CURVE(0x26, speed_curve), ITEM(0x29, stable_in), ITEM(0x2a, stable_out),
	ITEM(0x2b, grid[0].cols), ITEM(0x2c, grid[0].rows), ITEM(0x31, weights),
	CURVE(0x34, range_bright), CURVE(0x37, range_dark),
	ITEM(0x3a, range_bright_weight), ITEM(0x3b, range_dark_weight),
	ITEM(0x43, strategy.mode), ITEM(0x44, strategy.weight),
	CURVE(0x45, strategy.upper), CURVE(0x48, strategy.lower), ITEM(0x4b, stretch),
	CURVE(0x4c, bright.percent), CURVE(0x4f, bright.target),
	CURVE(0x55, balance_percent), CURVE(0x58, balance_target),
	CURVE(0x5b, balance_scale), CURVE(0x5e, balance_sort_weight), ITEM(0x61, balance_weight),
	CURVE(0x67, balance_mid.percent), CURVE(0x6a, balance_mid.target),
	CURVE(0x71, dark.percent), CURVE(0x74, dark.target),
	CURVE(0x7a, balance_dark.percent), CURVE(0x7d, balance_dark.target), ITEM(0x80, balance_dark_weight),
};

/* The long and the short table items: count, then the rows. */
static const u16 iq_tables[2][2] = { { 0x2d, 0x2e }, { 0x2f, 0x30 } };

static void read_iq(struct isp_ae *ae)
{
	struct ae_plain_table *table = kvcalloc(1, sizeof(*table), GFP_KERNEL);
	int i;

	for (i = 0; i < ARRAY_SIZE(iq_fields); i++)
		iq_item_read(ae->cfg, iq_fields[i].id, (u8 *)ae + iq_fields[i].offset);
	/* The kernel copy always de-bands; the file's mode is not used. */
	ae->flicker_mode = 1;

	/* Both tables pass through one buffer: an absent short table leaves the long one in it. */
	for (i = 0; i < 2; i++) {
		iq_item_read(ae->cfg, iq_tables[i][0], &table->rows);
		iq_item_read(ae->cfg, iq_tables[i][1], table->row);
		ae_set_table(ae, table, i);
	}
	kvfree(table);
	ae->update = 1;
}

/* The applied exposure as the current APEX record, before the first frame. */
void ae_start_bv(struct isp_ae *ae)
{
	struct ae_exposure *exp = &ae->exp;
	s32 sv = isp_apex_gain_to_sv(exp->gain);
	s32 tv = isp_apex_usec_to_tv(exp->shutter);
	s32 av = isp_apex_aperture(exp->aperture);

	ae->cur = (struct isp_apex_exposure){ .tv = tv, .sensor_sv = sv, .av = av, .bv = av + tv - sv };
}

static struct isp_apex_exposure manual_apex(u32 shutter)
{
	struct isp_plain_to_apex manual = { .f_number_x10 = 16, .shutter_us = shutter, .iso = 100, .lv_x10 = 100 };

	isp_apex_from_plain(&manual);
	return manual.exposure;
}

static struct ae_plain_exposure plain_exposure(const struct ae_exposure *exp)
{
	return (struct ae_plain_exposure){
		.aperture = exp->aperture,
		.gain = exp->gain_min,
		.isp_gain = exp->isp_gain_min,
		.shutter = exp->shutter_max,
	};
}

/* The API blocks start as copies of the live values, so an untouched block re-applies them. */
static void seed_api(struct isp_ae *ae)
{
	struct ae_pending *api = &ae->api;

	api->ev_grad = ae->ev_grad;
	api->ev_comp = ae->ev_comp;
	api->stable_out = ae->stable_out;
	api->stable_in = ae->stable_in;
	api->speed = ae->speed_curve;
	api->strategy = ae->strategy;
	api->flicker = ae->flicker;
	api->flicker_mode = ae->flicker_mode;
	api->flicker_ex = (struct ae_flicker_ex){
		.op_type = 1,
		.amplitude = 100 - ae->flicker_ex.amplitude,
		.score = ae->flicker_ex.score,
		.refresh = ae->flicker_ex.refresh,
		.valid = ae->flicker_ex.valid,
	};
	api->manual = plain_exposure(&ae->exp);
	api->manual_short = plain_exposure(&ae->exp_short);
	api->manual_apex = ae->manual;
	api->manual_apex_short = ae->manual_short;
	api->metering = ae->metering;
	memcpy(api->weights, ae->weights, sizeof(api->weights));
	api->mode = ae->mode;
	api->rgbir_max_y = ae->ir_max_y;
	api->rgbir_min_comp = ae->ir_min_comp;
	api->hdr_ratio = ae->hdr_ratio;
	api->stabilizer = ae->stabilizer;
	api->stabilizer_diff = ae->stabilizer_diff;
	api->stabilizer_percent = ae->stabilizer_percent;
	api->day_night[0] = ae->day_night;
	api->day_night[1] = ae->day_night_bv;
	api->day_night[2] = ae->day_night_word;
	api->strategy_ex = ae->strategy_ex;
}

static void start_exposure(struct ae_exposure *exp)
{
	exp->gain = exp->gain_min;
	exp->isp_gain = exp->isp_gain_min;
	exp->shutter = exp->shutter_max;
}

static void set_defaults(struct isp_ae *ae)
{
	set_tuning(ae);
	ae->manual = manual_apex(8333);
	ae->manual_short = manual_apex(833);
	ae->prev = ae->cur = ae->manual;
	read_iq(ae);
	/* The table's darkest row is where the exposure starts. */
	start_exposure(&ae->exp);
	start_exposure(&ae->exp_short);
	seed_api(ae);
	ae_start_bv(ae);
}

static u32 clamp_up(u32 value, u32 floor, u32 limit)
{
	value = max(value, floor);
	return min(value, limit);
}

static void first_exposure(struct ae_exposure *exp, u32 shutter_floor)
{
	exp->isp_gain = clamp_up(exp->isp_gain_min, 1024, exp->isp_gain_limit);
	exp->gain = clamp_up(exp->sensor_gain_min, 1024, exp->sensor_gain_max);
	exp->shutter = clamp_up(exp->sensor_shutter_min, shutter_floor, exp->sensor_shutter_max);
}

static void report_start(struct isp_ae *ae, struct isp_ae_out *out)
{
	const struct ae_exposure *exp = &ae->exp, *exp_short = &ae->exp_short;
	int i;

	out->change = 1;
	out->long_exp = (struct isp_exposure){ exp->shutter, exp->gain, exp->isp_gain };
	out->short_exp = (struct isp_exposure){ exp_short->shutter, exp_short->gain, exp_short->isp_gain };
	out->bv = ae->bv;
	out->current_y = ae->cur_y[ae->set];
	out->avg_y = ae->avg_y;
	out->target_y = ae->target_smooth;
	out->stable = ae->stable;
	out->hdr_count = ae->hdr_ratio.points;
	out->reserved = 0;
	for (i = 0; i < ARRAY_SIZE(out->hdr_ratio); i++)
		out->hdr_ratio[i] = ae->hdr_ratio.x[i];
	out->hist_max = ae->hist_max;
}

static void take_sensor_limits(struct isp_ae *ae, const struct isp_ae_init *attr)
{
	ae->exp.sensor_shutter_min = attr->shutter_min;
	ae->exp.sensor_shutter_max = attr->shutter_max;
	ae->exp.sensor_gain_min = attr->gain_min;
	ae->exp.sensor_gain_max = attr->gain_max;
	ae->exp.isp_gain_limit = attr->digital_gain_max;
	ae->exp.shutter_step = attr->shutter_step;
	ae->exp_short.sensor_shutter_min = attr->short_shutter_min;
	ae->exp_short.sensor_shutter_max = attr->short_shutter_max;
	ae->exp_short.sensor_gain_min = attr->short_gain_min;
	ae->exp_short.sensor_gain_max = attr->short_gain_max;
	ae->exp_short.isp_gain_limit = attr->digital_gain_max;
	ae->exp_short.shutter_step = attr->short_shutter_step;
}

int AeInitParamConversion(struct isp_ae *ae, const struct isp_ae_init *attr)
{
	take_sensor_limits(ae, attr);
	return 0;
}
EXPORT_SYMBOL(AeInitParamConversion);

struct isp_ae *AeInit(struct iq_cfg *cfg, const struct isp_ae_init *attr, const struct isp_ae_in *in,
		struct isp_ae_out *out)
{
	/* Set 0 meters the whole frame, set 1 (HDR short) its centre 40 %. */
	static const u32 window[2] = { 1024, 409 };
	struct isp_ae *ae = kvcalloc(1, sizeof(*ae), GFP_KERNEL);
	struct ae_cells cells[2];
	int set, k;

	ae_layout_check();
	if (!ae)
		return NULL;
	ae->cfg = cfg;
	ae->in = in;
	ae->out = out;
	set_defaults(ae);
	take_sensor_limits(ae, attr);

	for (set = 0; set < 2; set++) {
		struct ae_grid *grid = &ae->grid[set];
		u32 **arrays[] = { &grid->count, &grid->sum, &grid->avg, &grid->sorted };

		cells[set] = (struct ae_cells){ grid->cols, grid->rows };
		for (k = 0; k < ARRAY_SIZE(arrays); k++)
			*arrays[k] = kvcalloc(grid->cols * grid->rows, sizeof(u32), GFP_KERNEL);
	}
	for (set = 0; set < 2; set++)
		ae_lay_grid(ae, set, window[set], window[set], 0, 0, cells[set]);

	first_exposure(&ae->exp, 300);
	first_exposure(&ae->exp_short, 30);
	report_start(ae, ae->out);
	return ae;
}
EXPORT_SYMBOL(AeInit);

int AeRelease(struct isp_ae *ae)
{
	int set;

	if (!ae)
		return 0;
	for (set = 0; set < 2; set++) {
		struct ae_grid *grid = &ae->grid[set];

		u32 *arrays[] = { grid->count, grid->sum, grid->avg, grid->sorted };
		int k;

		for (k = 0; k < ARRAY_SIZE(arrays); k++)
			if (arrays[k])
				kvfree(arrays[k]);
	}
	kvfree(ae);
	return 0;
}
EXPORT_SYMBOL(AeRelease);
