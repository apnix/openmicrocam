/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_VIF_ABI_H
#define MICROCAM_MHAL_VIF_ABI_H

#include <linux/bug.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <mhal/core.h>
#include <mhal/vif_if.h>

/* [R] mhal-vif.md §§9, 12, 15 and the MI callers. Reserved fields retain their positions. */
struct vif_ring_elem;
typedef void (*vif_event_fn)(u32 ch, u32 type, struct vif_ring_elem *elem, void *context);
typedef int (*vif_pts_fn)(u64 *pts);

struct vif_mem_ops {
	int (*alloc)(u32 dev, const char *name, u32 size, u64 *addr);
	int (*free)(u32 dev, u64 addr);
	void *(*map)(u64 addr, u32 size, u8 cached);
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
};

enum vif_interface {
	VIF_BT656, VIF_PARALLEL, VIF_BT1120, VIF_BT1120_INTERLEAVED, VIF_MIPI,
};

enum vif_work_mode {
	VIF_REALTIME, VIF_FRAME, VIF_OFF,
};

struct vif_group_cfg {
	u32 intf, mux, hdr, edge;
	u32 pin_polarity[3], reserved[3];
	u32 mclk, scan;
};

struct vif_dev_cfg {
	u16 x, y, width, height;
	u32 pixel, precision, frame_mask, line1;
	u32 reserved0;
	vif_event_fn line1_cb;
	u32 reserved1[2];
};

struct vif_pipe_cfg {
	u32 on, halve;
};

struct vif_port_cfg {
	u32 on, fbc;
	u16 x, y, width, height;
	u32 out_height, out_width;
	u32 work, pixel, rate, both_fields;
};

struct vif_pad_mux {
	u8 pad;
	u8 reserved[3];
	u32 plane[4];
};

struct vif_ring_elem {
	u64 addr[2], reserved_addr[2];
	u32 stride[2];
	u16 x, y, width, height;
	u64 pts;
	u32 status, field, cookie, pixel, precision;
	u32 frame_lo, frame_hi_ring, error;
};

struct vif_port_stat {
	u32 vb_fail;
	u8 fill, queue, dequeue, reserved;
	u32 starts, done, dropped;
	u32 received_width, received_height;
	u32 dma_width, dma_height, sub_width, sub_height;
	u8 slots[8];
};

struct vif_ch_info {
	u8 enabled, source, rgb, precision, reserved0, source_copy;
	u8 reserved1[2];
	u32 crop_width, crop_height, pixel_count, line_count, crop_x, crop_y;
};

static inline void vif_check_abi(void)
{
	BUILD_BUG_ON(sizeof(struct vif_mem_ops) != 0x14);
	BUILD_BUG_ON(offsetof(struct vif_mem_ops, flush) != 0x10);
	BUILD_BUG_ON(sizeof(struct vif_group_cfg) != 0x30);
	BUILD_BUG_ON(offsetof(struct vif_group_cfg, hdr) != 0x08);
	BUILD_BUG_ON(offsetof(struct vif_group_cfg, mclk) != 0x28);
	BUILD_BUG_ON(sizeof(struct vif_dev_cfg) != 0x28);
	BUILD_BUG_ON(offsetof(struct vif_dev_cfg, frame_mask) != 0x10);
	BUILD_BUG_ON(offsetof(struct vif_dev_cfg, line1_cb) != 0x1c);
	BUILD_BUG_ON(sizeof(struct vif_pipe_cfg) != 0x08);
	BUILD_BUG_ON(offsetof(struct vif_pipe_cfg, halve) != 0x04);
	BUILD_BUG_ON(sizeof(struct vif_port_cfg) != 0x28);
	BUILD_BUG_ON(offsetof(struct vif_port_cfg, out_height) != 0x10);
	BUILD_BUG_ON(offsetof(struct vif_port_cfg, work) != 0x18);
	BUILD_BUG_ON(offsetof(struct vif_port_cfg, both_fields) != 0x24);
	BUILD_BUG_ON(sizeof(struct vif_pad_mux) != 0x14);
	BUILD_BUG_ON(offsetof(struct vif_pad_mux, plane) != 0x04);
	BUILD_BUG_ON(sizeof(struct vif_ring_elem) != 0x58);
	BUILD_BUG_ON(offsetof(struct vif_ring_elem, stride) != 0x20);
	BUILD_BUG_ON(offsetof(struct vif_ring_elem, pts) != 0x30);
	BUILD_BUG_ON(offsetof(struct vif_ring_elem, frame_hi_ring) != 0x50);
	BUILD_BUG_ON(sizeof(struct vif_port_stat) != 0x34);
	BUILD_BUG_ON(offsetof(struct vif_port_stat, received_width) != 0x14);
	BUILD_BUG_ON(offsetof(struct vif_port_stat, slots) != 0x2c);
	BUILD_BUG_ON(sizeof(struct vif_ch_info) != 0x20);
	BUILD_BUG_ON(offsetof(struct vif_ch_info, crop_width) != 0x08);
}

