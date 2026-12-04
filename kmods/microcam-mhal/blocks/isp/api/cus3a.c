/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* User-space 3A exchange, statistics/window adaptors, sensor I2C and metadata. */
#include <linux/module.h>
#include <linux/mutex.h>
#include "../stats/stats.h"
#include "api.h"

enum {
	API_CUS3A_AE = BIT(1),
	API_CUS3A_AWB = BIT(3),
	API_CUS3A_AF = BIT(4),
	API_BYP_AE = BIT(0),
	API_BYP_AWB = BIT(1),
	API_BYP_AF = BIT(2),
	API_META_AF_BYTES = 0x1b00,
	API_AF_WIN_COUNT = 16,
	API_AF_COORD_LIMIT = 1023,
	API_AE_INIT_SHUTTER = 300,
	API_AE_INIT_IGAIN = 1024,
	API_AE_INIT_IGAIN_MAX = 0x3fff,
	API_AE_INIT_APERTURE = 18,
	API_AE_INIT_FPS = 30,
	API_CTRL_DGAIN = BIT(0),	/* ctrl's low IQ bit: the digital gain follows each AE result */
	API_FREEZE = 0xdb,		/* debug_freeze's value that freezes the shadow apply */
};

/* Packed header laid out at the front of the VPE metadata buffer. */
struct api_vpe_meta {
	u16 header_tag;
	u16 reserved;
	u32 af_roi_mode;
	u16 af_h_blocks;
	u16 af_v_blocks;
	u32 af_windows[API_AF_WIN_COUNT][4];
	u8 af_stats[API_META_AF_BYTES];
};

void isp_api_set_3a_bypass(u32 mask, u32 enable)
{
	if (enable)
		isp_cus3a_bypass |= mask;
	else
		isp_cus3a_bypass &= ~mask;
}

int isp_api_get_custom_3a_status(u32 ch_id, struct isp_cus_3a_enable *out)
{
	struct isp_channel *ch = api_channel(ch_id);
	u32 bits;

	if (!ch || !out)
		return -1;
	bits = ch->cus3a;
	out->ae = !!(bits & API_CUS3A_AE);
	out->awb = !!(bits & API_CUS3A_AWB);
	out->af = !!(bits & API_CUS3A_AF);
	return 0;
}

/* Only the user's three bits change; one the debug bypass holds stays off, and no request turns all off. */
int cus3a_enable(u32 ch_id, const struct isp_cus_3a_enable *en)
{
	u32 *flags, on = 0;

	if (ch_id >= ARRAY_SIZE(g_tIspMidHandler.cus3a))
		return ISP_API_FAILED;
	if (en) {
		if (en->ae && !(isp_cus3a_bypass & API_BYP_AE))
			on |= API_CUS3A_AE;
		if (en->awb && !(isp_cus3a_bypass & API_BYP_AWB))
			on |= API_CUS3A_AWB;
		if (en->af && !(isp_cus3a_bypass & API_BYP_AF))
			on |= API_CUS3A_AF;
	}
	flags = &g_tIspMidHandler.cus3a[ch_id];
	*flags = (*flags & ~(API_CUS3A_AE | API_CUS3A_AWB | API_CUS3A_AF)) | on;
	isp_mid_enable_channel_3a(ch_id, *flags);
	return ISP_API_OK;
}

static void fetch_exposure_bounds(u32 vif, u32 *step, u32 *sh_min, u32 *sh_max,
				  u32 *gn_min, u32 *gn_max)
{
	u32 sh[4] = { 0 };

	DrvSensorGetShutterInfo(vif, sh);
	DrvSensorGetAEMinMaxGain(vif, gn_min, gn_max);
	*step = sh[3];
	*sh_min = sh[2] / 1000U;
	*sh_max = sh[1] / 1000U;
}

