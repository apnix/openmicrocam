/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include "stats.h"

/* The register indices below are halfword offsets within the bank. */
static u16 *grid_bank(struct isp_hal *hal)
{
	return hal->bank[ISP_SLOT_131B];
}

static void write_gain(struct isp_hal *hal, u32 slot, u32 reg, u32 enabled, u32 gain)
{
	u16 *bank = hal->bank[slot];

	isp_hal_write_mask(bank, reg, !!enabled, BIT(0));
	isp_hal_write_mask(bank, reg + 2, gain & 0xffff, 0xffff);
	isp_hal_write_mask(bank, reg + 4, (gain >> 16) & 3, 3);
}

int isp_stats_hw_set_ae_digital_gain(struct isp_hal *hal, u32 on, u32 on_value, u32 enabled, u32 gain)
{
	write_gain(hal, ISP_SLOT_1312, 0x20, enabled, gain);
	return 0;
}

int isp_stats_hw_set_ae_digital_gain_p1(struct isp_hal *hal, u32 enabled, u32 gain)
{
	write_gain(hal, ISP_SLOT_1313, 0x20, enabled, gain);
	return 0;
}

int isp_stats_hw_set_ae_post_gain(struct isp_hal *hal, u32 enabled, u32 gain)
{
	write_gain(hal, ISP_SLOT_1312, 0xc0, enabled, gain);
	return 0;
}

int isp_stats_hw_set_ae_row_irq(struct isp_hal *hal, u32 rows)
{
	isp_hal_write_mask(grid_bank(hal), 0x2c, min(rows, 31U), 0x1f);
	return 0;
}

int isp_stats_hw_set_ae_grid(void)
{
	return 0;
}

int isp_stats_hw_read_ae(void)
{
	return 0;
}

int isp_stats_hw_read_awb(void)
{
	return 0;
}

int isp_stats_hw_read_ae_window(struct isp_hal *hal, u16 *dims)
{
	const u16 *bank = grid_bank(hal);

	dims[0] = (READ_ONCE(bank[0x60]) & 0xff) + 1;
	dims[1] = (READ_ONCE(bank[0x62]) & 0xff) + 1;
	return 0;
}

int isp_stats_hw_enable_ae(struct isp_hal *hal, u32 on)
{
	isp_hal_write_mask(grid_bank(hal), 4, on, BIT(0));
	return 0;
}

int isp_stats_hw_enable_awb(struct isp_hal *hal, u32 on)
{
	isp_hal_write_mask(grid_bank(hal), 4, on, BIT(4));
	return 0;
}

static int isp_stats_hw_awb_enabled(struct isp_hal *hal, u8 *on)
{
	*on = !!(READ_ONCE(grid_bank(hal)[4]) & BIT(4));
	return 0;
}

static u16 histogram_bit(unsigned int window)
{
	return BIT(8 + 4 * window);
}

int isp_stats_hw_enable_histogram(struct isp_hal *hal, u32 on, int window)
{
	if (window < 0 || window > 1)
		return -1;

	isp_hal_write_mask(grid_bank(hal), 4, on, histogram_bit(window));
	return 0;
}

static int isp_stats_hw_histogram_enabled(struct isp_hal *hal, u8 *on, u32 window)
{
	*on = window <= 2 && (READ_ONCE(grid_bank(hal)[4]) & histogram_bit(window == 1));
	return 0;
}

int isp_stats_hw_set_ae_awb_mode(struct isp_hal *hal, u32 mode)
{
	isp_hal_write_mask(grid_bank(hal), 2, mode, BIT(0));
	return 0;
}

static int grid_source(struct isp_hal *hal, u32 reg, u32 source, u32 last)
{
	if (source < 2 || source > last)
		return -1;

	isp_hal_write_mask(grid_bank(hal), reg, source, 0xf);
	return 0;
}

int isp_stats_hw_route_ae(struct isp_hal *hal, u32 source)
{
	return grid_source(hal, 6, source, 7);
}

int isp_stats_hw_route_awb(struct isp_hal *hal, u32 source)
{
	return grid_source(hal, 8, source, 6);
}

int isp_stats_hw_route_histogram(struct isp_hal *hal, u32 source)
{
	return grid_source(hal, 10, source, 7);
}

static int isp_stats_hw_read_awb_source(struct isp_hal *hal, u32 *source)
{
	*source = READ_ONCE(grid_bank(hal)[8]) & 0xf;
	return 0;
}

static int isp_stats_hw_read_histogram_source(struct isp_hal *hal, u32 *source)
{
	*source = READ_ONCE(grid_bank(hal)[10]) & 0xf;
	return 0;
}

