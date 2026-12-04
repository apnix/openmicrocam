/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Raw fetch, raw store and image-store DMA helpers and exports [R isp-2 §8, isp-1 §7].
 */
#include <linux/module.h>
#include <linux/mutex.h>
#include "fmode.h"

#define FMODE_RDMA_FENCE11_RIU	0x001302f4U
#define FMODE_CMDQ_POLL_NS	1000000000U

struct raw_store_pipe_param {
	u32 width;
	u32 height;
	u32 hw_prec;
	u32 mode_sel;
	u32 comp_en;
	u8 req_cnt;
	u8 burst_len;
	u8 pad[2];
};

struct raw_fetch_pipe_param {
	u32 width;
	u32 height;
	u32 pitch;
	u32 reserved0;
	u32 hw_prec;
	u32 bayer;
	u32 yuv_swap;
	u32 enable;
	u32 comp_en;
	u32 ring_en;
	u32 fixed4;
	u32 hdr_ne1;
	u32 hdr_eq1;
	u32 bayer_flag;
	u8 req_cnt;
	u8 burst_len;
	u8 pad[2];
};

static u16 fmode_ext_wdma_fence3;

/*
 * The DMA precision code of a pixel format, the same for store and fetch. A 10- or 12-bit
 * format in a compressed ring is carried compressed (code 10).
 */
static u32 raw_hw_precision(u32 fmt, u32 ring_en, u32 comp_en)
{
	static const u8 prec_of_fmt[] = { 0, 1, 3, 2, 2, 2, 10 };
	u32 prec = fmt < ARRAY_SIZE(prec_of_fmt) ? prec_of_fmt[fmt] : 2;

	if (ring_en && comp_en && (prec == 1 || prec == 3))
		prec = 10;
	return prec;
}

/* The base address the DMA takes: rounded up to 16 bytes, bit 31 cleared. */
static u32 raw_dma_addr(u32 addr)
{
	return (addr + 0xfU) & 0x7ffffff0U;
}

int fmode_raw_store_hw(u32 node, struct fmode_raw_store_cfg *cfg)
{
	void *hal = DrvIsp_GetHandle();
	struct raw_store_pipe_param param = { 0 };
	bool compressed;
	u32 pipe, addr;

	if (!hal || !cfg)
		return -1;
	/* node 10 names its pipe; nodes 0-3 take pipes 0 and 1 in turn */
	if (node == 10)
		pipe = cfg->pipe_sel;
	else if (node <= 3)
		pipe = node & 1;
	else
		return -1;
	param.mode_sel = node == 10 || node < 2;

	cfg->hw_prec = raw_hw_precision(cfg->fmt, cfg->ring_en, cfg->comp_en);
	compressed = cfg->hw_prec == 10;
	DrvIsp_DMA_FbcEnable(hal, pipe, compressed);
	if (compressed)
		DrvIsp_DMA_CompressEnable(hal, 1);
	DrvIsp_WDMA_GetMiuReqParam((u16)node, (u16)cfg->ring_en, (u16)cfg->comp_en,
				   &param.req_cnt, &param.burst_len);

	if (cfg->width && cfg->height && cfg->pitch0) {
		param.width = cfg->width;
		param.height = cfg->height;
		param.hw_prec = cfg->hw_prec;
		param.comp_en = cfg->comp_en;
		DrvIsp_RawStorePipeConfig(hal, pipe, (u32 *)&param);
	}

	if (!cfg->addr0)
		return 0;
	addr = raw_dma_addr(cfg->addr0);
	DrvIsp_WdmaMiuSel(hal, pipe, addr >= isp_mid_miu_boundary());
	DrvIsp_WdmaSetFrameIndexMode(hal, pipe, cfg->ring_en ? 1 : 0);
	if (cfg->ring_en) {
		/* the ring holds an eighth of the HDR frame's lines when the store has a size */
		u32 lines = g_tIspMidHandler.hdr_buf.height;

		if (cfg->height)
			lines = (lines + 7U) / 8U;
		DrvIsp_WdmaUpdateBaseAddrEx(hal, pipe, addr, 0);
		DrvIsp_WdmaUpdateBaseAddrEx(hal, pipe, addr, 1);
		DrvIsp_DMA_RingBufferSetSize(hal, pipe, lines - 1U);
	} else {
		DrvIsp_RawStorePipeUpdateAddr(hal, pipe, addr);
	}
	DrvIsp_DMA_RingBufferEnable(hal, pipe, cfg->ring_en ? 1 : 0);
	return 0;
}

