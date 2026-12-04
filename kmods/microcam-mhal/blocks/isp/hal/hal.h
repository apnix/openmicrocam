/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_HAL_H
#define MICROCAM_MHAL_ISP_HAL_H

#include <linux/interrupt.h>
#include "../isp.h"
#include <mhal/params.h>

/*
 * [R] isp-1-hal.md §2.1. The register handle: one CPU pointer per bank or sub-block,
 * then the writer that receives normal writes while a CMDQ or batch target is set.
 */
#define ISP_HAL_BANKS 82
struct isp_hal {
	u16 *bank[ISP_HAL_BANKS];
	const struct isp_mload_writer *writer;
	u32 stats_va;		/* the statistics area, for the readers */
};

/* Slots of the banks named in hal's code; the whole map: isp-1-hal.md §9. */
enum {
	ISP_SLOT_1302 = 0, ISP_SLOT_1303 = 1, ISP_SLOT_1311 = 2, ISP_SLOT_1312 = 3,
	ISP_SLOT_1313 = 4, ISP_SLOT_1316 = 5, ISP_SLOT_1317 = 6, ISP_SLOT_1318 = 7, ISP_SLOT_1319 = 8,
	ISP_SLOT_131B = 10, ISP_SLOT_131D = 12, ISP_SLOT_131E = 13, ISP_SLOT_1320 = 14,
	ISP_SLOT_1321 = 15, ISP_SLOT_1322 = 16, ISP_SLOT_1325 = 17, ISP_SLOT_1326 = 18,
	ISP_SLOT_1327 = 19, ISP_SLOT_1328 = 20, ISP_SLOT_1329 = 21, ISP_SLOT_132A = 22, ISP_SLOT_132B = 23,
	ISP_SLOT_1330 = 26, ISP_SLOT_1331 = 27, ISP_SLOT_133D = 28, ISP_SLOT_1342 = 29,
	ISP_SLOT_1333 = 30, ISP_SLOT_1334 = 31, ISP_SLOT_1335 = 32, ISP_SLOT_1338 = 33, ISP_SLOT_1339 = 34, ISP_SLOT_133A = 35,
	ISP_SLOT_133E = 36, ISP_SLOT_1308_78 = 41, ISP_SLOT_130B_78 = 48, ISP_SLOT_1348_78 = 53,
	ISP_SLOT_1349_78 = 58, ISP_SLOT_130C = 59, ISP_SLOT_130D = 64,
	ISP_SLOT_1309_Y2B = 74,	/* 74 + k: the YUV-to-Bayer unit of route k, 1309 + 0x10 k */
};

/* The driver context that DrvIsp_* receive as their first argument. */
struct isp_drv {
	struct isp_hal *hal;
	u32 stats_miu, stats_va;	/* the statistics area DrvIsp_HWBufferAssign gave */
	struct { isp_event_fn fn; void *data; } cb[7];
};

/* The current register handle, shared by the ISP parts. */
extern struct isp_hal *isp_hal_current;

/*
 * [R isp-1-hal.md §4.5] Interrupt counters and time stamps, per event id 16 * group + bit.
 * The part tests read the counters at these offsets: keep the layout.
 */
#define ISP_IRQ_IDS 112
#define ISP_IRQ_ID(group, bit) ((group) * 16 + (bit))
#define ISP_IRQ_VSYNC ISP_IRQ_ID(0, 12)	/* the input's frame start: the stamps' reference */
struct isp_irq_info {
	struct { u32 period, prev; } interval[ISP_IRQ_IDS];	/* ns */
	struct { u32 s, ns; } stamp[ISP_IRQ_IDS];
	u16 fence6, reserved0;		/* debug fence 6 at the last interrupt: frame mode */
	u32 frame_copy;
	u32 line[ISP_IRQ_IDS];		/* input line count at the event */
	u32 count[ISP_IRQ_IDS];
	u32 frames;
	u32 ch_frames[32];		/* frame mode, by RDMA fence 1 */
	u32 reset_done;
	u16 fence7;			/* debug fence 7: the open channels */
	u8 rdma0_seen, reserved1;
	u32 reset_req;
	u32 ch_period[32];		/* µs */
};
extern struct isp_irq_info isp_irq_state;
extern u32 isp_irq_line_history[ISP_IRQ_IDS][16];
extern u32 isp_irq_reset_flags;

