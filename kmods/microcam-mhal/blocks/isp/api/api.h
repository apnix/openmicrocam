/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_API_H
#define MICROCAM_MHAL_ISP_API_H

#include <linux/kernel.h>
#include <linux/string.h>

#include "../isp.h"
#include "../mid/channel.h"

/* API status codes returned on the ISP control boundary. */
enum isp_api_status {
	ISP_API_OK = 0,
	ISP_API_FAILED = 5,
	ISP_API_NO_HANDLE = 6,
	ISP_API_BAD_PARAM = 7,
	ISP_API_BAD_ARG = 12,
	ISP_API_BAD_SIZE = 14,
	ISP_API_UNKNOWN = 15,
};

/* Shared global state owned by mid and frame. */
extern struct mutex isp_mid_mutex;


/* Channel lookup helper. */
static inline void *api_channel(u32 id)
{
	return id < ARRAY_SIZE(g_tIspMidHandler.channel) ? g_tIspMidHandler.channel[id] : NULL;
}

static inline struct iq_ctx *api_channel_iq(struct isp_channel *ch)
{
	return ch->iq[ch->iq_slot].ctx;
}

/* Kernel / CamOS helpers. */
int isp_mid_lock(void);
int isp_mid_unlock(void);
int isp_mid_enable_channel_3a(u32 ch, u32 mask);
u32 isp_mid_sensor_to_vif(u32 sensor);
int isp_mid_is_frame_mode(u32 mode);
int isp_mid_sensor_is_bound(u32 sensor);
const char *isp_mid_iq_directory(void);

/* Sibling frame / fmode helpers. */
void isp_frame_compensate_sensor_exposure(u32 vif, struct isp_channel *ch);
int isp_frame_queue_sensor_exposure(u8 vif, struct isp_channel *ch, u64 frame, u32 shutter, u32 gain);
void isp_frame_refresh_iq_gains(struct isp_channel *ch);
int isp_frame_queue_digital_gain(u32 id, struct isp_channel *ch, u64 frame, u32 delay);
int isp_frame_run_work(void *queue, u32 unused, u64 due, u32 types, u32 replay);
void isp_frame_notify_sensor_ae(u32 vif, struct isp_channel *ch, u32 status);
int isp_fmode_process_iq(u32 id, struct isp_channel *ch, u32 force_ae, u32 force_flag);
int isp_fmode_exposure_hdr_mode(u32 gain_mode, u32 sh_mode, u32 mode, u8 *out);
int isp_fmode_capture_count(u32 id, u32 *count);

/* Sibling stats helpers. */
int isp_stats_set_ae_grid(u32 ch, u32 cols, u32 rows);
int isp_stats_set_awb_grid(u32 ch, u32 cols, u32 rows, u8 ratio);
int isp_stats_read_awb_grid(u32 ch, u32 *cols, u32 *rows, u8 *ratio);
int isp_stats_set_ae_bounds(u32 ch, const u32 *rect);
int isp_stats_set_awb_bounds(u32 ch, const u32 *rect);
int isp_stats_set_af_windows(u32 ch, const u32 *coords, u32 index);
int isp_stats_read_af_windows(u32 ch, u32 *coords, u32 index);
int isp_stats_set_af_filter(u32 ch, const void *value);
int isp_stats_read_af_filter(u32 ch, void *value);
int isp_stats_set_af_square_filter(u32 ch, const void *value);
int isp_stats_read_af_square_filter(u32 ch, void *value);
int isp_stats_set_af_roi_mode(u32 ch, const struct isp_cus_af_mode *mode);
int isp_stats_read_af_roi_mode(u32 ch, struct isp_cus_af_mode *mode);
int isp_stats_set_histogram_windows(u32 ch, const u16 *window);
int isp_stats_read_histogram_windows(u32 ch, u16 *window);
int isp_stats_set_af_luma_weights(u32 ch, const void *value);
int isp_stats_read_af_luma_weights(u32 ch, void *value);
int isp_stats_set_af_source(u32 ch, const u32 *source);
int isp_stats_read_af_source(u32 ch, u32 *source);
int isp_stats_set_af_prefilter(u32 ch, const void *value);
int isp_stats_read_af_prefilter(u32 ch, void *value);
int isp_stats_set_af_luma_map(u32 ch, const void *value);
int isp_stats_read_af_luma_map(u32 ch, void *value);
int isp_stats_set_af_ldg(u32 ch, const void *value);
int isp_stats_read_af_ldg(u32 ch, void *value);

