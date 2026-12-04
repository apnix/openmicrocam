/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_FMODE_H
#define MICROCAM_MHAL_ISP_FMODE_H

#include <linux/string.h>
#include <linux/types.h>
#include "../isp.h"
#include "../mid/channel.h"

#define FMODE_MAX_CHANNELS	32

static inline void *fmode_get_channel(u32 ch_id)
{
	if (ch_id >= FMODE_MAX_CHANNELS)
		return NULL;
	return g_tIspMidHandler.channel[ch_id];
}

static inline bool fmode_ch_open(const struct isp_channel *ch)
{
	return ch && ch->opened != 0;
}

static inline bool fmode_rot_swaps_wh(u32 rot)
{
	return rot == 1 || rot == 3 || rot == 6 || rot == 7;
}

/* Frame context pushed onto g_tIspMidHandler.frame_ring (0x50 bytes). */
struct fmode_frame_ctx {
	u32 channel;
	u32 reserved0;
	u32 fence_id;
	u32 reserved1;
	u32 meta_lo;
	u32 meta_hi;
	u32 reserved2;
	void *stats_buf;
	u32 stats_info[10];
	s32 mload_slot;
	u32 reserved3[2];
};

/* Raw store descriptor passed to CameraRawStore / fmode_raw_store_hw (0x4c bytes). */
struct fmode_raw_store_cfg {
	u32 pitch0;
	u32 pitch1;
	u32 width;
	u32 height;
	u32 fmt;
	u32 bayer;
	u32 addr0;
	u32 addr1;
	u32 comp_en;
	u32 ring_en;
	u32 hw_prec;
	u16 enable;
	u16 reserved0;
	u32 ext_fmt;
	u16 crop_en;
	u16 reserved1;
	u32 crop_x;
	u32 crop_y;
	u32 crop_w;
	u32 crop_h;
	u32 pipe_sel;
};

/* Raw fetch descriptor passed to CameraRawFetch / fmode_raw_fetch_hw (0x2c bytes). */
struct fmode_raw_fetch_cfg {
	u32 pitch;
	u32 width;
	u32 height;
	u32 reserved0;
	u32 fmt;
	u32 bayer;
	u32 yuv_order;
	u32 addr;
	u32 comp_en;
	u32 ring_en;
	u32 hdr_mode;
};

/* Platform OS layer */
extern struct mutex isp_mid_mutex;
int DrvSensorGetShutterInfo(u32 pad, u32 *info);
int DrvSensorGetAEMinMaxGain(u32 pad, u32 *min_gain, u32 *max_gain);
int DrvSensorSetUs(u32 pad, u32 shutter_us);
int DrvSensorSetGain(u32 pad, u32 gain);

/* Internal ISP sibling functions. */
u32 isp_mid_log_mask(void);
u32 isp_mid_miu_boundary(void);
u32 isp_mid_time_now(u32 mode);
int isp_mid_is_frame_mode(u32 mode);
int isp_mid_uses_post_nr3d(u32 mode, u32 hdr);
int isp_mid_sensor_is_bound(s32 sensor);
u32 isp_mid_sensor_to_vif(u32 sensor);
int isp_mid_channel_to_vif(struct isp_channel *ch);
int isp_mid_ext_wdma_is_420(void);
int isp_mid_bits_per_pixel(u32 fmt, u32 prec, u32 input, u32 fbc);
u32 isp_mid_bayer_order(u32 fmt);
u32 isp_mid_yuv_order(u32 fmt);
int isp_dbg_query_dma(struct isp_instance *inst, void *port);
int isp_mid_alloc_dma(u32 dev, const void *ops, const char *name, u32 size,
			 u32 *pa, void **va, u32 *miu, u32 cached);
int isp_mid_free_dma(u32 dev, u32 miu, void *va, u32 size);
void *isp_pool_take(void *pool);
int isp_pool_return(void *pool, void *buf);
u32 isp_pool_buffer_miu(void *buf);
void *isp_pool_buffer_cpu(void *buf);
u32 isp_pool_buffer_size(void *pool);
int isp_frame_use_cmdq(struct cq_iface *cmdq, u32 buf_mode);
void isp_frame_switch_cmdq(u32 mode);
int isp_cmdq_wait_event(struct cq_iface *cmdq, u32 event_id);
int isp_cmdq_next_buffer(struct isp_channel *ch);
int isp_cmdq_end_batch(struct isp_channel *ch);
int isp_index_cmdq_enable(u16 ch_id, struct isp_channel *ch, u32 en);
void isp_frame_mask_isp_input(u32 mode, u32 pipe, u32 mask);
void isp_frame_update_rate(struct isp_channel *ch);
void isp_frame_update_iq(struct isp_channel *ch, void *stats_ptrs, u32 frame_lo);
void isp_stats_configure_3a(u32 ch_id, struct isp_channel *ch, struct isp_attr *attr);
void isp_frame_apply_digital_gain(u32 mode);
void isp_frame_apply_iq_shadow(u32 *args);
void isp_frame_flush_work(void *wq);
int isp_frame_enqueue_work(void *wq, u64 due_frame, void (*fn)(void *), u32 type,
		  const void *data, const char *name, u32 flags);
