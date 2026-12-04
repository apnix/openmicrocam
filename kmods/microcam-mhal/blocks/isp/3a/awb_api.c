/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include "awb.h"

enum { AWB_API_NO_HANDLE = 6, AWB_API_BAD_VALUE = 7, AWB_API_BAD_INDEX = 10,
       AWB_API_NO_PAYLOAD = 12, AWB_API_BAD_VERSION = 13 };

struct awb_attr {
	u32 state, mode;
	u16 manual[AWB_CHANNELS];
	u8 speed, settle, release, reserved;
	u32 algorithm, advanced;
	u8 strength_red, strength_blue;
	struct awb_limits limits[2];
	u16 weight[AWB_LV_POINTS][AWB_LIGHTS];
	u16 red[AWB_LV_POINTS][AWB_LIGHTS], blue[AWB_LV_POINTS][AWB_LIGHTS];
	u16 white[AWB_LIGHTS], reserved2;
	u32 window[AWB_WINDOW_SIDE * AWB_WINDOW_SIDE];
};

struct awb_extra_attr {
	u32 enabled;
	struct {
		u16 red, blue;
		u8 size, reserved[3];
		u32 exclude;
	} light[AWB_EXTRA_LIGHTS];
};

struct awb_multi_attr {
	u32 enabled;
	u8 sensitivity, strength;
	u16 ccm[2][9];
};

struct awb_info {
	u32 converged;
	u16 gain[AWB_CHANNELS], ct;
	u8 white, reserved;
	u32 multi;
	u8 peak[2], reserved2[2];
};

struct awb_ct_stats {
	u16 cols, rows;
	u16 x[64 * AWB_GRID_ROWS], y[64 * AWB_GRID_ROWS];
};

int awb_api_set_attributes(struct isp_awb *awb, void *payload)
{
	struct awb_attr *in = payload;
	unsigned int lv, i;
	int status;

	BUILD_BUG_ON(sizeof(*in) != 1464);
	if (!awb)
		return AWB_API_NO_HANDLE;

	/* The state first: the mode setter reads it. */
	awb_set_state(awb, in->state);
	awb_set_mode(awb, in->mode);
	status = awb_set_manual(awb, in->manual);
	awb_set_speed(awb, in->speed);
	awb_set_thresholds(awb, in->settle, in->release);
	awb_set_algorithm(awb, in->algorithm);
	awb_set_advanced(awb, (u16)in->advanced);
	awb_set_strength(awb, in->strength_red, in->strength_blue);
	awb_set_limits(awb, in->limits[0], in->limits[1]);
	for (lv = 0; lv < AWB_LV_POINTS; ++lv) {
		awb_set_light_weight(awb, lv, in->weight[lv]);
		awb_set_prefer_red(awb, lv, in->red[lv]);
		awb_set_prefer_blue(awb, lv, in->blue[lv]);
	}
	for (i = 0; i < AWB_LIGHTS; ++i)
		in->white[i] = clamp_t(u16, in->white[i], 1, 400);
	awb_set_white_weight(awb, in->white);
	awb_set_window(awb, in->window);
	awb->jump = 1;
	return status ? AWB_API_BAD_VALUE : 0;
}

int awb_api_get_attributes(struct isp_awb *awb, void *payload)
{
	struct awb_attr *out = payload;
	unsigned int lv;

	if (!awb)
		return AWB_API_NO_HANDLE;
	awb_get_state(awb, &out->state);
	awb_get_mode(awb, &out->mode);
	awb_get_manual(awb, out->manual);
	awb_get_speed(awb, &out->speed);
	awb_get_thresholds(awb, &out->settle, &out->release);
	awb_get_algorithm(awb, &out->algorithm);
	awb_get_advanced(awb, &out->advanced);
	awb_get_strength(awb, &out->strength_red, &out->strength_blue);
	awb_get_limits(awb, out->limits);
	for (lv = 0; lv < AWB_LV_POINTS; ++lv) {
		awb_get_light_weight(awb, lv, out->weight[lv]);
		awb_get_prefer_red(awb, lv, out->red[lv]);
		awb_get_prefer_blue(awb, lv, out->blue[lv]);
	}
	awb_get_white_weight(awb, out->white);
	awb_get_window(awb, out->window);
	return 0;
}

int awb_api_set_extra_lights(struct isp_awb *awb, void *payload)
{
	const struct awb_extra_attr *in = payload;
	struct awb_extra_config extra = {};
	unsigned int i;

	if (!awb)
		return AWB_API_NO_HANDLE;
	extra.enabled = in->enabled;
	for (i = 0; i < AWB_EXTRA_LIGHTS; ++i) {
		extra.light[i].red = in->light[i].red;
		extra.light[i].blue = in->light[i].blue;
		extra.light[i].size = in->light[i].size;
		extra.light[i].exclude = in->light[i].exclude;
	}
	return awb_set_extra(awb, &extra);
}