int cus3a_ae_limits(u32 ch_id, struct isp_cus_ae_init *out)
{
	struct isp_channel *ch = api_channel(ch_id);
	u32 sensor, vif, planes = 0;

	if (!ch || !out)
		return ISP_API_FAILED;
	if (!(ch->ctrl & ISP_CTRL_AE))
		return ISP_API_OK;

	sensor = ch->sensor;
	vif = isp_mid_sensor_to_vif(sensor);
	DrvSensorGetPlaneMode(sensor, &planes);

	out->size = sizeof(*out);
	memset(out->sensor_id, 0, sizeof(out->sensor_id));
	out->shutter = API_AE_INIT_SHUTTER;
	out->isp_gain = API_AE_INIT_IGAIN;
	out->isp_gain_max = API_AE_INIT_IGAIN_MAX;
	out->aperture = API_AE_INIT_APERTURE;
	out->fps = API_AE_INIT_FPS;
	out->blocks_x = ch->inout.ae.blocks_x;
	out->blocks_y = ch->inout.ae.blocks_y;

	fetch_exposure_bounds(vif, &out->short_shutter_step, &out->short_shutter_min,
			      &out->short_shutter_max, &out->short_sensor_gain_min,
			      &out->short_sensor_gain_max);
	if (planes) {
		u32 long_vif = vif + DrvIsp_Vif_GetHdrChOffset();

		fetch_exposure_bounds(long_vif, &out->shutter_step, &out->shutter_min,
				      &out->shutter_max, &out->sensor_gain_min,
				      &out->sensor_gain_max);
	} else {
		out->shutter_step = out->short_shutter_step;
		out->shutter_min = out->short_shutter_min;
		out->shutter_max = out->short_shutter_max;
		out->sensor_gain_min = out->short_sensor_gain_min;
		out->sensor_gain_max = out->short_sensor_gain_max;
	}
	out->sensor_gain = out->sensor_gain_max;
	return ISP_API_OK;
}

int cus3a_ae_state(u32 ch_id, struct isp_cus_ae_info *out)
{
	struct isp_channel *ch = api_channel(ch_id);
	u32 fps = 0;
	u8 hdr = 0;

	if (!ch || !out)
		return ISP_API_FAILED;
	if (!(ch->ctrl & ISP_CTRL_AE))
		return ISP_API_OK;

	DrvSensorGetFPS(ch->sensor, &fps);
	isp_fmode_exposure_hdr_mode(ch->plane.gain_ctrl_num, ch->plane.shutter_ctrl_num,
						     (u8)ch->mode, &hdr);
	out->hist1 = 0;
	out->hist2 = 0;
	out->blocks_x = ch->inout.ae.blocks_x;
	out->blocks_y = ch->inout.ae.blocks_y;
	out->averages = 0;
	out->long_exp = ch->ae_out.long_exp;
	out->short_exp = ch->ae_out.short_exp;
	out->previous_avg_y = ch->ae_out.avg_y;
	out->hdr = hdr;
	out->aperture = ch->ae_out.aperture;
	out->fps = fps;
	out->previous_weight_y = ch->ae_out.current_y;
	return ISP_API_OK;
}

/* The user's AE result becomes the channel's, as the in-kernel AE leaves its own. */
static void take_ae_result(struct isp_channel *ch, const struct isp_cus_ae_result *in)
{
	struct isp_ae_out *out = &ch->ae_out;
	u32 avg = in->avg_y * 10U;

	out->change = in->change;
	out->long_exp = in->long_exp;
	out->short_exp = in->short_exp;
	out->bv = in->bv;
	out->current_y = in->weight_y;
	out->avg_y = avg;
	out->weight_y_short = avg;
	out->avg_y_short = avg;
	out->stable = 0;
	out->limit = 0;
	out->deband_fps = in->deband_fps;
	out->aperture = (u16)in->aperture;
	out->hist_max = 0;
	ch->cus3a_taken = 1;
}

/*
 * The real-time path queues the result for the frames ahead, as the frame-end AE does. A channel closed
 * while a queue was filled fails the call.
 */
static int queue_ae_result(u32 ch_id, struct isp_channel *ch, u8 vif)
{
	u64 frame = ch->frame;

	if (ch->ae_out.change) {
		isp_frame_queue_sensor_exposure(vif, ch, frame, ch->shutter_offset, ch->gain_offset);
		if (!ch->opened)
			return ISP_API_FAILED;
	}
	isp_frame_refresh_iq_gains(ch);
	if ((ch->ctrl & API_CTRL_DGAIN) && ch->debug_freeze != API_FREEZE) {
		isp_frame_queue_digital_gain(ch_id, ch, frame, ch->dgain_offset);
		if (!ch->opened)
			return ISP_API_FAILED;
	}
	isp_frame_run_work(&ch->work, 0, frame, 1, 1);
	isp_frame_notify_sensor_ae(vif, ch, 1);
	return ISP_API_OK;
}

int cus3a_ae_apply(u32 ch_id, const struct isp_cus_ae_result *in)
{
	struct isp_channel *ch = api_channel(ch_id);
	u8 vif;

	if (!ch || !in)
		return ISP_API_FAILED;
	if (!(ch->ctrl & ISP_CTRL_AE) || !(ch->cus3a & API_CUS3A_AE))
		return ISP_API_OK;

	vif = (u8)isp_mid_sensor_to_vif(ch->sensor);
	if (in->change) {
		take_ae_result(ch, in);
		isp_frame_compensate_sensor_exposure(vif, ch);
	}
	if (isp_mid_is_frame_mode(ch->mode)) {
		isp_fmode_process_iq(ch_id, ch, 1, 0);
		return ISP_API_OK;
	}
	return queue_ae_result(ch_id, ch, vif);
}