/* Sibling dbg helpers. */
u32 isp_dbg_capture_size(u32 ch, void *out);
u32 isp_dbg_request_raw(u32 ch, const u32 *req);
u32 isp_dbg_enable_output_capture(u32 ch, const u32 *req);
u32 isp_dbg_request_hdr(u32 ch, const u32 *req);

/* Sensor / VCM helpers. */
struct api_i2c_req {
	u32 slave, reg_bytes, val_bytes, speed, reg, val;
};
int DrvSensorGetPlaneMode(u32 pad, u32 *mode);
int DrvSensorGetShutterInfo(u32 chn, u32 *info);
int DrvSensorGetAEMinMaxGain(u32 chn, u32 *min_gain, u32 *max_gain);
int DrvSensorGetFPS(u32 pad, u32 *fps);
int DrvSensorI2cRead(u32 pad, struct api_i2c_req *req);
int DrvSensorI2cWrite(u32 pad, struct api_i2c_req *req);
int DrvVcmGetCurPos(u32 chn, u32 *pos);
int DrvVcmGetMinMaxPos(u32 chn, u32 *min_pos, u32 *max_pos);
int DrvVcmSetPos(u32 chn, u32 pos);

/* 3A API handlers (defined in blocks/isp/3a). */
int ae_api_get_weighted_luma(struct isp_ae *ae, void *data);
int ae_api_read_exposure(struct isp_ae *ae, void *data);
int ae_api_get_day_night_state(struct isp_ae *ae, void *data);
int ae_api_set_ev_bias(struct isp_ae *ae, void *data);
int ae_api_get_ev_bias(struct isp_ae *ae, void *data);
int ae_api_set_mode(struct isp_ae *ae, void *data);
int ae_api_get_mode(struct isp_ae *ae, void *data);
int ae_api_set_manual_long(struct isp_ae *ae, void *data);
int ae_api_get_manual_long(struct isp_ae *ae, void *data);
int ae_api_set_run_state(struct isp_ae *ae, void *data);
int ae_api_get_run_state(struct isp_ae *ae, void *data);
int ae_api_set_target(struct isp_ae *ae, void *data);
int ae_api_get_target(struct isp_ae *ae, void *data);
int ae_api_set_convergence(struct isp_ae *ae, void *data);
int ae_api_get_convergence(struct isp_ae *ae, void *data);
int ae_api_set_limits(struct isp_ae *ae, void *data);
int ae_api_get_limits(struct isp_ae *ae, void *data);
int ae_api_set_exposure_table(struct isp_ae *ae, void *data);
int ae_api_get_exposure_table(struct isp_ae *ae, void *data);
int ae_api_set_short_exposure_table(struct isp_ae *ae, void *data);
int ae_api_get_short_exposure_table(struct isp_ae *ae, void *data);
int ae_api_set_weight_mode(struct isp_ae *ae, void *data);
int ae_api_get_weight_mode(struct isp_ae *ae, void *data);
int ae_api_set_weights(struct isp_ae *ae, void *data);
int ae_api_get_weights(struct isp_ae *ae, void *data);
int ae_api_get_flicker_mode(struct isp_ae *ae, void *data);
int ae_api_set_strategy(struct isp_ae *ae, void *data);
int ae_api_get_strategy(struct isp_ae *ae, void *data);
int ae_api_set_rgbir(struct isp_ae *ae, void *data);
int ae_api_get_rgbir(struct isp_ae *ae, void *data);
int ae_api_set_hdr(struct isp_ae *ae, void *data);
int ae_api_get_hdr(struct isp_ae *ae, void *data);
int ae_api_set_manual_short(struct isp_ae *ae, void *data);
int ae_api_get_manual_short(struct isp_ae *ae, void *data);
int ae_api_set_flicker_ranges(struct isp_ae *ae, void *data);
int ae_api_get_flicker_ranges(struct isp_ae *ae, void *data);
int ae_api_get_flicker_state(struct isp_ae *ae, void *data);
int ae_api_set_stabilizer(struct isp_ae *ae, void *data);
int ae_api_get_stabilizer(struct isp_ae *ae, void *data);
int ae_api_set_strategy_extra(struct isp_ae *ae, void *data);
int ae_api_get_strategy_extra(struct isp_ae *ae, void *data);
int ae_api_get_strategy_state(struct isp_ae *ae, void *data);
int ae_api_set_day_night(struct isp_ae *ae, void *data);
int ae_api_get_day_night(struct isp_ae *ae, void *data);