/* The other DrvVif exports are declared in mhal/vif_if.h and mhal/core.h. */
int MHal_VIF_Init(void);
int MHal_VIF_Deinit(void);
int MHal_VIF_Reset(void);
int MHal_VIF_GroupSetConfig(u32 group, const struct vif_group_cfg *cfg, const struct vif_mem_ops *ops);
int MHal_VIF_GroupEnable(u32 group);
int MHal_VIF_GroupDisable(u32 group);
int MHal_VIF_GroupReset(u32 group, u32 kind);
int MHal_VIF_DevSetConfig(u32 dev, const struct vif_dev_cfg *cfg);
int MHal_VIF_DevEnable(u32 dev);
int MHal_VIF_DevDisable(u32 dev);
int MHal_VIF_DevReset(u32 dev, u32 kind);
int MHal_VIF_PipeSetConfig(u32 dev, u32 pipe, const struct vif_pipe_cfg *cfg);
int MHal_VIF_PipeQuery(void);
int MHal_VIF_PortSetConfig(u32 pipe, u32 port, const struct vif_port_cfg *cfg);
int MHal_VIF_PortStatQuery(u32 pipe, u32 port, struct vif_port_stat *stat);
int MHal_VIF_QueueFrameBuffer(u32 dev, u32 port, const struct vif_ring_elem *elem);
int MHal_VIF_QueryFrames(u32 ch, u32 port, u32 *count);
int MHal_VIF_DequeueFrameBuffer(u32 ch, u32 port, struct vif_ring_elem *elem);
int MHal_VIF_RegisterEventCallback(u32 dev, u32 type, vif_event_fn fn, u32 reserved, void *context);
int MHal_VIF_RegisterGetPtsCallback(vif_pts_fn fn);
int MHal_VIF_SetVIFDev2SensorPadMux(u32 group, const struct vif_pad_mux *map);
int MHal_VIF_GetVIFDev2SensorPadMux(u32 group, struct vif_pad_mux *map);
int MHal_VIF_InputMask(u32 dev, u32 masked);
int MHal_VIF_GetInputMask(u32 dev, u8 *masked);
int MHal_VIF_SetMclk(u32 reserved, u32 channel);
u64 MHal_Vif_GetSensorFrmCnt64(u32 dev);

/* Channel and group lookup. */
int HalVif_DevID2GroupID(u32 dev, u32 *group);
u32 DrvVif_ChnID2PhyChn(u32 ch);
u32 DrvVif_GetHdrMode(u32 group);
u32 DrvVif_GetPhyChnStatus(u32 ch);
void HalVif_GetInfo(u32 ch, struct vif_ch_info *info);
void *DrvVifGetRtHdrBufHandle(void);

/* Pad map choice. */
int DrvVif_SetUseDefaultPadMap(u8 on);
u8 DrvVif_IsUseDefaultPadMap(void);

/* Input mask and interrupts. */
int DrvVif_CheckInputMask(u32 ch, u32 masked);
int DrvVif_CheckMaskStatus(u32 ch);
int DrvVif_EnableInterrupt(u32 ch, u32 on);

/* Frame end and frame counts. */
void DrvVif_DoVifFrameEndCb(u32 ch);
u32 DrvVif_GetTotalFrameCount(u32 ch);
void DrvVif_ResetTotalFrameCount(void);

void VIFPipeDbgSetEn(u32 pipe, u32 on);

#endif