static void grid_normalize(u16 *bank, u32 reg, u32 width, u32 height, bool histogram)
{
	u32 left = (width + 1) / 2, right = width / 2;
	u32 top = (height + 1) / 2, bottom = height / 2;
	u32 samples[] = { left * bottom, left * top + right * bottom,
			  right * top, right * bottom, left * bottom + right * top,
			  left * top };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(samples); i++) {
		u32 n = samples[i];
		u32 gain = 0;

		if (n)
			gain = histogram ? (0x10000 + n / 2) / n :
				(0x640000 / n + 50) / 100;
		isp_hal_write_mask(bank, reg + 2 * i, (u16)(gain - 1), 0xffff);
	}
}

/* The AE grid: blocks of width × height from (x, y). */
static void ae_grid(struct isp_hal *hal, u32 width, u32 height, u32 x, u32 y)
{
	u16 *bank = grid_bank(hal);

	isp_hal_write_mask(bank, 0x60, width - 1, 0xff);
	isp_hal_write_mask(bank, 0x62, height - 1, 0xff);
	isp_hal_write_mask(bank, 0x68, x, 0x1fff);
	isp_hal_write_mask(bank, 0x6a, y, 0x1fff);
	grid_normalize(bank, 0x70, width, height, false);
	isp_hal_write_mask(bank, 0x7c, 0, 0xf);
}

static bool window_fits(const struct isp_window *window, const struct isp_window *bounds, u32 width, u32 height)
{
	return window->width >= width && window->height >= height &&
		window->x + window->width <= bounds->width && window->y + window->height <= bounds->height;
}

u32 DrvIsp_SetAeWin(void *isp, const struct isp_ae_grid *grid, const struct isp_window *window,
		    const struct isp_window *bounds)
{
	struct isp_drv *drv = isp;
	u16 bw, bh, x, y;

	if (!window_fits(window, bounds, 320, 256))
		return -1;

	bw = grid->block_w ?: (u16)(window->width / 32);
	bh = grid->block_h ?: (u16)(window->height / 32);
	x = window->x + DIV_ROUND_UP(window->width & 31, 2);
	y = window->y + DIV_ROUND_UP(window->height & 31, 2);
	ae_grid(drv->hal, bw, bh, x, y);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_SetAeWin);

/*
 * The AWB grid: nx × ny blocks over width × height, centred; in each block a sample of sx × sy (even, at
 * least 4 × 2, at most the block) is summed, and each colour's sum scaled to 16 bits × ratio.
 */
static void awb_grid(struct isp_hal *hal, u32 width, u32 height, u32 nx, u32 ny, u32 sx, u32 sy, u8 ratio)
{
	u16 *bank = grid_bank(hal);
	u32 bw = nx ? (width + 1) / nx : 0, bh = ny ? (height + 1) / ny : 0;
	u32 area;
	u16 red_blue, green;
	unsigned int i;

	sx = (sx < 4 ? 4 : min(sx, bw)) & ~1U;
	sy = (sy < 2 ? 2 : min(sy, bh)) & ~1U;
	area = sx * sy;
	red_blue = ratio * (0x10000 / max(1U, area / 4)) - 1;
	green = ratio * (0x10000 / max(1U, area / 2)) - 1;

	isp_hal_write_mask(bank, 0x80, bw - 1, 0x7ff);
	isp_hal_write_mask(bank, 0x82, bh - 1, 0x7ff);
	isp_hal_write_mask(bank, 0x84, nx - 1, 0x7f);
	isp_hal_write_mask(bank, 0x86, ny - 1, 0x7f);
	isp_hal_write_mask(bank, 0x88, nx ? ((width + 1) % nx) / 2 : 0, 0x1fff);
	isp_hal_write_mask(bank, 0x8a, ny ? ((height + 1) % ny) / 2 : 0, 0x1fff);
	isp_hal_write_mask(bank, 0x90, sx - 1, 0x7ff);
	isp_hal_write_mask(bank, 0x92, sy - 1, 0x7ff);
	for (i = 0; i < 6; i++)
		isp_hal_write_mask(bank, 0xa0 + 2 * i, i % 3 == 1 ? green : red_blue, 0xffff);
}

