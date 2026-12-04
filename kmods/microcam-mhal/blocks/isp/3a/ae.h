/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The kernel AE object and its records. The IQ items, the API payloads and the output block have the interface's
 * layout; the object's own state is in our order.
 */
#ifndef MICROCAM_ISP_3A_AE_H
#define MICROCAM_ISP_3A_AE_H

#include <linux/kernel.h>
#include "../isp.h"
#include "apex.h"

/* One row of a plain exposure table: aperture, shutter, total gain and the sensor's share of it. */
struct ae_plain_row {
	u16 aperture, reserved;
	u32 shutter, gain, sensor_gain;
};

/* The plain exposure table as the IQ file and API 0x140a / 0x140b carry it; the setter fills the header. */
struct ae_plain_table {
	u16 rows, isp_gain_min, gain_min, shutter_min;
	u32 isp_gain_max, gain_max, shutter_max;
	struct ae_plain_row row[16];
	u64 exposure[16];
};

/* The same table in APEX, followed by copies of its first and its last row. */
struct ae_apex_table {
	u16 rows;
	struct isp_apex_exposure row[16], first, last;
};

/* The words of the Strategy-EX status. */
enum { AE_EX_BLEND, AE_EX_UPPER, AE_EX_LOWER, AE_EX_BRIGHT_COUNT, AE_EX_DARK_COUNT, AE_EX_BRIGHT_Y, AE_EX_DARK_Y };

/* The eight Strategy-EX curves over BV, bright tone first. */
enum {
	AE_EX_BRIGHT_LEVEL, AE_EX_BRIGHT_SHARE, AE_EX_BRIGHT_TARGET, AE_EX_BRIGHT_DOWN,
	AE_EX_DARK_LEVEL, AE_EX_DARK_SHARE, AE_EX_DARK_TARGET, AE_EX_DARK_UP,
};

/* An exposure and its limits, for the long and the HDR short frame. */
struct ae_exposure {
	u32 shutter, gain, isp_gain, total_gain;
	u16 aperture;
	/* Shutter x gains over the aperture squared: this frame's and the one the next move aims at. */
	u64 exposure, next_exposure;
	/* quantum: the asked shutter over the rounded one, x1024; at_limit: a value sits on a user limit. */
	u32 quantum, at_limit;
	/* User limits: API 0x1409 and the exposure table. */
	u16 shutter_min;
	u32 shutter_max;
	u16 f_number_min, f_number_max, gain_min;
	u32 gain_max;
	u16 isp_gain_min;
	u32 isp_gain_max;
	/* Sensor limits: AeInit and AeInitParamConversion. */
	u16 sensor_shutter_min;
	u32 sensor_shutter_max;
	u16 sensor_gain_min;
	u32 sensor_gain_max, isp_gain_limit, shutter_step;
};

/* The two table rows a BV lies between, the brighter first, and that BV. */
struct ae_span {
	u8 bright, dark;
	s32 bv;
};

/* A plain exposure as API 0x1405 / 0x1412 carry it. */
struct ae_plain_exposure {
	u16 aperture, reserved;
	u32 gain, isp_gain, shutter;
};

/* A metering grid over the statistics blocks and its four per-cell arrays. */
struct ae_grid {
	u8 cols, rows, x0, y0, x1, y1;
	u8 x[33], y[33];
	/* The weighted and the plain mean of the cells, luminance x10. */
	u32 weighted_y, mean_y;
	u32 *count, *sum, *avg, *sorted;
};

/* The bins of the luminance histogram, each two 8-bit levels wide. */
#define AE_HIST_BINS 128

/* A histogram request: mode, direction, exclusion. */
struct ae_hist_request {
	u32 mode, direction, exclude;
};

/*
 * A histogram query: the request, the histogram, and the measured values. Mode 0 averages the brightest or darkest
 * share of the pixels, mode 1 counts the pixels beyond a level; luminance x10.
 */
