/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Interrupt counters, debug reads and the chip's capabilities [R isp-1-hal.md §4.5, §5.5].
 */
#include <linux/module.h>
#include <linux/string.h>
#include "hal.h"

/* Clears the intervals, counts and channel frames; the time stamps and line counts stay. */
void isp_hal_clear_irq_counts(void)
{
	struct isp_irq_info *info = &isp_irq_state;

	memset(info->interval, 0, sizeof(info->interval));
	memset(info->count, 0, sizeof(info->count));
	memset(info->ch_frames, 0, sizeof(info->ch_frames));
}

/* The counters mi_isp reads by number [R isp-1-hal.md §4.6]: event ids 16 * group + bit. */
static const u8 irq_event[9] = { 49, 51, 52, 55, 48, 12, 30, 53, 10 };

u32 isp_hal_irq_count(u32 irq)
{
	if (irq < ARRAY_SIZE(irq_event))
		return isp_irq_state.count[irq_event[irq]];
	return irq == 9;
}

u32 DrvIsp_GetIrqsCnt(u32 irq)
{
	return isp_hal_irq_count(irq);
}
EXPORT_SYMBOL(DrvIsp_GetIrqsCnt);

u32 isp_hal_channel_frames(u32 channel)
{
	return isp_irq_state.ch_frames[channel];
}

u32 DrvIsp_GetFrameDoneIrqsCnt(u32 channel)
{
	return isp_hal_channel_frames(channel);
}
EXPORT_SYMBOL(DrvIsp_GetFrameDoneIrqsCnt);

u32 isp_hal_read_reset_status(void)
{
	return isp_irq_state.reset_done;
}

void isp_hal_write_reset_status(u32 status)
{
	isp_irq_state.reset_done = status;
}

u32 isp_hal_sensor_frames(void)
{
	return isp_irq_state.frame_copy;
}

u32 DrvIsp_GetSensorFrameCount(void)
{
	return isp_hal_sensor_frames();
}
EXPORT_SYMBOL(DrvIsp_GetSensorFrameCount);

/*
 * The debug output: select a source in 1302.22[11:8] and a sub-source in 1302.22[3:0],
 * read 1302.20 and 1302.21[7:0], then put the source back. CPU stores: the read follows
 * at once.
 */
u32 isp_hal_read_debug_output(struct isp_hal *hal, u32 select, u32 sub)
{
	volatile u16 *bank = hal->bank[ISP_SLOT_1302];
	volatile u8 *group = (volatile u8 *)&bank[0x44] + 1;
	volatile u8 *item = (volatile u8 *)&bank[0x44];
	u8 kept = *group & 0xf;
	u32 out;

	*group = (*group & 0xf0) | (select & 0xf);
	*item = (*item & 0xf0) | (sub & 0xf);
	out = bank[0x40] | (u32)*(volatile u8 *)&bank[0x42] << 16;
	*group = (*group & 0xf0) | kept;
	return out;
}

u32 isp_hal_read_scaler_ack(struct isp_hal *hal)
{
	return (isp_hal_read_debug_output(hal, 3, 0) >> 5) & 2;
}

u32 isp_hal_output_lines(struct isp_hal *hal)
{
	return isp_hal_read_debug_output(hal, 0xf, 0);
}

u32 isp_hal_output_pixels(struct isp_hal *hal)
{
	return isp_hal_read_debug_output(hal, 0xe, 0);
}

u32 isp_hal_input_pixels(struct isp_hal *hal)
{
	return isp_hal_read_debug_output(hal, 0xc, 0);
}

u32 isp_hal_debug_misc_done(struct isp_hal *hal)
{
	return isp_hal_read_debug_output(hal, 0xb, 2);
}

/* The DRAM kind in 1012.01[3:2] and the package in 101F.70[5:4]. */
u32 isp_hal_dram_type(void)
{
	u32 id = (isp_hal_read_riu(0x101202) & 0xf) >> 2;

	if (isp_mid_log_mask() & BIT(3))
		printk("DRAM: %#04x\n", id);
	return id;
}

u32 DrvIsp_ReadDramId(void)
{
	return isp_hal_dram_type();
}
EXPORT_SYMBOL(DrvIsp_ReadDramId);

