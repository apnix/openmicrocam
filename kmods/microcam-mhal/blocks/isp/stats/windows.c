/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <microcam_linux.h>
#include "stats.h"

enum {
	SKIP_AE_WINDOW = BIT(3),
	SKIP_AWB_WINDOW = BIT(4),
	SKIP_AF_WINDOW = BIT(5),
};

static bool channel_frame_mode(const struct isp_channel *channel)
{
	return isp_mid_is_frame_mode(channel->mode);
}

static struct isp_attr *camera_attr(u32 ch)
{
	struct isp_channel *channel = stats_channel(ch);

	return channel ? &channel->inout : NULL;
}

/* An AF setting of the channel's record, at offset in it: kept, then applied unless in frame mode. */
static int af_store(u32 ch, const void *value, size_t offset, size_t size,
		    u32 (*apply)(void *, void *))
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	u8 *entry;

	if (!channel || !value || !isp || (isp_cus3a_bypass & SKIP_AF_WINDOW))
		return 0;

	entry = (u8 *)&channel->inout + offset;
	memcpy(entry, value, size);
	return channel_frame_mode(channel) ? 0 : apply(isp, entry);
}

static int af_readback(u32 ch, void *value, size_t offset, size_t size)
{
	struct isp_attr *attr = camera_attr(ch);

	if (attr && value)
		memcpy(value, (u8 *)attr + offset, size);
	return 0;
}

#define AF_STORE(ch, value, field, apply) \
	af_store(ch, value, offsetof(struct isp_attr, field), sizeof_field(struct isp_attr, field), apply)
#define AF_READBACK(ch, value, field) \
	af_readback(ch, value, offsetof(struct isp_attr, field), sizeof_field(struct isp_attr, field))

int isp_stats_set_af_roi_mode(u32 ch, const struct isp_cus_af_mode *mode)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	struct isp_af_windows *af;

	if (!channel || !mode || !isp || (isp_cus3a_bypass & SKIP_AF_WINDOW))
		return 0;

	af = &channel->inout.af;
	af->mode = mode->mode;
	af->rows = mode->vertical_blocks;
	return channel_frame_mode(channel) ? 0 : DrvIsp_SetAfROIMode(isp, af->mode, af->rows);
}

int isp_stats_read_af_roi_mode(u32 ch, struct isp_cus_af_mode *mode)
{
	const struct isp_attr *attr = camera_attr(ch);

	if (attr && mode) {
		mode->mode = attr->af.mode;
		mode->vertical_blocks = attr->af.rows;
	}
	return 0;
}

static u32 set_af_y(void *isp, void *value)
{
	const u8 *rgb = value;

	return DrvIsp_SetAfYParam(isp, rgb[0], rgb[1], rgb[2]);
}

int isp_stats_set_af_luma_weights(u32 ch, const void *value)
{
	return AF_STORE(ch, value, af_y, set_af_y);
}

int isp_stats_read_af_luma_weights(u32 ch, void *value)
{
	return AF_READBACK(ch, value, af_y);
}

int isp_stats_set_af_source(u32 ch, const u32 *source)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();

	if (!channel || !source || !isp)
		return 0;
	channel->inout.af_source = *source;
	return channel_frame_mode(channel) ? 0 : DrvIsp_SetAfSource(isp, &channel->inout.af_source);
}

int isp_stats_read_af_source(u32 ch, u32 *source)
{
	const struct isp_attr *attr = camera_attr(ch);

	if (attr && source)
		*source = attr->af_source;
	return 0;
}

int isp_stats_set_af_windows(u32 ch, const u32 *coords, u32 index)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	struct isp_af_windows *af;

	if (!channel || !coords || !isp || index >= 16 || (isp_cus3a_bypass & SKIP_AF_WINDOW))
		return 0;

	af = &channel->inout.af;
	memcpy(&af->window[index], coords, sizeof(af->window[index]));
	return channel_frame_mode(channel) ? 0 : isp_stats_af_window(isp, af, index);
}

int isp_stats_read_af_windows(u32 ch, u32 *coords, u32 index)
{
	struct isp_channel *channel = stats_channel(ch);

	if (!coords)
		return 0;
	if (channel && index < 16 &&
	    channel->plane.crop_w && channel->plane.crop_h)
		memcpy(coords, &channel->inout.af.window[index], sizeof(channel->inout.af.window[index]));
	else
		memset(coords, 0, 16);
	return 0;
}

static u32 set_af_coefficients(void *isp, void *value)
{
	return DrvIsp_SetAfFilterAttr(isp, value);
}

static u32 set_af_square(void *isp, void *value)
{
	return DrvIsp_SetAfFilterSq(isp, value);
}

static u32 set_af_prefilter(void *isp, void *value)
{
	return DrvIsp_SetAfPreFilter(isp, value);
}

static u32 set_af_y_map(void *isp, void *value)
{
	return DrvIsp_SetAfYMap(isp, value);
}

static u32 set_af_ldg(void *isp, void *value)
{
	return DrvIsp_SetAfLdg(isp, value);
}

int isp_stats_set_af_filter(u32 ch, const void *value)
{
	return AF_STORE(ch, value, af_filter, set_af_coefficients);
}

int isp_stats_read_af_filter(u32 ch, void *value)
{
	return AF_READBACK(ch, value, af_filter);
}