static inline void isp_hal_abi_check(void)
{
	BUILD_BUG_ON(sizeof(struct isp_hal) != 0x150);
	BUILD_BUG_ON(offsetof(struct isp_hal, writer) != 0x148);
	BUILD_BUG_ON(sizeof(struct isp_drv) != 0x44);
	BUILD_BUG_ON(offsetof(struct isp_drv, cb) != 0xc);
	BUILD_BUG_ON(offsetof(struct isp_irq_info, fence6) != 0x700);
	BUILD_BUG_ON(offsetof(struct isp_irq_info, count) != 0x8c8);
	BUILD_BUG_ON(offsetof(struct isp_irq_info, frames) != 0xa88);
	BUILD_BUG_ON(offsetof(struct isp_irq_info, reset_done) != 0xb0c);
	BUILD_BUG_ON(offsetof(struct isp_irq_info, rdma0_seen) != 0xb12);
	BUILD_BUG_ON(offsetof(struct isp_irq_info, reset_req) != 0xb14);
	BUILD_BUG_ON(sizeof(struct isp_irq_info) != 0xb98);
	BUILD_BUG_ON(offsetof(struct isp_wbg_cfg, ch) != 0x08);
	BUILD_BUG_ON(offsetof(struct isp_wbg_cfg, unity) != 0x28);
}

/* registers */
void isp_hal_write(struct isp_hal *hal, u16 *bank, u32 reg, u16 value);
void isp_hal_write_mask(u16 *bank, u32 reg, u32 field, u32 mask);
void isp_hal_write_indexed_fields(u16 *bank, const u16 *image, const u16 (*fields)[2], u32 count);
void isp_hal_write_field_table(u16 *bank, const u16 (*fields)[3], u32 count);
u32 isp_hal_field_shift(u32 mask);
int isp_hal_write_riu(u32 address, u16 value);
u16 isp_hal_read_riu(u32 address);
const struct isp_mload_writer *isp_hal_swap_writer(struct isp_hal *hal,
						   const struct isp_mload_writer *writer);
u32 isp_hal_riu_offset(const void *va);
void *isp_hal_riu_base(void);

/* the interrupt controller */
void isp_hal_unmask_default_irqs(struct isp_hal *hal);
void isp_hal_mask_all_irqs(struct isp_hal *hal);
u32 isp_hal_irq_status1(struct isp_hal *hal);
u32 isp_hal_irq_status2(struct isp_hal *hal);
u32 isp_hal_irq_status3(struct isp_hal *hal);
u32 isp_hal_irq_status4(struct isp_hal *hal);
u32 isp_hal_irq_status5(struct isp_hal *hal);
u32 isp_hal_irq_status6(struct isp_hal *hal);
u32 isp_hal_irq_status7(struct isp_hal *hal);
struct isp_hal *isp_hal_ack_irq1(struct isp_hal *hal, u32 bits);
struct isp_hal *isp_hal_ack_irq2(struct isp_hal *hal, u32 bits);
struct isp_hal *isp_hal_ack_irq3(struct isp_hal *hal, u32 bits);
struct isp_hal *isp_hal_ack_irq4(struct isp_hal *hal, u32 bits);
struct isp_hal *isp_hal_ack_irq5(struct isp_hal *hal, u32 bits);
struct isp_hal *isp_hal_ack_irq6(struct isp_hal *hal, u32 bits);
struct isp_hal *isp_hal_ack_irq7(struct isp_hal *hal, u32 bits);
void isp_hal_set_irq_mask(struct isp_hal *hal, u32 group, u16 bits, u32 on);
void isp_hal_read_irq_bits(struct isp_hal *hal, u32 group, u32 bits, u32 *out);
void isp_hal_set_event_irq(struct isp_hal *hal, u32 mode, u32 on);
int isp_hal_read_event_irq(struct isp_hal *hal, u32 mode, u32 *code);
void isp_drv_mask_all_irqs(struct isp_drv *drv);

/* the interrupt decode */
int isp_hal_record_irq_time(u32 group, u32 bit);
int isp_hal_record_irq_line(u32 group, u32 bit, u32 line);
u32 isp_hal_input_lines(struct isp_hal *hal);
u32 isp_hal_fifo_peak(struct isp_hal *hal, u32 pipe);

/* the driver thread */
struct task_struct;
struct task_struct *isp_worker_run(int (*fn)(void *), void *arg, const char *name);
void isp_worker_stop(struct task_struct *t);
int isp_drv_queue_irq_work(isp_event_fn fn, void *data, u32 event_arg);