int cus3a_awb_state(u32 ch_id, struct isp_cus_awb_info *out)
{
	struct isp_channel *ch = api_channel(ch_id);

	if (!ch || !out)
		return ISP_API_FAILED;
	if (!(ch->ctrl & ISP_CTRL_AWB))
		return ISP_API_OK;

	out->blocks_x = ch->inout.awb.blocks_x;
	out->blocks_y = ch->inout.awb.blocks_y;
	out->r = ch->awb_out.gains[0];
	out->g = ch->awb_out.gains[1];
	out->b = ch->awb_out.gains[3];
	out->hdr = (u8)isp_mid_uses_hdr_pipe(ch->mode);
	out->bv = ch->ae_out.bv;
	out->weight_y = ch->ae_out.current_y;
	return ISP_API_OK;
}

int cus3a_awb_apply(u32 ch_id, const struct isp_cus_awb_result *in)
{
	struct isp_channel *ch = api_channel(ch_id);

	if (!ch || !in)
		return ISP_API_FAILED;
	if (!(ch->ctrl & ISP_CTRL_AWB) || !(ch->cus3a & API_CUS3A_AWB) || !in->change)
		return ISP_API_OK;

	ch->awb_out.gains[0] = (u16)in->r;
	ch->awb_out.gains[1] = (u16)in->g;
	ch->awb_out.gains[2] = (u16)in->g;
	ch->awb_out.gains[3] = (u16)in->b;
	ch->awb_out.ct = (u16)in->ct;
	ch->cus3a_taken = 1;
	return ISP_API_OK;
}

/* Also read by the statistics device's AF record. */
int isp_api_read_af_state(u32 ch_id, struct isp_cus_af_info *out)
{
	struct isp_channel *ch = api_channel(ch_id);
	u32 vif, cur = 0, lo = 0, hi = 0;

	if (!ch || !out)
		return ISP_API_FAILED;

	vif = isp_mid_sensor_to_vif(ch->sensor);
	if (DrvVcmGetMinMaxPos(vif, &lo, &hi) || DrvVcmGetCurPos(vif, &cur))
		return ISP_API_FAILED;

	out->minimum = lo;
	out->maximum = hi;
	out->current_pos = cur;
	return 0;
}

int cus3a_af_apply(u32 ch_id, const struct isp_cus_af_result *in)
{
	struct isp_channel *ch = api_channel(ch_id);
	u32 vif;

	if (!ch || !in)
		return ISP_API_FAILED;
	if (!(ch->cus3a & API_CUS3A_AF))
		return 0;

	if (in->change) {
		vif = isp_mid_sensor_to_vif(ch->sensor);
		DrvVcmSetPos(vif, in->next_pos);
	}
	return 0;
}

int cus3a_sensor_read(u32 ch_id, struct api_i2c_req *req)
{
	struct isp_channel *ch = api_channel(ch_id);
	struct api_i2c_req local;
	u32 sensor;

	if (!ch || !req)
		return ISP_API_FAILED;
	sensor = ch->sensor;
	if (!isp_mid_sensor_is_bound(sensor))
		return ISP_API_FAILED;

	local = *req;
	DrvSensorI2cRead(sensor, &local);
	req->val = local.val;
	return ISP_API_OK;
}

int cus3a_sensor_write(u32 ch_id, const struct api_i2c_req *req)
{
	struct isp_channel *ch = api_channel(ch_id);
	struct api_i2c_req local;
	u32 sensor;

	if (!ch || !req)
		return ISP_API_FAILED;
	sensor = ch->sensor;
	if (!isp_mid_sensor_is_bound(sensor))
		return ISP_API_FAILED;

	local = *req;
	DrvSensorI2cWrite(sensor, &local);
	return ISP_API_OK;
}

static void pack_af_metadata(u32 ch_id, struct isp_channel *ch, struct api_vpe_meta *meta)
{
	struct isp_cus_af_mode roi = { 0 };
	const void *af_area = ((const void *)ch->stats.region[STAT_AF]);
	unsigned int i;

	if (af_area)
		memcpy(meta->af_stats, af_area, sizeof(meta->af_stats));
	for (i = 0; i < API_AF_WIN_COUNT; i++)
		isp_stats_read_af_windows(ch_id, meta->af_windows[i], i);
	isp_stats_read_af_roi_mode(ch_id, &roi);
	meta->header_tag = 0;
	meta->af_roi_mode = roi.mode;
	meta->af_h_blocks = API_AF_WIN_COUNT;
	meta->af_v_blocks = (u16)roi.vertical_blocks;
}

