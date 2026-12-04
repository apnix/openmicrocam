/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include "stats.h"

#define AF_MAIN 9
#define AF_FILTER 11

static u16 af_read(const u16 *bank, u32 reg, u16 mask)
{
	return (READ_ONCE(bank[reg]) & mask) >> __ffs(mask);
}

static void af_write_fields(u16 *bank, const struct isp_field *fields, size_t count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		isp_hal_write_mask(bank, fields[i].reg, fields[i].value, fields[i].mask);
}

/* Register 8's engine bits: the five filters' and the luma's. */
#define AF_ENGINES	(GENMASK(4, 0) | BIT(7))

int isp_stats_hw_enable_af(struct isp_hal *hal, u32 on, int defaults)
{
	static const struct isp_field reset_filter[] = {
		{ 0x0a, 0xf, 0xf },     { 0x0a, 0x10, 0 },
		{ 0x60, 0x3ff, 0 },     { 0x62, 0x3ff, 0x2cc },
		{ 0x64, 0x3ff, 0x3ff }, { 0x66, 0x3ff, 0x3ff },
		{ 0x68, 0x3ff, 0x3ff }, { 0x6a, 0xff, 0 },
		{ 0x6a, 0xff00, 0 },    { 0x6c, 0xff, 0xdc },
		{ 0x6c, 0xff00, 0xdc }, { 0x6e, 0xff, 0xdc },
		{ 0x70, 0x1fff, 0 },    { 0x72, 0x1fff, 0xb4 },
		{ 0x74, 0x1fff, 0 },    { 0x76, 0x1fff, 0 },
		{ 0xc2, 0xf, 4 },       { 0xc2, 0xf0, 4 },
		{ 0xc2, 0xf00, 4 },     { 0xc2, 0xf000, 4 },
		{ 0xc4, 0xf, 4 },       { 0xc4, 0xf0, 7 },
		{ 0xc4, 0xf00, 7 },     { 0xc4, 0xf000, 7 },
		{ 0xc6, 0xff, 0xff },   { 0xc8, 0xff, 0xfa },
		{ 0xca, 0xff, 0xf0 },   { 0xcc, 0xff, 0xdc },
		{ 0xce, 0xff, 0x80 },   { 0xd0, 0xff, 0x80 },
		{ 0xd2, 0xff, 0 },      { 0xd4, 0xff, 0 },
		{ 0xd6, 0xff, 0 },
	};
	u16 *bank = hal->bank[AF_MAIN];
	unsigned int i;

	isp_hal_write_mask(bank, 8, on & 1 ? AF_ENGINES : 0, AF_ENGINES);
	isp_hal_write_mask(bank, 0, 0x11, 0x11);
	if (defaults == 1) {
		for (i = 0; i < 5; i++) {
			isp_hal_write_mask(bank, 0xae + 4 * i, 0, 0x3ff);
			isp_hal_write_mask(bank, 0xb0 + 4 * i, 0x3ff, 0x3ff);
		}
		af_write_fields(hal->bank[AF_FILTER], reset_filter, ARRAY_SIZE(reset_filter));
	}
	return 0;
}

int isp_stats_hw_route_af(struct isp_hal *hal, u32 source)
{
	if (source < 2 || source > 7)
		return -1;

	isp_hal_write_mask(hal->bank[AF_MAIN], 0xce, source, 0xf);
	return 0;
}

static int isp_stats_hw_read_af_source(struct isp_hal *hal, u8 *source)
{
	*source = af_read(hal->bank[AF_MAIN], 0xce, 0xf);
	return 0;
}

int isp_stats_hw_set_af_mode(void)
{
	return 0;
}

int isp_stats_hw_read_af(void)
{
	return 0;
}

static int isp_stats_hw_set_af_roi_mode(struct isp_hal *hal, int mode, int rows)
{
	u16 *bank = hal->bank[AF_MAIN];

	if (mode == 0 || mode == 1) {
		isp_hal_write_mask(bank, 8, mode, BIT(10));
		isp_hal_write_mask(bank, 0xce, mode ? min((u32)rows - 1, 15U) : 0, 0xf0);
	}
	return 0;
}

static int isp_stats_hw_read_af_roi_mode(struct isp_hal *hal, u32 *mode, int *rows)
{
	u16 *bank = hal->bank[AF_MAIN];

	*mode = af_read(bank, 8, BIT(10));
	*rows = af_read(bank, 0xce, 0xf0) + 1;
	return 0;
}