u16 isp_hal_read_debug_fence(struct isp_hal *hal, u32 id);
void isp_hal_write_debug_fence(struct isp_hal *hal, u32 id, u16 value);
void isp_hal_ack_cmdq_irq(struct isp_hal *hal, u32 id);
void isp_hal_mask_cmdq_irq(struct isp_hal *hal, u32 id, u32 mask);
void isp_hal_force_cmdq_irq(struct isp_hal *hal, u32 id, u32 force);
int isp_hal_wait_cmdq_irq(struct isp_hal *hal, u32 id, u32 time);
u32 isp_hal_cmdq_trigger_bus(struct isp_hal *hal, u32 id);
u32 isp_hal_frame_cmdq_bytes(void);
u16 isp_hal_vpe_fence(void);
void isp_hal_clear_irq_counts(void);
u32 isp_hal_irq_count(u32 irq);
u32 isp_hal_channel_frames(u32 channel);
u32 isp_hal_read_reset_status(void);
void isp_hal_write_reset_status(u32 status);
u32 isp_hal_sensor_frames(void);
u32 isp_hal_read_debug_output(struct isp_hal *hal, u32 select, u32 sub);
u32 isp_hal_read_scaler_ack(struct isp_hal *hal);
u32 isp_hal_output_lines(struct isp_hal *hal);
u32 isp_hal_output_pixels(struct isp_hal *hal);
u32 isp_hal_input_pixels(struct isp_hal *hal);
u32 isp_hal_debug_misc_done(struct isp_hal *hal);
u32 isp_hal_dram_type(void);
u32 isp_hal_resolution_class(void);
bool isp_hal_width_supported(u32 width);
u32 isp_hal_hdr_supported(void);
bool isp_hal_rotation_supported(u32 code);
bool isp_hal_check_line_buffer(u32 width, u32 *limit);
void isp_hal_rdma_request_params(int width, int height, u8 *length, u8 *threshold);
void isp_hal_wdma_request_params(u16 node, u16 ring, u16 comp, u8 *req, u8 *burst);
u32 isp_hal_vif_hdr_offset(void);
u32 isp_hal_yuv_pipe(void);

/* the ISP top's setters the driver layer calls */
int isp_hal_enable_pipe(struct isp_hal *hal, u32 pipe, u32 on);
int isp_hal_reset_pipe(struct isp_hal *hal, u32 pipe, u32 reset);
int isp_hal_enable_scaler_link(struct isp_hal *hal, u32 on);
int isp_hal_gate_bayer_clock(struct isp_hal *hal, u32 on);
int isp_hal_gate_pixel_clock(struct isp_hal *hal, u32 on);
int isp_hal_gate_dpc_clock(struct isp_hal *hal, u32 on);
int isp_hal_gate_wdr_clock(struct isp_hal *hal, u32 on);
int isp_hal_set_latch_mode(struct isp_hal *hal, u32 mode);
int isp_hal_set_double_buffering(struct isp_hal *hal, u32 unused, u32 enable);
int isp_hal_set_input_conversion(struct isp_hal *hal, u32 format);
int isp_hal_select_write_mux(struct isp_hal *hal, u32 unused, u32 source);
u8 isp_hal_set_input_mask(struct isp_hal *hal, u32 pipe, u32 masked);
int isp_hal_init_registers(struct isp_hal *hal);
int isp_hal_alloc(struct isp_drv *drv);
void *isp_drv_acquire(void);
int isp_clkgen_set(u32 clock, u8 code, u32 on);
int isp_clkgen_read(u32 clock, u32 *mhz, u8 *on);
void isp_hal_set_clock_rate(u32 hz);
void isp_drv_set_clock_rate(u32 hz);
bool isp_drv_is_frame_mode(u32 mode);
int isp_hal_set_bayer_order(struct isp_hal *hal, u32 pipe, u32 id);
int isp_hal_set_input_type(struct isp_hal *hal, u32 pipe, u32 type);
int isp_hal_set_yuv_order(struct isp_hal *hal, u32 pipe, u32 order);
int isp_hal_set_input_depth(struct isp_hal *hal, u32 channel, u32 precision);
int isp_hal_gate_interface_clock(struct isp_hal *hal, u32 pipe, u32 on);
int isp_hal_reset_interface(struct isp_hal *hal, u32 port, u32 reset);
int isp_hal_set_input_size(struct isp_hal *hal, u32 pipe, u32 width, u32 height);
int isp_hal_set_input_line_irq(struct isp_hal *hal, u32 line);
int isp_hal_set_output_line_irq(struct isp_hal *hal, u32 pipe, u32 line);
int isp_hal_set_hdr_buffer_lines(struct isp_hal *hal, u32 line);
int isp_hal_set_hdr_core_lines(struct isp_hal *hal, u32 line);
int isp_hal_set_icpa_sync(struct isp_hal *hal, u32 pipe, u32 value);
int isp_hal_enable_hdr(struct isp_hal *hal, u32 on);