struct ae_hist_query {
	const u16 *hist;
	u32 total, bins, range;
	struct ae_hist_request request;
	u32 permille, exclude_permille, low, high;
	u32 y, y4, share, reached, peak_at, peak_count;
};

/* Ask a query of a histogram whose bins span luminance 0..255. */
static inline void ae_hist_ask(struct ae_hist_query *q, const u16 *hist, u32 bins, u32 total,
		struct ae_hist_request request, u32 permille)
{
	q->hist = hist;
	q->total = total;
	q->bins = bins;
	q->range = 256;
	q->request = request;
	q->permille = permille;
}

struct ae_strategy {
	u32 mode, weight;
	struct ae_curve upper, lower;
	u32 tone[3][2];
};

struct ae_tone_strategy {
	struct ae_hist_request request;
	struct ae_curve percent, target;
	u32 result[5];
	u32 strength, sensitivity;
};

/* A part of the tone balance: the histogram request, the share and level curves, the results (AE_TONE_*). */
struct ae_balance_part {
	struct ae_hist_request request;
	struct ae_curve percent, target;
	u32 result[5];
};

struct ae_strategy_ex {
	u32 enable, mode, priority;
	struct ae_curve curve[8];
};

struct ae_flicker_ex {
	u32 enable, op_type;
	u8 amplitude, score, refresh, valid;
	u32 type;
};

/* What the API setters stage for the next DoAe (§2.16). */
struct ae_pending {
	u32 pending;
	u32 mode;
	struct ae_plain_exposure manual, manual_short;
	struct isp_apex_exposure manual_apex, manual_apex_short;
	struct ae_plain_table table, table_short;
	s32 ev_comp;
	u32 ev_grad;
	u16 stable_in, stable_out;
	struct ae_curve speed;
	u32 metering;
	u8 weights[3][1024];
	struct ae_strategy strategy;
	struct ae_strategy_ex strategy_ex;
	u32 flicker, flicker_mode;
	struct ae_flicker_ex flicker_ex;
	u32 rgbir;
	u16 rgbir_max_y, rgbir_min_comp;
	u32 stabilizer;
	u16 stabilizer_diff, stabilizer_percent;
	struct ae_curve hdr_ratio;
	u32 day_night[3];
};

/* Hold a converged exposure while the luminance stays within a band of the one it converged at. */
struct ae_time_buffer {
	u32 enable, y, frames;
	u32 band_above, wait_above, band_below, wait_below;
};

struct isp_ae {
	/* The caller's: the IQ configuration, this frame's input and output. */
	struct iq_cfg *cfg;
	const struct isp_ae_in *in;
	struct isp_ae_out *out;
	u32 state, frame, update, unreliable_frames;
	u16 debug;
	struct ae_pending api;

	/* The exposure: mode, tables, the long and the short frame, the APEX records of the move. */
	u32 mode;
	struct ae_plain_table table, table_short;
	struct ae_apex_table apex, apex_short;
	struct ae_span span, span_short;
	struct ae_exposure exp, exp_short;
	struct isp_apex_exposure prev, cur, next, next_short, manual, manual_short;
	u32 shutter_comp, deband_to_isp, table_trim;
	u32 fps, deband_fps;
	struct ae_curve hdr_ratio;

	/* Metering: the grids, the weights, the histograms and the query they are measured with. */
	u32 metering;
	struct ae_grid grid[2];
	u8 weights[3][1024];
	u16 hist[AE_HIST_BINS];
	u16 ir_hist[256];
	u32 hist_total, ir_hist_total;
	u8 hist_max;
	struct ae_hist_query hist_query;
	/* The luminance of each grid set, the means, the BV. */
	u32 cur_y[6], avg_y, avg_y_short;
	s32 bv;

	/* The target: by BV, after the strategy, smoothed, after EV compensation. */
	struct ae_curve target_curve, ev_curve, smooth_curve;
	u32 target, target_smooth, target_final, target_upper, target_lower;
	s32 ev_comp;
	u32 ev_grad, ev_ratio;