static int isp_stats_hw_set_af_luma_weights(struct isp_hal *hal, u32 red, u16 green, u32 blue)
{
	u16 *bank = hal->bank[AF_MAIN];

	isp_hal_write_mask(bank, 4, red, 0xff);
	isp_hal_write_mask(bank, 4, green, 0xff00);
	isp_hal_write_mask(bank, 6, green, 0xff);
	isp_hal_write_mask(bank, 6, blue, 0xff00);
	return 0;
}

static int isp_stats_hw_read_af_luma_weights(struct isp_hal *hal, u8 *red, u8 *green, u8 *blue)
{
	u16 *bank = hal->bank[AF_MAIN];

	*red = af_read(bank, 4, 0xff);
	*green = af_read(bank, 4, 0xff00);
	*blue = af_read(bank, 6, 0xff00);
	return 0;
}

static const u8 af_coords[] = { 0, 4, 2, 6 };

int isp_stats_hw_af_window_count(struct isp_hal *hal, u32 *count)
{
	*count = 5;
	return 0;
}

static int isp_stats_hw_set_af_windows(struct isp_hal *hal, int left, int top, int right, int bottom, int index)
{
	u32 coords[] = { left >> 1, top >> 1, right >> 1, bottom >> 1 };
	u16 *bank = hal->bank[AF_MAIN];
	unsigned int i;

	if (coords[0] > coords[2] || coords[1] > coords[3])
		return -1;
	if (index < 0 || index >= 16)
		return 0;

	for (i = 0; i < ARRAY_SIZE(af_coords); i++)
		isp_hal_write_mask(bank, 0x1c + 8 * index + af_coords[i], coords[i], 0x1fff);
	return 0;
}

static int isp_stats_hw_read_af_windows(struct isp_hal *hal, u32 *coords, u32 index)
{
	u16 *bank = hal->bank[AF_MAIN];
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(af_coords); i++) {
		if (index < 16)
			coords[i] = af_read(bank, 0x1c + 8 * index + af_coords[i], 0x1fff);
		coords[i] <<= 1;
	}
	return 0;
}

static int isp_stats_hw_set_af_prefilter(struct isp_hal *hal, const u8 *cfg)
{
	u16 *bank = hal->bank[AF_FILTER];
	unsigned int group, i;

	for (group = 0; group < 2; group++) {
		isp_hal_write_mask(bank, 2, cfg[6 * group], BIT(4 * group));
		for (i = 0; i < 4; i++)
			isp_hal_write_mask(bank, 0x58 + 4 * group, cfg[6 * group + i + 1], 3 << (4 * i));
		isp_hal_write_mask(bank, 0x5a + 4 * group, cfg[6 * group + 5], 3);
	}
	return 0;
}

static int isp_stats_hw_read_af_prefilter(struct isp_hal *hal, u8 *cfg)
{
	const u16 *bank = hal->bank[AF_FILTER];
	unsigned int group, i;

	for (group = 0; group < 2; group++) {
		cfg[6 * group] = af_read(bank, 2, BIT(4 * group));
		for (i = 0; i < 4; i++)
			cfg[6 * group + i + 1] = af_read(bank, 0x58 + 4 * group, 3 << (4 * i));
		cfg[6 * group + 5] = af_read(bank, 0x5a + 4 * group, 3);
	}
	return 0;
}

static int isp_stats_hw_set_af_luma_map(struct isp_hal *hal, const u8 *cfg)
{
	u16 *bank = hal->bank[AF_FILTER];
	unsigned int i;

	isp_hal_write_mask(bank, 0, cfg[0] & 1 ? 0x11 : 0, 0x11);
	isp_hal_write_mask(bank, 0, cfg[1], BIT(8));
	for (i = 0; i < 8; i++)
		isp_hal_write_mask(bank, 0x42 + 2 * (i / 4), cfg[2 + i], 0xf << ((i % 4) * 4));
	for (i = 0; i < 9; i++)
		isp_hal_write_mask(bank, 0x46 + 2 * i, STATS_AT(cfg, 10 + i * 2, u16), 0x3ff);
	return 0;
}

static int isp_stats_hw_read_af_luma_map(void)
{
	return 0;
}

static int isp_stats_hw_set_af_ldg(struct isp_hal *hal, const u8 *cfg)
{
	u16 *bank = hal->bank[AF_FILTER];
	unsigned int row, i;

	for (i = 0; i < 4; i++)
		isp_hal_write_mask(bank, 8, cfg[i], BIT(i * 4));
	/* Each curve: six points (x, y), then the slope 256·dy/dx of each of its five segments. */
	for (row = 0; row < 2; row++) {
		const u16 *x = (const u16 *)(cfg + 4 + row * 18);
		const u8 *y = cfg + 0x10 + row * 18;
		u32 reg = 0x80 + row * 0x20;

		for (i = 0; i < 6; i++) {
			isp_hal_write_mask(bank, reg + 2 * i, x[i], 0x3ff);
			isp_hal_write_mask(bank, reg + 0x0c + 2 * (i / 2), y[i], 0xff << (8 * (i % 2)));
		}
		for (i = 0; i < 5; i++) {
			int dx = x[i + 1] - x[i];
			int slope = dx ? 256 * (y[i + 1] - y[i]) / dx : 0;

			isp_hal_write_mask(bank, reg + 0x12 + 2 * i, slope & 0xfff, 0x1fff);
		}
	}
	return 0;
}

