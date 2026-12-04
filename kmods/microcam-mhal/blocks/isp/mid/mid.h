/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* mid: mi_isp's lifecycle, the channel data it opens and the services the other parts share. */
#ifndef MICROCAM_MHAL_ISP_MID_H
#define MICROCAM_MHAL_ISP_MID_H

#include <mhal/params.h>
#include <mhal/vif_if.h>
#include "channel.h"

/* DrvSensorGetShutterInfo's record: the sensor's shutter range in ns. */
struct mid_shutter_info {
	u32 reserved, max, min, step;
};

/* The MHAL front end's state. */
extern u32 isp_log_mask;		/* isp_mid_log_mask: bit 0 info, 1 errors, 3 MHAL calls, 2/6 time stamps */
extern u16 isp_mid_lock_on;		/* isp_mid_lock takes the process lock only when set */
extern u32 isp_vpe_users;		/* instances alive; the MHAL mutex lives while > 0 */
extern u32 isp_vpe_up;			/* MHalVpeIspInit done */
extern char isp_root_path[0x80];	/* sysfs isproot: where the IQ files are */
extern u32 isp_mid_scaler_ttl;
extern void *isp_mid_riu;
extern u8 isp_mid_log_flags;
extern struct mutex isp_mid_mutex;

/* The buffer pool: a fixed ring of equal DMA slices. */
struct mid_buf {
	u32 busy, pa;
	void *va;
	u32 miu;
};
struct mid_pool {
	u32 count, size, next, used, peak;
	struct mid_buf buf[];
};

int DrvSensorExist(u32 pad);
int isp_cmdq_acquire(void);
void isp_cmdq_release(void);
int isp_mid_close_channel(u32 channel);
void isp_mid_reset_channel(u32 channel);
void isp_mid_check_vif_mask(const char *who, u32 hdr);

u32 isp_mid_log_mask(void);
void *isp_mid_riu_base(void);
int isp_mid_is_frame_mode(u32 mode);
int isp_mid_sensor_is_bound(u32 sensor);
int isp_mid_uses_post_nr3d(u32 hdr, u32 nr3d);
int isp_mid_uses_gamma_16_to_12(u32 hdr, u32 nr3d, u32 input);
s32 isp_mid_channel_to_vif(const struct isp_channel *ch);
int isp_mid_bits_per_pixel(u32 pixel, u32 precision, u32 input, u32 fbc);
u32 isp_mid_bayer_order(u32 pixel);
u32 isp_mid_yuv_order(u32 pixel);
int isp_mid_check_open_args(struct isp_open_attr *attr);
int isp_mid_set_channel_formats(struct isp_open_attr *attr, struct isp_channel *ch);
int isp_mid_build_mode(struct isp_open_attr *attr, struct isp_channel *ch, struct isp_attr *out);
u32 isp_mid_sensor_to_vif(u32 sensor);
void isp_mid_set_scaler_ttl(u32 on);
u32 isp_mid_count_open_channels(void);
int isp_mid_alloc_dma(u32 owner, u32 phys_given, const char *name, u32 size,
			 u32 *phys, void **va, u32 *miu, u8 cached);
int isp_mid_free_dma(u32 owner, u32 miu, void *va, u32 size);
int isp_mid_alloc_memory(u32 owner, const char *name, u32 size, u64 *addr);
int isp_mid_free_memory(u32 owner, u64 addr);
void *isp_mid_map_memory(u64 addr, u32 size, u8 cached);
void isp_mid_unmap_memory(void *va);
void isp_mid_flush_cache(void *va, u32 size);

