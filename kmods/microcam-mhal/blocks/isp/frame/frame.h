/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_ISP_FRAME_H
#define MICROCAM_ISP_FRAME_H

#include <linux/kernel.h>
#include "../hal/hal.h"
#include "../mid/channel.h"

/* A field of an IQ slot or an algorithm's record, reached by its offset. */
#define AT(rec, off, type) (*(type *)((u8 *)(rec) + (off)))
#define AT_PTR(rec, off) ((void *)((u8 *)(rec) + (off)))

enum {
	CUS_AE = 0x2, CUS_AWB = 0x8, CUS_AF = 0x10,
	WORK_SENSOR = 1, WORK_ISP = 2,
};

static inline struct index_mode *index_state(struct isp_channel *ch)
{
	BUILD_BUG_ON(offsetof(struct index_mode, starts) != 0x24);
	return &ch->index;
}

extern struct mutex isp_mid_mutex;

static inline void *frame_channel(const struct isp_mid_abi *mid, u32 id)
{
	return id < ARRAY_SIZE(mid->channel) ? mid->channel[id] : NULL;
}

static inline bool frame_channel_open(struct isp_channel *ch)
{
	return ch && ch->opened;
}

int isp_mid_is_frame_mode(u32 mode);
u32 isp_mid_yuv_pipe(struct isp_channel *ch);
int isp_mid_uses_post_nr3d(u32 mode, u32 hdr);
u32 isp_mid_sensor_to_vif(u32 sensor);
int isp_mid_channel_to_vif(struct isp_channel *ch);
u32 isp_mid_time_now(u32 mode);
void isp_stats_route_hdr_awb(u32 id, struct isp_channel *ch);
void isp_fmode_frame_done(struct isp_channel *ch, u32 event);
void isp_stats_signal_frame(u32 id, u32 type);
void isp_fmode_ring_flush(void *ring);
void IspDriverThreadWqFlush(void);
u32 isp_mid_miu_boundary(void);
void *isp_mid_riu_base(void);
int isp_mid_alloc_dma(u32 dev, const struct isp_mem_ops *ops, const char *name,
			 u32 size, u32 *pa, void **va, u32 *miu, u32 cached);
int isp_mid_free_dma(u32 dev, u32 miu, void *va, u32 size);
void *isp_pool_create(u32 count, u32 size, u32 pa, void *va, u32 miu);
void isp_pool_destroy(void *pool);
void *isp_pool_take(void *pool);
int isp_pool_return(void *pool, void *item);
void *isp_pool_buffer_cpu(void *item);

int DrvSensorTryGain(u32 ch, u32 gain);
int DrvSensorTryShutter(u32 ch, u32 shutter);
int DrvSensorSetGain(u32 ch, u32 gain);
int DrvSensorSetUs(u32 ch, u32 shutter);
int DrvSensorAeNotify(u32 ch, u32 status);
int DrvSensorGetFPS(u32 ch, u32 *fps);

typedef void (*frame_work_fn)(void *args);
#define FRAME_WORK_BYTES 0x44

int isp_frame_enqueue_work(void *queue, u64 due, frame_work_fn fn, u32 type,
		  const void *args, const char *name, u32 flags);
int isp_frame_run_work(void *queue, u32 unused, u64 due, u32 types, u32 replay);
void isp_frame_sensor_done(struct isp_mid_abi *mid, u32 sensor, u32 event);

extern u16 isp_frame_batch_fence;
extern u32 isp_frame_fence_misses;