static int isp_stats_hw_read_af_ldg(void)
{
	return 0;
}

static void af_coeffs(struct isp_hal *hal, u16 *out, const u16 *in)
{
	static const u8 widths[] = { 10, 11, 10, 8, 8 };
	static const u8 filter_base[] = { 0x10, 0x1a, 0x24, 0x2e };
	static const u8 main_base[] = { 0x0e, 0xa0 };
	static const u8 limits[] = { 0x0a, 0x0c, 0x18, 0x1a, 0x9c, 0x9e, 0xaa, 0xac };
	unsigned int group, i, index = 0;

	for (group = 0; group < 6; group++) {
		u16 *bank = hal->bank[group < 2 ? AF_MAIN : AF_FILTER];
		u8 reg = group < 2 ? main_base[group] : filter_base[group - 2];

		if (group >= 2) {
			u16 bit = BIT(4 * (group - 2));

			if (in)
				isp_hal_write_mask(bank, 6, in[index], bit);
			else
				out[index] = af_read(bank, 6, bit);
			index++;
		}

		for (i = 0; i < ARRAY_SIZE(widths); i++, index++) {
			unsigned int sign = BIT(widths[i] - 1);
			unsigned int mask = 2 * sign - 1;

			if (in) {
				int value = in[index];

				if (value > sign)
					value = sign | ((sign - value) & (sign - 1));
				isp_hal_write_mask(bank, reg + i * 2, value & mask, mask);
			} else {
				u16 value = af_read(bank, reg + i * 2, mask);

				out[index] = value & sign ? 3 * sign - value : value;
			}
		}

		if (group < 2) {
			for (i = 0; i < 4; i++, index++) {
				if (in)
					isp_hal_write_mask(bank, limits[group * 4 + i], in[index], 0x3ff);
				else
					out[index] = af_read(bank, limits[group * 4 + i], 0x3ff);
			}
		}
	}
}

static int isp_stats_hw_set_af_filter(struct isp_hal *hal, const u16 *in)
{
	if (!in)
		return -1;
	af_coeffs(hal, NULL, in);
	return 0;
}

static int isp_stats_hw_read_af_filter(struct isp_hal *hal, u16 *out)
{
	if (!out)
		return -1;
	af_coeffs(hal, out, NULL);
	return 0;
}

static int isp_stats_hw_set_af_square_filter(struct isp_hal *hal, const u8 *in)
{
	u16 *bank = hal->bank[AF_MAIN];
	unsigned int i;

	if (!in)
		return -1;

	isp_hal_write_mask(bank, 8, !!in[0], BIT(7));
	isp_hal_write_mask(bank, 0xcc, min_t(u16, STATS_AT(in, 2, u16), 0x3ff), 0x3ff);
	isp_hal_write_mask(bank, 8, in[4] ? 3 : 0, GENMASK(9, 8));
	isp_hal_write_mask(bank, 8, in[5] ? 3 : 0, GENMASK(12, 11));
	for (i = 0; i < 4; i++)
		isp_hal_write_mask(bank, 0xd0 + 2 * i, min_t(u16, STATS_AT(in, 6 + 2 * i, u16), 0x3ff), 0x3ff);
	for (i = 0; i < 12; i++)
		isp_hal_write_mask(bank, 0xd8 + 2 * (i / 4), min_t(u8, in[0xe + i], 15), 0xf << (4 * (i % 4)));
	for (i = 0; i < 13; i++)
		isp_hal_write_mask(bank, 0xde + 2 * i, min_t(u16, STATS_AT(in, 0x1a + 2 * i, u16), 0x1fff), 0x1fff);
	return 0;
}

