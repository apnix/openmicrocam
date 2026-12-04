/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include "awb.h"

int awb_set_state(struct isp_awb *awb, u32 state)
{
	awb->api_state = state;
	if (state == 1)
		awb->mode = AWB_HOLD;
	return 0;
}

int awb_get_state(struct isp_awb *awb, u32 *state)
{
	*state = awb->api_state;
	return 0;
}

int awb_set_mode(struct isp_awb *awb, u32 mode)
{
	awb->api_mode = mode;
	if (awb->api_state != 1)
		awb->mode = mode == AWB_MANUAL_GAIN || mode == AWB_MANUAL_CT ? mode : AWB_AUTO;
	return 0;
}

int awb_get_mode(struct isp_awb *awb, u32 *mode)
{
	*mode = awb->api_mode;
	return 0;
}

int awb_set_manual(struct isp_awb *awb, const u16 *gains)
{
	memcpy(awb->manual, gains, sizeof(awb->manual));
	return 0;
}

int awb_get_manual(struct isp_awb *awb, u16 *gains)
{
	memcpy(gains, awb->manual, sizeof(awb->manual));
	return 0;
}

int awb_set_speed(struct isp_awb *awb, u32 speed)
{
	awb->speed = clamp(speed, 1U, 100U);
	return 0;
}

int awb_get_speed(struct isp_awb *awb, u8 *speed)
{
	*speed = awb->speed;
	return 0;
}

int awb_set_thresholds(struct isp_awb *awb, u8 enter, u8 leave)
{
	awb->settle_threshold = enter;
	awb->release_threshold = leave;
	return 0;
}

int awb_get_thresholds(struct isp_awb *awb, u8 *enter, u8 *leave)
{
	*enter = awb->settle_threshold;
	*leave = awb->release_threshold;
	return 0;
}

int awb_set_algorithm(struct isp_awb *awb, u32 algorithm)
{
	if (algorithm > AWB_MULTI)
		return -1;
	awb->algorithm = algorithm;
	return 0;
}

int awb_get_algorithm(struct isp_awb *awb, u32 *algorithm)
{
	*algorithm = awb->algorithm;
	return 0;
}

int awb_set_advanced(struct isp_awb *awb, u32 advanced)
{
	if (advanced > 1)
		return -1;
	awb->advanced = advanced;
	return 0;
}

int awb_get_advanced(struct isp_awb *awb, u32 *advanced)
{
	*advanced = awb->advanced;
	return 0;
}

int awb_set_strength(struct isp_awb *awb, u8 red, u8 blue)
{
	awb->strength_red = red;
	awb->strength_blue = blue;
	return 0;
}

int awb_get_strength(struct isp_awb *awb, u8 *red, u8 *blue)
{
	*red = awb->strength_red;
	*blue = awb->strength_blue;
	return 0;
}

static void clamp_limits(struct awb_limits *limit)
{
	limit->high = clamp_t(u16, limit->high, 256, AWB_MAX_GAIN);
	limit->low = clamp_t(u16, limit->low, 256, AWB_MAX_GAIN);
}

int awb_set_limits(struct isp_awb *awb, struct awb_limits red, struct awb_limits blue)
{
	clamp_limits(&red);
	clamp_limits(&blue);
	if (red.high < red.low || blue.high < blue.low)
		return -1;
	awb->limits[0] = red;
	awb->limits[1] = blue;
	return 0;
}

int awb_get_limits(struct isp_awb *awb, struct awb_limits *limits)
{
	memcpy(limits, awb->limits, sizeof(awb->limits));
	return 0;
}

#define AWB_LV_ACCESSORS(field) \
int awb_set_##field(struct isp_awb *awb, u16 lv, const u16 *weights) \
{ \
	unsigned int i; \
	if (!weights || lv >= AWB_LV_POINTS) \
		return -1; \
	for (i = 0; i < AWB_LIGHTS; ++i) \
		awb->field[i][lv] = weights[i]; \
	return 0; \
} \
int awb_get_##field(struct isp_awb *awb, u16 lv, u16 *weights) \
{ \
	unsigned int i; \
	if (!weights || lv >= AWB_LV_POINTS) \
		return -1; \
	for (i = 0; i < AWB_LIGHTS; ++i) \
		weights[i] = awb->field[i][lv]; \
	return 0; \
}

AWB_LV_ACCESSORS(light_weight)
AWB_LV_ACCESSORS(prefer_red)
AWB_LV_ACCESSORS(prefer_blue)
#undef AWB_LV_ACCESSORS

int awb_set_white_weight(struct isp_awb *awb, const u16 *weights)
{
	if (!weights)
		return -1;
	memcpy(awb->white_weight, weights, sizeof(awb->white_weight));
	return 0;
}

int awb_get_white_weight(struct isp_awb *awb, u16 *weights)
{
	if (!weights)
		return -1;
	memcpy(weights, awb->white_weight, sizeof(awb->white_weight));
	return 0;
}

int awb_set_window(struct isp_awb *awb, const u32 *window)
{
	if (!window)
		return -1;
	memcpy(awb->window, window, sizeof(awb->window));
	return 0;
}

int awb_get_window(struct isp_awb *awb, u32 *window)
{
	if (!window)
		return -1;
	memcpy(window, awb->window, sizeof(awb->window));
	return 0;
}

int awb_set_extra(struct isp_awb *awb, const struct awb_extra_config *extra)
{
	unsigned int i;

	awb->extra = *extra;
	for (i = 0; i < AWB_EXTRA_LIGHTS; ++i) {
		const struct awb_extra *light = &extra->light[i];
		bool valid = light->red >= 256 && light->red <= AWB_MAX_GAIN &&
			     light->blue >= 256 && light->blue <= AWB_MAX_GAIN &&
			     light->size >= 1 && light->size <= 32;

		awb->extra_state[i] = (struct awb_extra_state){ valid, light->exclude };
		if (valid) {
			s32 x = AWB_COORD_SCALE / light->red;
			s32 y = AWB_COORD_SCALE / light->blue;
			s32 half = light->size / 2;
			s32 odd = light->size % 2;

			awb->extra_area[i] = awb_rectangle(max(0, x - half - odd), y + half + odd,
							   x + half, max(0, y - half));
		} else {
			awb->extra_area[i] = awb_rectangle(1, 1, 1, 1);
		}
	}
	return 0;
}

int awb_get_extra(struct isp_awb *awb, struct awb_extra_config *extra)
{
	*extra = awb->extra;
	return 0;
}

int awb_set_manual_ct(struct isp_awb *awb, const u32 *ct)
{
	awb->manual_ct = *ct;
	if (awb->api_state != 1 && awb->api_mode == AWB_MANUAL_CT)
		awb->mode = AWB_MANUAL_CT;
	return 0;
}

int awb_get_manual_ct(struct isp_awb *awb, u32 *ct)
{
	*ct = awb->manual_ct;
	return 0;
}

int awb_set_day_night(struct isp_awb *awb, const struct awb_day_night *detection)
{
	awb->detection = *detection;
	awb->detection.score_threshold = min(awb->detection.score_threshold, 2000U);
	return 0;
}

int awb_get_day_night(struct isp_awb *awb, struct awb_day_night *detection)
{
	*detection = awb->detection;
	return 0;
}

int awb_set_stabilizer(struct isp_awb *awb, const struct awb_stabilizer *stabilizer)
{
	awb->stabilizer = *stabilizer;
	return 0;
}

int awb_get_stabilizer(struct isp_awb *awb, struct awb_stabilizer *stabilizer)
{
	*stabilizer = awb->stabilizer;
	return 0;
}
