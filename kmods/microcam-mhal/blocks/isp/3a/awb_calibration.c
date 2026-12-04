/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include "awb.h"

int awb_update_fine_areas(struct isp_awb *awb)
{
	unsigned int light;

	for (light = 0; light < AWB_LIGHTS; ++light) {
		const struct awb_area *area = &awb->areas[light];
		struct awb_area *fine = &awb->fine_area[2 * light];

		*fine = *area;
		if (light + 1 < AWB_LIGHTS) {
			const struct awb_area *next = area + 1;
			struct awb_area middle = {
				{ (area->upper_left.x + next->upper_left.x) / 2,
				  (area->upper_left.y + next->upper_left.y) / 2 },
				{ (area->lower_left.x + next->lower_left.x) / 2,
				  (area->lower_left.y + next->lower_left.y) / 2 },
				{ (area->lower_right.x + next->lower_right.x) / 2,
				  (area->lower_right.y + next->lower_right.y) / 2 },
				{ (area->upper_right.x + next->upper_right.x) / 2,
				  (area->upper_right.y + next->upper_right.y) / 2 },
			};

			fine[1] = middle;
		}
	}
	return 0;
}

static struct awb_rect area_rect(const struct awb_area *area)
{
	return (struct awb_rect){
		.x = area->upper_left.x,
		.y = area->upper_left.y,
		.width = area->upper_right.x - area->upper_left.x,
		.height = area->upper_left.y - area->lower_left.y,
	};
}

int awb_get_golden(struct isp_awb *awb, struct awb_golden *out)
{
	unsigned int i;

	out->first = awb->first_light;
	out->last = awb->last_light;
	for (i = 0; i < AWB_LIGHTS; ++i)
		out->light[i] = area_rect(&awb->golden[i]);
	return 0;
}

int awb_get_areas(struct isp_awb *awb, struct awb_rect *out)
{
	unsigned int i;

	for (i = 0; i < AWB_LIGHTS; ++i)
		out[i] = area_rect(&awb->active[i]);
	return 0;
}

struct awb_area awb_rectangle(s32 left, s32 top, s32 right, s32 bottom)
{
	return (struct awb_area){
		{ left, top }, { left, bottom }, { right, bottom }, { right, top },
	};
}

int awb_set_golden(struct isp_awb *awb, const struct awb_golden *in)
{
	unsigned int i;

	if (in->last >= AWB_LIGHTS || in->first > in->last)
		return -1;

	for (i = 0; i < AWB_LIGHTS; ++i) {
		const struct awb_rect *r = &in->light[i];

		if (!r->height || !r->width || r->height > r->y)
			return -1;
		if (i < 5 && r->y <= in->light[i + 1].y)
			return -1;
		if (i >= 5 && i + 1 < AWB_LIGHTS && r->x >= in->light[i + 1].x)
			return -1;
	}
	for (i = 0; i < AWB_LIGHTS; ++i) {
		const struct awb_rect *r = &in->light[i];

		awb->golden[i] = awb_rectangle(r->x, r->y, r->x + r->width, r->y - r->height);
	}
	awb_update_light_gains(awb, awb->golden);
	awb->areas = awb->golden;
	awb_init_calibration(awb);
	awb_update_fine_areas(awb);
	awb->first_light = in->first;
	awb->last_light = in->last;
	return 0;
}

/* A point moved as the unit's white point is from the golden one, its offset scaled by percent. */
static bool move_point(struct awb_point *p, struct awb_point golden, struct awb_point unit,
		       struct awb_point scale)
{
	p->x = unit.x + (p->x - golden.x) * scale.x / 100;
	if (p->x < 2)
		return false;
	p->y = unit.y + (p->y - golden.y) * scale.y / 100;
	return p->y >= 2;
}

static bool move_area(struct awb_area *area, struct awb_point golden, struct awb_point unit,
		      struct awb_point scale)
{
	return move_point(&area->upper_left, golden, unit, scale) &&
	       move_point(&area->lower_left, golden, unit, scale) &&
	       move_point(&area->lower_right, golden, unit, scale) &&
	       move_point(&area->upper_right, golden, unit, scale);
}

/* A gain pair as a point of the light-area plane. */
static struct awb_point gain_point(struct awb_pair gain)
{
	return (struct awb_point){
		gain.red ? (s32)AWB_COORD_SCALE / (s32)gain.red : 0,
		gain.blue ? (s32)AWB_COORD_SCALE / (s32)gain.blue : 0,
	};
}

static bool area_has_coordinates(const struct awb_area *a)
{
	return a->upper_left.x >= 2 && a->upper_left.y >= 2 &&
	       a->lower_left.x >= 2 && a->lower_left.y >= 2 &&
	       a->lower_right.x >= 2 && a->lower_right.y >= 2 &&
	       a->upper_right.x >= 2 && a->upper_right.y >= 2;
}

int awb_init_calibration(struct isp_awb *awb)
{
	struct awb_area active[AWB_LIGHTS];
	struct awb_point golden, unit, scale = { 100, 100 };
	unsigned int i;

	if (awb->calibration_on != 1 || (awb->calibration_mode != 1 && awb->calibration_mode != 2)) {
		memcpy(awb->active, awb->golden, sizeof(awb->active));
		return -1;
	}

	golden = gain_point(awb->white_points[0].golden);
	unit = gain_point(awb->white_points[0].unit);
	if (awb->calibration_mode == 2) {
		struct awb_point g2 = gain_point(awb->white_points[1].golden);
		struct awb_point u2 = gain_point(awb->white_points[1].unit);

		if (g2.x != golden.x && g2.y != golden.y) {
			scale.x = 100 * (u2.x - unit.x) / (g2.x - golden.x);
			scale.y = 100 * (u2.y - unit.y) / (g2.y - golden.y);
		}
	}

	for (i = 0; i < AWB_LIGHTS; ++i) {
		active[i] = awb->golden[i];
		if (area_has_coordinates(&active[i]) &&
		    !move_area(&active[i], golden, unit, scale))
			return -1;
	}
	memcpy(awb->active, active, sizeof(active));
	awb_update_light_gains(awb, active);
	awb->areas = awb->active;
	awb_update_fine_areas(awb);
	return 0;
}

static int awb_verify_calibration(struct isp_awb *awb, const struct awb_calibration *cal)
{
	if (cal->mode != 2)
		return 0;
	if (cal->gains.golden[0][0] < cal->gains.golden[1][0] || cal->gains.golden[0][1] > cal->gains.golden[1][1] ||
	    cal->gains.unit[0][0] < cal->gains.unit[1][0] || cal->gains.unit[0][1] > cal->gains.unit[1][1])
		return -1;
	return 0;
}

int awb_calibrate(struct isp_awb *awb, const struct awb_calibration *cal)
{
	unsigned int i;

	if (awb_verify_calibration(awb, cal))
		return -1;
	awb->calibration_on = 1;
	awb->calibration_mode = cal->mode;
	for (i = 0; i < 2; ++i) {
		awb->white_points[i].golden = (struct awb_pair){ AWB_ONE, AWB_ONE };
		awb->white_points[i].unit = awb->white_points[i].golden;
		if (i == 0 || cal->mode == 2) {
			awb->white_points[i].golden = (struct awb_pair){ cal->gains.golden[i][0], cal->gains.golden[i][1] };
			awb->white_points[i].unit = (struct awb_pair){ cal->gains.unit[i][0], cal->gains.unit[i][1] };
		}
	}
	return awb_init_calibration(awb);
}
