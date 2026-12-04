// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Measuring the scene: the metering grids laid over the statistics blocks, the luminance of their cells, the
 * histogram queries, and the mean of a share of the sorted cells.
 */
#include <linux/kernel.h>
#include <linux/sort.h>
#include <linux/string.h>

#include "ae.h"


/* The mean of an empty measurement, luminance x10. */
#define AE_Y_NONE 470

static bool tracing_bins(const struct isp_ae *ae)
{
	return ae->frame && (ae->debug & 0x4);
}

/* How many blocks a window of size/1024 of the grid spans: at least one per cell, at most the whole grid. */
static u32 window_span(u32 blocks, u32 size, u32 cells)
{
	u32 span = (clamp(size, 4u, 1024u) * blocks + 512) >> 10;

	return span > blocks ? blocks : max(span, cells);
}

/* Cell edges evenly between from and to; both axes round by half the row count. */
static void cut(u8 *edge, u8 cells, u8 from, u8 to, s32 divisor, s32 half)
{
	s32 at;
	int i;

	for (i = 0; i < cells; i++) {
		at = from + (i * (to - from) + half) / divisor;
		edge[i] = at > to ? to : max_t(s32, at, from);
	}
	edge[cells] = to;
}

/*
 * A metering grid of cells.cols x cells.rows over the statistics blocks: a window width/1024 x height/1024 of the
 * block grid, centred, moved by x_shift blocks and by y_shift/90 of the block rows.
 */
int ae_lay_grid(struct isp_ae *ae, u32 set, u32 width, u32 height, s32 x_shift, s32 y_shift, struct ae_cells cells)
{
	struct ae_grid *grid = &ae->grid[set];
	u32 blocks_x = ae->in->blocks_x, blocks_y = ae->in->blocks_y;
	u32 w = window_span(blocks_x, width, cells.cols);
	u32 h = window_span(blocks_y, height, cells.rows);
	u32 x0 = min(x_shift + ((blocks_x - w) >> 1), blocks_x);
	s32 top = (s16)((blocks_y - h) >> 1) + y_shift * (s16)blocks_y / 90;
	u32 y0 = min_t(u32, top, blocks_y);

	grid->x0 = x0;
	grid->y0 = y0;
	grid->x1 = min(w + (u16)x0, blocks_x);
	grid->y1 = min(h + (u16)y0, blocks_y);
	grid->cols = clamp_t(u16, cells.cols, 1, 32);
	grid->rows = clamp_t(u16, cells.rows, 1, 32);
	cut(grid->x, grid->cols, grid->x0, grid->x1, cells.cols, cells.rows / 2);
	cut(grid->y, grid->rows, grid->y0, grid->y1, cells.rows, cells.rows / 2);
	return 0;
}

static void copy_histograms(struct isp_ae *ae)
{
	const struct isp_ae_in *in = ae->in;
	int i;

	for (i = 0; i < ARRAY_SIZE(ae->hist); i++)
		ae->hist[i] = in->histogram[i];
	if (!in->rgbir) {
		memset(ae->ir_hist, 0, sizeof(ae->ir_hist));
		return;
	}
	for (i = 0; i < ARRAY_SIZE(ae->ir_hist); i++) {
		ae->ir_hist[i] = in->rgbir[i];
		if (ae->debug & 0x400)
			printk("ae: ir bin %d: %u\n", i, in->rgbir[i]);
	}
}

/* Count the statistics blocks of each cell and add up their luminance. */
static void sum_blocks(struct isp_ae *ae, u32 set)
{
	struct ae_grid *grid = &ae->grid[set];
	const struct isp_ae_in *in = ae->in;
	const struct isp_ae_block *block = set ? in->avg_short : in->avg;
	u32 cx, cy, bx, by, cell, at;

	for (cy = 0; cy < grid->rows; cy++)
		for (cx = 0; cx < grid->cols; cx++) {
			cell = cy * grid->cols + cx;
			for (by = grid->y[cy]; by < grid->y[cy + 1]; by++)
				for (bx = grid->x[cx]; bx < grid->x[cx + 1]; bx++) {
					at = (u16)(in->blocks_x * by + bx);
					grid->count[cell]++;
					grid->sum[cell] += block[at].y;
				}
		}
}

/*
 * Each cell's mean luminance x10, the weighted mean of the cells (the long frame by the metering weights, the
 * short frame plainly), the plain mean, and the cells sorted for the share means. An empty cell keeps its value.
 */