/* Shared with frame and fmode. */
u32 isp_mid_yuv_pipe(struct isp_channel *ch);
void isp_mid_dnr_first_frame(u32 level);
void isp_frame_wdr_init(struct isp_channel *ch, u32 width, u32 height);
void isp_frame_shadow_apply(u32 id, u32 half, u32 slot, u32 history);
int isp_mid_wdr_free(struct isp_channel *ch);
int isp_mid_start_mload(struct isp_open_attr *attr, struct isp_channel *ch);
int isp_mid_stop_mload(struct isp_channel *ch);
int isp_mid_enable_channel_3a(u32 id, u32 want);
int isp_mid_bind_callbacks(struct isp_channel *ch);
int isp_mid_unbind_callbacks(struct isp_channel *ch);
void isp_mid_configure_scaler_yuv_to_bayer(u32 dev, u32 pipe, u32 h_dn, u32 enable, u32 width, u32 height, u32 bayer);

struct file;
struct file *isp_file_open(const char *path, int flags, umode_t mode);
ssize_t isp_file_read(struct file *file, void *buf, size_t size);
ssize_t isp_file_write(struct file *file, const void *buf, size_t size);
int isp_file_close(struct file *file);
ssize_t isp_mid_read_iq_file(u32 sensor, void *buf, size_t size);
int isp_mid_load_iq(u32 sensor, struct iq_cfg **cfg);
void isp_mid_unload_iq(u32 sensor, struct iq_cfg **cfg);
void isp_mid_set_iq_size(u32 id, struct isp_channel *ch, const struct isp_attr *out);
void isp_mid_start_algorithms(struct isp_channel *ch, u32 id, const struct mid_shutter_info *shutter, u16 gain_min,
			      u32 gain_max, u32 digital_gain_max, u16 width, u16 height, u16 r, u16 g, u16 b);
void isp_mid_stop_algorithms(struct isp_channel *ch);
void isp_mid_stop_wdr(struct isp_channel *ch);

/* What mid calls in frame, fmode and stats. */
struct cq_iface;
struct fmode_dnr_cfg;
void isp_frame_output_done(void *data, u32 event);
void isp_fmode_frame_done(struct isp_channel *ch, u32 event);
struct cq_iface *isp_frame_use_cmdq(struct cq_iface *cmdq, u32 batch);
int isp_cmdq_alloc_buffer(const struct isp_open_attr *attr, struct isp_channel *ch);
int isp_cmdq_free_buffer(struct isp_channel *ch);
int isp_cmdq_reset_buffer(void);
int isp_index_cmdq_acquire(void);
void isp_index_cmdq_release(void);
int isp_index_cmdq_stop(struct isp_channel *ch);
int isp_frame_start_workers(struct isp_channel *ch);
int isp_frame_drain_workers(struct isp_channel *ch, u32 keep_shared, u32 keep_ring);
int isp_frame_stop_workers(struct isp_channel *ch);
int isp_frame_run_work(void *queue, u32 unused, u64 frame, u32 types, u32 replay);
int isp_frame_queue_digital_gain(u32 id, struct isp_channel *ch, u64 frame, u32 delay);
void isp_frame_queue_iq_shadow(u32 id, struct isp_channel *ch, u64 frame, u32 delay, u32 half);
int isp_frame_queue_sensor_exposure(u8 vif, struct isp_channel *ch, u64 frame, u32 shutter, u32 gain);
int isp_frame_enable_reg_shadow(u32 mode, u32 pipe, u32 enable);
u8 isp_frame_mask_isp_input(u32 mode, u32 pipe, u32 mask);
void isp_frame_run_iq(struct isp_channel *ch, const void *stats);
void isp_frame_refresh_iq_gains(struct isp_channel *ch);
int isp_nr3d_alloc(struct isp_channel *ch, struct fmode_dnr_cfg *cfg, struct isp_attr *inout,
			      const struct isp_mem_ops *memory, u32 level);