int awb_api_read_state(struct isp_awb *awb, void *data);
int awb_api_set_attributes(struct isp_awb *awb, void *data);
int awb_api_get_attributes(struct isp_awb *awb, void *data);
int awb_api_set_extra_lights(struct isp_awb *awb, void *data);
int awb_api_get_extra_lights(struct isp_awb *awb, void *data);
int awb_api_set_multi_light(struct isp_awb *awb, void *data);
int awb_api_get_multi_light(struct isp_awb *awb, void *data);
int awb_api_set_manual_ct(struct isp_awb *awb, void *data);
int awb_api_get_manual_ct(struct isp_awb *awb, void *data);
int awb_api_set_day_night(struct isp_awb *awb, void *data);
int awb_api_get_day_night(struct isp_awb *awb, void *data);
int awb_api_set_stabilizer(struct isp_awb *awb, void *data);
int awb_api_get_stabilizer(struct isp_awb *awb, void *data);
int awb_api_get_day_night_state(struct isp_awb *awb, void *data);
int awb_api_set_golden_area(struct isp_awb *awb, void *data);
int awb_api_get_golden_area(struct isp_awb *awb, void *data);
int awb_api_get_ct_grid(struct isp_awb *awb, void *data);
int awb_api_get_sensor_grid(struct isp_awb *awb, void *data);
int awb_api_get_light_areas(struct isp_awb *awb, void *data);
int awb_apply_calibration(struct isp_awb *awb, void *data);

/* The IQ's part (iq_handlers.c). */
int iq_api_call(u32 id, struct iq_ctx *iq, u32 size, void *data, bool get);
int iq_calibrate(u32 id, struct iq_ctx *iq, void *data);

/* The user 3A, the statistics and the windows (cus3a.c); each returns an API status. */
void isp_api_set_3a_bypass(u32 mask, u32 enable);
int isp_api_get_custom_3a_status(u32 ch, struct isp_cus_3a_enable *out);
int isp_frame_read_metadata(u32 ch, struct isp_frame_info *info);
int isp_api_read_af_state(u32 ch, struct isp_cus_af_info *out);
int isp_api_read_af_grid(u32 ch, struct isp_cus_af_statistics *out);
int cus3a_enable(u32 ch, const struct isp_cus_3a_enable *en);
int cus3a_ae_limits(u32 ch, struct isp_cus_ae_init *out);
int cus3a_ae_state(u32 ch, struct isp_cus_ae_info *out);
int cus3a_ae_apply(u32 ch, const struct isp_cus_ae_result *in);
int cus3a_awb_state(u32 ch, struct isp_cus_awb_info *out);
int cus3a_awb_apply(u32 ch, const struct isp_cus_awb_result *in);
int cus3a_af_apply(u32 ch, const struct isp_cus_af_result *in);
int cus3a_sensor_read(u32 ch, struct api_i2c_req *req);
int cus3a_sensor_write(u32 ch, const struct api_i2c_req *req);
int cus3a_ae_averages(u32 ch, struct isp_cus_ae_stats *out);
int cus3a_awb_averages(u32 ch, u32 plane, struct isp_cus_awb_stats *out);
int cus3a_histogram(u32 ch, u32 window, void *out);
int cus3a_rgbir_histogram(u32 ch, void *out);
int cus3a_ae_grid(u32 ch, u32 mode);
int cus3a_ae_crop(u32 ch, const struct isp_cus_crop *crop);
int cus3a_awb_crop(u32 ch, const struct isp_cus_crop *crop);
int cus3a_awb_sampling_set(u32 ch, const struct isp_cus_awb_sample *sample);
int cus3a_awb_sampling_get(u32 ch, struct isp_cus_awb_sample *sample);
int cus3a_af_window(u32 ch, u32 x0, u32 y0, u32 x1, u32 y1, u32 index);

/* fe.c */
void isp_stats_add_event_device(void);
void isp_stats_signal_frame(u32 channel);
void isp_stats_signal_ready(u32 channel, u32 algo, u32 on);
void isp_stats_reopen_events(u32 channel);

#endif