int CameraIspAssignMetadataBuffer(u32 ch_id, void *data)
{
	struct isp_channel *ch = api_channel(ch_id);

	if (!ch || !data)
		return -1;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	pack_af_metadata(ch_id, ch, data);
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return 0;
}
EXPORT_SYMBOL(CameraIspAssignMetadataBuffer);

int MHalVpeIspAssignMetadataBuffer(struct isp_instance *instance, void *data)
{
	int status;

	if (!instance || !data)
		return 0;

	mutex_lock(&isp_mid_mutex);
	status = CameraIspAssignMetadataBuffer(instance->channel, data);
	mutex_unlock(&isp_mid_mutex);
	return status == 0;
}
EXPORT_SYMBOL(MHalVpeIspAssignMetadataBuffer);

/* Statistics: 0 when the frame's copy had data, else ISP_API_FAILED. */
int cus3a_ae_averages(u32 ch_id, struct isp_cus_ae_stats *out)
{
	return isp_stats_read_ae(ch_id, 0, sizeof(out->block), out->block, &out->blocks_x, &out->blocks_y) ?
		ISP_API_OK : ISP_API_FAILED;
}

int cus3a_awb_averages(u32 ch_id, u32 plane, struct isp_cus_awb_stats *out)
{
	return isp_stats_read_awb(ch_id, plane, sizeof(out->block), out->block, &out->blocks_x, &out->blocks_y) ?
		ISP_API_OK : ISP_API_FAILED;
}

int cus3a_histogram(u32 ch_id, u32 window, void *out)
{
	return isp_stats_read_histogram(ch_id, window, 256, out) ? ISP_API_OK : ISP_API_FAILED;
}

int cus3a_rgbir_histogram(u32 ch_id, void *out)
{
	return isp_stats_read_rgbir_histogram(ch_id, 512, out) ? ISP_API_OK : ISP_API_FAILED;
}

/* The statistics device reads the same records through the same reader. */
int isp_api_read_af_grid(u32 ch_id, struct isp_cus_af_statistics *out)
{
	isp_stats_read_af(ch_id, out);
	return ISP_API_OK;
}

int cus3a_ae_grid(u32 ch_id, u32 mode)
{
	static const struct { u16 cols, rows; } grid_modes[] = {
		{ 16, 24 }, { 32, 24 }, { 64, 48 }, { 64, 45 },
		{ 128, 80 }, { 128, 90 }, { 32, 32 },
	};

	if (mode >= ARRAY_SIZE(grid_modes))
		return -1;
	return isp_stats_set_ae_grid(ch_id, grid_modes[mode].cols, grid_modes[mode].rows);
}

int cus3a_ae_crop(u32 ch_id, const struct isp_cus_crop *crop)
{
	u32 rect[4] = { crop->x, crop->y, crop->height, crop->width };

	return isp_stats_set_ae_bounds(ch_id, rect);
}

int cus3a_awb_crop(u32 ch_id, const struct isp_cus_crop *crop)
{
	u32 rect[4] = { crop->x, crop->y, crop->height, crop->width };

	return isp_stats_set_awb_bounds(ch_id, rect);
}

int cus3a_awb_sampling_set(u32 ch_id, const struct isp_cus_awb_sample *sample)
{
	return isp_stats_set_awb_grid(ch_id, sample->blocks_x, sample->blocks_y, (u8)sample->ratio);
}

/* Always 0, as the read of the AWB grid cannot fail for the caller. */
int cus3a_awb_sampling_get(u32 ch_id, struct isp_cus_awb_sample *sample)
{
	u32 cols = 0, rows = 0;
	u8 ratio = 0;

	if (sample) {
		isp_stats_read_awb_grid(ch_id, &cols, &rows, &ratio);
		sample->blocks_x = cols;
		sample->blocks_y = rows;
		sample->ratio = ratio;
	}
	return ISP_API_OK;
}

int cus3a_af_window(u32 ch_id, u32 x0, u32 y0, u32 x1, u32 y1, u32 index)
{
	u32 clamped[4] = {
		min_t(u32, x0, API_AF_COORD_LIMIT),
		min_t(u32, y0, API_AF_COORD_LIMIT),
		min_t(u32, x1, API_AF_COORD_LIMIT),
		min_t(u32, y1, API_AF_COORD_LIMIT),
	};

	if (clamped[2] <= clamped[0] || clamped[3] <= clamped[1])
		return ISP_API_BAD_PARAM;

	return isp_stats_set_af_windows(ch_id, clamped, index);
}