int isp_nr3d_free(struct isp_channel *ch);
void isp_nr3d_start(struct isp_channel *ch, struct fmode_dnr_cfg *cfg, struct isp_attr *inout, u32 level);
void isp_nr3d_stop(void);
void isp_nr3d_enable(u32 level);
int isp_hdr_alloc(u32 pipe, void *attr, struct isp_channel *ch, struct isp_attr *inout);
int isp_hdr_start(u32 pipe, void *attr, struct isp_channel *ch, struct isp_attr *inout);
int isp_hdr_stop(u32 pipe, struct isp_channel *ch);
int isp_hdr_free(u32 pipe, struct isp_channel *ch);
int isp_fmode_convert_hdr_exposure(u32 vif, u32 mode, struct isp_channel *ch, void *shutter, u32 min_gain,
					  u32 max_gain);
void isp_stats_match_config(u32 id, const struct isp_channel *ch, struct isp_attr *attr);
void isp_stats_save_config(u32 id, const struct isp_channel *ch, const struct isp_attr *attr);
void isp_stats_restore_config(u32 id, const struct isp_channel *ch, struct isp_attr *attr);
void isp_stats_configure_3a(u32 id, struct isp_channel *ch, struct isp_attr *attr);
void isp_stats_signal_ready(u32 id, u32 algo, u32 on);
void isp_stats_reopen_events(u32 vif);
u32 IspMLoadGetWdrSize(void);
int DrvSensorGetShutterInfo(u32 vif, void *info);
int DrvSensorGetAEMinMaxGain(u32 vif, u32 *min_gain, u32 *max_gain);
void isp_frame_start(void *data, u32 event);
void isp_frame_sensor_done_irq(void *ctx);
void isp_frame_reset_3a_counts(struct isp_channel *ch, u32 id);
void isp_nr3d_config_at_level(u32 level, u32 *count, u32 *cfg);
void *isp_fmode_ring_init(u32 elem_size, u32 capacity);
void isp_fmode_ring_free(void *ring);
void isp_frame_start_work_thread(void *queue);
void isp_frame_stop_work_thread(void *queue);
u32 isp_mid_suspend_hw(void);

/* What mid's device takes from stats and dbg. */
struct file;
struct inode;
void isp_stats_add_event_device(void);
void isp_dbg_add_node(void);
int isp_dbg_report_channel(void *unused, char *buf, int size);
ssize_t isp_dbg_channel_write(struct file *file, const char __user *buf, size_t len, loff_t *pos);
long isp_dbg_channel_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

struct device;
struct device_attribute;
ssize_t isp_mid_store_iq_directory(struct device *dev, struct device_attribute *attr, const char *buf, size_t count);
ssize_t isp_mid_show_iq_directory(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t isp_mid_store_scaler_enable(struct device *dev, struct device_attribute *attr, const char *buf, size_t count);
ssize_t isp_mid_show_scaler_enable(struct device *dev, struct device_attribute *attr, char *buf);

#define mid_log(bit, ...) do { if (isp_mid_log_mask() & (bit)) printk(__VA_ARGS__); } while (0)

/* log.c */
void isp_mid_set_log_mask(u32 bits, u32 on);
void isp_mid_log_time(const char *tag);
u64 isp_mid_time_now(u32 unit);
void isp_mid_lock(void);
void isp_mid_unlock(void);
u32 isp_mid_miu_boundary(void);
char *isp_mid_iq_directory(void);

/* pool.c */
struct mid_pool *isp_pool_create(u32 count, u32 size, u32 pa, void *va, u32 miu);
void isp_pool_destroy(struct mid_pool *pool);
struct mid_buf *isp_pool_take(struct mid_pool *pool);
int isp_pool_return(struct mid_pool *pool, struct mid_buf *buf);
u32 isp_pool_buffer_size(const struct mid_pool *pool);
u32 isp_pool_high_water(const struct mid_pool *pool);
void *isp_pool_buffer_cpu(const struct mid_buf *buf);
u32 isp_pool_buffer_miu(const struct mid_buf *buf);

/* query.c */
u32 isp_mid_ext_wdma_is_420(void);

/* config.c */
struct isp_channel;
void isp_stats_route_hdr_awb(u32 channel, struct isp_channel *data);

#endif