static void average_cells(struct isp_ae *ae, u32 set)
{
	struct ae_grid *grid = &ae->grid[set];
	const u8 *weight = ae->weights[ae->metering];
	u32 cells = grid->cols * grid->rows;
	u32 weights = 0, cx, cy, cell, count, y, w;

	grid->weighted_y = grid->mean_y = 0;
	for (cy = 0; cy < grid->rows; cy++)
		for (cx = 0; cx < grid->cols; cx++) {
			cell = cy * grid->cols + cx;
			w = set ? 1 : weight[cy * 32 + cx];
			weights += w;
			count = (u16)grid->count[cell];
			if (!count)
				continue;
			y = (u16)((10 * grid->sum[cell] + count / 2) / count);
			grid->avg[cell] = grid->sorted[cell] = y;
			grid->weighted_y += w * y;
			grid->mean_y += y;
		}
	if (weights)
		grid->weighted_y = (grid->weighted_y + weights / 2) / weights;
	if (cells)
		grid->mean_y = (grid->mean_y + cells / 2) / cells;
	sort(grid->sorted, cells, sizeof(*grid->sorted), ae_grid_cell_compare, NULL);
}

/* The RGB-IR levels: the brightest IR percent, and the brightest luminance percent without the ISP gain. */
static void measure_ir(struct isp_ae *ae)
{
	struct ae_hist_query query = { 0 };

	ae_hist_ask(&query, ae->ir_hist, 256, ae->ir_hist_total, (struct ae_hist_request){ 0 }, 10);
	ae_hist_measure(ae, &query);
	ae->ir_top = query.y;

	/* The luminance histogram, over the IR histogram's pixel count. */
	ae_hist_ask(&query, ae->hist, 128, ae->ir_hist_total, (struct ae_hist_request){ 0 }, 10);
	ae_hist_measure(ae, &query);
	ae->visible_top = (query.y << 10) / ae->exp.isp_gain;
}

int ae_meter(struct isp_ae *ae)
{
	u32 sets = ae->in->avg_short ? 2 : 1;
	struct ae_grid *grid;
	u32 set;

	for (set = 0; set < sets; set++) {
		grid = &ae->grid[set];
		memset(grid->count, 0, grid->cols * grid->rows * sizeof(*grid->count));
		memset(grid->sum, 0, grid->cols * grid->rows * sizeof(*grid->sum));
	}
	copy_histograms(ae);
	ae_hist_top(ae);
	if (ae->rgbir)
		ae_ir_hist_total(ae);
	for (set = 0; set < sets; set++)
		sum_blocks(ae, set);
	for (set = 0; set < sets; set++)
		average_cells(ae, set);

	ae->set = 0;
	ae->cur_y[0] = ae->grid[0].weighted_y;
	ae->avg_y = ae->grid[0].mean_y;
	ae->cur_y[3] = ae->grid[1].weighted_y;
	ae->avg_y_short = ae->grid[1].mean_y;

	if (ae->rgbir) {
		measure_ir(ae);
	} else {
		ae->ir_top = ae->visible_top = 0;
	}
	return 0;
}

/* The mean of the counted pixels from their x10 sum, and four times it unrounded. */
static void finish(struct ae_hist_query *q, u32 pixels, u32 sum, u32 width)
{
	q->y = AE_Y_NONE;
	if (!pixels) {
		q->y4 = 4 * AE_Y_NONE;
		return;
	}
	q->y4 = (pixels / 2 + 4 * (width * sum)) / pixels;
	q->y = (q->y4 + 2) >> 2;
}

static void trace_bins(const struct isp_ae *ae, const struct ae_hist_query *q, u32 wanted, u32 bin)
{
	u32 last = q->bins - 1;
	u16 v[6];
	int k;

	for (k = 0; k < 6; k++)
		v[k] = q->hist[min(bin + k, last)];
	printk("ae: hist %u of %u pixels (%u per mille), bins %u..: %u %u %u %u %u %u\n", wanted, q->total, q->permille, bin, v[0], v[1], v[2], v[3], v[4], v[5]);
}

/*
 * Mode 0: the mean of the share of pixels counted from the bright or the dark end, without the first excluded
 * share. A bin is valued at its top from the bright end and at its bottom from the dark end.
 */
static void hist_share(const struct isp_ae *ae, struct ae_hist_query *q, u32 width)
{
	bool from_bright = !q->request.direction;
	u32 wanted = (q->permille * q->total + 500) / 1000;
	u32 skip = 0, counted = 0, sum = 0, skipped = 0, skipped_sum = 0;
	u32 n, bin, value, count;

	if (q->request.exclude == 1) {
		skip = (q->exclude_permille * q->total + 500) / 1000;
		if (wanted < skip)
			skip = 0;
	}
	for (n = 0; n < q->bins; n++) {
		bin = from_bright ? q->bins - 1 - n : n;
		value = 10 * (from_bright ? bin + 1 : bin);
		count = q->hist[bin];
		if (count > q->peak_count) {
			q->peak_count = count;
			q->peak_at = from_bright ? width * (bin + 1) - 1 : width * bin;
		}
		if (counted + count >= wanted) {
			sum += value * (wanted - counted);
			q->reached = width * bin;
			if (!from_bright && tracing_bins(ae))
				printk("ae: hist %u of %u pixels reached at bin %u (%u there), sum %u\n", wanted, q->total, bin, count, sum);
			counted = wanted;
			break;
		}
		sum += value * count;
		if (!from_bright && bin % 10 == 0 && tracing_bins(ae))
			trace_bins(ae, q, wanted, bin);
		if (skipped < skip && skip < skipped + count) {
			skipped_sum += value * (skip - skipped);
			skipped = skip;
		} else if (skip > skipped + count) {
			skipped_sum += value * count;
			skipped += count;
		}
		counted += count;
	}
	finish(q, counted - skipped, sum - skipped_sum, width);
}