int isp_frame_run_work(void *wq, u32 arg1, u64 frame, u32 type, u32 arg5);
int isp_frame_queue_sensor_exposure(u8 vif_ch, struct isp_channel *ch, u64 frame, u32 sh_off, u32 gn_off);
int isp_frame_queue_digital_gain(u32 ch_id, struct isp_channel *ch, u64 frame, u32 delay);
int isp_frame_queue_iq_shadow(u32 ch_id, struct isp_channel *ch, u64 frame, u32 delay, u32 half);
void isp_stats_signal_frame(u32 ch_id, u32 arg);


typedef void (*fmode_flush_fn)(void *, u32);

/* fmode internal symbols shared across fmode files and sibling ISP parts. */
void *isp_fmode_ring_init(u32 elem_size, u32 capacity);
void isp_fmode_ring_free(void *ring);
void isp_fmode_ring_flush(void *ring);
s32 isp_fmode_ring_status(void *ring);
s32 isp_fmode_ring_push(void *ring, const void *elem);
s32 isp_fmode_ring_pop(void *ring, void *elem);

void isp_nr3d_config_at_level(u32 level, u32 *count, u32 *cfg);
void isp_mid_dnr_first_frame(u32 level);
void isp_nr3d_enable(u32 level);
u32 isp_nr3d_block_width(u32 dram_id, u32 unused, u32 comp_mode, u32 width);
void isp_nr3d_start(struct isp_channel *ch, struct fmode_dnr_cfg *dnr_cfg, struct isp_attr *inout_cfg, u32 level);
void isp_nr3d_stop(void);
int isp_nr3d_alloc(struct isp_channel *ch, struct fmode_dnr_cfg *dnr_cfg, struct isp_attr *inout_cfg,
			      const void *mem_ops, u32 level);
int isp_nr3d_free(struct isp_channel *ch);

int isp_hdr_alloc(u32 ch_id, void *open_attr, struct isp_channel *ch, struct isp_attr *inout_cfg);
int isp_hdr_free(u32 ch_id, struct isp_channel *ch);
int isp_hdr_start(u32 ch_id, void *open_attr, struct isp_channel *ch, struct isp_attr *inout_cfg);
int isp_hdr_stop(u32 ch_id, struct isp_channel *ch);
int isp_fmode_exposure_hdr_mode(u32 gain_mode, u32 sh_mode,
						  u32 open_mode, u8 *hdr_mode);
int isp_fmode_convert_exposure_values(const void *in, void *out);
int isp_fmode_convert_hdr_exposure(u32 pad, u32 open_mode, struct isp_channel *ch,
					  const u32 *short_sh_info, u32 short_gn_min,
					  u32 short_gn_max);
void isp_fmode_apply_exposure(const u32 *param);
void isp_fmode_queue_exposure(u32 ch_id, struct isp_channel *ch, u64 frame, u32 offset);

int fmode_raw_store_hw(u32 node, struct fmode_raw_store_cfg *cfg);
int fmode_raw_fetch_hw(u32 pipe, struct fmode_raw_fetch_cfg *cfg);
int isp_fmode_capture_size(u32 ch_id, u32 type, u32 *w, u32 *h, u32 *prec);
int isp_fmode_capture_count(u32 ch_id, u32 *count);
int isp_fmode_capture_enable(u32 ch_id, u32 enable, u32 addr, u32 width, u32 height, u32 node);
void isp_fmode_capture_line_hit(void *data, u32 event_arg);

int isp_fmode_bypass_pipe(u32 ch_id, struct isp_channel *ch, u32 meta_lo, u32 meta_hi);
int isp_fmode_activate_pipe(u32 ch_id, struct isp_channel *ch, u32 meta_lo, u32 meta_hi);
int isp_fmode_switch_context(u32 ch_id, u32 unused, u32 meta_lo, u32 meta_hi);
int isp_fmode_process_iq(u32 ch_id, struct isp_channel *ch, u32 force_ae, u32 force_flag);
void isp_fmode_frame_done(struct isp_channel *ch_hint, u32 event_arg);
int isp_fmode_configure_ir_port(struct isp_instance *instance, const struct isp_dma_port *port);
int isp_fmode_submit_yuv422(struct isp_instance *instance, struct cq_iface *cmdq,
			     const struct isp_process_desc *desc);
int isp_fmode_submit_bayer(struct isp_instance *instance, struct cq_iface *cmdq,
			    const struct isp_process_desc *desc);

#endif