int fmode_raw_fetch_hw(u32 pipe, struct fmode_raw_fetch_cfg *cfg)
{
	void *hal = DrvIsp_GetHandle();
	struct raw_fetch_pipe_param param = { .fixed4 = 4 };
	bool compressed;
	u32 addr;

	if (!hal || !cfg || pipe > 1)
		return -1;

	param.hw_prec = raw_hw_precision(cfg->fmt, cfg->ring_en, cfg->comp_en);
	param.bayer_flag = cfg->fmt != 4 && cfg->fmt != 5;
	compressed = param.hw_prec == 10;
	if (compressed)
		DrvIsp_DMA_FbdFrameWidth(hal, pipe, cfg->width);
	DrvIsp_DMA_FbdEnable(hal, pipe, compressed);

	param.bayer = min(cfg->bayer, 3U);
	param.yuv_swap = (cfg->yuv_order | 2U) == 2U;
	param.hdr_eq1 = cfg->hdr_mode == 1;
	param.hdr_ne1 = !param.hdr_eq1;
	DrvIsp_RDMA_GetMiuReqParam((int)cfg->width, (int)cfg->height,
				   &param.req_cnt, &param.burst_len);

	if (cfg->width && cfg->height && cfg->pitch) {
		param.width = cfg->width;
		param.height = cfg->height;
		param.pitch = cfg->pitch;
		param.reserved0 = cfg->reserved0;
		param.enable = 1;
		param.comp_en = cfg->comp_en;
		param.ring_en = cfg->ring_en;
		DrvIsp_RawFetchPipeConfig(hal, pipe, (u32 *)&param);
	}

	if (!cfg->addr)
		return 0;
	addr = raw_dma_addr(cfg->addr);
	DrvIsp_RdmaMiuSel(hal, pipe, addr >= isp_mid_miu_boundary());
	DrvIsp_RdmaSetFrameIndexMode(hal, pipe, cfg->ring_en ? 1 : 0);
	if (cfg->ring_en) {
		DrvIsp_RdmaUpdateBaseAddrEx(hal, pipe, addr, 0);
		DrvIsp_RdmaUpdateBaseAddrEx(hal, pipe, addr, 1);
	} else {
		DrvIsp_RawFetchPipeUpdateAddr(hal, pipe, addr);
	}
	return 0;
}

/*
 * Where a store's or fetch's register writes go: straight to the registers when no CMDQ takes
 * them, into the CMDQ itself while a batch is being built (and back to the batch after).
 */
static void raw_writes_begin(bool batch, bool via_cmdq)
{
	if (!via_cmdq)
		isp_frame_switch_cmdq(0);
	else if (batch)
		isp_frame_switch_cmdq(1);
}

static void raw_writes_end(bool batch)
{
	if (batch)
		isp_frame_switch_cmdq(2);
}

u32 CameraRawFetch(u32 ch_id, u32 pipe, int cfg_ptr, u32 unused)
{
	struct fmode_raw_fetch_cfg *cfg = (struct fmode_raw_fetch_cfg *)(uintptr_t)cfg_ptr;
	bool batch, via_cmdq;
	u32 ret;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);

	if ((isp_skip_flags & (1U << 11)) && g_tIspMidHandler.hdr_buf.miu != 0) {
		cfg->addr = g_tIspMidHandler.hdr_buf.miu;
	}

	batch = g_tIspMidHandler.batch_mode != 0;
	via_cmdq = g_tIspMidHandler.target != NULL;
	raw_writes_begin(batch, via_cmdq);
	ret = (u32)fmode_raw_fetch_hw(pipe, cfg);
	/* a fetch written straight to the registers leaves the target as it is */
	if (via_cmdq)
		raw_writes_end(batch);

	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return ret;
}
EXPORT_SYMBOL(CameraRawFetch);