u32 isp_hal_resolution_class(void)
{
	u32 id = (isp_hal_read_riu(0x101fe0) & 0x3f) >> 4;

	if (isp_mid_log_mask() & BIT(3))
		printk("ISP chip: %#04x\n", id);
	return id;
}

u32 DrvIsp_ReadResolutionId(void)
{
	return isp_hal_resolution_class();
}
EXPORT_SYMBOL(DrvIsp_ReadResolutionId);

/*
 * Widths over 3072 need the 4K bond: efuse 101F.2E[1:0] set and not 3, unless 101F.2F
 * selects 101F.2C in place of 101F.26; then bit 4 of that word must be set.
 */
bool isp_hal_width_supported(u32 width)
{
	u32 bond = isp_hal_read_riu(0x101f5c) & 3, sel, word = 0x101f4c;

	if (!bond)
		return true;
	if (bond == 3) {
		sel = isp_hal_read_riu(0x101f5e) & 3;
		if (!sel)
			return true;
		if (sel == 3)
			word = 0x101f58;
	}
	return !(isp_hal_read_riu(word) & 0x10) || width <= 3072;
}

bool DrvIsp_CheckChipCapability(u32 width, u32 height)
{
	return isp_hal_width_supported(width);
}
EXPORT_SYMBOL(DrvIsp_CheckChipCapability);

u32 isp_hal_hdr_supported(void)
{
	return 1;
}

u32 DrvIsp_CheckHdrCapability(void)
{
	return isp_hal_hdr_supported();
}
EXPORT_SYMBOL(DrvIsp_CheckHdrCapability);

bool isp_hal_rotation_supported(u32 code)
{
	return code < 8;
}

bool DrvIsp_CheckRotationCapability(u32 code)
{
	return isp_hal_rotation_supported(code);
}
EXPORT_SYMBOL(DrvIsp_CheckRotationCapability);

/* The line buffer holds 4208 pixels. */
bool isp_hal_check_line_buffer(u32 width, u32 *limit)
{
	*limit = 4208;
	return width <= 4208;
}

bool DrvIsp_CheckLineBufferCapability(u32 width, u32 *limit)
{
	return isp_hal_check_line_buffer(width, limit);
}
EXPORT_SYMBOL(DrvIsp_CheckLineBufferCapability);

/* MIU request length and threshold of an RDMA: only DRAM kind 1 sets them. */
void isp_hal_rdma_request_params(int width, int height, u8 *length, u8 *threshold)
{
	u8 v = 0;

	if (isp_hal_dram_type() == 1)
		v = width == 1280 && height == 720 ? 0x28 : 0x40;
	*length = v;
	*threshold = v;
}

void DrvIsp_RDMA_GetMiuReqParam(int width, int height, u8 *length, u8 *threshold)
{
	isp_hal_rdma_request_params(width, height, length, threshold);
}
EXPORT_SYMBOL(DrvIsp_RDMA_GetMiuReqParam);

void isp_hal_wdma_request_params(u16 node, u16 ring, u16 comp, u8 *req, u8 *burst)
{
	bool kind1 = isp_hal_dram_type() == 1;

	*req = kind1 ? 0x1e : 0x10;
	*burst = kind1 ? 0x40 : 0x20;
}

void DrvIsp_WDMA_GetMiuReqParam(u16 node, u16 ring, u16 comp, u8 *req, u8 *burst)
{
	isp_hal_wdma_request_params(node, ring, comp, req, burst);
}
EXPORT_SYMBOL(DrvIsp_WDMA_GetMiuReqParam);

u32 isp_hal_vif_hdr_offset(void)
{
	return 1;
}

u32 DrvIsp_Vif_GetHdrChOffset(void)
{
	return isp_hal_vif_hdr_offset();
}
EXPORT_SYMBOL(DrvIsp_Vif_GetHdrChOffset);

u32 isp_hal_yuv_pipe(void)
{
	return 0;
}

u32 DrvIsp_GetYuvPipeId(void)
{
	return isp_hal_yuv_pipe();
}
EXPORT_SYMBOL(DrvIsp_GetYuvPipeId);
