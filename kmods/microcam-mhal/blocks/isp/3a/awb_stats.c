/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include "awb.h"

static bool inside_edge(struct awb_point a, struct awb_point b, s32 x, s32 y, bool right)
{
	s32 edge = a.x;

	if (a.x != b.x) {
		s32 slope;

		if (a.y == b.y)
			return true;
		slope = (b.x - a.x) * 1024 / (b.y - a.y);
		edge += (y - a.y) * slope / 1024;
	}
	return right ? x <= edge : x >= edge;
}

/* The first of areas[first..last] that holds the point, or none. */
static u32 light_area(const struct awb_area *areas, u32 none, s32 x, s32 y, u16 first, u16 last)
{
	unsigned int i;

	for (i = first; i <= last && i < none; ++i) {
		const struct awb_area *a = &areas[i];

		if (y >= a->lower_left.y && y <= a->upper_left.y &&
		    inside_edge(a->upper_left, a->lower_left, x, y, false) &&
		    inside_edge(a->lower_right, a->upper_right, x, y, true))
			return i;
	}
	return none;
}

static void count_block(struct awb_meter *meter, struct isp_awb_block rgb, u32 weight)
{
	meter->blocks++;
	meter->window_sum += weight;
	meter->rgb.red += weight * rgb.r;
	meter->rgb.green += weight * rgb.g;
	meter->rgb.blue += weight * rgb.b;
}

/* The mixed-light pass: the block in each fine area that holds its point, unweighted. */
static void count_fine(struct isp_awb *awb, s32 x, s32 y, struct isp_awb_block rgb)
{
	unsigned int i;

	for (i = 2 * awb->first_light; i <= 2 * awb->last_light && i < AWB_FINE_LIGHTS; ++i) {
		const struct awb_area *a = &awb->fine_area[i];
		struct awb_meter *meter = &awb->scan.fine[i];

		if (x < a->upper_left.x || x > a->lower_right.x ||
		    y < a->lower_left.y || y > a->upper_left.y)
			continue;
		meter->blocks++;
		meter->rgb.red += rgb.r;
		meter->rgb.green += rgb.g;
		meter->rgb.blue += rgb.b;
	}
}

static bool in_luma_range(const struct isp_awb *awb, struct isp_awb_block rgb)
{
	return rgb.r > awb->lum_min && rgb.r < awb->lum_max &&
	       rgb.g > awb->lum_min && rgb.g < awb->lum_max &&
	       rgb.b > awb->lum_min && rgb.b < awb->lum_max;
}

static struct awb_point block_point(struct isp_awb_block rgb)
{
	u32 inverse = 25600 / max_t(u32, rgb.g, 1);

	return (struct awb_point){ (inverse * rgb.r) >> 8, (inverse * rgb.b) >> 8 };
}

static void meter_grid(struct isp_awb *awb, bool short_frame)
{
	const struct isp_awb_block *long_grid = awb->in->avg;
	const struct isp_awb_block *grid = short_frame ? awb->in->avg_short : long_grid;
	unsigned int row, col;

	for (row = 0; row < AWB_GRID_ROWS; row += awb->row_step) {
		for (col = 0; col < AWB_GRID_COLS; col += awb->col_step) {
			unsigned int index = row * AWB_GRID_COLS + col;
			struct isp_awb_block rgb = grid[index];
			struct isp_awb_block gray = long_grid[index];
			struct awb_point p;
			u32 weight, light;

			/* The HDR pass measures colour from the short grid and grey from the long grid. */
			awb->scan.gray.red += gray.r;
			awb->scan.gray.green += gray.g;
			awb->scan.gray.blue += gray.b;
			if (!short_frame)
				awb->scan.samples++;
			if (!in_luma_range(awb, rgb))
				continue;

			p = block_point(rgb);
			weight = awb->window[row / (AWB_GRID_ROWS / AWB_WINDOW_SIDE)]
					    [col * AWB_WINDOW_SIDE / AWB_GRID_COLS];

			/* A block in a user area counts there only, or nowhere when the area excludes it. */
			if (awb->advanced == 1 && awb->extra.enabled) {
				u32 extra = light_area(awb->extra_area, AWB_EXTRA_LIGHTS, p.x, p.y, 0,
						       AWB_EXTRA_LIGHTS - 1);

				if (extra < AWB_EXTRA_LIGHTS) {
					if (!awb->extra.light[extra].exclude)
						count_block(&awb->scan.extra_meter[extra], rgb, weight);
					continue;
				}
			}

			light = light_area(awb->areas, AWB_LIGHTS, p.x, p.y, awb->first_light, awb->last_light);
			if (light < AWB_LIGHTS)
				count_block(&awb->scan.meter[light], rgb, weight);
			if (awb->algorithm == AWB_MULTI && awb->multi_on == 1)
				count_fine(awb, p.x, p.y, long_grid[index]);
			awb->valid_blocks++;
		}
	}
}

void awb_meter_frame(struct isp_awb *awb)
{
	memset(&awb->scan, 0, sizeof(awb->scan));
	awb->valid_blocks = 0;

	meter_grid(awb, false);
	if (awb->in->hdr == 1)
		meter_grid(awb, true);

	awb->day = 0;
	if (awb->detection.enabled == 1) {
		u32 green = max(awb->scan.gray.green, 1U);
		u32 red = 100 * awb->scan.gray.red / green - 100;
		u32 blue = 100 * awb->scan.gray.blue / green - 100;

		awb->day_score = red * red + blue * blue;
		awb->day = awb->day_score > awb->detection.score_threshold;
	}
}

int awb_ct_statistics(struct isp_awb *awb, u16 *cols, u16 *rows, u16 *x, u16 *y)
{
	unsigned int row, col;

	if (!x || !y)
		return -1;
	*cols = min(AWB_GRID_COLS / awb->col_step, 64);
	*rows = AWB_GRID_ROWS / awb->row_step;
	for (row = 0; row < *rows; ++row) {
		for (col = 0; col < *cols; ++col) {
			struct isp_awb_block rgb = awb->in->avg[row * AWB_GRID_COLS + col * awb->col_step];
			struct awb_point point = {};

			if (in_luma_range(awb, rgb))
				point = block_point(rgb);
			*x++ = point.x;
			*y++ = point.y;
		}
	}
	return 0;
}