u32 CameraRawFetchTrigger(u32 ch_id, int pipe)
{
	void *hal = DrvIsp_GetHandle();
	struct isp_channel *ch;
	struct cq_iface *cmdq;
	u32 mode;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);

	ch = fmode_get_channel(ch_id);
	if (!hal || !fmode_ch_open(ch) || (pipe != 0 && pipe != 1)) {
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		return (u32)-1;
	}

	mode = ch->mode;
	isp_frame_mask_isp_input(mode, (u32)pipe, 0);

	cmdq = g_tIspMidHandler.target;
	if (g_tIspMidHandler.batch_mode == 0) {
		if (!cmdq) {
			isp_frame_switch_cmdq(0);
			DrvIsp_RawFetchPipeTrigger(hal, (u32)pipe);
		} else {
			int hdr_en;

			cmdq->poll_bits(cmdq, FMODE_RDMA_FENCE11_RIU, 0x5a5a, 0xffff, 1);
			DrvIsp_RawFetchPipeTrigger(hal, (u32)pipe);

			hdr_en = isp_mid_uses_hdr_pipe(mode);
			if ((!hdr_en && pipe == 0) || (hdr_en == 1 && pipe == 1)) {
				DrvIsp_SetRdmaFenceID(hal, 1, (u16)((ch_id & 0xffffU) | 0x4000U));
				if (pipe == 0) {
					DrvIsp_ClrCmdqIrq(hal, 0x200);
					isp_cmdq_wait_event(cmdq, 0x200);
					DrvIsp_ClrCmdqIrq(hal, 0x200);
				}
				DrvIsp_ClrCmdqIrq(hal, 1);
				isp_cmdq_wait_event(cmdq, 1);
				DrvIsp_ClrCmdqIrq(hal, 1);
				DrvIsp_SetRdmaFenceID(hal, 0, (u16)g_tIspMidHandler.ctx_seq);
				DrvIsp_SetRdmaFenceID(hal, 1, (u16)(ch_id & 0xffffU));
				DrvIsp_ExtWdmaActDisable(hal, 7, 0);
				isp_frame_mask_isp_input(mode, 0, 1);
				if (isp_mid_uses_hdr_pipe(mode) == 1 && pipe == 1)
					isp_frame_mask_isp_input(mode, 1, 1);
			}
		}
	} else if (!cmdq) {
		isp_frame_switch_cmdq(0);
		DrvIsp_RawFetchPipeTrigger(hal, (u32)pipe);
	} else {
		isp_frame_switch_cmdq(1);
		DrvIsp_RawFetchPipeTrigger(hal, (u32)pipe);
		isp_frame_switch_cmdq(2);
	}

	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return 0;
}
EXPORT_SYMBOL(CameraRawFetchTrigger);

u32 CameraRawStore(int ch_id, int node, u32 *cfg_words)
{
	struct fmode_raw_store_cfg *cfg = (struct fmode_raw_store_cfg *)cfg_words;
	void *hal = DrvIsp_GetHandle();
	struct cq_iface *cmdq;
	bool batch, via_cmdq;
	struct isp_channel *ch;
	u32 ret;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);

	ch = fmode_get_channel((u32)ch_id);
	if (!hal || !fmode_ch_open(ch)) {
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		return (u32)-1;
	}

	/* format 3 is always written straight to the registers */
	batch = g_tIspMidHandler.batch_mode != 0;
	cmdq = g_tIspMidHandler.target;
	via_cmdq = cmdq && cfg->fmt != 3;

	switch (node) {
	case 0:
	case 1:
	case 10:
		raw_writes_begin(batch, via_cmdq);
		ret = (u32)fmode_raw_store_hw((u32)node, cfg);
		raw_writes_end(batch);
		break;
	case 2:
	case 4:
	case 6:
	case 7:
	case 8:
	case 9: {
		/* node 4 in a batch closes the ext WDMA in the CMDQ itself */
		bool node4_seq = batch && via_cmdq && node == 4;
		struct isp_ext_wdma_cfg ext;

		memset(&ext, 0, sizeof(ext));
		if (node == 7) {
			ext.width = cfg->width >> 1;
			ext.height = cfg->height >> 1;
		} else {
			ext.width = cfg->width;
			ext.height = cfg->height;
		}
		ext.addr0 = raw_dma_addr(cfg->addr0);
		ext.addr1 = raw_dma_addr(cfg->addr1);
		ext.pitch0 = cfg->pitch0;
		ext.pitch1 = cfg->pitch1;
		ext.comp_en = (u8)cfg->comp_en;
		ext.enable = cfg->enable;
		ext.ext_fmt = (u16)cfg->ext_fmt;
		ext.reserved2 = (u16)(cfg->ext_fmt >> 16);
		ext.crop_en = cfg->crop_en;
		if (ext.crop_en && (cfg->crop_w != cfg->width || cfg->crop_h != cfg->height)) {
			cfg->crop_w = cfg->width;
			cfg->crop_h = cfg->height;
		}
		ext.crop_x = cfg->crop_x;
		ext.crop_y = cfg->crop_y;
		ext.crop_w = cfg->crop_w;
		ext.crop_h = cfg->crop_h;

		if (node == 6)
			ext.node = 4;
		else if (node == 2)
			ext.node = 1;
		else if (node == 7)
			ext.node = 8;
		else
			ext.node = 7;

		if (isp_mid_chip.revision == 2) {
			DrvIsp_SetDebugFenceID(hal, 0, 1);
			ext.req_cnt = 0x3e;
			ext.req_thd = 0x3e;
		} else {
			DrvIsp_SetDebugFenceID(hal, 0, 0);
			ext.req_cnt = 4;
			ext.req_thd = 0x1f;
		}
		ext.req_len = 0x1f;
		if (node == 9)
			ext.node9_flag = 1;

		raw_writes_begin(batch, via_cmdq);
		if (node4_seq)
			DrvIsp_PollCmdqIrq(hal, 0x10, FMODE_CMDQ_POLL_NS);
		ret = DrvIsp_ExtWdmaActConfig(hal, ext);
		if (node4_seq) {
			isp_cmdq_wait_event(cmdq, 4);
			DrvIsp_ClrCmdqIrq(hal, 4);
			DrvIsp_MaskCmdqIrq(hal, 1, 0);
			DrvIsp_ExtWdmaActDisable(hal, 7, 0);
			DrvIsp_SetDebugFenceID(hal, 3, ++fmode_ext_wdma_fence3);
		}
		raw_writes_end(batch);
		break;
	}
	default:
		ret = (u32)-1;
		break;
	}

	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return ret;
}
EXPORT_SYMBOL(CameraRawStore);