	/* The move: the luminance this frame aims at, its ratio and stops, convergence and how the sensor followed. */
	u32 next_y, ratio;
	s32 delta_ev;
	u16 stable_in, stable_out, speed;
	struct ae_curve speed_curve;
	/* settled: converged since the last move; high_bv_frames: bright frames the sensor followed well. */
	u8 set, stable, settled, at_boundary, high_bv_frames;
	u32 settled_frames, linearity;
	struct ae_time_buffer time_buffer;

	/* The strategy and its tone targets. */
	struct ae_strategy strategy;
	struct ae_tone_strategy bright, dark;
	u32 strategy_target;
	struct ae_strategy_ex strategy_ex;
	/*
	 * Strategy-EX status: API 0x1417 (AE_EX_*), the luminance at which each share is reached, the largest offsets
	 * down and up, and the gamma blend ratio of the last four frames.
	 */
	u16 strategy_ex_info[7];
	u8 strategy_ex_reached[2];
	u16 strategy_ex_bright_max, strategy_ex_dark_max;
	u16 strategy_ex_blend[4];
	/* The dynamic range: per end the share curve, the weight of the sorted cells, the share and both means. */
	struct ae_curve range_bright;
	u32 range_bright_weight, range_bright_permille, range_bright_hist, range_bright_sorted;
	struct ae_curve range_dark;
	u32 range_dark_weight, range_dark_permille, range_dark_hist, range_dark_sorted;
	/* Bright over dark mean, Q14. */
	u32 range_ratio;
	/*
	 * The tone balance, the auto strategy's target with stretch on. The bright part (results AE_TONE_* without the
	 * target): its level scaled by a weight by BV, its mean blended with the sorted cells' by a weight by BV. Then
	 * the highlight limit, the mid tone, and the dark part with the same blend and a smoothed target.
	 */
	u32 stretch, auto_strength, auto_sensitivity, balance_value;
	struct ae_hist_request balance_request;
	struct ae_curve balance_percent, balance_target, balance_scale, balance_sort_weight;
	u32 balance_result[4];
	u32 balance_weight, balance_sorted, balance_y, balance_scale_weight, balance_bright;
	struct ae_balance_part balance_highlight, balance_mid, balance_dark;
	u32 balance_dark_weight, balance_dark_sorted, balance_dark_y, balance_dark_smooth;

	/* Flicker: the setting, FlickerEx, and the two detectors. */
	u32 flicker, flicker_mode, flicker_strict;
	struct ae_flicker_ex flicker_ex;
	/*
	 * The start-up detector: the block-row sums of this and the last frame and the fit of their difference to each
	 * square wave.
	 */
	u32 flicker_rows[32], flicker_rows_prev[32];
	s32 flicker_fit[16];
	/*
	 * The run-time detector: armed after three stable frames; a cycle of `period` frames from a reference frame;
	 * per strip of four block columns the row sums of this and the reference frame, and the largest and smallest
	 * energy of the frames inside a cycle; hits and rounds of low score.
	 */
	u8 detect_debug, detect_armed, detect_effective, detect_fps;
	u16 detect_score;
	u32 detect_low, detect_phase;
	u8 detect_period, detect_cycles;
	u16 detect_hits;
	u32 detect_max[8], detect_min[8];
	u32 strip_rows[8][32], strip_rows_ref[8][32];

	/* RGB-IR: the IR ratio now and latched, its limits, the IR and visible levels. */
	u8 rgbir, rgbir_live, rgbir_latched;
	u16 ir_ratio, ir_ratio_latched, ir_min_comp, ir_target, ir_max_y, ir_top, visible_top;

	/* The stabilizer's motion detection. */
	u32 stabilizer;
	u16 stabilizer_diff, stabilizer_percent;
	u32 motion_state;
	u16 motion_blocks, motion_period;
	struct isp_ae_block motion_prev[1024];

	/* Day / night detection. */
	u32 day_night, day_night_mode;
	s32 day_night_bv;
	u32 day_night_word, day_night_flag;
};