static int isp_stats_hw_read_af_square_filter(struct isp_hal *hal, u8 *out)
{
	const u16 *bank = hal->bank[AF_MAIN];
	unsigned int i;

	if (!out)
		return -1;
	out[0] = af_read(bank, 8, BIT(7));
	STATS_AT(out, 2, u16) = af_read(bank, 0xcc, 0x3ff);
	for (i = 0; i < 4; i++)
		STATS_AT(out, 6 + 2 * i, u16) = af_read(bank, 0xd0 + 2 * i, 0x3ff);
	for (i = 0; i < 12; i++)
		out[0xe + i] = af_read(bank, 0xd8 + 2 * (i / 4), 0xf << (4 * (i % 4)));
	for (i = 0; i < 13; i++)
		STATS_AT(out, 0x1a + 2 * i, u16) = af_read(bank, 0xde + 2 * i, 0x1fff);
	return 0;
}

u32 DrvIsp_SetAfROIMode(void *isp, int mode, int rows)
{
	return isp_stats_hw_set_af_roi_mode(((struct isp_drv *)isp)->hal, mode, rows);
}
EXPORT_SYMBOL(DrvIsp_SetAfROIMode);

u32 DrvIsp_GetAfROIMode(void *isp, u32 *mode, int *rows)
{
	return isp_stats_hw_read_af_roi_mode(((struct isp_drv *)isp)->hal, mode, rows);
}
EXPORT_SYMBOL(DrvIsp_GetAfROIMode);

u32 DrvIsp_SetAfYParam(void *isp, u32 red, u16 green, u32 blue)
{
	return isp_stats_hw_set_af_luma_weights(((struct isp_drv *)isp)->hal, red, green, blue);
}
EXPORT_SYMBOL(DrvIsp_SetAfYParam);

u32 DrvIsp_GetAfYParam(void *isp, u8 *red, u8 *green, u8 *blue)
{
	return isp_stats_hw_read_af_luma_weights(((struct isp_drv *)isp)->hal, red, green, blue);
}
EXPORT_SYMBOL(DrvIsp_GetAfYParam);

u32 DrvIsp_SetAfSource(void *isp, u8 *source)
{
	return isp_stats_hw_route_af(((struct isp_drv *)isp)->hal, *source);
}
EXPORT_SYMBOL(DrvIsp_SetAfSource);

u32 DrvIsp_GetAfSource(void *isp, u8 *source)
{
	return isp_stats_hw_read_af_source(((struct isp_drv *)isp)->hal, source);
}
EXPORT_SYMBOL(DrvIsp_GetAfSource);

u32 DrvIsp_SetAfWin(void *isp, int *coords, int index, u32 width, u32 height)
{
	u32 right = (u32)coords[2] < width ? coords[2] : width - 2;
	u32 bottom = (u32)coords[3] < height ? coords[3] : height - 2;

	return isp_stats_hw_set_af_windows(((struct isp_drv *)isp)->hal, coords[0], coords[1], right, bottom, index);
}
EXPORT_SYMBOL(DrvIsp_SetAfWin);

u32 DrvIsp_GetAfWin(void *isp, u32 *coords, u32 index)
{
	return coords ? isp_stats_hw_read_af_windows(((struct isp_drv *)isp)->hal, coords, index) : 0;
}
EXPORT_SYMBOL(DrvIsp_GetAfWin);

u32 DrvIsp_SetAfFilterAttr(void *isp, const u16 *coefficients)
{
	return isp_stats_hw_set_af_filter(((struct isp_drv *)isp)->hal, coefficients);
}
EXPORT_SYMBOL(DrvIsp_SetAfFilterAttr);

u32 DrvIsp_GetAfFilterAttr(void *isp, u16 *coefficients)
{
	return isp_stats_hw_read_af_filter(((struct isp_drv *)isp)->hal, coefficients);
}
EXPORT_SYMBOL(DrvIsp_GetAfFilterAttr);

u32 DrvIsp_SetAfFilterSq(void *isp, char *cfg)
{
	return isp_stats_hw_set_af_square_filter(((struct isp_drv *)isp)->hal, (const u8 *)cfg);
}
EXPORT_SYMBOL(DrvIsp_SetAfFilterSq);

u32 DrvIsp_GetAfFilterSq(void *isp, u8 *cfg)
{
	return isp_stats_hw_read_af_square_filter(((struct isp_drv *)isp)->hal, cfg);
}
EXPORT_SYMBOL(DrvIsp_GetAfFilterSq);

u32 DrvIsp_SetAfPreFilter(void *isp, const void *filter)
{
	return isp_stats_hw_set_af_prefilter(((struct isp_drv *)isp)->hal, filter);
}
EXPORT_SYMBOL(DrvIsp_SetAfPreFilter);

u32 DrvIsp_GetAfPreFilter(void *isp, void *filter)
{
	return isp_stats_hw_read_af_prefilter(((struct isp_drv *)isp)->hal, filter);
}
EXPORT_SYMBOL(DrvIsp_GetAfPreFilter);