void isp_frame_switch_cmdq(u32 mode);
struct cq_iface *isp_frame_use_cmdq(struct cq_iface *cmdq, u32 batch);
int isp_cmdq_alloc_buffer(const struct isp_open_attr *attr, struct isp_channel *ch);
int isp_cmdq_free_buffer(struct isp_channel *ch);
int isp_cmdq_next_buffer(struct isp_channel *ch);
int isp_cmdq_end_batch(struct isp_channel *ch);
int isp_cmdq_reset_buffer(void);
int isp_cmdq_acquire(void);
void isp_cmdq_release(void);
int isp_index_cmdq_start(const struct isp_mem_ops *ops, struct isp_channel *ch);
int isp_index_cmdq_stop(struct isp_channel *ch);
int isp_index_cmdq_write_mask(struct isp_channel *ch, u32 addr, u16 value, u16 mask);
void isp_index_cmdq_start_slave(struct cq_iface *cmdq, struct isp_channel *ch);
void isp_index_cmdq_wait_slave(struct cq_iface *cmdq, struct isp_channel *ch);
int isp_frame_save_metadata(struct isp_channel *ch);
u8 isp_frame_mask_isp_input(u32 mode, u32 pipe, u32 mask);
void isp_frame_update_iq(struct isp_channel *ch, const void *stats, u32 frame);
int isp_frame_queue_sensor_exposure(u8 vif, struct isp_channel *ch, u64 frame, u32 shutter, u32 gain);
int isp_frame_queue_digital_gain(u32 id, struct isp_channel *ch, u64 frame, u32 delay);
void isp_frame_queue_iq_shadow(u32 id, struct isp_channel *ch, u64 frame, u32 delay, u32 half);
void isp_frame_notify_sensor_ae(u32 vif, struct isp_channel *ch, u32 status);
void isp_frame_apply_digital_gain(u32 mode);

void isp_frame_shadow_apply(u32 id, u32 half, u32 slot, u32 history);
void isp_frame_wdr_init(struct isp_channel *ch, u32 width, u32 height);
void isp_frame_rotate_iq(struct isp_channel *ch);

enum { METADATA_SLOTS = 16 };
struct isp_frame_stamp {
	u64 pts;
	u32 slot;
};

struct isp_frame_metadata {
	u32 shutter, gain, ct;
};


/* algorithms.c */
struct isp_channel;
void isp_frame_compensate_sensor_exposure(u32 vif, struct isp_channel *ch);
void isp_frame_run_iq(struct isp_channel *ch, const void *stats);
void isp_frame_refresh_iq_gains(struct isp_channel *ch);

/* cmdq.c */
struct cq_iface;
int isp_cmdq_write_mask(void *writer, u32 addr, u16 value, u16 mask);
int isp_cmdq_write(void *writer, u32 addr, u16 value);
void isp_frame_write_mask(struct cq_iface *cmdq, u32 bank, u32 reg, u16 value, u16 mask);
int isp_cmdq_wait_event(struct cq_iface *cmdq, u32 event_id);

/* index.c */
int isp_index_cmdq_enable(u16 id, struct isp_channel *ch, u32 enable);
void isp_index_cmdq_dump(u32 id);
int isp_index_cmdq_acquire(void);
void isp_index_cmdq_release(void);

/* metadata.c */
struct isp_frame_info;
int isp_frame_read_metadata(u32 ch_id, struct isp_frame_info *info);

/* realtime.c */
u8 isp_frame_mask_vif_input(u32 mode, u32 vif, u32 mask);
int isp_frame_enable_reg_shadow(u32 mode, u32 pipe, u32 enable);
void isp_frame_update_rate(struct isp_channel *ch);
void isp_frame_reset_3a_counts(struct isp_channel *ch, u32 id);
void isp_frame_start(void *data, u32 event);
void isp_frame_output_done(void *data, u32 event);

/* shadow.c */
void isp_frame_apply_iq_shadow(void *args);

/* work.c */
struct channel_queue;
struct sensor_queue;
void isp_frame_start_work_thread(struct sensor_queue *q);
void isp_frame_stop_work_thread(struct sensor_queue *q);
void isp_frame_sensor_done_irq(void *ctx);
int isp_frame_create_work(struct channel_queue *q);
int isp_frame_destroy_work(struct channel_queue *q);
int isp_frame_flush_work(void *queue);
int isp_frame_start_workers(struct isp_channel *ch);
int isp_frame_drain_workers(struct isp_channel *ch, u32 keep_shared, u32 keep_ring);
int isp_frame_stop_workers(struct isp_channel *ch);

#endif