/* The records whose layout is an interface: the IQ items and the API payloads. */
static inline void ae_layout_check(void)
{
	BUILD_BUG_ON(sizeof(struct ae_curve) != 0x84);
	BUILD_BUG_ON(sizeof(struct ae_plain_table) != 0x198);
	BUILD_BUG_ON(sizeof(struct ae_plain_exposure) != 0x10);
	BUILD_BUG_ON(sizeof(struct ae_strategy) != 0x128);
}

/* The cells of a metering grid, passed by value to ae_lay_grid. */
struct ae_cells {
	u16 cols, rows;
};

/* The state machine of DoAe: a start converts the applied exposure to APEX first. */
enum { AE_START, AE_RUN, AE_RESUME, AE_PAUSED, AE_PAUSED_RESTART };

int ae_set_table(struct isp_ae *ae, struct ae_plain_table *table, bool hdr_short);
void ae_start_bv(struct isp_ae *ae);
int ae_take_api(struct isp_ae *ae);

/* The detectors and the RGB-IR step. */
void ae_detect_mains_startup(struct isp_ae *ae);
void ae_detect_mains_running(struct isp_ae *ae);
void ae_detect_motion(struct isp_ae *ae);
void ae_rgbir_step(struct isp_ae *ae);

/* The debug word's bits that trace the per-frame flow, and the AE settings and tables. */
#define AE_DEBUG_FLOW 0x2
#define AE_DEBUG 0x20

/* One exposure value (one stop) in the Q14 APEX unit. */
#define AE_EV 16384

/* The debug bit of the linear-exposure interpolation variant (isp-5-3a.md §2.8). */
#define AE_DEBUG_LINEAR 0x10

/* The APEX gains together, and the BV an exposure asks of the scene. */
static inline s32 ae_sv(const struct isp_apex_exposure *apex)
{
	return apex->sensor_sv + apex->digital_sv;
}

static inline s32 ae_bv(const struct isp_apex_exposure *apex)
{
	return apex->av + apex->tv - ae_sv(apex);
}

/* API payloads of the AE ids (isp-3-iq-api.md §4.2). */
struct ae_api_ev_comp {
	s32 ev;
	u32 grad;
};

struct ae_api_converge {
	u32 stable_in, stable_out;
	u32 speed_x[4], speed_y[4];
};

struct ae_api_limits {
	u32 shutter_min, shutter_max, f_number_min, f_number_max;
	u32 sensor_gain_min, isp_gain_min, sensor_gain_max, isp_gain_max;
};

struct ae_api_table {
	u32 rows;
	struct ae_plain_row row[16];
};

struct ae_api_weights {
	u32 metering;
	u8 table[3][1024];
};

struct ae_api_flicker_info {
	u32 effective, type;
	u16 score;
};

struct ae_api_rgbir {
	u32 enable;
	u16 max_y, min_comp;
};

struct ae_api_stabilizer {
	u32 enable;
	u16 diff, percent;
};

/* Strategy-EX: four target curves over one bright and one dark BV axis. */
struct ae_api_strategy_ex {
	u32 enable, mode, priority;
	u16 bright_points, reserved0;
	s32 bright_x[16], bright_y[4][16];
	u16 dark_points, reserved1;
	s32 dark_x[16], dark_y[4][16];
};

struct ae_api_hist_y {
	u32 lum_y, avg_y;
	u32 hist[128];
};

struct ae_api_exposure {
	u32 aperture, gain, isp_gain, shutter;
};

struct ae_api_info {
	u32 stable, at_boundary;
	struct ae_api_exposure exposure, exposure_short;
	struct ae_api_hist_y y;
	s32 lv, bv;
	u32 target;
};

