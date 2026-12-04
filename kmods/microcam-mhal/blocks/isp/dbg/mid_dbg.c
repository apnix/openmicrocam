/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * ISPMID debug layer: FPGA pattern-gen tables, debug forcing, raw capture callbacks,
 * /dev/ispmid console and ioctl, and sysfs ispmid_info formatter
 * [R isp-2-ispmid-mload-ispscl.md §9].
 */
#include "dbg.h"
#include <linux/fs.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <microcam_linux.h>
#include <mhal/clocks.h>
#include "../hal/hal.h"

static struct cq_iface *dbg_cmdq;
static s32 dbg_cmdq_id = -1;
static struct isp_dbg_cmdq_mmap dbg_cmdq_mmap;
static struct isp_open_attr fpga_attr;
static char ut_report[128];
static struct file *ut_report_file;

/* A file of the console's, NULL when it does not open. */
static struct file *dbg_open(const char *path, int flags)
{
	struct file *f = filp_open(path, flags, 0);

	return IS_ERR(f) ? NULL : f;
}

struct riu_pair {
	u32 addr;
	u16 val;
};

/* Write each register of a list, in its order, through the RIU window. */
static void riu_write_list(const struct riu_pair *pairs, u32 count)
{
	u8 *base = isp_mid_riu_base();
	u32 i;

	for (i = 0; i < count; i++)
		*(u16 *)(base + ((pairs[i].addr << 1) & 0x1fffffeU)) = pairs[i].val;
}

void isp_dbg_configure_scaler_link(void)
{
	static const struct riu_pair table[] = {
		{ 0x133920, 0x0001 }, { 0x133924, 0x0001 }, { 0x133926, 0x0011 },
		{ 0x13392a, 0x01c2 }, { 0x13392c, 0x1e87 }, { 0x13392e, 0x1fb7 },
		{ 0x133930, 0x0107 }, { 0x133932, 0x0204 }, { 0x133934, 0x0064 },
		{ 0x133936, 0x1f68 }, { 0x133938, 0x1ed6 }, { 0x13393a, 0x01c2 },
		{ 0x133ed0, 0x0006 }, { 0x132500, 0x0001 }, { 0x130228, 0x0201 },
		{ 0x130210, 0x0100 }, { 0x130212, 0x0700 }, { 0x130210, 0x011f },
		{ 0x130212, 0x070f }, { 0x13022e, 0x0001 }, { 0x13022c, 0x0002 },
		{ 0x130208, 0x007f }, { 0x130200, 0x0001 },
	};

	riu_write_list(table, ARRAY_SIZE(table));
}