int isp_fmode_capture_size(u32 ch_id, u32 type, u32 *w, u32 *h, u32 *prec)
{
	struct isp_channel *ch;

	*w = 0;
	*h = 0;
	ch = fmode_get_channel(ch_id);
	if (!fmode_ch_open(ch))
		return -1;

	if (type == 2) {
		*w = ch->inout.in.width;
		*h = ch->inout.in.height;
		*prec = 2;
	} else if (type == 1) {
		*w = ch->inout.in.width;
		*h = ch->inout.in.height;
		*prec = ch->inout.depth;
	} else {
		*w = ch->inout.crop_w;
		*h = ch->inout.crop_h;
		*prec = 2;
	}
	return 0;
}

int isp_fmode_capture_count(u32 ch_id, u32 *count)
{
	struct isp_channel *ch = fmode_get_channel(ch_id);

	if (!fmode_ch_open(ch))
		return -1;

	*count = ch->raw_state & 0x7fffffffU;
	return 0;
}

void isp_fmode_capture_line_hit(void *data, u32 event_arg)
{
	struct isp_channel *ch = data;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	if (fmode_ch_open(ch))
		ch->raw_state++;
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
}

int isp_fmode_capture_enable(u32 ch_id, u32 enable, u32 addr, u32 width, u32 height, u32 node)
{
	void *hal = DrvIsp_GetHandle();
	struct isp_channel *ch = fmode_get_channel(ch_id);

	if (!fmode_ch_open(ch))
		return -1;

	if (!enable) {
		bool raw_pipe_disable = (node == 0) ||
			((DrvIsp_IsExtWdma2() || DrvIsp_IsExtWdma420()) && node == 2);

		if (raw_pipe_disable) {
			mutex_lock(&g_tIspMidHandler.process_lock.lock);
			isp_frame_switch_cmdq(0);
			DrvIsp_RawStorePipeDisable(hal, 0);
			DrvIsp_RegisterCallback(hal, 5, NULL, NULL);
			if (g_tIspMidHandler.batch_mode != 0)
				isp_frame_switch_cmdq(2);
			mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		} else if (node == 2 || node == 4 || node == 6 || node == 7 || node == 9) {
			u32 wdma_id = (node == 4 || node == 9) ? 7 : 8;

			DrvIsp_RegisterCallback(hal, 4, NULL, NULL);
			if (!isp_mid_is_frame_mode(ch->mode))
				DrvIsp_ExtWdmaActDisable(hal, (int)wdma_id, 1);
		}
		ch->raw_state = 0;
		return 0;
	}

	if (node < 4) {
		u32 in_w = (ch->inout.in.width + 3U) & ~3U;
		u32 in_h = ch->inout.in.height;

		if (width != in_w || height != in_h || node == 2)
			return -1;
	} else if (node < 8 || node == 9) {
		u32 crop_w = ((u32)ch->inout.crop_w + 3U) & ~3U;
		u32 crop_h = ch->inout.crop_h;

		if (width != crop_w || height != crop_h)
			return -1;
		if (DrvIsp_IsExtWdma420() && (node == 4 || node == 9) &&
		    DrvIsp_IsExtWdmaActEnable(hal))
			return -1;
	}

	if (DrvIsp_IsExtWdma420() && node == 4)
		DrvIsp_RegisterCallback(hal, 4, isp_fmode_capture_line_hit, ch);

	if (DrvIsp_IsExtWdma420() && node == 4 &&
	    isp_mid_is_frame_mode(ch->mode) == 1) {
		ch->tool_ext_req = 1;
		ch->tool_ext_addr = addr;
	} else {
		struct fmode_raw_store_cfg store;
		u32 aligned = raw_dma_addr(addr);

		memset(&store, 0, sizeof(store));
		store.pitch0 = width << 1;
		store.pitch1 = width << 1;
		store.width = width;
		store.height = height;
		store.fmt = 3;
		store.addr0 = aligned;
		store.addr1 = aligned;
		store.comp_en = 1;
		store.enable = (u16)enable;
		store.crop_en = (u16)enable;
		store.crop_w = width;
		store.crop_h = height;
		CameraRawStore((int)ch_id, (int)node, (u32 *)&store);
	}

	ch->raw_state = 0;
	return 0;
}