/* The settings, the getters and the steps of a frame. */
int ae_set_ev_comp(struct isp_ae *ae, s32 ev, u32 grad);
int ae_get_ev_comp(struct isp_ae *ae, s32 *ev, u32 *grad);
int ae_set_mode(struct isp_ae *ae, u32 mode);
int ae_get_mode(struct isp_ae *ae, u32 *mode);
int ae_set_manual(struct isp_ae *ae, u16 f_number, u32 gain, u32 isp_gain, u32 shutter);
int ae_get_manual(struct isp_ae *ae, u16 *f_number, u32 *gain, u32 *isp_gain, u32 *shutter);
int ae_set_manual_short(struct isp_ae *ae, u16 f_number, u32 gain, u32 isp_gain, u32 shutter);
int ae_get_manual_short(struct isp_ae *ae, u16 *f_number, u32 *gain, u32 *isp_gain, u32 *shutter);
int ae_pause(struct isp_ae *ae);
int ae_resume(struct isp_ae *ae);
u32 ae_get_state(struct isp_ae *ae);
int ae_set_target(struct isp_ae *ae, const struct ae_curve *target);
int ae_get_target(struct isp_ae *ae, struct ae_curve *target);
int ae_set_stable_band(struct isp_ae *ae, u32 in, u32 out);
int ae_get_stable_band(struct isp_ae *ae, u32 *in, u32 *out);
int ae_set_speed(struct isp_ae *ae, const u32 *x, const u32 *y);
int ae_get_speed(struct isp_ae *ae, u32 *x, u32 *y);
int ae_set_shutters(struct isp_ae *ae, u16 min, u32 max);
int ae_get_shutters(struct isp_ae *ae, u16 *min, u32 *max);
int ae_set_f_numbers(struct isp_ae *ae, u32 first, u32 second);
int ae_get_f_numbers(struct isp_ae *ae, u16 *first, u16 *second);
int ae_set_max_gains(struct isp_ae *ae, u32 isp_gain, u32 gain);
int ae_get_max_gains(struct isp_ae *ae, u32 *isp_gain, u32 *gain);
int ae_set_min_gains(struct isp_ae *ae, u32 isp_gain, u32 gain);
int ae_get_min_gains(struct isp_ae *ae, u16 *isp_gain, u16 *gain);
int ae_get_table(struct isp_ae *ae, struct ae_plain_table *table);
int ae_get_table_short(struct isp_ae *ae, struct ae_plain_table *table);
int ae_set_metering(struct isp_ae *ae, u32 metering);
int ae_get_metering(struct isp_ae *ae, u32 *metering);
int ae_set_weights(struct isp_ae *ae, const u8 *average, const u8 *center, const u8 *spot);
int ae_get_weights(struct isp_ae *ae, u8 *average, u8 *center, u8 *spot);
int ae_set_flicker(struct isp_ae *ae, u32 hz60);
int ae_get_flicker(struct isp_ae *ae, u32 *hz60);
int ae_set_flicker_mode(struct isp_ae *ae, u32 mode);
int ae_get_flicker_mode(struct isp_ae *ae, u32 *mode);
int ae_set_flicker_ex(struct isp_ae *ae, const struct ae_flicker_ex *ex);
int ae_get_flicker_ex(struct isp_ae *ae, struct ae_flicker_ex *ex);
int ae_set_strategy(struct isp_ae *ae, const struct ae_strategy *strategy);
int ae_get_strategy(struct isp_ae *ae, struct ae_strategy *strategy);
int ae_set_strategy_ex(struct isp_ae *ae, const struct ae_api_strategy_ex *ex);
int ae_get_strategy_ex(struct isp_ae *ae, struct ae_api_strategy_ex *ex);
int ae_set_rgbir(struct isp_ae *ae, const struct ae_api_rgbir *rgbir);
int ae_get_rgbir(struct isp_ae *ae, struct ae_api_rgbir *rgbir);
int ae_set_hdr_ratio(struct isp_ae *ae, const struct ae_curve *ratio);
int ae_get_hdr_ratio(struct isp_ae *ae, struct ae_curve *ratio);
int ae_set_stabilizer(struct isp_ae *ae, const struct ae_api_stabilizer *stabilizer);
int ae_get_stabilizer(struct isp_ae *ae, struct ae_api_stabilizer *stabilizer);
int ae_set_day_night(struct isp_ae *ae, const u32 *words);
int ae_get_day_night(struct isp_ae *ae, u32 *words);
u32 ae_lum_y(struct isp_ae *ae);
u32 ae_avg_y(struct isp_ae *ae);
int ae_get_hist(struct isp_ae *ae, u32 *hist);
s32 ae_scene_bv(struct isp_ae *ae);
s32 ae_scene_lv(struct isp_ae *ae);
s32 ae_cur_bv(struct isp_ae *ae);
s32 ae_cur_lv(struct isp_ae *ae);
int ae_get_exposure(struct isp_ae *ae, u16 *aperture, u32 *gain, u32 *isp_gain, u32 *shutter);
int ae_get_exposure_short(struct isp_ae *ae, u16 *aperture, u32 *gain, u32 *isp_gain, u32 *shutter);
u32 ae_table_rows(struct isp_ae *ae);
u32 ae_table_rows_short(struct isp_ae *ae);
u8 ae_stable_now(struct isp_ae *ae);
u8 ae_on_table_end(struct isp_ae *ae);
int ae_aperture_limited(struct isp_ae *ae);
int ae_time_buffer_holds(struct isp_ae *ae);
void ae_hist_top(struct isp_ae *ae);
int ae_run_frame(struct isp_ae *ae);
int ae_converged(struct isp_ae *ae);
u32 ae_linearity(struct isp_ae *ae, struct isp_apex_exposure prev, struct isp_apex_exposure cur, u32 prev_y,
		u32 y);