/*
 * Mode 1: the share of pixels beyond the level q->low, from the bright end above it or from the dark end below
 * it, and their mean; with exclusion, the pixels beyond q->high leave the mean but stay in the share.
 */
static void hist_level(struct ae_hist_query *q, u32 width)
{
	bool from_bright = !q->request.direction;
	u32 low = (q->low + width / 2) / width, high = (q->high + width / 2) / width;
	u32 counted = 0, sum = 0, skipped = 0, skipped_sum = 0;
	u32 bins = from_bright ? (q->bins - 1 > low ? q->bins - 1 - low : 0) : low;
	u32 n, bin, value, count;
	bool beyond;

	q->share = 0;
	if (from_bright ? low >= high : low <= high)
		q->request.exclude = 0;
	for (n = 0; n < bins; n++) {
		bin = from_bright ? q->bins - 1 - n : n;
		count = q->hist[bin];
		q->share += count;
		if (count > q->peak_count) {
			q->peak_count = count;
			q->peak_at = from_bright ? width * (bin + 1) - 1 : width * bin;
		}
		value = 10 * (from_bright ? bin + 1 : bin) * count;
		counted += count;
		sum += value;
		beyond = from_bright ? high < bin : high > bin;
		if (q->request.exclude == 1 && beyond) {
			skipped += count;
			skipped_sum += value;
		}
	}
	q->share = (1000 * q->share + q->total / 2) / q->total;
	finish(q, counted - skipped, sum - skipped_sum, width);
}

int ae_hist_measure(struct isp_ae *ae, struct ae_hist_query *query)
{
	u32 width = query->range / query->bins;

	query->peak_at = query->peak_count = 0;
	if (query->request.mode == 0)
		hist_share(ae, query, width);
	else if (query->request.mode == 1)
		hist_level(query, width);
	return 0;
}

/*
 * The mean luminance x10 of the brightest or the darkest permille of the sorted cells. Each whole cell stands for
 * 1000 / cells per mille; the rest of the share comes from the next cell, and a share below one cell still takes
 * one whole cell.
 */
u32 ae_sorted_mean(struct isp_ae *ae, u32 set, u32 from_bright, u32 permille)
{
	const struct ae_grid *grid = &ae->grid[set];
	s32 cells = grid->cols * grid->rows;
	u32 share = max(1000 / cells, 1);
	u32 whole = share > permille ? 1 : (u16)(permille / share);
	u32 part = permille % share;
	u32 sum = 0, y;
	s32 n;

	for (n = 0; n < cells; n++) {
		y = grid->sorted[from_bright ? cells - 1 - n : n];
		if (n == whole) {
			sum += y * part;
			break;
		}
		sum += y * share;
	}
	return (sum + permille / 2) / max(permille, 1u);
}


/* One end's luminance: the share's histogram mean and sorted-cell mean, blended by the weight out of 1024. */
static u32 range_end(struct isp_ae *ae, bool bright, const struct ae_curve *share, u32 weight, u32 *permille,
		u32 *hist, u32 *sorted)
{
	struct ae_hist_query *q = &ae->hist_query;

	*permille = ae_curve_at(*share, ae->bv);
	ae_hist_ask(q, ae->hist, 128, ae->hist_total, (struct ae_hist_request){ .direction = !bright }, *permille);
	ae_hist_measure(ae, q);
	*hist = q->y;
	*sorted = ae_sorted_mean(ae, 0, bright, *permille);
	return weight * *sorted + (1024 - weight) * *hist + 512;
}

/* The scene's dynamic range: the mean of its bright end over the mean of its dark end, Q14. */
int ae_dynamic_range(struct isp_ae *ae)
{
	u32 bright, dark;

	bright = range_end(ae, true, &ae->range_bright, ae->range_bright_weight, &ae->range_bright_permille,
			&ae->range_bright_hist, &ae->range_bright_sorted) >> 10;
	dark = range_end(ae, false, &ae->range_dark, ae->range_dark_weight, &ae->range_dark_permille,
			&ae->range_dark_hist, &ae->range_dark_sorted) >> 10;
	ae->range_ratio = (bright << 14) / max(dark, 1u);
	if (tracing_bins(ae))
		printk("ae: dynamic range %u over %u\n", bright, dark);
	return 0;
}
