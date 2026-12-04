/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include "../mid/mid.h"
#include "stats.h"

/* A window with no bounds yet gets the whole frame as both. */
static void default_window(struct isp_window *window, struct isp_window *bounds, u32 width, u32 height)
{
	if (!bounds->height && !bounds->width) {
		*bounds = (struct isp_window){ 0, 0, height, width };
		*window = *bounds;
	}
}

/* What the engines count over: the sensor input under HDR, the ISP output otherwise; AF by its own source. */
struct stats_frame {
	u32 width, height;
	u32 af_width, af_height;
};

static void select_sources(struct isp_hal *hal, const struct isp_attr *attr, struct stats_frame *frame)
{
	bool hdr = attr->hdr_pipe;
	u32 af_source = attr->af_source;
	bool af_on_output = af_source == 4 || af_source == 5;
	u32 in_width = attr->in.width, in_height = attr->in.height;
	u32 out_width = attr->crop_w, out_height = attr->crop_h;

	isp_gamma16to12_enable(hal, attr->gamma_16to12);
	isp_stats_hw_set_ae_row_irq(hal, 0x1d);
	isp_stats_hw_route_ae(hal, hdr ? 7 : 5);
	isp_stats_hw_route_awb(hal, hdr ? 6 : 4);
	isp_stats_hw_route_histogram(hal, hdr ? 7 : 5);
	isp_stats_hw_route_af(hal, af_source);
	frame->width = hdr ? in_width : out_width;
	frame->height = hdr ? in_height : out_height;
	frame->af_width = af_on_output ? out_width : in_width;
	frame->af_height = af_on_output ? out_height : in_height;
}

/* AE, AWB, both histogram windows and AF stop counting. */
static void engines_off(struct isp_hal *hal)
{
	isp_stats_hw_enable_ae(hal, 0);
	isp_stats_hw_enable_awb(hal, 0);
	isp_stats_hw_enable_histogram(hal, 0, 0);
	isp_stats_hw_enable_histogram(hal, 0, 1);
	isp_stats_hw_enable_af(hal, 0, 0);
}

u32 isp_stats_af_window(void *isp, const struct isp_af_windows *af, u32 index)
{
	int pixels[] = {
		(af->width * af->window[index].left) >> 10, (af->height * af->window[index].top) >> 10,
		(af->width * af->window[index].right) >> 10, (af->height * af->window[index].bottom) >> 10,
	};

	return DrvIsp_SetAfWin(isp, pixels, index, af->width, af->height);
}

static void set_rgbir(struct isp_hal *hal, const struct isp_attr *attr)
{
	u32 format = attr->bayer_order;
	bool enabled = format != 8;

	if (enabled) {
		u16 block_width = 2 * (attr->crop_w / 256) - 1;
		u16 block_height = 2 * (attr->crop_h / 180) - 1;
		u32 area = (block_width + 1) * (block_height + 1);
		u16 window[] = { 0, 127, 0, 89, 0, 0, block_width, block_height,
				 area ? 0x40000 / area : 0 };

		isp_rgbir_format(hal, format);
		isp_stats_hw_set_rgbir_windows(hal, window);
	} else {
		isp_rgbir_format(hal, 0);
	}
	isp_stats_hw_enable_rgbir(hal, enabled);
}

static void set_af(struct isp_drv *drv, struct isp_attr *attr, u32 width, u32 height)
{
	struct isp_hal *hal = drv->hal;
	unsigned int i;

	attr->af.width = width;
	attr->af.height = height;
	isp_stats_hw_configure_af_filter(hal, attr);
	isp_stats_hw_configure_af_square_filter(hal, attr);
	isp_stats_hw_configure_af_luma_weights(hal, attr);
	isp_stats_hw_configure_af_prefilter(hal, attr);
	isp_stats_hw_configure_af_luma_map(hal, attr);
	isp_stats_hw_configure_af_ldg(hal, attr);
	for (i = 0; i < ARRAY_SIZE(attr->af.window); i++)
		isp_stats_af_window(drv, &attr->af, i);
	DrvIsp_SetAfROIMode(drv, attr->af.mode, attr->af.rows);
}

