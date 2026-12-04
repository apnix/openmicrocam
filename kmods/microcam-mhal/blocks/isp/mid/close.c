/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Closing a channel. The channel's own buffers always go; what the ISP shares between
 * channels (the CMDQ service, the HDR pipe, 3DNR, the statistics engine, WDR, power)
 * goes only with the last open channel.
 */
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <microcam_linux.h>
#include "../stats/stats.h"
#include "mid.h"

/* Stop the in-kernel algorithms the channel ran: nCtrlFlag bits 4, 5, 6 are AE, AWB, AF. */
static void close_algorithms(u32 id, struct isp_channel *ch)
{
	u32 algo;

	for (algo = 0; algo < 3; algo++)
		if (ch->ctrl & BIT(4 + algo))
			isp_stats_signal_ready(id, algo, 0);
	isp_mid_enable_channel_3a(id, 0);
	ch->opened = 0;
}

/* The buffers and the IQ file one channel holds. */
static void close_buffers(struct isp_channel *ch)
{
	u32 sensor = ch->sensor;
	struct iq_cfg **iq = &ch->iq_cfg;

	isp_mid_wdr_free(ch);
	isp_hdr_free(isp_mid_yuv_pipe(ch), ch);
	isp_nr3d_free(ch);
	isp_mid_stop_algorithms(ch);
	if (*iq)
		isp_mid_unload_iq(isp_mid_sensor_is_bound(sensor) ? sensor : 0, iq);
	*iq = NULL;
	isp_mid_stop_mload(ch);
	isp_stats_free(ch);
}

/* A realtime channel needs the VIF to feed the ISP: input 0, and input 1 too for an HDR pair. */
void isp_mid_check_vif_mask(const char *who, u32 hdr)
{
	u32 mask = DrvIsp_Vif_GetInputMask(DrvIsp_GetHandle());

	if (!(mask & BIT(0)) || (!(mask & BIT(1)) && hdr - 1 < 4))
		mid_log(1, "%s: the VIF input mask %#x does not fit HDR %u\n", who, mask, hdr);
}

/*
 * Close a channel from inside open (the caller holds the process lock): the channel data
 * is cleared but stays allocated for the open to fill again.
 */
void isp_mid_reset_channel(u32 id)
{
	struct isp_channel *ch = g_tIspMidHandler.channel[id];
	u32 others;

	if (!ch) {
		mid_log(2, "isp ch %u: already closed\n", id);
		return;
	}
	mid_log(1, "isp ch %u: closing for a reopen\n", id);
	if (ch->opened) {
		close_algorithms(id, ch);
		others = isp_mid_count_open_channels();
		isp_index_cmdq_stop(ch);
		isp_frame_drain_workers(ch, others, 0);
		isp_frame_stop_workers(ch);
		if (!others) {
			isp_hdr_stop(isp_mid_yuv_pipe(ch), ch);
			isp_nr3d_stop();
			isp_stats_stop_3a();
			isp_mid_stop_wdr(ch);
		}
		close_buffers(ch);
	}
	memset(ch, 0, sizeof(*ch));
}

int isp_mid_close_channel(u32 id)
{
	void *isp = DrvIsp_GetHandle();
	struct isp_channel *ch;
	u32 mode, others, pipe;
	bool frame_mode;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	ch = g_tIspMidHandler.channel[id];
	if (!ch) {
		mid_log(2, "isp ch %u: already closed\n", id);
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		return 0;
	}
	mid_log(1, "isp ch %u: close\n", id);
	if (!ch->opened)
		goto free;

	mode = ch->mode;
	frame_mode = isp_mid_is_frame_mode(mode);
	pipe = isp_mid_yuv_pipe(ch);
	if (!frame_mode)
		isp_mid_check_vif_mask("isp close", ch->inout.hdr);
	close_algorithms(id, ch);
	others = isp_mid_count_open_channels();

	/* The MHAL CMDQ goes back without the lock: its owner may be waiting for it. */
	if (!frame_mode || !others) {
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		isp_frame_use_cmdq(NULL, 0);
		mutex_lock(&g_tIspMidHandler.process_lock.lock);
	}
	DrvIsp_SetDebugFenceID(isp, 7, DrvIsp_GetDebugFenceID(isp, 7) & ~BIT(id));
	if (!others)
		isp_mid_unbind_callbacks(ch);
	if (!frame_mode && !pipe)
		isp_frame_mask_isp_input(mode, pipe, 1);
	if (others) {
		isp_index_cmdq_stop(ch);
	} else {
		if (!frame_mode)
			isp_cmdq_reset_buffer();
		isp_cmdq_free_buffer(ch);
		isp_index_cmdq_release();
	}

	/* A YUV channel without in-kernel work has nothing more to stop. */
	if (isp_mid_uses_yuv(~0u, ch)) {
		if (!others)
			DrvIsp_PowerOff(isp, frame_mode);
		else if (pipe == 2)
			DrvIsp_PowerOffYuvPipe(isp);
		if (!(ch->ctrl & (BIT(1) | BIT(3))))
			goto free;
	}
	isp_frame_drain_workers(ch, others, 0);
	isp_frame_stop_workers(ch);
	if (!others)
		isp_hdr_stop(pipe, ch);
	isp_frame_enable_reg_shadow(mode, 0, 0);
	if (!others) {
		DrvIsp_PowerOff(isp, frame_mode);
		isp_nr3d_stop();
		isp_stats_stop_3a();
		isp_mid_stop_wdr(ch);
		DrvIsp_ExtWdmaActDisable(isp, 7, 1);
	}
	close_buffers(ch);
free:
	memset(ch, 0, sizeof(*ch));
	g_tIspMidHandler.channel[id] = NULL;
	kvfree(ch);
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	mid_log(1, "isp ch %u: closed\n", id);
	return 0;
}