/* the IQ sub-blocks */
int isp_hal_enable_iq_block(struct isp_hal *hal, u32 id, u32 on);
int isp_hal_set_white_balance(struct isp_hal *hal, const struct isp_wbg_cfg *cfg);
int isp_hal_init_iq(struct isp_hal *hal);
int isp_hal_bypass_iq(struct isp_hal *hal);

/* the resets */
int isp_hal_reset_blocks(struct isp_hal *hal, u32 flags);
int isp_hal_read_reset_request(struct isp_hal *hal, u32 *request);
int isp_drv_reset_blocks(void *isp, u32 flags);

/* the driver layer's open, close and clock defaults */
void isp_drv_release(void *isp);
u32 isp_drv_clock_count(void);
u32 isp_drv_default_clock(u32 *index);

/*
 * [R isp-1-hal.md §2.1] The module state the dbg part's isp_dbg_hw_write, isp_dbg_hw_ioctl and
 * isp_dbg_hw_show also read. data.c holds it.
 */
#define ISP_CLOCKS 8
extern struct isp_drv *isp_drv_current;

/* the kernel glue and the module's clock */
struct platform_device;
struct platform_device *isp_pdev(void);
int isp_clock_acquire(struct platform_device *pdev, u32 count);
void isp_clock_release(struct platform_device *pdev);
void isp_clock_apply_rate(struct platform_device *pdev, u32 hz);
void isp_clock_select_parent(struct platform_device *pdev, u32 index);
void isp_clock_disable(struct platform_device *pdev);
void isp_clock_probe(void);
void isp_clock_remove(void);
void isp_clock_stage_rate(u32 hz);
u32 isp_clock_read_rate(void);
int isp_clock_parent_index(void);
int isp_clock_suspend(void);
int isp_clock_resume(void);

/* dma's and other parts' entries hal calls */
int isp_dma_rotator_reset(struct isp_hal *hal, u32 reset);
int isp_dma_read_enable(struct isp_hal *hal, u32 rdma, u32 on);
int isp_dma_fbd_enable(struct isp_hal *hal, u32 fbd, u32 on);
int isp_dma_fbc_vsync_source(struct isp_hal *hal, u32 select);
int isp_dma_read_request_gap(struct isp_hal *hal, u32 rdma, u32 blank);
int isp_dma_read_request_threshold(struct isp_hal *hal, u32 rdma, u32 threshold);
int isp_dma_read_burst_length(struct isp_hal *hal, u32 rdma, u32 burst);
int isp_dma_read_reset(struct isp_hal *hal, u32 rdma);
int isp_stats_hw_set_ae_digital_gain(struct isp_hal *hal, u32 on, u32 on_value, u32 enable, u32 gain);
int isp_stats_hw_set_ae_digital_gain_p1(struct isp_hal *hal, u32 enable, u32 gain);
int isp_stats_hw_set_ae_post_gain(struct isp_hal *hal, u32 enable, u32 gain);
u32 isp_hal_dispatch_irqs(struct isp_hal *hal, u32 *event_arg);
u32 isp_dma_read_fence(struct isp_hal *hal, u32 id);
u32 isp_dma_rotator_lines(struct isp_hal *hal);
u32 isp_dma_output_lines(struct isp_hal *hal);
u32 isp_mid_log_mask(void);
void isp_mid_log_time(const char *tag);
int isp_dma_output_is_420(void);
int isp_drv_handle_irq(struct isp_drv *drv);

/* drv.c */
u32 isp_hal_clock_count(void);
u32 isp_hal_default_clock(u32 *index);

/* glue.c */
irqreturn_t isp_hal_irq_handler(int irq, void *dev_id);

/* input.c */
u8 isp_hal_read_input_mask(struct isp_hal *hal, u32 pipe);
u8 isp_hal_set_vif_mask(void *unused, u32 channel, u8 mask);
u32 isp_hal_read_vif_mask(void);
int isp_hal_select_pipe_source(struct isp_hal *hal, u32 pipe, u32 source, u32 channel);

/* setters.c */
int isp_hal_select_read_mux(void);
int isp_hal_read_crop(void);
int isp_hal_set_crop(void);
int isp_hal_set_wdma_crop(void);
int isp_hal_set_bayer_scaler(void);
int isp_hal_gate_raw_clock(void);
int isp_hal_gate_ispdp_clock(void);
int isp_hal_gate_kernel_clock(void);
int isp_hal_disable_ispdp_clock(void);
int isp_hal_disable_raw_denoise_clock(void);
int isp_hal_enable_raw_denoise_wdma_clock(void);
int isp_hal_select_shading_source(void);
int isp_hal_init_open_iq(void);
void isp_hal_write_debug_value(struct isp_hal *hal, u32 value);

#endif
