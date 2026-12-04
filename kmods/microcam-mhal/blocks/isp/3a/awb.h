/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_ISP_3A_AWB_H
#define MICROCAM_ISP_3A_AWB_H

#include <linux/kernel.h>
#include "../isp.h"

enum {
	AWB_RED, AWB_GREEN_RED, AWB_GREEN_BLUE, AWB_BLUE,
	AWB_CHANNELS,
};

enum {
	AWB_LIGHTS = 10,
	AWB_FINE_LIGHTS = 2 * AWB_LIGHTS - 1,
	AWB_EXTRA_LIGHTS = 4,
	AWB_LV_POINTS = 18,
	AWB_GRID_COLS = 128,
	AWB_GRID_ROWS = 90,
	AWB_WINDOW_SIDE = 9,
	AWB_ONE = 1024,
	AWB_MAX_GAIN = 8191,
	AWB_COORD_SCALE = 100 * AWB_ONE,
};

enum awb_mode {
	AWB_AUTO, AWB_MANUAL_GAIN, AWB_MANUAL_CT,
	AWB_HOLD = 4, AWB_RESUME,
};

enum awb_algorithm {
	AWB_GRAY, AWB_NORMAL, AWB_BALANCE, AWB_MULTI,
};

struct awb_point { s32 x, y; };
struct awb_area { struct awb_point upper_left, lower_left, lower_right, upper_right; };
struct awb_pair { u32 red, blue; };
struct awb_totals { u32 red, green, blue; };
struct awb_meter {
	u32 blocks, window_sum, weight, lv_weight;
	struct awb_totals rgb;
};

struct awb_light { u16 ct, red, blue; };
struct awb_history { struct awb_pair gain; };
struct awb_extra {
	u16 red, blue;
	u8 size;
	u32 exclude;
};
struct awb_extra_config { u32 enabled; struct awb_extra light[AWB_EXTRA_LIGHTS]; };
struct awb_extra_state { u32 valid, exclude; };

struct awb_limits { u16 high, low; };
struct awb_rect { u16 x, y, width, height; };
struct awb_golden { u16 first, last; struct awb_rect light[AWB_LIGHTS]; };

struct awb_day_night { u32 enabled; s32 dark_bv; u32 score_threshold; };
struct awb_stabilizer { u32 enabled; u16 gray_delta, frames, gain_delta, reserved; };
struct awb_calibration {
	u32 reserved[2], mode;
	struct { u16 golden[2][2], unit[2][2]; } gains;
};

struct awb_white_point { struct awb_pair golden, unit; };

struct awb_scan {
	u32 samples;
	struct awb_totals gray;
	struct awb_meter meter[AWB_LIGHTS], fine[AWB_FINE_LIGHTS], extra_meter[AWB_EXTRA_LIGHTS];
};

struct awb_debug { u32 run, manual, red, blue, level; };

struct isp_awb {
	/* The caller's blocks and the IQ configuration. */
	struct iq_cfg *cfg;
	const struct isp_awb_in *in;
	struct isp_awb_out *out;

	/* The API settings. */
	u32 api_state, api_mode, mode;
	u32 algorithm, advanced;
	u8 speed, settle_threshold, release_threshold;
	u8 strength_red, strength_blue;
	struct awb_limits limits[2];
	u16 manual[AWB_CHANNELS];
	u32 manual_ct;
	u16 white_weight[AWB_LIGHTS];
	u32 window[AWB_WINDOW_SIDE][AWB_WINDOW_SIDE];
	struct awb_extra_config extra;
	struct awb_day_night detection;
	struct awb_stabilizer stabilizer;
	u8 debug_level;

	/* The tuning: the IQ items and the light areas made from them. */
	u16 first_light, last_light, min_blocks, lum_max, lum_min;
	u8 third_threshold;
	u16 low_lux, sample[2], sample_low[2];
	u16 light_weight[AWB_LIGHTS][AWB_LV_POINTS];
	u16 prefer_red[AWB_LIGHTS][AWB_LV_POINTS], prefer_blue[AWB_LIGHTS][AWB_LV_POINTS];
	u16 daylight[AWB_LIGHTS][AWB_LV_POINTS];
	struct awb_area golden[AWB_LIGHTS], fine_area[AWB_FINE_LIGHTS], active[AWB_LIGHTS];
	struct awb_area extra_area[AWB_EXTRA_LIGHTS];
	const struct awb_area *areas;
	struct awb_light light[AWB_LIGHTS];
	u16 col_step, row_step;