int awb_api_get_extra_lights(struct isp_awb *awb, void *payload)
{
	struct awb_extra_attr *out = payload;
	struct awb_extra_config extra = {};
	unsigned int i;
	int status;

	if (!awb)
		return AWB_API_NO_HANDLE;
	status = awb_get_extra(awb, &extra);
	out->enabled = extra.enabled;
	for (i = 0; i < AWB_EXTRA_LIGHTS; ++i) {
		out->light[i].red = extra.light[i].red;
		out->light[i].blue = extra.light[i].blue;
		out->light[i].size = extra.light[i].size;
		out->light[i].exclude = extra.light[i].exclude;
	}
	return status;
}

int awb_api_read_state(struct isp_awb *awb, void *payload)
{
	struct awb_info *out = payload;
	unsigned int i;

	if (!awb)
		return AWB_API_NO_HANDLE;
	out->converged = awb->converged;
	for (i = 0; i < AWB_CHANNELS; ++i)
		out->gain[i] = awb->applied[i];
	out->ct = awb->ct;
	out->white = awb->reference_white;
	out->multi = awb->multi_detected;
	memcpy(out->peak, awb->peak, sizeof(out->peak));
	return 0;
}

#define AWB_FORWARD(handler, step) \
int handler(struct isp_awb *awb, void *payload) \
{ \
	return awb ? awb_##step(awb, payload) : AWB_API_NO_HANDLE; \
}

AWB_FORWARD(awb_api_set_golden_area, set_golden)
AWB_FORWARD(awb_api_get_golden_area, get_golden)
AWB_FORWARD(awb_api_get_light_areas, get_areas)
AWB_FORWARD(awb_api_set_manual_ct, set_manual_ct)
AWB_FORWARD(awb_api_get_manual_ct, get_manual_ct)
AWB_FORWARD(awb_api_set_day_night, set_day_night)
AWB_FORWARD(awb_api_get_day_night, get_day_night)
AWB_FORWARD(awb_api_set_stabilizer, set_stabilizer)
AWB_FORWARD(awb_api_get_stabilizer, get_stabilizer)
#undef AWB_FORWARD

int awb_api_get_sensor_grid(struct isp_awb *awb, void *payload)
{
	if (!awb)
		return AWB_API_NO_HANDLE;
	memcpy(payload, awb->in->avg, AWB_GRID_COLS * AWB_GRID_ROWS * sizeof(*awb->in->avg));
	return 0;
}

int awb_api_get_ct_grid(struct isp_awb *awb, void *payload)
{
	struct awb_ct_stats *out = payload;

	if (!awb || !out)
		return AWB_API_NO_HANDLE;
	return awb_ct_statistics(awb, &out->cols, &out->rows, out->x, out->y);
}

int awb_api_set_multi_light(struct isp_awb *awb, void *payload)
{
	const struct awb_multi_attr *in = payload;
	unsigned int side, i;

	if (!awb)
		return AWB_API_NO_HANDLE;
	awb->multi_on = !!in->enabled;
	awb->multi_sensitivity = clamp_t(u8, in->sensitivity, 1, 10);
	awb->multi_strength = min_t(u8, in->strength, 100);
	for (side = 0; side < ARRAY_SIZE(in->ccm); ++side)
		for (i = 0; i < ARRAY_SIZE(in->ccm[side]); ++i)
			awb->reference_ccm[side][i] = min_t(u16, in->ccm[side][i], AWB_MAX_GAIN);
	awb->ccm_dirty = 1;
	return 0;
}

int awb_api_get_multi_light(struct isp_awb *awb, void *payload)
{
	struct awb_multi_attr *out = payload;

	if (!awb)
		return AWB_API_NO_HANDLE;
	if (!out)
		return AWB_API_NO_PAYLOAD;
	out->enabled = awb->multi_on;
	out->sensitivity = awb->multi_sensitivity;
	out->strength = awb->multi_strength;
	memcpy(out->ccm, awb->reference_ccm, sizeof(out->ccm));
	return 0;
}

int awb_api_get_day_night_state(struct isp_awb *awb, void *payload)
{
	u32 *out = payload;

	if (!awb)
		return AWB_API_NO_HANDLE;
	out[1] = awb->day;
	out[2] = awb->day_score;
	return 0;
}

int awb_apply_calibration(struct isp_awb *awb, void *payload)
{
	struct awb_calibration cal;
	u8 *data = payload;
	unsigned int offset;
	int status;

	if (!awb)
		return AWB_API_NO_HANDLE;
	if (!data)
		return AWB_API_NO_PAYLOAD;
	switch (data[0]) {
	case 3:
		offset = 0x38;
		break;
	case 4:
		offset = 0x30;
		break;
	default:
		return AWB_API_BAD_VERSION;
	}

	memcpy(cal.reserved, data + 0x20, sizeof(cal.reserved));
	cal.mode = data[0x1c];
	memcpy(&cal.gains, data + offset, sizeof(cal.gains));
	status = awb_calibrate(awb, &cal);
	memcpy(data + 0x20, cal.reserved, sizeof(cal.reserved));
	data[0x1c] = cal.mode;
	memcpy(data + offset, &cal.gains, sizeof(cal.gains));
	return status;
}
