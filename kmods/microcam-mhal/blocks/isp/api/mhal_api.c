/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The upper ISP API: MHalIspApiSet/Get route an id to the lower API, the user 3A or the debug words. */
#include <linux/module.h>
#include <linux/mutex.h>
#include "api.h"

enum {
	API_SKIP_ALGO_SET = BIT(5),
	API_AWB_WARMUP_MAX = 100,
	API_ROOT_PATH_SIZE = 64,
};

typedef int (*isp_api_filter_fn)(u32 dev, u32 ch, u32 id, u32 size, void *data, u32 dir);
static isp_api_filter_fn isp_api_cmd_filter;

/* The ISP's root directory, for the user's tools. */
static int root_path(u32 ch_id, char *path)
{
	const char *root = isp_mid_iq_directory();

	if (!path)
		return -1;
	snprintf(path, API_ROOT_PATH_SIZE, "%s", root ? root : "");
	return 0;
}

static bool is_algo_id(u32 id)
{
	return (id >= 0x1000 && id <= 0x1fff) || (id >= 0x2400 && id <= 0x2dff);
}

static int route_cus3a_set(u32 ch_id, struct isp_channel *ch, u32 id, u32 size, void *data)
{
	switch (id) {
	case ISP_CUS_AE_RESULT:
		return size == sizeof(struct isp_cus_ae_result) ?
			cus3a_ae_apply(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_RESULT:
		return size == sizeof(struct isp_cus_awb_result) ?
			cus3a_awb_apply(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AE_BLOCKS:
		return size == sizeof(u32) ?
			cus3a_ae_grid(ch_id, *(const u32 *)data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_SAMPLE:
		return size == sizeof(struct isp_cus_awb_sample) ?
			cus3a_awb_sampling_set(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_WINDOW: {
		const struct isp_cus_af_window *win = data;

		return size == sizeof(*win) ?
			cus3a_af_window(ch_id, win->x0, win->y0, win->x1, win->y1, win->index) :
			ISP_API_BAD_SIZE;
	}
	case ISP_CUS_AF_FILTER:
		return size == sizeof(struct isp_cus_af_filter) ?
			isp_stats_set_af_filter(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_FILTER_SQ:
		return size == sizeof(struct isp_cus_af_filter_sq) ?
			isp_stats_set_af_square_filter(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_MODE:
		return size == sizeof(struct isp_cus_af_mode) ?
			isp_stats_set_af_roi_mode(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_HIST_WINDOW:
		return size == sizeof(struct isp_cus_stats_window) ?
			isp_stats_set_histogram_windows(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_HDR_RAW:
		return size == sizeof(struct isp_cus_hdr_raw) ?
			(int)isp_dbg_request_hdr(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_SENSOR_I2C:
		return size == sizeof(struct isp_cus_i2c) ?
			cus3a_sensor_write(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_RESULT:
		return size == sizeof(struct isp_cus_af_result) ?
			cus3a_af_apply(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AE_CROP:
		return size == sizeof(struct isp_cus_crop) ?
			cus3a_ae_crop(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_CROP:
		return size == sizeof(struct isp_cus_crop) ?
			cus3a_awb_crop(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_Y:
		return size == sizeof(struct isp_cus_af_y) ?
			isp_stats_set_af_luma_weights(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_SOURCE:
		return size == sizeof(u32) ?
			isp_stats_set_af_source(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_PRE:
		return size == sizeof(struct isp_cus_af_prefilter) ?
			isp_stats_set_af_prefilter(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_Y_MAP:
		return size == sizeof(struct isp_cus_af_y_map) ?
			isp_stats_set_af_luma_map(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_LDG:
		return size == sizeof(struct isp_cus_af_ldg) ?
			isp_stats_set_af_ldg(ch_id, data) : ISP_API_BAD_SIZE;
	case 0x3000:
		ch->ae_debug[1] = *(const u32 *)data;
		return ISP_API_OK;
	case 0x3001:
		ch->awb_debug[4] = *(const u32 *)data;
		return ISP_API_OK;
	case 0x3002:
		ch->awb_settled = min_t(u32, *(const u32 *)data, API_AWB_WARMUP_MAX);
		return ISP_API_OK;
	case 0x3003:
		ch->af_debug = *(const u32 *)data;
		return ISP_API_OK;
	default:
		return ISP_API_UNKNOWN;
	}
}

static int route_cus3a_get(u32 ch_id, struct isp_channel *ch, u32 id, u32 size, void *data)
{
	switch (id) {
	case ISP_CUS_AE_AVG:
		return size == sizeof(struct isp_cus_ae_stats) ?
			cus3a_ae_averages(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_HIST0:
		return size == 256 ?
			cus3a_histogram(ch_id, 0, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_HIST1:
		return size == 256 ?
			cus3a_histogram(ch_id, 1, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AE_INIT:
		return size == sizeof(struct isp_cus_ae_init) ?
			cus3a_ae_limits(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AE_INFO:
		return size == sizeof(struct isp_cus_ae_info) ?
			cus3a_ae_state(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_AVG:
		return size == sizeof(struct isp_cus_awb_stats) ?
			cus3a_awb_averages(ch_id, 0, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_INFO:
		return size == sizeof(struct isp_cus_awb_info) ?
			cus3a_awb_state(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AE_BLOCKS:
		return size == sizeof(u32) ? ISP_API_OK : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_SAMPLE:
		return size == sizeof(struct isp_cus_awb_sample) ?
			cus3a_awb_sampling_get(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_STATS:
		return size == sizeof(struct isp_cus_af_statistics) ?
			isp_api_read_af_grid(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_WINDOW: {
		struct isp_cus_af_window *win = data;

		return size == sizeof(*win) ?
			isp_stats_read_af_windows(ch_id, &win->x0, win->index) : ISP_API_BAD_SIZE;
	}
	case ISP_CUS_AF_FILTER:
		return size == sizeof(struct isp_cus_af_filter) ?
			isp_stats_read_af_filter(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_FILTER_SQ:
		return size == sizeof(struct isp_cus_af_filter_sq) ?
			isp_stats_read_af_square_filter(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_MODE:
		return size == sizeof(struct isp_cus_af_mode) ?
			isp_stats_read_af_roi_mode(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_HIST_WINDOW:
		return size == sizeof(struct isp_cus_stats_window) ?
			isp_stats_read_histogram_windows(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_RESOLUTION:
		return size == sizeof(struct isp_cus_image_resolution) ?
			(int)isp_dbg_capture_size(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_OUT_IMAGE:
		return size == sizeof(struct isp_cus_out_image) ?
			(int)isp_dbg_enable_output_capture(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_OUT_COUNT:
		return size == sizeof(u32) ?
			isp_fmode_capture_count(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_FRAME_INFO:
		return size == sizeof(struct isp_frame_info) ?
			(isp_frame_read_metadata(ch_id, data) ? ISP_API_FAILED : ISP_API_OK) :
			ISP_API_BAD_SIZE;
	case ISP_CUS_SENSOR_I2C:
		return size == sizeof(struct isp_cus_i2c) ?
			cus3a_sensor_read(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AWB_SHORT:
		return size == sizeof(struct isp_cus_awb_stats) ?
			cus3a_awb_averages(ch_id, 1, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_RAW_IMAGE:
		return size == sizeof(struct isp_cus_raw_image) ?
			(int)isp_dbg_request_raw(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_RGBIR_HIST:
		return size == 512 ?
			cus3a_rgbir_histogram(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_INFO:
		return size == sizeof(struct isp_cus_af_info) ?
			isp_api_read_af_state(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AE_CROP:
	case ISP_CUS_AWB_CROP:
		return size == sizeof(struct isp_cus_crop) ? ISP_API_OK : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_Y:
		return size == sizeof(struct isp_cus_af_y) ?
			isp_stats_read_af_luma_weights(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_SOURCE:
		return size == sizeof(u32) ?
			isp_stats_read_af_source(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_PRE:
		return size == sizeof(struct isp_cus_af_prefilter) ?
			isp_stats_read_af_prefilter(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_Y_MAP:
		return size == sizeof(struct isp_cus_af_y_map) ?
			isp_stats_read_af_luma_map(ch_id, data) : ISP_API_BAD_SIZE;
	case ISP_CUS_AF_LDG:
		return size == sizeof(struct isp_cus_af_ldg) ?
			isp_stats_read_af_ldg(ch_id, data) : ISP_API_BAD_SIZE;
	case 0x3000:
		*(u32 *)data = ch->ae_debug[1];
		return ISP_API_OK;
	case 0x3001:
		*(u32 *)data = ch->awb_debug[4];
		return ISP_API_OK;
	case 0x3002:
		*(u32 *)data = ch->awb_settled;
		return ISP_API_OK;
	case 0x3003:
		*(u32 *)data = ch->af_debug;
		return ISP_API_OK;
	default:
		return ISP_API_UNKNOWN;
	}
}

static int isp_api_set(u32 dev, u32 ch_id, u32 id, u32 size, void *data)
{
	struct isp_channel *ch;
	struct iq_ctx *iq;
	int status;

	if (isp_api_cmd_filter) {
		status = isp_api_cmd_filter(dev, ch_id, id, size, data, 0);
		if (status != ISP_API_UNKNOWN)
			return status;
	}

	isp_mid_lock();

	if (id == ISP_CUS_ENABLE) {
		status = size == sizeof(struct isp_cus_3a_enable) ?
			cus3a_enable(ch_id, data) : ISP_API_BAD_SIZE;
		goto out;
	}

	ch = api_channel(ch_id);
	if (!ch) {
		status = ISP_API_NO_HANDLE;
		goto out;
	}
	iq = api_channel_iq(ch);
	if (!iq) {
		status = ISP_API_NO_HANDLE;
		goto out;
	}

	if (is_algo_id(id)) {
		if (!(isp_skip_flags & API_SKIP_ALGO_SET))
			DrvAlgo_IF_ApiSet(id, ch->ae,
					  ch->awb,
					  NULL, iq, size, data);
		status = ISP_API_OK;
	} else {
		status = route_cus3a_set(ch_id, ch, id, size, data);
	}

out:
	isp_mid_unlock();
	return status;
}

static int isp_api_get(u32 dev, u32 ch_id, u32 id, u32 size, void *data)
{
	struct isp_channel *ch;
	struct iq_ctx *iq;
	int status;

	if (isp_api_cmd_filter) {
		status = isp_api_cmd_filter(dev, ch_id, id, size, data, 1);
		if (status != ISP_API_UNKNOWN)
			return status;
	}

	isp_mid_lock();

	if (id == 0x66) {
		status = size == API_ROOT_PATH_SIZE ?
			root_path(ch_id, data) : ISP_API_BAD_SIZE;
		goto out;
	}

	ch = api_channel(ch_id);
	if (!ch) {
		status = ISP_API_NO_HANDLE;
		goto out;
	}
	iq = api_channel_iq(ch);
	if (!iq) {
		status = ISP_API_NO_HANDLE;
		goto out;
	}

	if (is_algo_id(id)) {
		DrvAlgo_IF_ApiGet(id, ch->ae,
				  ch->awb,
				  NULL, iq, size, data);
		status = ISP_API_OK;
	} else {
		status = route_cus3a_get(ch_id, ch, id, size, data);
	}

out:
	isp_mid_unlock();
	return status;
}

int MHalIspApiSet(u32 dev, u32 channel, u32 id, u32 size, void *data)
{
	int status;

	mutex_lock(&isp_mid_mutex);
	status = isp_api_set(dev, channel, id, size, data);
	mutex_unlock(&isp_mid_mutex);
	return status;
}
EXPORT_SYMBOL(MHalIspApiSet);

int MHalIspApiGet(u32 dev, u32 channel, u32 id, u32 size, void *data)
{
	int status;

	mutex_lock(&isp_mid_mutex);
	status = isp_api_get(dev, channel, id, size, data);
	mutex_unlock(&isp_mid_mutex);
	return status;
}
EXPORT_SYMBOL(MHalIspApiGet);