	/* The unit calibration. */
	u32 calibration_on;
	u16 calibration_mode;
	struct awb_white_point white_points[2];

	/* The mixed-light detection and its CCM. */
	u32 multi_on;
	u8 multi_sensitivity, multi_strength;
	u16 reference_ccm[2][9];
	u32 multi_detected, ccm_dirty;
	u8 peak[2];
	s8 target_ratio[2], ratio[2], previous_ratio[2];
	u16 dynamic_weight[AWB_LIGHTS], target_weight[AWB_LIGHTS];
	u32 white_score[AWB_LIGHTS];
	u8 reference_white, white_frames;

	/* The frame state. */
	u32 frame, first_frame, start_frame, lv;
	u16 ct;
	u8 jump_frames;
	u32 jump;
	struct awb_scan scan;
	u32 valid_blocks;
	u8 best[3], best_extra;
	struct awb_extra_state extra_state[AWB_EXTRA_LIGHTS];
	u32 initial[AWB_CHANNELS], smooth[AWB_CHANNELS], output[AWB_CHANNELS], applied[AWB_CHANNELS];
	struct awb_history history[8];
	struct awb_pair target_gain;
	u8 converged, settle_frames;
	u32 day, day_score;
	struct awb_pair reference_gray, gray_gain;
	u16 held_frames;
};
int awb_set_state(struct isp_awb *awb, u32 state);
int awb_get_state(struct isp_awb *awb, u32 *state);
int awb_set_mode(struct isp_awb *awb, u32 mode);
int awb_get_mode(struct isp_awb *awb, u32 *mode);
int awb_set_manual(struct isp_awb *awb, const u16 *gains);
int awb_get_manual(struct isp_awb *awb, u16 *gains);
int awb_set_speed(struct isp_awb *awb, u32 speed);
int awb_get_speed(struct isp_awb *awb, u8 *speed);
int awb_set_thresholds(struct isp_awb *awb, u8 settle, u8 release);
int awb_get_thresholds(struct isp_awb *awb, u8 *settle, u8 *release);
int awb_set_algorithm(struct isp_awb *awb, u32 algorithm);
int awb_get_algorithm(struct isp_awb *awb, u32 *algorithm);
int awb_set_advanced(struct isp_awb *awb, u32 advanced);
int awb_get_advanced(struct isp_awb *awb, u32 *advanced);
int awb_set_strength(struct isp_awb *awb, u8 red, u8 blue);
int awb_get_strength(struct isp_awb *awb, u8 *red, u8 *blue);
int awb_set_limits(struct isp_awb *awb, struct awb_limits red, struct awb_limits blue);
int awb_get_limits(struct isp_awb *awb, struct awb_limits *limits);
int awb_set_light_weight(struct isp_awb *awb, u16 lv, const u16 *weights);
int awb_get_light_weight(struct isp_awb *awb, u16 lv, u16 *weights);
int awb_set_prefer_red(struct isp_awb *awb, u16 lv, const u16 *weights);
int awb_get_prefer_red(struct isp_awb *awb, u16 lv, u16 *weights);
int awb_set_prefer_blue(struct isp_awb *awb, u16 lv, const u16 *weights);
int awb_get_prefer_blue(struct isp_awb *awb, u16 lv, u16 *weights);
int awb_set_white_weight(struct isp_awb *awb, const u16 *weights);
int awb_get_white_weight(struct isp_awb *awb, u16 *weights);
int awb_set_window(struct isp_awb *awb, const u32 *window);
int awb_get_window(struct isp_awb *awb, u32 *window);
int awb_set_extra(struct isp_awb *awb, const struct awb_extra_config *extra);
int awb_get_extra(struct isp_awb *awb, struct awb_extra_config *extra);
int awb_set_manual_ct(struct isp_awb *awb, const u32 *ct);
int awb_get_manual_ct(struct isp_awb *awb, u32 *ct);
int awb_set_day_night(struct isp_awb *awb, const struct awb_day_night *detection);
int awb_get_day_night(struct isp_awb *awb, struct awb_day_night *detection);
int awb_set_golden(struct isp_awb *awb, const struct awb_golden *golden);
int awb_get_golden(struct isp_awb *awb, struct awb_golden *golden);
int awb_get_areas(struct isp_awb *awb, struct awb_rect *areas);
int awb_set_stabilizer(struct isp_awb *awb, const struct awb_stabilizer *stabilizer);
int awb_get_stabilizer(struct isp_awb *awb, struct awb_stabilizer *stabilizer);
int awb_calibrate(struct isp_awb *awb, const struct awb_calibration *calibration);
int awb_ct_statistics(struct isp_awb *awb, u16 *cols, u16 *rows, u16 *x, u16 *y);