void isp_dbg_configure_test_pattern(int enable, u32 width, u32 height)
{
	static const struct riu_pair init_seq[] = {
		{ 0x101ea0, 0x0000 }, { 0x1038c2, 0x0400 }, { 0x130400, 0x8301 },
		{ 0x130440, 0x0013 }, { 0x130442, 0x02cf }, { 0x130444, 0x00ef },
		{ 0x130446, 0x0202 }, { 0x130448, 0x20ff }, { 0x13044a, 0x003f },
		{ 0x13044c, 0x003f }, { 0x13044e, 0x0000 }, { 0x130450, 0x0000 },
		{ 0x130456, 0x0000 }, { 0x130458, 0x0000 }, { 0x130496, 0x0000 },
		{ 0x130484, 0x0096 }, { 0x130486, 0x0815 }, { 0x130488, 0x0021 },
		{ 0x13048a, 0x0458 }, { 0x130480, 0x0500 }, { 0x130484, 0x0024 },
		{ 0x130480, 0x0300 }, { 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
		{ 0x13047c, 0x0000 }, { 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
		{ 0x13047c, 0x0000 }, { 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
		{ 0x13047c, 0x0000 }, { 0x13047c, 0x0000 }, { 0x13040c, 0x0000 },
		{ 0x13040e, 0x1340 }, { 0x130400, 0x9f05 }, { 0x130484, 0x0024 },
		{ 0x130480, 0x0300 }, { 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
		{ 0x13047c, 0x0000 }, { 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
		{ 0x13047c, 0x0000 }, { 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
		{ 0x13047c, 0x0000 }, { 0x13047c, 0x0000 },
	};
	static const struct riu_pair deinit_seq[] = {
		{ 0x13040c, 0x1f00 }, { 0x13040e, 0x0000 }, { 0x130460, 0x0000 },
		{ 0x130462, 0x0000 }, { 0x130466, 0x0000 }, { 0x130440, 0x0000 },
		{ 0x130400, 0x8001 },
	};
	u8 *base = isp_mid_riu_base();

	if (width < 2 || height < 2) {
		width = 1920;
		height = 1080;
	}
	if (enable) {
		/* the second pair is the ISP clock at 432 MHz (1038.61); where the generator is the clock framework's,
		 * the ISP's own clock is chosen */
		riu_write_list(init_seq, 1);
		if (mhal_clks_by_block())
			riu_write_list(init_seq + 1, 1);
		else
			isp_clock_select_parent(isp_pdev(), 1);
		riu_write_list(init_seq + 2, ARRAY_SIZE(init_seq) - 2);
		*(u16 *)(base + 0x260884) = (u16)(width - 1);
		*(u16 *)(base + 0x260888) = (u16)(height - 1);
	} else {
		/* the pattern generator is given 10 ms before it is switched off */
		msleep(10);
		riu_write_list(deinit_seq, ARRAY_SIZE(deinit_seq));
	}
}

static inline struct isp_channel *mid_chn(u32 ch)
{
	return ch < 32 ? g_tIspMidHandler.channel[ch] : NULL;
}

static inline bool chn_open(const struct isp_channel *c)
{
	return c && c->opened != 0;
}


/* ---- Debug forcing & info ---- */

void isp_dbg_set_sensor_rate(u32 pad, u32 fps)
{
	if (!(isp_skip_flags & 1)) {
		DrvSensorSetFPS(pad, fps);
		DrvSensorAeNotify(pad, 1);
	}
}

void *isp_dbg_mload(void)
{
	struct isp_channel *c = mid_chn(0);

	return c ? c->mload : NULL;
}

void isp_dbg_set_flags(u32 ch, u32 bit, u32 on)
{
	struct isp_channel *c = mid_chn(ch);
	u32 mask = 1U << (bit & 0xff);

	if (!c) {
		u32 *slot = &g_tIspMidHandler.ctrl_next[ch];
		u32 cur = *slot;

		*slot = (on ? (cur | mask) : (cur & ~mask)) | 0x80000000U;
	} else {
		u32 cur = c->ctrl;

		c->ctrl = on ? (cur | mask) : (cur & ~mask);
	}
}

void isp_dbg_ae_command(u32 ch, u32 idx, u32 val)
{
	struct isp_channel *c = mid_chn(ch);

	if (!chn_open(c)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, ch:%d data:%p\n", "CameraDebugAE", ch, c);
		return;
	}
	if (idx * 4 < 8)
		c->ae_debug[idx] = val;
	else if (isp_mid_log_mask() & 1)
		printk("[DbgAE] cmd out of range!!\n");
}

void isp_dbg_awb_command(u32 ch, u32 idx, u32 val)
{
	struct isp_channel *c = mid_chn(ch);

	if (!chn_open(c)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, ch:%d data:%p\n", "CameraDebugAWB", ch, c);
		return;
	}
	if (idx * 4 < 0x14)
		c->awb_debug[idx] = val;
	else if (isp_mid_log_mask() & 1)
		printk("[DbgAWB] cmd out of range!!\n");
}

void isp_dbg_af_command(void)
{
}

void isp_dbg_iq_command(u32 ch, u32 idx, u32 val)
{
	struct isp_channel *c = mid_chn(ch);

	if (!chn_open(c)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, ch:%d data:%p\n", "CameraDebugIQ", ch, c);
		return;
	}
	if (idx * 4 < 0x98) {
		u32 slot = c->iq_slot;

		c->iq[slot].shadow.debug[idx] = val;
	} else if (isp_mid_log_mask() & 1) {
		printk("[DbgIQ] cmd out of range!!\n");
	}
}

int isp_dbg_report_channel(void *unused, char *buf, int size)
{
	u32 opened = isp_mid_count_open_channels();
	int pos = 0;
	u32 ch;
	struct isp_channel *c0;

	if (opened == 0 || opened > 32)
		return 0;

	pos += snprintf(buf + pos, size - pos, "ChipRev: %d, Bus: %d, ResId: %d\n", (int)isp_mid_chip.revision,
			DrvIsp_ReadDramId(), DrvIsp_ReadResolutionId());
	pos += snprintf(buf + pos, size - pos, "Total ISP process channel num : %d\n", opened);
	pos += snprintf(buf + pos, size - pos, " =============================================================================================================\n");
	pos += snprintf(buf + pos, size - pos, "  Ch  InW  InH Mod HDR 3DNR Rot Fmt BayID RGBIR SnrID ShDly GnDly ShDiff GnDiff CtrlFlag Cus3A  nFrmCnt MaxUse\n");
	pos += snprintf(buf + pos, size - pos, " -------------------------------------------------------------------------------------------------------------\n");

	for (ch = 0; ch < 32; ch++) {
		struct isp_channel *c = mid_chn(ch);

		if (!chn_open(c))
			continue;
		pos += snprintf(buf + pos, size - pos, "  %2d %4d %4d   %d   %d    %d   %d  %2d     %d     %d 0x%03x     %d     %d      %d      %d     0x%02x  0x%02x %8lld      %d\n", ch, c->inout.in.width, c->inout.in.height, c->inout.mode, c->inout.hdr, c->dnr_level, c->inout.rotation, c->inout.depth, c->inout.bayer_phase, c->inout.bayer_order, c->sensor & 0xfffU, c->plane.shutter_delay, c->plane.gain_delay, c->shutter_offset, c->gain_offset, c->ctrl, c->cus3a, c->frame, isp_pool_high_water(c->stats.pool));
	}

	pos += snprintf(buf + pos, size - pos, " =============================================================================================================\n");
	pos += snprintf(buf + pos, size - pos, "\n =====================================================================================================================================================\n");
	pos += snprintf(buf + pos, size - pos, "  Ch fps   VifCnt(done)  MetaFID(done)   CtxCnt  IQFsCnt(Lost)  IQFeCnt(Lost)  FDIrqCnt Time(SW) Time(HW)  FenceID MLost  Stats_Buf_Put  Stats_Buf_Get\n");
	pos += snprintf(buf + pos, size - pos, " -----------------------------------------------------------------------------------------------------------------------------------------------------\n");

	for (ch = 0; ch < 32; ch++) {
		struct isp_channel *c = mid_chn(ch);

		if (!chn_open(c) || c->inout.frame_mode == 0)
			continue;
		pos += snprintf(buf + pos, size - pos, "  %2d  %2d %8lld(%4d) %8lld(%4d) %8d %8d(%4d) %8d(%4d)  %8d     %4d    %5d %8d  %4d  %13d  %13d\n", ch, c->fps, c->vif_snap, ((u32)c->vif_frame_done) % 10000U, c->meta_frame, ((u32)c->meta_done) % 10000U, c->fps_frames, c->iq_fs_count, c->iq_fs_lost, c->iq_fe_count, c->iq_fe_lost, DrvIsp_GetFrameDoneIrqsCnt(ch), c->proc_time, c->hw_time * 100U, c->done_fence, c->mload_lost, c->stats_get, c->stats_put);
	}

	pos += snprintf(buf + pos, size - pos, " =====================================================================================================================================================\n");
	pos += snprintf(buf + pos, size - pos, "MaxCmdQWr\t: %d\n", g_tIspMidHandler.largest_batch);

	c0 = mid_chn(0);
	if (!c0 || c0->inout.frame_mode != 0) {
		void *h = DrvIsp_GetHandle();

		pos += snprintf(buf + pos, size - pos, "RDMA Fence(Done): %u(%u)\n", (u16)g_tIspMidHandler.ctx_seq, DrvIsp_GetRdmaFenceID(h, 0));
		pos += snprintf(buf + pos, size - pos, "RDMA debug ID\t: 0x%04x\n", DrvIsp_GetRdmaFenceID(h, 1));
		pos += snprintf(buf + pos, size - pos, "nFDLastRdmaFenceID(Done): %u; FD_FrameCounter: %u\n", (u16)g_tIspMidHandler.last_fence, g_tIspMidHandler.done_count);
	} else {
		void *h = DrvIsp_GetHandle();

		pos += snprintf(buf + pos, size - pos, "ISP Fence(Done)\t: %u(%u)\n", 0U, DrvIsp_GetDebugFenceID(h, 2));
		if (isp_skip_flags & 8) {
			u32 b, i;
			void **slots = g_tIspMidHandler.batches.items;

			for (b = 0; b < 2; b++) {
				const u8 *va = isp_pool_buffer_cpu(slots[b]);

				for (i = 0; i < 50; i++)
					pos += snprintf(buf + pos, size - pos, "CmdQBuf\t: %u 0x%x, %d\n", i, *(const u32 *)(va + i * 8), *(const u16 *)(va + i * 8 + 4));
			}
		}
	}

	if (c0)
		pos += snprintf(buf + pos, size - pos, "AWB\t\t: R=%u, GR=%u, GB=%u, B=%u \n", c0->awb_gains[0], c0->awb_gains[1], c0->awb_gains[2], c0->awb_gains[3]);

	buf[pos] = '\0';
	return pos;
}

/* ---- Raw capture and tool DMA request helpers ---- */

u8 isp_dbg_dma_requested(u32 ch, u32 *addr_out)
{
	static const char log_name[] = "CameraIspCheckExtDmaRequestFromTool";
	struct isp_channel *c;
	u8 found = 0;
	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	c = mid_chn(ch);
	if (!chn_open(c)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, line:%d error!\n", log_name, __LINE__);
	} else if (c->tool_ext_req) {
		*addr_out = c->tool_ext_addr;
		c->tool_ext_req = 0;
		if (isp_mid_log_mask() & 1)
			printk("[%s] Ch = %d\n", log_name, ch);
		c->raw_state = c->raw_state + 1;
		found = 1;
	}
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return found;
}

u32 isp_dbg_query_dma(void *ctx, void *port_cfg)
{
	const struct isp_instance *inst = ctx;
	struct isp_ext_dma_port *port = port_cfg;
	u32 addr = 0;
	u32 rot;

	if (!inst || !port) {
		if (isp_mid_log_mask() & 2)
			printk("[%s] line: %d, Ctx=%p, Cfg=%p\n", "_MHalIspCheckExtDmaRequestFromTool", __LINE__, ctx, port_cfg);
		return 0;
	}
	if (!isp_dbg_dma_requested(inst->channel, &addr))
		return 0;

	port->image.enable = 1;
	port->image.pixel = 0;
	port->image.address[0] = addr;
	port->image.address[1] = addr;
	port->crop = 0;
	port->x = 0;
	port->y = 0;

	rot = inst->rotation;
	if (rot == 1 || rot == 3 || rot == 6 || rot == 7) {
		port->image.pitch[0] = inst->height << 1;
		port->image.pitch[1] = inst->height << 1;
		port->width = (u16)inst->height;
		port->height = (u16)inst->width;
	} else {
		port->image.pitch[0] = inst->width << 1;
		port->image.pitch[1] = inst->width << 1;
		port->width = (u16)inst->width;
		port->height = (u16)inst->height;
	}
	return 1;
}

static void hdr_raw_cmdq_program(void *isp, u32 irq_id, bool is_fetch,
				 u32 bpp, u32 addr, u32 enable_flag, u32 fence_id, u16 fence_val)
{
	struct cq_iface *svc = g_tIspMidHandler.service;
	struct cq_iface *saved;

	if (!svc)
		return;

	saved = g_tIspMidHandler.target;
	g_tIspMidHandler.target = svc;
	isp_frame_switch_cmdq(1);
	DrvIsp_ClrCmdqIrq(isp, irq_id);
	isp_cmdq_wait_event(svc, irq_id);
	DrvIsp_ClrCmdqIrq(isp, irq_id);
	/* The HDR flag turns on both compression and the eighth-height ring. */
	if (is_fetch)
		DrvIsp_RawFetchPitchAddrConfig(isp, 1, g_tIspMidHandler.hdr_buf.width, g_tIspMidHandler.hdr_buf.height, bpp, addr,
					       enable_flag, enable_flag, g_tIspMidHandler.hdr_buf.stride, 0);
	else
		DrvIsp_RawStorePitchAddrConfig(isp, 1, 1, g_tIspMidHandler.hdr_buf.width, g_tIspMidHandler.hdr_buf.height, bpp, addr,
					       enable_flag, 1);
	DrvIsp_SetDebugFenceID(isp, fence_id, fence_val);
	isp_frame_switch_cmdq(2);
	g_tIspMidHandler.target = saved;
}

void isp_dbg_hdr_read_done(void *data, u32 event)
{
	struct isp_channel *c = data;
	void *isp = DrvIsp_GetHandle();
	u32 state;

	if (!chn_open(c) || !isp_mid_uses_hdr_pipe(c->mode)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, line:%d error!\n", "CameraIsp_CaptureHdrRawRdmaDoneProc", __LINE__);
		return;
	}

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	state = c->raw_state;
	if (state & 0x80000000U) {
		if ((state & 0x7fffffffU) == 0 && c->raw_addr != 0) {
			hdr_raw_cmdq_program(isp, 0x100, true, c->inout.depth,
					     c->raw_addr, 0, 5, 0xaa);
			c->raw_state = state + 1;
		}
		c->raw_steps = c->raw_steps + 1;
		if (isp_mid_log_mask() & 1)
			printk("[R1] VpeCmdQ = %p, (0x%x, 0x%x)\n", g_tIspMidHandler.target, c->raw_state, c->raw_steps);
	} else if (state != 0) {
		hdr_raw_cmdq_program(isp, 0x100, true, c->inout.depth,
				     g_tIspMidHandler.hdr_buf.miu, 1, 5, 0);
		DrvIsp_RegisterCallback(isp, 3, NULL, NULL);
		c->raw_state = state + 1;
		c->raw_steps = c->raw_steps + 1;
		if (isp_mid_log_mask() & 1)
			printk("[R2] VpeCmdQ = %p, (0x%x, 0x%x)\n", g_tIspMidHandler.target, c->raw_state, c->raw_steps);
	}
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
}

void isp_dbg_hdr_write_done(void *data, u32 event)
{
	struct isp_channel *c = data;
	void *isp = DrvIsp_GetHandle();
	u32 step;

	if (!chn_open(c) || !isp_mid_uses_hdr_pipe(c->mode)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, line:%d error!\n", "CameraIsp_CaptureHdrRawWdmaDoneProc", __LINE__);
		return;
	}

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	step = c->raw_steps;
	if (step == 0) {
		if (c->raw_addr != 0) {
			hdr_raw_cmdq_program(isp, 0x80, false, c->inout.depth,
					     c->raw_addr, 0, 4, 0x55);
			c->raw_state = c->raw_state | 0x80000000U;
			if (isp_mid_log_mask() & 1)
				printk("[W1] VpeCmdQ = %p, (0x%x, 0x%x)\n", g_tIspMidHandler.target, c->raw_state, step);
		}
	} else if (step == 2) {
		hdr_raw_cmdq_program(isp, 0x80, false, c->inout.depth,
				     g_tIspMidHandler.hdr_buf.miu, 1, 4, 0);
		c->raw_state = c->raw_state & 0x7fffffffU;
		DrvIsp_RegisterCallback(isp, 6, NULL, NULL);
		if (isp_mid_log_mask() & 1)
			printk("[W2] VpeCmdQ = %p, (0x%x, 0x%x)\n", g_tIspMidHandler.target, c->raw_state, step);
	}
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
}

void isp_dbg_raw_write_done(void *data, u32 event)
{
	struct isp_channel *c = data;
	static const char log_name[] = "CameraIsp_CaptureRawDmaDoneProc";
	void *isp = DrvIsp_GetHandle();
	if (!chn_open(c)) {
		if (isp_mid_log_mask() & 2)
			printk("%s, line:%d error!\n", log_name, __LINE__);
		return;
	}

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	isp_frame_switch_cmdq(0);
	if (c->raw_state != 0) {
		DrvIsp_RawStorePipeDisable(isp, 0);
		DrvIsp_RegisterCallback(isp, 5, NULL, NULL);
		if (isp_mid_log_mask() & 1)
			printk("[%s] Pipe0 DONE\n", log_name);
	}
	if (g_tIspMidHandler.batch_mode)
		isp_frame_switch_cmdq(2);
	if (isp_mid_log_mask() & 1)
		printk("[R]\n");
	c->raw_state = c->raw_state + 1;
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
}

int isp_dbg_capture_hdr(u32 ch, u32 en, u32 miu, u32 w, u32 h, u32 depth)
{
	static const char log_name[] = "CameraIsp_CaptureHdrPipeRawImage";
	void *isp = DrvIsp_GetHandle();
	struct isp_channel *c = mid_chn(ch);
	if (!chn_open(c) || !isp_mid_uses_hdr_pipe(c->mode) ||
	    isp_mid_is_frame_mode(c->inout.mode) == 1) {
		if (isp_mid_log_mask() & 2)
			printk("%s, line:%d error!\n", log_name, __LINE__);
		return -1;
	}
	if (c->inout.in.width != w || c->inout.in.height != h || c->inout.depth != depth) {
		if (isp_mid_log_mask() & 2) {
			printk("%s, line:%d error!\n", log_name, __LINE__);
			printk("Input (w,h,d)=(%d,%d,%d), Ch (w,h,d)=(%d,%d,%d)\n", w, h, depth, c->inout.in.width, c->inout.in.height, c->inout.depth);
		}
		return -1;
	}
	if (!en) {
		DrvIsp_RegisterCallback(isp, 3, NULL, NULL);
		DrvIsp_RegisterCallback(isp, 6, NULL, NULL);
		c->raw_addr = 0;
		if (isp_mid_log_mask() & 1)
			printk("Disable HDR P1 Raw capture[0x%x][0x%x]\n", c->raw_state, c->raw_steps);
	} else {
		DrvIsp_RegisterCallback(isp, 3, isp_dbg_hdr_read_done, c);
		DrvIsp_RegisterCallback(isp, 6, isp_dbg_hdr_write_done, c);
		c->raw_state = 0;
		c->raw_steps = 0;
		c->raw_addr = (miu + 0xfU) & 0x7ffffff0U;
		if (isp_mid_log_mask() & 1)
			printk("[%s] width=%d, height=%d, depth=%d, addr=0x%x\n", log_name, w, h, depth, c->raw_addr);
	}
	return 0;
}

int isp_dbg_capture_raw(u32 ch, u32 pipe, u32 miu)
{
	void *isp = DrvIsp_GetHandle();
	struct isp_channel *c = mid_chn(ch);

	/* frame mode is a property of the channel's open mode (+0x10) */
	if (!chn_open(c) || isp_mid_is_frame_mode(c->mode) == 1) {
		if (isp_mid_log_mask() & 2)
			printk("%s, line:%d error!\n", "CameraIsp_CaptureRawImage", __LINE__);
		return -1;
	}
	if (pipe == 0) {
		u32 w = (*(u16 *)(&c->inout.plane_w) + 3U) & ~3U;
		u32 h = *(u16 *)(&c->inout.plane_h);

		isp_fmode_capture_enable(ch, 1, miu, w, h, 0);
		DrvIsp_RegisterCallback(isp, 5, isp_dbg_raw_write_done, c);
	} else if (pipe == 1) {
		isp_dbg_capture_hdr(ch, 1, miu,
						 *(u16 *)(&c->inout.plane_w),
						 *(u16 *)(&c->inout.plane_h),
						 c->inout.depth);
	}
	return 0;
}

u32 isp_dbg_capture_size(u32 ch, void *out)
{
	u32 *p = out;

	return isp_fmode_capture_size(ch, p[2], &p[0], &p[1], &p[3]) ? 5 : 0;
}

u32 isp_dbg_request_raw(u32 ch, const u32 *req)
{
	if (!req || !req[1])
		return 12;
	return (u32)isp_dbg_capture_raw(ch, req[0], req[1]);
}

u32 isp_dbg_enable_output_capture(u32 ch, const u32 *req)
{
	u32 ret;

	if (!req[3] || !req[1] || !req[2])
		return 12;

	isp_mid_unlock();
	printk("[MS_CAM_EnableISPOutImage] node = %d, enable = %d\n", req[4], req[0]);
	if (req[0] && (req[4] == 0 || req[4] == 2)) {
		u32 raw[2] = { 0, req[3] };

		ret = isp_dbg_request_raw(ch, raw);
	} else {
		ret = (u32)isp_fmode_capture_enable(ch, req[0], req[3], req[1], req[2], req[4]);
	}
	isp_mid_lock();
	return ret;
}

u32 isp_dbg_request_hdr(u32 ch, const u32 *req)
{
	static const char log_name[] = "MS_CAM_CaptureHdrRawImage";
	if (!req[3] || !req[1] || !req[2])
		return 12;
	printk("[%s] node = %d, enable = %d\n", log_name, req[4], req[0]);
	if (!req[0])
		return (u32)isp_dbg_capture_hdr(ch, 0, req[3], req[1], req[2], req[5]);

	printk("[%s] MIU = 0x%x\n", log_name, req[3]);
	{
		u32 raw[2] = { 1, req[3] };

		return isp_dbg_request_raw(ch, raw);
	}
}

/* ---- CMDQ test helpers ---- */

void isp_dbg_alloc_cmdq(struct isp_dbg_cmdq_mmap *info)
{
	void *va = NULL;
	u32 phy = 0, miu = 0;

	if (mhal_dmem_alloc("CMDMEM", 0x80000, &va, &phy, &miu) != 0) {
		if (isp_mid_log_mask() & 2)
			printk("[CMDQ]can't allocate cmdq memory\n");
		return;
	}
	info->cmd_phy = phy;
	info->cmd_va = va;
	info->cmd_size = 0x80000;
	memset(va, 0, 0x80000);

	if (mhal_dmem_alloc("MLOADMEM", 0x80000, &va, &phy, &miu) != 0) {
		if (isp_mid_log_mask() & 2)
			printk("[CMDQ]can't allocate MLOAD memory\n");
		return;
	}
	info->mload_phy = phy;
	info->mload_va = va;
	info->mload_size = 0x80000;
	memset(va, 0, 0x80000);
}

int isp_dbg_acquire_cmdq(void)
{
	u32 buf_cfg[4] = { 0x20000, 0x20, 0, 0 };
	struct cq_iface *svc;

	if (dbg_cmdq)
		return 0;

	dbg_cmdq_id = MHAL_CMDQ_GetFreeId();
	svc = MHAL_CMDQ_GetSysCmdqService(dbg_cmdq_id, buf_cfg, 0);
	dbg_cmdq = svc;
	if (!svc) {
		if (isp_mid_log_mask() & 2)
			printk("[%s] Error, Can't get VPE CmdQ Service!! CmdQ ID = %d\n", "CameraCmdqGetVpeCmdqService", dbg_cmdq_id);
		return -1;
	}
	if (isp_mid_log_mask() & 1)
		printk("VPE CmdQ Free ID = %d, VpeCmdQHnd = 0x%x\n", dbg_cmdq_id, (u32)(uintptr_t)svc);
	return 0;
}

void isp_dbg_release_cmdq(void)
{
	if (!dbg_cmdq)
		return;
	MHAL_CMDQ_ReleaseSysCmdqService(dbg_cmdq_id);
	MHAL_CMDQ_ReleaseId(dbg_cmdq_id);
	dbg_cmdq = NULL;
	dbg_cmdq_id = -1;
}

/* ---- /dev/ispmid console (write) ---- */

static u32 hdr_depth_code(u32 prec)
{
	static const char *const msg[4] = {
		"HDR 8-bits\n", "HDR 10-bits\n", "HDR 12-bits\n", "HDR 16-bits\n"
	};
	u32 code = prec == 0 ? 0 : prec == 1 ? 1 : prec == 3 ? 2 : 3;

	if (isp_mid_log_mask() & 1)
		printk("%s", msg[code]);
	return code;
}

/* isp_dbg_channel_write's commands, each given the parsed line. */

static void cmd_open(const struct dbg_line *l)
{
	CameraOpen(0);
}

/* A 1080p sensor channel with default attributes. */
static void cmd_openex(const struct dbg_line *l)
{
	struct isp_open_attr a;

	memset(&a, 0, sizeof(a));
	a.width = a.crop_x = a.out_w = 1920;
	a.height = a.crop_y = a.out_h = 1080;
	a.pixel = 3;
	MhalCameraOpen(&a);
}

static void cmd_close(const struct dbg_line *l)
{
	CameraClose();
}

static void cmd_swch(const struct dbg_line *l)
{
	isp_fmode_switch_context(l->arg[0]);
}

static void cmd_ctlflag(const struct dbg_line *l)
{
	isp_dbg_set_flags(l->arg[0], l->arg[1], l->arg[2] & 0xff);
}

static void cmd_fps(const struct dbg_line *l)
{
	isp_dbg_set_sensor_rate(l->arg[0], l->arg[1]);
}

static void cmd_log_en(const struct dbg_line *l)
{
	isp_mid_set_log_mask(l->arg[0], l->arg[1]);
}

static void cmd_isproot(const struct dbg_line *l)
{
	char *root = isp_mid_iq_directory();

	sscanf(l->text, "%*s %63s", root);
	if (isp_mid_log_mask() & 1)
		printk("[ISP] Change isp root to %s\n", root);
}

static void cmd_skip_func(const struct dbg_line *l)
{
	u32 bits = l->arg[0];

	printk("\n[Isp Skip] 0x%x\n", bits);
	isp_skip_flags = bits ? isp_skip_flags | bits : 0;
}

static void cmd_bypass_cus3a(const struct dbg_line *l)
{
	isp_api_set_3a_bypass(l->arg[0], l->arg[1]);
}

static void cmd_dbgae(const struct dbg_line *l)
{
	isp_dbg_ae_command(l->arg[0], l->arg[1], l->arg[2]);
}

static void cmd_dbgawb(const struct dbg_line *l)
{
	isp_dbg_awb_command(l->arg[0], l->arg[1], l->arg[2]);
}

static void cmd_dbgaf(const struct dbg_line *l)
{
	isp_dbg_af_command();
}

static void cmd_dbgiq(const struct dbg_line *l)
{
	isp_dbg_iq_command(l->arg[0], l->arg[1], l->arg[2]);
}

/* Sensor gain, ISP gain and brightness forced on a channel; 0 picks the neutral value. */
static void cmd_ae_gain(const struct dbg_line *l)
{
	struct isp_channel *c = mid_chn(l->arg[0]);

	if (!c)
		return;
	c->ae_out.long_exp.sensor_gain = l->arg[1] ?: 0x400;
	c->ae_out.long_exp.isp_gain = l->arg[2] ?: 0x400;
	c->ae_out.bv = l->arg[3] ?: 0xfffec000U;
	printk("\n------> SensorGain=%d, IspGain=%d, i4BVx16384=%d.-", c->ae_out.long_exp.sensor_gain, c->ae_out.long_exp.isp_gain, c->ae_out.bv);
}

static void cmd_cmdq(const struct dbg_line *l)
{
	if (isp_mid_log_mask() & 1)
		printk("MHAL_CMDQ_InitCmdqMmapInfo\n");
	memset(&dbg_cmdq_mmap, 0, sizeof(dbg_cmdq_mmap));
	isp_dbg_alloc_cmdq(&dbg_cmdq_mmap);
	if (MHAL_CMDQ_InitCmdqMmapInfo(&dbg_cmdq_mmap))
		return;
	printk("\n[MHAL_CMDQ_InitCmdqMmapInfo] SUCCESS");
	CameraInit();
}

static void cmd_cmdq_id(const struct dbg_line *l)
{
	CameraInit();
}

static void cmd_cmdq_riu_mode(const struct dbg_line *l)
{
	isp_frame_use_cmdq(NULL, 0);
}

static void cmd_cmdq_buf_mode(const struct dbg_line *l)
{
	isp_frame_use_cmdq(NULL, 1);
}

/* One register write through the command queue, kicked at once. */
static void cmd_cmdq_ut(const struct dbg_line *l)
{
	struct cq_iface *svc = g_tIspMidHandler.service;

	isp_frame_write_mask(svc, 0x1302, 0x68, 0x55aa, 0xffff);
	if (svc && svc->kick_off)
		svc->kick_off(svc);
}

static void cmd_cmdq_index_mode_dump(const struct dbg_line *l)
{
	isp_index_cmdq_dump(l->arg[0]);
}

/* The pattern generator replaces the sensor while VIF input is masked; a third number keeps it masked. */
static void cmd_vif_pat_on(const struct dbg_line *l)
{
	isp_frame_mask_vif_input(1, 0, 1);
	isp_dbg_configure_test_pattern(1, l->arg[0], l->arg[1]);
	if (!l->arg[2])
		isp_frame_mask_vif_input(1, 0, 0);
}

static void cmd_vif_pat_off(const struct dbg_line *l)
{
	isp_frame_mask_vif_input(1, 0, 1);
	isp_dbg_configure_test_pattern(0, 0, 0);
	isp_frame_mask_vif_input(1, 0, 0);
}

static void cmd_vif_mask_on(const struct dbg_line *l)
{
	isp_frame_mask_vif_input(1, 0, 1);
}

static void cmd_vif_mask_off(const struct dbg_line *l)
{
	isp_frame_mask_vif_input(1, 0, 0);
}

static void cmd_delay_100(const struct dbg_line *l)
{
	mdelay(100);
}

/* Prints a table of the MLOAD handle: arg 0 the entry's bytes (2, 4, 6 or 8), 1 the count, 2 the table id. */
static void cmd_mload_read(const struct dbg_line *l)
{
	u32 width = l->arg[0], i;
	const u16 *e;

	if (isp_mid_log_mask() & 1)
		printk("isp_buf_read fmt=%dBytes, size=%d, id=%d, ch=%d\n", l->arg[0], l->arg[1], l->arg[2], l->arg[3]);
	e = IspMLoadTableGet(isp_dbg_mload(), l->arg[2]);
	if (!e || (width != 2 && width != 4 && width != 6 && width != 8))
		return;
	for (i = 0; i < (u32)max(l->arg[1], 0); i++, e += width == 6 ? 4 : width / 2) {
		if (!(isp_mid_log_mask() & 1))
			continue;
		if (width == 2)
			printk("%d:0x%.4X\n", i, e[0]);
		else if (width == 4)
			printk("%d:0x%.4X,0x%.4X\n", i, e[0], e[1]);
		else
			printk("%d:0x%.4X,0x%.4X,0x%.4X\n", i, e[0], e[1], e[2]);
	}
}

/* The raw fetch DMA re-reads the HDR frame buffer; arg 1 = 9 asks for the second exposure. */
static void cmd_rdma_config(const struct dbg_line *l)
{
	u32 ch = g_tIspMidHandler.active_channel;
	struct isp_channel *c = mid_chn(ch);
	u32 cfg[11] = { 0 };
	u32 depth;

	if (!c)
		return;
	depth = hdr_depth_code(c->inout.depth);
	cfg[1] = g_tIspMidHandler.hdr_buf.width;
	cfg[0] = depth == 2 ? cfg[1] : cfg[1] * 2;
	cfg[2] = g_tIspMidHandler.hdr_buf.height;
	cfg[4] = depth;
	cfg[5] = c->inout.bayer_phase;
	cfg[7] = g_tIspMidHandler.hdr_buf.miu;
	cfg[8] = l->arg[1] == 9;
	CameraRawFetch(ch, l->arg[0] != 0, (int)(uintptr_t)cfg, 0);
}

static void cmd_rdma_trigger(const struct dbg_line *l)
{
	CameraRawFetchTrigger(g_tIspMidHandler.active_channel, l->arg[0] != 0);
}

static void cmd_wdma_config(const struct dbg_line *l)
{
	u32 ch = g_tIspMidHandler.active_channel;
	struct isp_channel *c = mid_chn(ch);
	u32 cfg[19] = { 0 };

	if (!c)
		return;
	cfg[2] = g_tIspMidHandler.hdr_buf.width;
	cfg[0] = cfg[1] = cfg[2] * 2;
	cfg[3] = g_tIspMidHandler.hdr_buf.height;
	cfg[4] = hdr_depth_code(c->inout.depth);
	cfg[5] = c->inout.bayer_phase;
	cfg[6] = cfg[7] = g_tIspMidHandler.hdr_buf.miu;
	cfg[8] = 1;
	cfg[18] = l->arg[0];
	CameraRawStore(ch, l->arg[0] ? 10 : 0, cfg);
}

/* The FPGA bring-up commands build fpga_attr step by step; fpga_open opens it. */
static void cmd_fpga_init(const struct dbg_line *l)
{
	struct isp_open_attr *a = &fpga_attr;
	int w = l->arg[1], h = l->arg[2], mode = l->arg[3];

	memset(a, 0, sizeof(*a));
	if (l->arg[0] < 4)
		a->channel = l->arg[0];
	a->width = w > 0 && w <= 4208 ? w : 1920;
	a->height = h > 0 && h <= 3048 ? h : 1080;
	a->mode = mode < 6 ? mode : 0;
	printk("\nInit-> Ch=%d, Width=%d, Height=%d, eMode=%d", a->channel, a->width, a->height, a->mode);
	a->crop_x = a->out_w = a->width;
	a->crop_y = a->out_h = a->height;
	a->pixel = a->mode == 1 || a->mode == 2 ? 4 : 3;
	a->yuv_order = 1;
	a->ack_tie = 1;
	if (a->mode == 1 || a->mode == 3)
		a->hdr = 2;
}

static void cmd_fpga_imi(const struct dbg_line *l)
{
	fpga_attr.imi = 8;
	fpga_attr.open_imi = 1;
	fpga_attr.pixel = 2;
}

static void cmd_fpga_hdr(const struct dbg_line *l)
{
	fpga_attr.mode = 1;
}

static void cmd_fpga_tie1(const struct dbg_line *l)
{
	fpga_attr.ack_tie = 1;
}

static void cmd_fpga_3dnr(const struct dbg_line *l)
{
	fpga_attr.nr3d = 2;
}

/* Rotation in degrees; 90 and 270 swap the crop. */
static void cmd_fpga_rot(const struct dbg_line *l)
{
	struct isp_open_attr *a = &fpga_attr;
	bool quarter = l->arg[0] == 90 || l->arg[0] == 270;

	a->nr3d = 1;
	switch (l->arg[0]) {
	case 90:  a->rotation = 1; break;
	case 180: a->rotation = 2; break;
	case 270: a->rotation = 3; break;
	case 360: a->rotation = 4; break;
	case 720: a->rotation = 5; break;
	default:  a->rotation = 0; break;
	}
	a->crop_x = quarter ? a->height : a->width;
	a->crop_y = quarter ? a->width : a->height;
}

static void cmd_fpga_open(const struct dbg_line *l)
{
	if (mid_chn(fpga_attr.channel)) {
		fpga_attr.memory = &g_tIspMidHandler.memory;
		return;
	}
	strcpy(ut_report, MhalCameraOpen(&fpga_attr) ?
	       "Isp CameraOpen() Pipe FAIL\n" : "Isp CameraOpen() Pipe PASS\n");
}

static void cmd_mhal_tie1(const struct dbg_line *l)
{
	printk("\n[Mhal Tie1] Ch=%d, En=%d", l->arg[0], l->arg[1]);
	CameraIspConfigAckTie1(l->arg[0], l->arg[1] & 0xff);
}

/* Channel 0's HDR frame buffer, allocated in HDR mode whatever mode the FPGA attributes hold. */
static void cmd_frame_buf(const struct dbg_line *l)
{
	struct isp_open_attr *a = &fpga_attr;
	u32 mode = a->mode;
	struct isp_channel *c0 = mid_chn(0);

	a->mode = 1;
	a->imi = 0;
	if (isp_hdr_alloc(0, a, c0, c0 ? &c0->inout : NULL)) {
		strcpy(ut_report, "ISP_FRAME_BUF FAIL\n");
		if (isp_mid_log_mask() & 2)
			printk("[%s] line: %d CameraIsp_HdrPipeAllocateBuffer Error!!!!!\n", __func__, __LINE__);
		return;
	}
	strcpy(ut_report, "ISP_FRAME_BUF PASS\n");
	a->mode = mode;
	printk("\nHDR width=%d, height=%d, pitch=%d, precision=%d", g_tIspMidHandler.hdr_buf.width, g_tIspMidHandler.hdr_buf.height, g_tIspMidHandler.hdr_buf.stride, c0 ? c0->inout.depth : 0);
	printk("\nHDR buffer vir=0x%x, miu=0x%x, phy=0x%x, size=%d", (u32)(uintptr_t)g_tIspMidHandler.hdr_buf.va, g_tIspMidHandler.hdr_buf.miu, g_tIspMidHandler.hdr_buf.pa, g_tIspMidHandler.hdr_buf.size);
}

static void cmd_fill_buf(const struct dbg_line *l)
{
	char path[64] = "isp_wdma_raw.bin";
	struct file *fh;

	sscanf(l->text, "%*s %63s", path);
	printk("\n[fill_buf] to open file: %s ...\n", path);
	fh = dbg_open(path, O_RDONLY);
	if (!fh) {
		printk("\n....... open file FAIL !!!");
		return;
	}
	kernel_read(fh, (void *)(uintptr_t)g_tIspMidHandler.hdr_buf.va, g_tIspMidHandler.hdr_buf.size, &fh->f_pos);
	filp_close(fh, NULL);
	printk("\n....... load file done ~~~");
}

/* Writes a buffer to a file the console creates (O_CREAT | O_RDWR). */
static void save_file(const char *path, void *data, u32 size, const char *done)
{
	struct file *fh = dbg_open(path, O_RDWR | O_CREAT);

	if (!fh)
		return;
	if (data)
		kernel_write(fh, data, size, &fh->f_pos);
	filp_close(fh, NULL);
	printk(done);
}

static void cmd_save_raw(const struct dbg_line *l)
{
	save_file("IspWdmaRaw.Bin", g_tIspMidHandler.hdr_buf.va, g_tIspMidHandler.hdr_buf.size, "\n[save_raw] Done...\n");
}

static void cmd_save_dma(const struct dbg_line *l)
{
	const struct isp_open_attr *a = &fpga_attr;
	bool rotated = a->rotation == 1 || a->rotation == 3;

	save_file(rotated ? "IspOutput_ROT.Bin" : "IspOutput.Bin", (void *)(uintptr_t)a->imi,
		  a->crop_x * a->crop_y * 2U, "\n[save_dma] Done...\n");
}

/* A DMA buffer of bytes_per_px × the FPGA crop; its address goes to the attributes' imi. */
static int fpga_dma_buffer(const char *name, u32 bytes_per_px, u32 *miu, u32 *phy, void **va)
{
	struct isp_open_attr *a = &fpga_attr;
	int err;

	*miu = *phy = 0;
	*va = NULL;
	err = isp_mid_alloc_dma(0, (void *)a->memory, name, a->crop_x * a->crop_y * bytes_per_px,
				   phy, va, miu, 0);
	if (!err)
		a->imi = (u32)(uintptr_t)*va;
	return err;
}

static void cmd_isp_raw(const struct dbg_line *l)
{
	u32 miu, phy;
	void *va;

	if (fpga_dma_buffer("isp_raw", 4, &miu, &phy, &va))
		return;
	printk("\nIsp RAW: Phs:0x%x, Virt:0x%x, Miu:0x%x\n", phy, (u32)(uintptr_t)va, miu);
	printk("CameraIsp_CaptureRawImage Pipe: %d Start...\n", l->arg[0]);
	isp_dbg_capture_raw(0, l->arg[0] != 0, miu);
}

/* ISP output stored to a buffer; a nonzero argument masks the input while the store is set up. */
static void cmd_isp_dma(const struct dbg_line *l)
{
	struct isp_open_attr *a = &fpga_attr;
	u32 miu, phy;
	void *va;

	if (l->arg[0]) {
		isp_frame_mask_vif_input(a->mode, 0, 1);
		mdelay(50);
	}
	if (!fpga_dma_buffer("isp_dma", 2, &miu, &phy, &va)) {
		printk("Isp Dma: Phs:0x%x, Virt:0x%x, Miu:0x%x, OutW=%d, OutH=%d", phy, (u32)(uintptr_t)va, miu, a->crop_x, a->crop_y);
		isp_fmode_capture_enable(a->channel, 1, miu, a->crop_x, a->crop_y,
					   a->channel == 2 ? 9 : 4);
	}
	if (l->arg[0])
		isp_frame_mask_vif_input(a->mode, 0, 0);
}

static void cmd_isp_dma_crop(const struct dbg_line *l)
{
	u32 miu, phy;
	void *va;

	if (fpga_dma_buffer("Isp_dma", 2, &miu, &phy, &va))
		return;
	printk("Isp Dma: Phs:0x%x, Virt:0x%x, Miu:0x%x", phy, (u32)(uintptr_t)va, miu);
	isp_fmode_capture_enable(0, 1, miu, 800, 480, 8);
}

/* Arg 0 halves the width first; arg 1 (below 16) moves to pipe channel + arg 1, from 2 on with a crop. */
static void cmd_ispscl_y2b(const struct dbg_line *l)
{
	struct isp_open_attr *a = &fpga_attr;
	struct ispscl_yuv2b_cfg cfg;
	int shift = l->arg[1] < 16 ? l->arg[1] : 0;

	if (!a->width || !a->height)
		return;
	printk("\nH_DN=%d, Uses %s, Pipe=%d", l->arg[0], shift ? "scl" : "yuv2b", a->channel + shift);
	if (l->arg[0]) {
		DrvIspScl_Yuv2B_H_DN(0, a->channel, 1, 0);
		a->width >>= 1;
		a->out_w = a->crop_x = a->width;
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.input_w = a->width;
	cfg.input_h = a->height;
	cfg.bayer = a->bayer;
	if (shift >= 2 && shift < 10) {
		cfg.crop_w = cfg.output_w = a->width;
		cfg.crop_h = cfg.output_h = a->height;
	}
	DrvIspScl_Yuv2B_Settle(0, a->channel + shift, &cfg, 1);
}

static void cmd_yuv_pipe2(const struct dbg_line *l)
{
	DrvIspScl_YuvPipe_Settle(0, fpga_attr.width, fpga_attr.height, 1);
}

/* The unit-test report: each command may leave a line in ut_report for this file. */
static void cmd_ut_file_open(const struct dbg_line *l)
{
	if (!ut_report_file)
		ut_report_file = dbg_open("unittest.report", O_RDWR | O_CREAT);
}

static void cmd_ut_file_close(const struct dbg_line *l)
{
	if (ut_report_file)
		filp_close(ut_report_file, NULL);
	ut_report_file = NULL;
}

static void ut_report_flush(void)
{
	if (ut_report_file)
		kernel_write(ut_report_file, ut_report, strlen(ut_report), &ut_report_file->f_pos);
	memset(ut_report, 0, 128);
}

/* PASS for each interrupt that has fired, and for channel 0's frame-start count. */
static void cmd_check_frame_start(const struct dbg_line *l)
{
	static const char *const irq_names[9] = {
		"AE_DONE", "AWB_DONE", "AWB_ROW_DONE", "AF_DONE", "MENULOAD_DONE",
		"ISPIF_VSYNC", "SW_INT_OUTPUT_DONE", "AE_WIN0_DONE", "ISP_BUSY_RISING_EDGE",
	};
	struct isp_channel *c0 = mid_chn(0);
	u32 i;

	for (i = 0; i < ARRAY_SIZE(irq_names); i++) {
		u32 n = DrvIsp_GetIrqsCnt(i);

		sprintf(ut_report, "GetIsr %s, Counter = %d; %s\n",
			irq_names[i], n, n ? "PASS" : "FAIL");
		ut_report_flush();
	}
	if (c0) {
		u32 frames = c0->frame;

		sprintf(ut_report, "Isp FrameStartProc() Counter : %d, %s\n",
			frames, frames ? "PASS" : "FAIL");
	}
}

static const struct dbg_cmd ispmid_cmds[] = {
	/* channels */
	{ "open", cmd_open },
	{ "openex", cmd_openex },
	{ "close", cmd_close },
	{ "swch", cmd_swch },
	{ "ctlflag", cmd_ctlflag },
	{ "fps", cmd_fps },
	/* settings */
	{ "log_en", cmd_log_en },
	{ "isproot", cmd_isproot },
	{ "skip_func", cmd_skip_func },
	{ "bypass_cus3a", cmd_bypass_cus3a },
	/* algorithm forcing */
	{ "dbgae", cmd_dbgae },
	{ "dbgawb", cmd_dbgawb },
	{ "dbgaf", cmd_dbgaf },
	{ "dbgiq", cmd_dbgiq },
	{ "ae_gain", cmd_ae_gain },
	/* command queue */
	{ "cmdq", cmd_cmdq },
	{ "cmdq_id", cmd_cmdq_id },
	{ "cmdq_riu_mode", cmd_cmdq_riu_mode },
	{ "cmdq_buf_mode", cmd_cmdq_buf_mode },
	{ "cmdq_ut", cmd_cmdq_ut },
	{ "cmdq_index_mode_dump", cmd_cmdq_index_mode_dump },
	{ "isp_mload_read", cmd_mload_read },
	/* VIF input */
	{ "vif_pat_on", cmd_vif_pat_on },
	{ "vif_pat_off", cmd_vif_pat_off },
	{ "vif_mask_on", cmd_vif_mask_on },
	{ "vif_mask_off", cmd_vif_mask_off },
	{ "delay_100", cmd_delay_100 },
	/* raw DMA */
	{ "rdma_config", cmd_rdma_config },
	{ "rdma_trigger", cmd_rdma_trigger },
	{ "wdma_config", cmd_wdma_config },
	{ "frame_buf", cmd_frame_buf },
	{ "fill_buf", cmd_fill_buf },
	{ "save_raw", cmd_save_raw },
	/* FPGA bring-up */
	{ "fpga_init", cmd_fpga_init },
	{ "fpga_vif", cmd_vif_pat_on },
	{ "fpga_imi", cmd_fpga_imi },
	{ "fpga_hdr", cmd_fpga_hdr },
	{ "fpga_tie1", cmd_fpga_tie1 },
	{ "fpga_3dnr", cmd_fpga_3dnr },
	{ "fpga_rot", cmd_fpga_rot },
	{ "fpga_open", cmd_fpga_open },
	{ "fpga_close", cmd_close },
	{ "mhal_tie1", cmd_mhal_tie1 },
	{ "isp_raw", cmd_isp_raw },
	{ "isp_dma", cmd_isp_dma },
	{ "isp_dma_crop", cmd_isp_dma_crop },
	{ "save_dma", cmd_save_dma },
	{ "ispscl_y2b", cmd_ispscl_y2b },
	{ "yuv_pipe2", cmd_yuv_pipe2 },
	/* unit-test report */
	{ "auto_ut_file_open", cmd_ut_file_open },
	{ "auto_ut_file_close", cmd_ut_file_close },
	{ "fpga_check_frame_start", cmd_check_frame_start },
};

ssize_t isp_dbg_channel_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *ppos)
{
	static const char log_name[] = "ispmid_fwrite";
	const struct dbg_cmd *cmd;
	struct dbg_line l;
	if (dbg_line_read(&l, ubuf, len, log_name))
		return len;
	if (isp_mid_log_mask() & 1)
		printk("[%s] CMD : %s\n", log_name, l.name);
	cmd = dbg_cmd_find(ispmid_cmds, ARRAY_SIZE(ispmid_cmds), l.name);
	if (cmd)
		cmd->run(&l);
	else if (isp_mid_log_mask() & 2)
		printk("Invalid command %s!!\n", l.name);
	ut_report_flush();
	dbg_line_free(&l);
	return len;
}

/* ---- /dev/ispmid ioctl ---- */

static u32 cmdq_mmap_inited;
static u64 ctx_sw_meta;

static u32 active_is_frame_mode(void)
{
	struct isp_channel *c = mid_chn(g_tIspMidHandler.active_channel);

	return c ? isp_mid_is_frame_mode(c->inout.mode) : 0;
}

static void ioctl_cmdq_subcmd(u32 sub, u32 ch)
{
	if (sub == 0x80) {
		if (cmdq_mmap_inited == 1)
			return;
		if (isp_mid_log_mask() & 1)
			printk("MHAL_CMDQ_InitCmdqMmapInfo\n");
		memset(&dbg_cmdq_mmap, 0, sizeof(dbg_cmdq_mmap));
		isp_dbg_alloc_cmdq(&dbg_cmdq_mmap);
		MHAL_CMDQ_InitCmdqMmapInfo(&dbg_cmdq_mmap);
		cmdq_mmap_inited = 1;
		if (isp_mid_log_mask() & 1)
			printk("===== MHAL_CMDQ_InitCmdqMmapInfo =====\n");
	} else if (sub == 0) {
		isp_frame_use_cmdq(NULL, active_is_frame_mode() == 0);
		isp_dbg_release_cmdq();
		if (isp_mid_log_mask() & 1)
			printk("VPE CmdQ OFF\n");
	} else if (sub == 1) {
		if (isp_dbg_acquire_cmdq() == 0) {
			isp_frame_use_cmdq(dbg_cmdq, active_is_frame_mode() == 0);
			if (isp_mid_log_mask() & 1)
				printk("VPE CmdQ ON\n");
		}
	} else if (sub == 2) {
		if (dbg_cmdq && dbg_cmdq->kick_off) {
			dbg_cmdq->kick_off(dbg_cmdq);
			if (isp_mid_log_mask() & 1)
				printk("KickOff VPE CmdQ\n");
		} else if (isp_mid_log_mask() & 2) {
			printk("MHAL_CMDQ_KickOffCmdq is NULL\n");
		}
	} else if (sub == 3) {
		if (dbg_cmdq && dbg_cmdq->kick_off && active_is_frame_mode()) {
			u16 target = (u16)g_tIspMidHandler.ctx_seq;
			int left = 500;

			while (left > 0) {
				msleep(1);
				if (DrvIsp_GetRdmaFenceID(DrvIsp_GetHandle(), 0) == target)
					break;
				left--;
			}
			if (left == 0 && (isp_mid_log_mask() & 1))
				printk("[%d]Wait CmdQ Timeout!!! LastFence = 0x%x, RdmaFence = 0x%x\n", 0, target, DrvIsp_GetRdmaFenceID(DrvIsp_GetHandle(), 0));
			if (isp_mid_log_mask() & 1)
				printk("[%d] Time out count = %d, (%d, %d)\n", 0, left, target, DrvIsp_GetRdmaFenceID(DrvIsp_GetHandle(), 0));
		}
	} else if (sub == 0x81) {
		CameraInit();
	} else if (sub == 0x8f) {
		CameraDeInit();
	} else if (sub == 0x88 && !active_is_frame_mode()) {
		int left = 500;
		u32 cnt = 0;

		while (left > 0) {
			isp_fmode_capture_count(ch, &cnt);
			msleep(1);
			if (cnt)
				break;
			left--;
		}
		if (left == 0 && (isp_mid_log_mask() & 1))
			printk("[%d]Wait CmdQ Timeout!!! nImageCount = 0x%x\n", 0, cnt);
		if (isp_mid_log_mask() & 1)
			printk("[%d] Time out count = %d, (%d)\n", 0, left, cnt);
	}
}

static long ioctl_open_ex(unsigned long arg)
{
	struct {
		u32 r0, ch, x, y, w, h, pix, bayer, mode, hdr, yuv_order, nr3d, rot;
		u8 ack_tie, h_dn, y2b_en, y2b_pipe;
	} req;
	struct isp_open_attr a;
	void *isp;

	if (copy_from_user(&req, (void __user *)arg, 0x38))
		return -EFAULT;

	isp = DrvIsp_GetHandle();
	DrvIsp_ConfigIspPipeSrcMux(isp, req.y2b_pipe, 0, 0);
	isp_mid_configure_scaler_yuv_to_bayer(0, req.y2b_pipe, req.h_dn, req.y2b_en,
				  req.w, req.h, req.bayer);
	if (isp_mid_log_mask() & 1)
		printk("[IOCTL_ISPMID_CAMERA_OPEN_EX] nDevId = %d, Y2BPipe =%d, HDnSampleEn = %d, Yuv2BayerEn = %d\n", 0, req.y2b_pipe, req.h_dn, req.y2b_en);

	if (req.y2b_pipe == 8 && req.y2b_en == 0) {
		DrvIsp_ConfigIspPipeSrcMux(DrvIsp_GetHandle(), 0, 4, 3);
		DrvIspScl_YuvPipe_Settle(0, req.w, req.h, 1);
		DrvIsp_ConfigAckTie1(DrvIsp_GetHandle(), 1);
		isp_dbg_configure_test_pattern(1, req.w, req.h);
		DrvIsp_Vif_InputMask(DrvIsp_GetHandle(), 0, 0);
		return 0;
	}

	memset(&a, 0, sizeof(a));
	a.width = req.h_dn ? (req.w >> 1) : req.w;
	a.height = req.h;
	a.pixel = req.pix;
	a.bayer = req.bayer;
	a.mode = req.mode;
	a.hdr = req.hdr;
	a.yuv_order = req.yuv_order;
	a.channel = req.ch;
	a.crop_x = a.width;
	a.crop_y = a.height;
	a.out_w = a.width;
	a.out_h = a.height;
	a.nr3d = req.nr3d;
	a.rotation = req.rot;
	a.ack_tie = req.ack_tie;
	if (isp_mid_is_frame_mode(a.mode))
		a.sensor = -1;
	MhalCameraOpen(&a);
	return 0;
}

long isp_dbg_channel_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	u32 type = (cmd & 0xffffU) >> 8;

	if (type != 'I' && type != 'q')
		return -ENOTTY;

	switch (cmd) {
	case 0x400c4901: {
		u32 p[3];

		if (copy_from_user(p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		CameraOpen(p[2]);
		break;
	}
	case 0x400c4902: {
		u32 p[3];

		if (copy_from_user(p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		CameraClose();
		break;
	}
	case 0x400c4905: {
		u32 p[3];

		if (copy_from_user(p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		ioctl_cmdq_subcmd(p[2], p[1]);
		break;
	}
	case 0x400c4907: {
		u32 p[3];

		if (copy_from_user(p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		ctx_sw_meta++;
		isp_fmode_switch_context(p[1]);
		if (isp_mid_log_mask() & 1)
			printk("IOCTL_ISPMID_CAMERA_CTX_SW, nCh=%d, MetaInfo = %lld\n", p[1], ctx_sw_meta);
		break;
	}
	case 0x40104908: {
		u32 p[4];

		if (copy_from_user(p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		if (isp_mid_log_mask() & 1)
			printk("IOCTL_ISPMID_GET_3A_STATISTIC, BufType=%d, PhyAddr = 0x%x, VirtAddr = 0x%x\n", p[1], p[2], p[3]);
		isp_stats_capture_3a(p[1], (void *)(uintptr_t)p[3]);
		break;
	}
	case 0x40384906:
		return ioctl_open_ex(arg);
	case 0x40404903: {
		u32 req[16], cfg[11];

		if (copy_from_user(req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		memset(cfg, 0, sizeof(cfg));
		cfg[0] = req[3];
		cfg[1] = req[4];
		cfg[2] = req[5];
		cfg[4] = req[8];
		cfg[5] = req[9];
		cfg[6] = req[10];
		cfg[7] = req[7];
		cfg[8] = req[11];
		cfg[9] = req[12];
		if (isp_mid_log_mask() & 1)
			printk("IOCTL_ISPMID_RAW_FETCH_CTL, nDevId = %d, nCh = %d, Node=%d, fmt: %d\n", 0, req[1], req[2], cfg[4]);
		CameraRawFetch(g_tIspMidHandler.active_channel, req[2], (int)(uintptr_t)cfg, 0);
		CameraRawFetchTrigger(g_tIspMidHandler.active_channel, req[2]);
		break;
	}
	case 0x40544904: {
		u32 req[21], cfg[19];
		u32 ch;

		if (copy_from_user(req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		memset(cfg, 0, sizeof(cfg));
		cfg[0] = req[3];
		cfg[1] = req[4];
		cfg[2] = req[5];
		cfg[3] = req[6];
		cfg[4] = req[9];
		cfg[5] = req[10];
		cfg[6] = req[7];
		cfg[7] = req[8];
		cfg[8] = req[11];
		cfg[9] = req[12];
		memcpy(&cfg[11], &req[13], 28);
		cfg[18] = req[20];
		if (isp_mid_log_mask() & 1)
			printk("IOCTL_ISPMID_RAW_STORE_CTL, nDevId = %d, nCh = %d, Node=%d, WdmaID = %d\n", 0, req[1], req[2], cfg[18]);
		if (req[2] == 9) {
			DrvIsp_Vif_InputMask(DrvIsp_GetHandle(), 0, 1);
			ch = 0;
		} else {
			ch = g_tIspMidHandler.active_channel;
		}
		CameraRawStore(ch, req[2], cfg);
		if (req[2] == 4) {
			struct isp_channel *c = mid_chn(g_tIspMidHandler.active_channel);

			if (c)
				c->raw_state = 0;
		}
		break;
	}
	case 0x40484910:
	case 0x40484911: {
		struct {
			char name[64];
			u32 va;
			u32 size;
		} io;
		struct file *fh;
		bool save = (cmd == 0x40484911);

		if (copy_from_user(&io, (void __user *)arg, 0x48))
			return -EFAULT;
		io.name[63] = '\0';
		printk(save ?
			    "[IOCTL_ISPMID_SAVE_FILE] Open file: %s, KvirtAddr = 0x%llx, FileSize = 0x%x\n" :
			    "[IOCTL_ISPMID_LOAD_FILE] Open file: %s, KvirtAddr = 0x%llx, FileSize = 0x%x\n", io.name, (u64)io.va, io.size);
		fh = dbg_open(io.name, save ? O_RDWR | O_CREAT : O_RDONLY);
		if (fh) {
			if (save)
				kernel_write(fh, (void *)(uintptr_t)io.va, io.size, &fh->f_pos);
			else
				kernel_read(fh, (void *)(uintptr_t)io.va, io.size, &fh->f_pos);
			filp_close(fh, NULL);
			printk(save ? "[IOCTL_ISPMID_SAVE_FILE] Save file done ~~~\n" :
					   "[IOCTL_ISPMID_LOAD_FILE] Load file done ~~~\n");
		} else {
			printk(save ? "[IOCTL_ISPMID_SAVE_FILE] Save file FAIL !!!\n" :
					   "[IOCTL_ISPMID_LOAD_FILE] Load file FAIL !!!\n");
		}
		break;
	}
	case 0x40544913: {
		u32 req[21];

		if (copy_from_user(req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		printk("[IOCTL_ISPMID_RELEASE_MEM] Dev = %d, ReqSize = %d, MiuAddr = 0x%llx, pKvirtAddr = %p\n", req[0], req[17], (u64)req[19], (void *)(uintptr_t)req[20]);
		if (isp_mid_free_dma(0, req[19], (void *)(uintptr_t)req[20], req[17]) &&
		    (isp_mid_log_mask() & 2))
			printk("[%s] Release Memory Fail!!\n", "ispmid_ioctl");
		break;
	}
	default:
		break;
	}
	return 0;
}