u32 DrvIsp_SetAwbWin(void *isp, struct isp_awb_grid *grid, const struct isp_window *window,
		     const struct isp_window *bounds)
{
	struct isp_drv *drv = isp;
	u32 nx = grid->blocks_x ?: 128, ny = grid->blocks_y ?: 90;

	if (!window_fits(window, bounds, 60, 40))
		return -1;

	if (nx > window->width / 10)
		grid->blocks_x = nx = window->width / 10;
	if (ny > window->height / 8)
		grid->blocks_y = ny = window->height / 8;

	awb_grid(drv->hal, window->width, window->height, nx, ny, grid->sample[0] ?: 4U, grid->sample[1] ?: 2U,
		 grid->ratio ?: 1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_SetAwbWin);

struct hist_config {
	u8 mode;
	u16 width, height, columns, rows, x, y;
};

static int isp_stats_hw_set_histogram_config(struct isp_hal *hal, const struct hist_config *cfg)
{
	u16 *bank = grid_bank(hal);

	isp_hal_write_mask(bank, 0xfc, cfg->mode, 0xf);
	isp_hal_write_mask(bank, 0xc2, cfg->width - 1, 0x7ff);
	isp_hal_write_mask(bank, 0xc4, cfg->height - 1, 0x7ff);
	isp_hal_write_mask(bank, 0xc6, cfg->columns - 1, 0x7f);
	isp_hal_write_mask(bank, 0xc8, cfg->rows - 1, 0x7f);
	isp_hal_write_mask(bank, 0xca, cfg->x, 0x1fff);
	isp_hal_write_mask(bank, 0xcc, cfg->y, 0x1fff);
	grid_normalize(bank, 0xf0, cfg->width, cfg->height, true);
	return 0;
}

u32 DrvIsp_SetHistoAttr(void *isp, u32 width, u32 height, u8 *out, u16 *window)
{
	struct isp_drv *drv = isp;
	struct hist_config *cfg = (void *)out;

	if (width < 120 || height < 5)
		return -1;

	cfg->mode = 0;
	cfg->columns = width < 2560 ? width / 20 : 128;
	cfg->rows = min(height, 90U);
	cfg->width = width / cfg->columns;
	cfg->height = height / cfg->rows;
	cfg->x = 0;
	cfg->y = 0;
	isp_stats_hw_set_histogram_config(drv->hal, cfg);
	window[0] = 0;
	window[1] = cfg->columns;
	window[2] = 0;
	window[3] = cfg->rows;
	return 0;
}
EXPORT_SYMBOL(DrvIsp_SetHistoAttr);

int isp_stats_hw_set_histogram_windows(struct isp_hal *hal, const u16 *coords, int window)
{
	u16 *bank = grid_bank(hal);
	u32 reg;
	unsigned int i;

	if (window < 0 || window > 1)
		return -1;

	reg = 0xd2 + 8 * window;
	for (i = 0; i < 4; i++)
		isp_hal_write_mask(bank, reg + 2 * i, coords[i] - (i & 1), 0x7f);
	isp_hal_write_mask(bank, 0xc0, 1, BIT(4 * window));
	return 0;
}

static int isp_stats_hw_read_histogram_windows(struct isp_hal *hal, u16 *coords, int window)
{
	const u16 *bank = grid_bank(hal);
	unsigned int i;

	if (window < 0 || window > 1)
		return -1;

	for (i = 0; i < 4; i++)
		coords[i] = READ_ONCE(bank[0xd2 + 8 * window + 2 * i]) & 0x7f;
	return 0;
}

u32 DrvIsp_SetHistoWins(void *isp, u16 *coords, int window)
{
	struct isp_drv *drv = isp;

	return coords ? isp_stats_hw_set_histogram_windows(drv->hal, coords, window) : 0;
}
EXPORT_SYMBOL(DrvIsp_SetHistoWins);

u32 DrvIsp_GetHistoWins(void *isp, u16 *coords, int window)
{
	struct isp_drv *drv = isp;

	return coords ? isp_stats_hw_read_histogram_windows(drv->hal, coords, window) : 0;
}
EXPORT_SYMBOL(DrvIsp_GetHistoWins);

u32 DrvIsp_AWB_StatisticConfigHDR(void *isp, struct isp_attr *attr, u32 source)
{
	struct isp_drv *drv = isp;

	if (!drv || !drv->hal)
		return -1;

	isp_stats_hw_route_awb(drv->hal, source);
	DrvIsp_SetAwbWin(drv, &attr->awb, &attr->awb_window, &attr->awb_bounds);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_AWB_StatisticConfigHDR);

u32 DrvIsp_Histo_StatisticConfigHDR(void *isp, const struct isp_attr *attr, u32 source)
{
	struct isp_drv *drv = isp;

	if (!drv || !drv->hal)
		return -1;
	isp_stats_hw_route_histogram(drv->hal, source);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_Histo_StatisticConfigHDR);

int isp_stats_hw_enable_rgbir(struct isp_hal *hal, u32 on)
{
	u16 *bank = hal->bank[7];

	isp_hal_write_mask(bank, 0, on & 1 ? 0x1b : 0, 0x1b);
	return 0;
}

int isp_stats_hw_enable_rgbir_monitor(struct isp_hal *hal)
{
	isp_hal_write_mask(hal->bank[7], 0, 1, BIT(5));
	return 0;
}

int isp_stats_hw_set_rgbir_config(struct isp_hal *hal, const u8 *cfg)
{
	u16 *bank = hal->bank[7];
	unsigned int i;

	isp_hal_write_mask(bank, 0x32, cfg[3], 0xf000);
	isp_hal_write_mask(bank, 0x32, STATS_AT(cfg, 4, u16), 0xfff);
	for (i = 0; i < 4; i++)
		isp_hal_write_mask(bank, 8, cfg[6 + i], 0xf << (i * 4));
	isp_hal_write_mask(bank, 10, cfg[10], 0xf);
	for (i = 0x0c; i <= 0x2e; i += 2)
		isp_hal_write_mask(bank, i, STATS_AT(cfg, i, u16), 0xfff);
	return 0;
}

int isp_stats_hw_set_rgbir_windows(struct isp_hal *hal, const u16 *cfg)
{
	u16 *bank = hal->bank[7];

	isp_hal_write_mask(bank, 0x44, cfg[4], 0x1fff);
	isp_hal_write_mask(bank, 0x46, cfg[5], 0x1fff);
	isp_hal_write_mask(bank, 0x48, cfg[6], 0xff);
	isp_hal_write_mask(bank, 0x48, cfg[7], 0xff00);
	isp_hal_write_mask(bank, 0x4a, cfg[0], 0xff);
	isp_hal_write_mask(bank, 0x4a, cfg[2], 0xff00);
	isp_hal_write_mask(bank, 0x4c, cfg[1], 0x7f);
	isp_hal_write_mask(bank, 0x4c, cfg[3], 0xff00);
	isp_hal_write_mask(bank, 0x4e, cfg[8], 0xffff);
	return 0;
}

int isp_stats_hw_read_rgbir_windows(struct isp_hal *hal, u16 *cfg)
{
	const u16 *bank = hal->bank[7];
	u16 start = READ_ONCE(bank[0x4a]), end = READ_ONCE(bank[0x4c]);
	u16 size = READ_ONCE(bank[0x48]);

	cfg[0] = start & 0xff;
	cfg[1] = end & 0x7f;
	cfg[2] = start >> 8;
	cfg[3] = end >> 8;
	cfg[4] = READ_ONCE(bank[0x44]) & 0x1fff;
	cfg[5] = READ_ONCE(bank[0x46]) & 0x1fff;
	cfg[6] = size & 0xff;
	cfg[7] = size >> 8;
	cfg[8] = READ_ONCE(bank[0x4e]);
	cfg[9] = 0;
	return 0;
}

u32 DrvIsp_AWB_StatsEnable(void *isp, u32 on)
{
	return isp_stats_hw_enable_awb(((struct isp_drv *)isp)->hal, on);
}
EXPORT_SYMBOL(DrvIsp_AWB_StatsEnable);

u32 DrvIsp_AWB_GetStatsEnable(void *isp, u8 *on)
{
	return isp_stats_hw_awb_enabled(((struct isp_drv *)isp)->hal, on);
}
EXPORT_SYMBOL(DrvIsp_AWB_GetStatsEnable);

u32 DrvIsp_AWB_SourceSelect(void *isp, u32 source)
{
	return isp_stats_hw_route_awb(((struct isp_drv *)isp)->hal, source);
}
EXPORT_SYMBOL(DrvIsp_AWB_SourceSelect);

u32 DrvIsp_AWB_GetSourceSelect(void *isp, u32 *source)
{
	return isp_stats_hw_read_awb_source(((struct isp_drv *)isp)->hal, source);
}
EXPORT_SYMBOL(DrvIsp_AWB_GetSourceSelect);

u32 DrvIsp_Histo_StatsEnable(void *isp, u32 on, int window)
{
	return isp_stats_hw_enable_histogram(((struct isp_drv *)isp)->hal, on, window);
}
EXPORT_SYMBOL(DrvIsp_Histo_StatsEnable);

u32 DrvIsp_Histo_GetStatsEnable(void *isp, u8 *on, u32 window)
{
	return isp_stats_hw_histogram_enabled(((struct isp_drv *)isp)->hal, on, window);
}
EXPORT_SYMBOL(DrvIsp_Histo_GetStatsEnable);

u32 DrvIsp_Histo_GetSourceSelect(void *isp, u32 *source)
{
	return isp_stats_hw_read_histogram_source(((struct isp_drv *)isp)->hal, source);
}
EXPORT_SYMBOL(DrvIsp_Histo_GetSourceSelect);