int awb_defaults(struct isp_awb *awb);
int awb_read_iq(struct isp_awb *awb);
int awb_init_calibration(struct isp_awb *awb);
int awb_update_fine_areas(struct isp_awb *awb);
struct awb_area awb_rectangle(s32 left, s32 top, s32 right, s32 bottom);
void awb_update_light_gains(struct isp_awb *awb, const struct awb_area *areas);
void awb_init_gain(struct isp_awb *awb);
void awb_check_gain(struct isp_awb *awb);
void awb_apply_gain(struct isp_awb *awb);
int awb_ct_to_gain(struct isp_awb *awb, u32 ct, u32 *red, u32 *blue);
void awb_manual_gain(struct isp_awb *awb);
void awb_manual_ct_gain(struct isp_awb *awb);
void awb_block_size(struct isp_awb *awb);
void awb_meter_frame(struct isp_awb *awb);
void awb_process(struct isp_awb *awb);
void awb_find_lights(struct isp_awb *awb);
void awb_find_user_lights(struct isp_awb *awb);
void awb_target_gain(struct isp_awb *awb);
void awb_apply_strength(struct isp_awb *awb);
void awb_check_reference_white(struct isp_awb *awb);
void awb_multi_check(struct isp_awb *awb);
void awb_log_frame(struct isp_awb *awb);
void awb_log_api(struct isp_awb *awb);

int awb_api_set_attributes(struct isp_awb *awb, void *payload);
int awb_api_get_attributes(struct isp_awb *awb, void *payload);
int awb_api_set_extra_lights(struct isp_awb *awb, void *payload);
int awb_api_get_extra_lights(struct isp_awb *awb, void *payload);
int awb_api_read_state(struct isp_awb *awb, void *payload);
int awb_api_set_golden_area(struct isp_awb *awb, void *payload);
int awb_api_get_golden_area(struct isp_awb *awb, void *payload);
int awb_api_get_light_areas(struct isp_awb *awb, void *payload);
int awb_api_set_manual_ct(struct isp_awb *awb, void *payload);
int awb_api_get_manual_ct(struct isp_awb *awb, void *payload);
int awb_api_set_day_night(struct isp_awb *awb, void *payload);
int awb_api_get_day_night(struct isp_awb *awb, void *payload);
int awb_api_set_stabilizer(struct isp_awb *awb, void *payload);
int awb_api_get_stabilizer(struct isp_awb *awb, void *payload);
int awb_api_get_day_night_state(struct isp_awb *awb, void *payload);
int awb_api_get_sensor_grid(struct isp_awb *awb, void *payload);
int awb_api_get_ct_grid(struct isp_awb *awb, void *payload);
int awb_api_set_multi_light(struct isp_awb *awb, void *payload);
int awb_api_get_multi_light(struct isp_awb *awb, void *payload);
int awb_apply_calibration(struct isp_awb *awb, void *payload);

static inline u32 awb_div(u32 numerator, u32 denominator)
{
	return denominator ? numerator / denominator : 0;
}

#endif