u32 DrvIsp_3A_StatisticConfig(void *isp, struct isp_attr *attr)
{
	struct isp_drv *drv = isp;
	struct stats_frame frame;
	bool ae_on, af_on;
	u16 hist_settings[7] = {}, hist_window[4] = {};
	unsigned int i;

	if (!drv || !drv->hal || !attr)
		return -1;

	select_sources(drv->hal, attr, &frame);
	default_window(&attr->ae_window, &attr->ae_bounds, frame.width, frame.height);
	default_window(&attr->awb_window, &attr->awb_bounds, frame.width, frame.height);
	set_rgbir(drv->hal, attr);
	if (attr->yuv) {
		engines_off(drv->hal);
		return 0;
	}

	ae_on = attr->ae_on;
	af_on = !attr->simple_bayer;
	if (ae_on)
		DrvIsp_SetAeWin(drv, &attr->ae, &attr->ae_window, &attr->ae_bounds);
	isp_stats_hw_enable_ae(drv->hal, ae_on);
	DrvIsp_SetAwbWin(drv, &attr->awb, &attr->awb_window, &attr->awb_bounds);
	isp_stats_hw_set_ae_awb_mode(drv->hal, 0);
	isp_stats_hw_enable_awb(drv->hal, attr->awb_on);
	/* the histograms run when AE or AF needs them */
	DrvIsp_SetHistoAttr(drv, frame.width, frame.height, (u8 *)hist_settings, hist_window);
	for (i = 0; i < 2; i++) {
		isp_stats_hw_set_histogram_windows(drv->hal, hist_window, i);
		isp_stats_hw_enable_histogram(drv->hal, ae_on || af_on, i);
	}
	if (frame.af_width >= 5 && frame.af_height >= 5) {
		set_af(drv, attr, frame.af_width, frame.af_height);
		isp_stats_hw_enable_af(drv->hal, af_on, !attr->af_dirty);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_3A_StatisticConfig);

u32 DrvIsp_3A_StatisticDisable(void *isp)
{
	struct isp_hal *hal = ((struct isp_drv *)isp)->hal;

	engines_off(hal);
	isp_stats_hw_enable_rgbir(hal, 0);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_3A_StatisticDisable);

void isp_stats_start_3a(u32 channel, struct isp_attr *attr)
{
	void *isp = DrvIsp_GetHandle();

	if (isp)
		DrvIsp_3A_StatisticConfig(isp, attr);
}

void isp_stats_stop_3a(void)
{
	void *isp = DrvIsp_GetHandle();

	if (isp) {
		DrvIsp_3A_StatisticDisable(isp);
		g_tIspMidHandler.simple_count = 0;
	}
}

static struct isp_af_windows saved_windows[4];

void isp_stats_save_config(u32 channel, const struct isp_channel *data, const struct isp_attr *attr)
{
	if (data && channel < ARRAY_SIZE(saved_windows))
		saved_windows[channel] = attr->af;
}

static bool af_windows_fit(const struct isp_af_windows *windows, u32 height)
{
	u32 bottom[16], top[16];
	unsigned int i, j;

	if (!windows->rows || windows->rows > ARRAY_SIZE(top))
		return false;

	for (i = 0; i < windows->rows; i++) {
		top[i] = (height * windows->window[i].top) >> 10;
		bottom[i] = (height * windows->window[i].bottom) >> 10;
	}
	for (i = 0; i < windows->rows; i++)
		for (j = 0; j < windows->rows; j++)
			if (i != j && top[j] && bottom[j] &&
			    ((top[j] <= top[i] && top[i] <= bottom[j]) ||
			     (top[j] <= bottom[i] && bottom[i] <= bottom[j])))
				return false;
	return true;
}

void isp_stats_restore_config(u32 channel, const struct isp_channel *data, struct isp_attr *attr)
{
	struct isp_af_windows *current_win = &attr->af;
	const struct isp_af_windows *saved;
	void *isp = DrvIsp_GetHandle();
	u32 width, height;
	unsigned int i;

	if (!data || !isp || attr->af_dirty != 1 || channel >= ARRAY_SIZE(saved_windows) ||
	    !(data->cus3a & BIT(4)))
		return;

	saved = &saved_windows[channel];
	width = current_win->width;
	height = current_win->height;
	if ((width < saved->width || height < saved->height) && saved->mode == 1 &&
	    !af_windows_fit(saved, height))
		return;

	*current_win = *saved;
	current_win->width = width;
	current_win->height = height;
	DrvIsp_SetAfROIMode(isp, current_win->mode, current_win->rows);
	for (i = 0; i < ARRAY_SIZE(current_win->window); i++)
		isp_stats_af_window(isp, current_win, i);
}

void isp_stats_match_config(u32 channel, const struct isp_channel *data, struct isp_attr *attr)
{
	if (data && data->opened) {
		attr->af_dirty = 1;
		attr->af.width = attr->in.width;
		attr->af.height = attr->in.height;
	}
}

void isp_stats_configure_3a(u32 channel, struct isp_channel *data, struct isp_attr *attr)
{
	void *isp;

	if (!data || !attr)
		return;

	isp = DrvIsp_GetHandle();
	if (isp && !isp_mid_is_frame_mode(data->mode))
		DrvIsp_AWB_SwitchHwBuffForHdrPipe(isp, 1);
	isp_mid_set_iq_size(channel, data, attr);
	isp_stats_start_3a(channel, attr);
}

static void hdr_awb(void *isp, struct isp_attr *attr, u8 *phase)
{
	u8 enabled;
	u32 source;

	DrvIsp_AWB_GetStatsEnable(isp, &enabled);
	if (enabled) {
		DrvIsp_AWB_StatsEnable(isp, 0);
		return;
	}
	if (*phase == 1) {
		DrvIsp_AWB_StatsEnable(isp, 1);
	} else {
		DrvIsp_AWB_GetSourceSelect(isp, &source);
		source = source == 2 ? 6 : 2;
		DrvIsp_AWB_StatisticConfigHDR(isp, attr, source);
		DrvIsp_AWB_SwitchHwBuffForHdrPipe(isp, source == 6);
	}
	*phase = (*phase + 1) & 1;
}

static void hdr_histogram(void *isp, const struct isp_attr *attr, u8 *phase)
{
	u8 enabled;
	u32 source;

	DrvIsp_Histo_GetStatsEnable(isp, &enabled, 0);
	if (enabled) {
		DrvIsp_Histo_StatsEnable(isp, 0, 0);
		return;
	}
	if (*phase == 1) {
		DrvIsp_Histo_StatsEnable(isp, 1, 0);
	} else {
		DrvIsp_Histo_GetSourceSelect(isp, &source);
		source = source == 3 ? 7 : 3;
		DrvIsp_Histo_StatisticConfigHDR(isp, attr, source);
		DrvIsp_Histo_SwitchHwBuffForHdrPipe(isp, source == 7);
	}
	*phase = (*phase + 1) & 1;
}

void isp_stats_route_hdr_awb(u32 channel, struct isp_channel *data)
{
	void *isp = DrvIsp_GetHandle();
	u32 previous, current_count;

	if (!isp || !data || !data->opened ||
	    !isp_mid_uses_hdr_pipe(data->mode))
		return;

	previous = data->hdr_stats_frame;
	current_count = DrvIsp_GetSensorFrameCount();
	data->hdr_stats_frame = current_count;
	if (previous < current_count) {
		hdr_awb(isp, &data->inout, (u8 *)&data->hdr_awb);
		hdr_histogram(isp, &data->inout, (u8 *)&data->hdr_histogram);
	}
}