int isp_stats_set_af_square_filter(u32 ch, const void *value)
{
	return AF_STORE(ch, value, af_filter_sq, set_af_square);
}

int isp_stats_read_af_square_filter(u32 ch, void *value)
{
	return AF_READBACK(ch, value, af_filter_sq);
}

int isp_stats_set_af_prefilter(u32 ch, const void *value)
{
	return AF_STORE(ch, value, af_prefilter, set_af_prefilter);
}

int isp_stats_read_af_prefilter(u32 ch, void *value)
{
	return AF_READBACK(ch, value, af_prefilter);
}

int isp_stats_set_af_luma_map(u32 ch, const void *value)
{
	return AF_STORE(ch, value, af_y_map, set_af_y_map);
}

int isp_stats_read_af_luma_map(u32 ch, void *value)
{
	return AF_READBACK(ch, value, af_y_map);
}

int isp_stats_set_af_ldg(u32 ch, const void *value)
{
	return AF_STORE(ch, value, af_ldg, set_af_ldg);
}

int isp_stats_read_af_ldg(u32 ch, void *value)
{
	return AF_READBACK(ch, value, af_ldg);
}

int isp_stats_set_ae_grid(u32 ch, u32 columns, u32 rows)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	struct isp_attr *attr;

	if (!channel || !isp || columns != 32 || rows != 32)
		return -1;
	if (isp_cus3a_bypass & SKIP_AE_WINDOW)
		return 0;

	attr = &channel->inout;
	attr->ae.blocks_x = columns;
	attr->ae.blocks_y = rows;
	if (!channel_frame_mode(channel))
		return DrvIsp_SetAeWin(isp, &attr->ae, &attr->ae_window, &attr->ae_bounds);
	return 0;
}

int isp_stats_set_awb_grid(u32 ch, u32 columns, u32 rows, u8 ratio)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	struct isp_attr *attr;

	if (!channel || !isp || (isp_cus3a_bypass & SKIP_AWB_WINDOW))
		return 0;

	attr = &channel->inout;
	attr->awb.blocks_x = clamp(columns, 6U, 128U);
	attr->awb.blocks_y = clamp(rows, 5U, 90U);
	attr->awb.ratio = ratio;
	if (!channel_frame_mode(channel))
		return DrvIsp_SetAwbWin(isp, &attr->awb, &attr->awb_window, &attr->awb_bounds);
	return 0;
}

int isp_stats_read_awb_grid(u32 ch, u32 *columns, u32 *rows, u8 *ratio)
{
	const struct isp_attr *attr = camera_attr(ch);

	if (attr && DrvIsp_GetHandle() && columns && rows && ratio) {
		*columns = attr->awb.blocks_x;
		*rows = attr->awb.blocks_y;
		*ratio = attr->awb.ratio;
	}
	return 0;
}

static int set_crop(u32 ch, const u32 *rect, bool awb)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	struct isp_window *window, old;
	struct isp_ae_grid old_ae;
	struct isp_attr *attr;
	int rc;

	if (!channel || !isp || !rect || !channel->opened)
		return -1;
	if (isp_cus3a_bypass & (awb ? SKIP_AWB_WINDOW : SKIP_AE_WINDOW))
		return 0;

	/* rect: x, y, height, width in a 1024 x 1024 space over the sensor's frame */
	attr = &channel->inout;
	window = awb ? &attr->awb_window : &attr->ae_window;
	old = *window;
	old_ae = attr->ae;
	window->x = (rect[0] * attr->plane_w) >> 10;
	window->y = (rect[1] * attr->plane_h) >> 10;
	window->height = (rect[2] * attr->plane_h) >> 10;
	window->width = (rect[3] * attr->plane_w) >> 10;
	if (!awb)
		attr->ae.block_w = attr->ae.block_h = 0;
	if (channel_frame_mode(channel))
		return 0;
	if (awb)
		rc = DrvIsp_SetAwbWin(isp, &attr->awb, window, &attr->awb_bounds);
	else
		rc = DrvIsp_SetAeWin(isp, &attr->ae, window, &attr->ae_bounds);
	if (rc == -1) {
		*window = old;
		attr->ae = old_ae;
	}
	return rc;
}

int isp_stats_set_ae_bounds(u32 ch, const u32 *rect)
{
	return set_crop(ch, rect, false);
}

int isp_stats_set_awb_bounds(u32 ch, const u32 *rect)
{
	return set_crop(ch, rect, true);
}

int isp_stats_set_histogram_windows(u32 ch, const u16 *window)
{
	struct isp_channel *channel = stats_channel(ch);
	void *isp = DrvIsp_GetHandle();
	u16 coords[4];

	if (!channel || !isp || !window || (isp_cus3a_bypass & SKIP_AE_WINDOW) ||
	    channel_frame_mode(channel))
		return 0;
	memcpy(coords, window, sizeof(coords));
	return DrvIsp_SetHistoWins(isp, coords, (s16)window[4]);
}

int isp_stats_read_histogram_windows(u32 ch, u16 *window)
{
	void *isp = DrvIsp_GetHandle();
	int rc;

	if (!stats_channel(ch) || !isp || !window)
		return 0;
	rc = DrvIsp_GetHistoWins(isp, window, window[4]);
	if (rc)
		memset(window, 0, 4 * sizeof(*window));
	return rc;
}