int ae_step_luminance(struct isp_ae *ae);
int ae_find_span(struct isp_ae *ae, struct ae_span *span);
int ae_find_span_short(struct isp_ae *ae, struct ae_span *span);
s32 ae_closest_av(struct isp_ae *ae, s32 av, u32 direction, u32 nth);
int ae_apex_to_exposure(struct isp_ae *ae, struct isp_apex_exposure apex, struct ae_exposure *exp);
int ae_move_aperture_priority(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next);
int ae_move_gain_priority(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next);
int ae_move_shutter_priority(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next);
void ae_ir_hist_total(struct isp_ae *ae);
int ae_lay_grid(struct isp_ae *ae, u32 set, u32 width, u32 height, s32 x_shift, s32 y_shift, struct ae_cells cells);
int ae_meter(struct isp_ae *ae);
int ae_hist_measure(struct isp_ae *ae, struct ae_hist_query *query);
u32 ae_sorted_mean(struct isp_ae *ae, u32 set, u32 from_bright, u32 permille);
int ae_dynamic_range(struct isp_ae *ae);
int ae_ex_target(struct isp_ae *ae);
int ae_scene_target(struct isp_ae *ae);
int ae_tone_target(struct isp_ae *ae);
int ae_balance_target(struct isp_ae *ae);
int ae_ex_tone_y(struct isp_ae *ae);
int ae_ex_counts(struct isp_ae *ae);
int ae_ex_gamma_blend(struct isp_ae *ae);
u32 ae_ir_isp_gain(struct isp_ae *ae, u32 gain);
int ae_limit(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp);
int ae_deband(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp);
int ae_apply(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp);
void ae_snap_aperture(struct isp_ae *ae, struct isp_apex_exposure *next, s32 av);
int ae_next_long(struct isp_ae *ae);
int ae_next_short(struct isp_ae *ae);
int ae_interpolate(struct isp_ae *ae, s32 bv);
int ae_interpolate_short(struct isp_ae *ae, s32 bv, u64 exposure);
int ae_move_auto(struct isp_ae *ae, u32 dark, u32 bright, struct isp_apex_exposure *next, struct ae_exposure *exp);
int ae_hdr_short_sv(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp);
int ae_hdr_short_tv(struct isp_ae *ae, struct isp_apex_exposure *apex);