u32 DrvIsp_SetAfYMap(void *isp, u8 *map)
{
	return isp_stats_hw_set_af_luma_map(((struct isp_drv *)isp)->hal, map);
}
EXPORT_SYMBOL(DrvIsp_SetAfYMap);

u32 DrvIsp_GetAfYMap(void *isp, void *map)
{
	return isp_stats_hw_read_af_luma_map();
}
EXPORT_SYMBOL(DrvIsp_GetAfYMap);

u32 DrvIsp_SetAfLdg(void *isp, u8 *ldg)
{
	return isp_stats_hw_set_af_ldg(((struct isp_drv *)isp)->hal, ldg);
}
EXPORT_SYMBOL(DrvIsp_SetAfLdg);

u32 DrvIsp_GetAfLdg(void *isp, void *ldg)
{
	return isp_stats_hw_read_af_ldg();
}
EXPORT_SYMBOL(DrvIsp_GetAfLdg);

void isp_stats_hw_configure_af_filter(struct isp_hal *hal, struct isp_attr *attr)
{
	static const u16 defaults[] = {
		37, 0, 549, 235, 49, 0, 1023, 0, 1023,
		19, 0, 531, 250, 59, 0, 1023, 0, 1023,
		1, 37, 0, 549, 25, 28,
		1, 32, 0, 544, 169, 0,
		1, 19, 0, 531, 201, 36,
		1, 17, 0, 529, 219, 30,
	};
	u16 *coefficients = attr->af_filter;

	if (!(coefficients[0] | coefficients[1] | coefficients[2]))
		memcpy(coefficients, defaults, sizeof(defaults));
	isp_stats_hw_set_af_filter(hal, coefficients);
}

void isp_stats_hw_configure_af_square_filter(struct isp_hal *hal, struct isp_attr *attr)
{
	static const u8 defaults[] = {
		0, 0, 0xff, 3, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		6, 7, 7, 6, 6, 6, 7, 6, 6, 7, 6, 6,
		0, 0, 0x20, 0, 0x20, 1, 0x20, 3, 0x80, 4, 0x20, 6, 0, 8,
		0x80, 0x0c, 0x20, 0x0f, 0xff, 0x11, 0x7f, 0x18, 0x1f, 0x1c, 0xff, 0x1f,
	};

	u8 *sq = attr->af_filter_sq.bytes;

	if (!(STATS_AT(sq, 0x0e, u16) | sq[0x10]))
		memcpy(sq, defaults, sizeof(defaults));
	isp_stats_hw_set_af_square_filter(hal, sq);
}

void isp_stats_hw_configure_af_luma_weights(struct isp_hal *hal, struct isp_attr *attr)
{
	struct isp_cus_af_y *y = &attr->af_y;

	if (!(y->r | y->g | y->b))
		*y = (struct isp_cus_af_y){ 0x4c, 0x4b, 0x1d };
	isp_stats_hw_set_af_luma_weights(hal, y->r, y->g, y->b);
}

void isp_stats_hw_configure_af_prefilter(struct isp_hal *hal, const struct isp_attr *attr)
{
	isp_stats_hw_set_af_prefilter(hal, attr->af_prefilter.bytes);
}

void isp_stats_hw_configure_af_luma_map(struct isp_hal *hal, struct isp_attr *attr)
{
	static const u8 defaults[] = {
		0, 0, 4, 4, 4, 4, 6, 7, 8, 9, 0, 0, 0x48, 0, 0x87, 0,
		0xb7, 0, 0xde, 0, 0x54, 1, 0xf5, 1, 0xd2, 2, 0xff, 3,
	};
	u8 *map = attr->af_y_map.bytes;
	const u16 *points = (const u16 *)(map + 10);

	if (!(points[0] | points[1] | points[2] | points[3] | points[4]))
		memcpy(map, defaults, sizeof(defaults));
	isp_stats_hw_set_af_luma_map(hal, map);
}

void isp_stats_hw_configure_af_ldg(struct isp_hal *hal, struct isp_attr *attr)
{
	static const u8 defaults[40] = {
		0, 0, 0, 0, 0, 0, 0x2c, 1, 0xff, 3, 0xff, 3,
		0xff, 3, 0xff, 3, 0xff, 0xff, 0x28, 0x28, 0x28, 0x28,
	};

	u8 *ldg = attr->af_ldg.bytes;

	if (!(STATS_AT(ldg, 0x10, u16) | STATS_AT(ldg, 0x12, u16) | ldg[0x14]))
		memcpy(ldg, defaults, sizeof(defaults));
	isp_stats_hw_set_af_ldg(hal, ldg);
}