/* The AE ids' handlers, called by the API dispatch. An absent AE object is 6. */
int ae_api_get_weighted_luma(struct isp_ae *ae, struct ae_api_hist_y *y);
int ae_api_read_exposure(struct isp_ae *ae, struct ae_api_info *info);
int ae_api_set_ev_bias(struct isp_ae *ae, const struct ae_api_ev_comp *ev);
int ae_api_get_ev_bias(struct isp_ae *ae, struct ae_api_ev_comp *ev);
int ae_api_set_mode(struct isp_ae *ae, const u32 *mode);
int ae_api_get_mode(struct isp_ae *ae, u32 *mode);
int ae_api_set_manual_long(struct isp_ae *ae, const struct ae_plain_exposure *exposure);
int ae_api_get_manual_long(struct isp_ae *ae, struct ae_plain_exposure *exposure);
int ae_api_set_manual_short(struct isp_ae *ae, const struct ae_plain_exposure *exposure);
int ae_api_get_manual_short(struct isp_ae *ae, struct ae_plain_exposure *exposure);
int ae_api_set_run_state(struct isp_ae *ae, const u32 *paused);
int ae_api_get_run_state(struct isp_ae *ae, u32 *paused);
int ae_api_set_target(struct isp_ae *ae, const struct ae_curve *target);
int ae_api_get_target(struct isp_ae *ae, struct ae_curve *target);
int ae_api_set_convergence(struct isp_ae *ae, const struct ae_api_converge *converge);
int ae_api_get_convergence(struct isp_ae *ae, struct ae_api_converge *converge);
int ae_api_set_limits(struct isp_ae *ae, struct ae_api_limits *limits);
int ae_api_get_limits(struct isp_ae *ae, struct ae_api_limits *limits);
int ae_api_set_exposure_table(struct isp_ae *ae, const struct ae_api_table *table);
int ae_api_get_exposure_table(struct isp_ae *ae, struct ae_api_table *table);
int ae_api_set_short_exposure_table(struct isp_ae *ae, const struct ae_api_table *table);
int ae_api_get_short_exposure_table(struct isp_ae *ae, struct ae_api_table *table);
int ae_api_set_weight_mode(struct isp_ae *ae, const u32 *metering);
int ae_api_get_weight_mode(struct isp_ae *ae, u32 *metering);
int ae_api_set_weights(struct isp_ae *ae, const struct ae_api_weights *weights);
int ae_api_get_weights(struct isp_ae *ae, struct ae_api_weights *weights);
int ae_api_get_flicker_mode(struct isp_ae *ae, u32 *flicker);
int ae_api_set_flicker_ranges(struct isp_ae *ae, const struct ae_flicker_ex *ex);
int ae_api_get_flicker_ranges(struct isp_ae *ae, struct ae_flicker_ex *ex);
int ae_api_get_flicker_state(struct isp_ae *ae, struct ae_api_flicker_info *info);
int ae_api_set_strategy(struct isp_ae *ae, const struct ae_strategy *strategy);
int ae_api_get_strategy(struct isp_ae *ae, struct ae_strategy *strategy);
int ae_api_set_strategy_extra(struct isp_ae *ae, const struct ae_api_strategy_ex *ex);
int ae_api_get_strategy_extra(struct isp_ae *ae, struct ae_api_strategy_ex *ex);
int ae_api_get_strategy_state(struct isp_ae *ae, u16 *info);
int ae_api_set_rgbir(struct isp_ae *ae, const struct ae_api_rgbir *rgbir);
int ae_api_get_rgbir(struct isp_ae *ae, struct ae_api_rgbir *rgbir);
int ae_api_set_hdr(struct isp_ae *ae, const struct ae_curve *ratio);
int ae_api_get_hdr(struct isp_ae *ae, struct ae_curve *ratio);
int ae_api_set_stabilizer(struct isp_ae *ae, const struct ae_api_stabilizer *stabilizer);
int ae_api_get_stabilizer(struct isp_ae *ae, struct ae_api_stabilizer *stabilizer);
int ae_api_set_day_night(struct isp_ae *ae, const u32 *words);
int ae_api_get_day_night(struct isp_ae *ae, u32 *words);
int ae_api_get_day_night_state(struct isp_ae *ae, u32 *night);
#endif
