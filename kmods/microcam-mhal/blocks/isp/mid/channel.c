/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Per-channel services of open and close: the MLoad writer, the 3A switches, the
 * frame callbacks, the WDR buffer and the YUV-to-Bayer path.
 */
#include <linux/kernel.h>
#include <mhal/isp_if.h>
#include <mhal/isrcb.h>
#include "mid.h"

/* The ISP pipe a realtime YUV channel runs on; 0 for everything else. */
u32 isp_mid_yuv_pipe(struct isp_channel *ch)
{
	if (!ch || !isp_mid_uses_yuv(~0u, ch) || isp_mid_is_frame_mode(ch->mode))
		return 0;
	return DrvIsp_GetYuvPipeId();
}

/* Arm the 3DNR engine's first-frame reset for @level (the level's frame count decides). */
void isp_mid_dnr_first_frame(u32 level)
{
	void *isp = DrvIsp_GetHandle();
	u32 frames = 1, cfg[2] = { 0 };

	isp_nr3d_config_at_level(level, &frames, cfg);
	DrvIsp_DNREngineSoftwareResetFor1stFrame(isp, 0, frames != 0);
}

int isp_mid_wdr_free(struct isp_channel *ch)
{
	struct mid_dma_buf *wdr = &ch->wdr;

	if (wdr->miu)
		isp_mid_free_dma(ch->owner, wdr->miu, wdr->va, wdr->size);
	memset(wdr, 0, sizeof(*wdr));
	return 0;
}

int isp_mid_start_mload(struct isp_open_attr *attr, struct isp_channel *ch)
{
	struct isp_mload *mload;

	if (!attr || !ch)
		return -1;
	IspMLoadSetMemAllocator(attr->memory);
	mload = IspMLoadInit(ch->owner);
	ch->mload = mload;
	if (!mload) {
		mid_log(2, "isp: MLoad writer did not start\n");
		return -1;
	}
	if (isp_mid_is_frame_mode(attr->mode))
		return 0;
	ch->mload_slot = IspMLoadNextFrame(mload);
	if (ch->mload_slot == -1) {
		mid_log(2, "isp: no memory for the first MLoad frame\n");
		panic("isp: MLoad has no frame buffer");
		return -1;
	}
	return 0;
}

int isp_mid_stop_mload(struct isp_channel *ch)
{
	struct isp_mload *mload;

	if (!ch)
		return -1;
	mload = ch->mload;
	if (!isp_mid_is_frame_mode(ch->mode) && ch->mload_slot >= 0)
		IspMLoadFreeFrame(mload, ch->mload_slot);
	IspMLoadDeInit(mload);
	ch->mload = NULL;
	return 0;
}

/*
 * The user 3A of channel @id: bit 1 AE, bit 3 AWB, bit 4 AF of @want, each kept only
 * when debug has not switched it off and the channel's algorithms run it.
 */
int isp_mid_enable_channel_3a(u32 id, u32 want)
{
	static const struct { u32 want, off, runs; } algo[] = {
		{ 1 << 1, 1 << 0, 1 << 4 },	/* AE */
		{ 1 << 3, 1 << 1, 1 << 5 },	/* AWB */
		{ 1 << 4, 1 << 2, 1 << 6 },	/* AF */
	};
	struct isp_channel *ch;
	u32 cus3a, i;

	if (id >= ARRAY_SIZE(g_tIspMidHandler.channel)) {
		mid_log(2, "isp: 3A switch for channel %u, which does not exist\n", id);
		return -1;
	}
	ch = g_tIspMidHandler.channel[id];
	if (!ch) {
		mid_log(8, "isp: 3A switch for channel %u, which is not open\n", id);
		return 0;
	}
	cus3a = ch->cus3a;
	for (i = 0; i < ARRAY_SIZE(algo); i++) {
		if ((want & algo[i].want) && !(isp_cus3a_bypass & algo[i].off) &&
		    (ch->ctrl & algo[i].runs))
			cus3a |= algo[i].want;
		else
			cus3a &= ~algo[i].want;
	}
	ch->cus3a = cus3a;
	isp_frame_reset_3a_counts(ch, id);
	return 0;
}

/* Sensor frame-done interrupts: VIF events 4..7 and 0x34..0x37, one per VIF channel. */
static const u32 sensor_events[8] = { 4, 5, 6, 7, 0x34, 0x35, 0x36, 0x37 };

int isp_mid_bind_callbacks(struct isp_channel *ch)
{
	void *isp = DrvIsp_GetHandle();
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	u32 i;

	if (!ch || !isp) {
		mid_log(1, "isp: callbacks for a channel that is not there\n");
		return -1;
	}
	if (DrvIsp_RegisterCallback(isp, 0, isp_frame_output_done, mid))
		return -1;
	if (!isp_mid_is_frame_mode(ch->mode) &&
	    DrvIsp_RegisterCallback(isp, 1, isp_frame_start, mid))
		return -1;
	for (i = 0; i < ARRAY_SIZE(sensor_events); i++)
		if (!mid->vif_callback[i])
			mid->vif_callback[i] = ISRCB_RegisterCallback(sensor_events[i],
					isp_frame_sensor_done_irq, (void *)(uintptr_t)i);
	return 0;
}

int isp_mid_unbind_callbacks(struct isp_channel *ch)
{
	void *isp = DrvIsp_GetHandle();
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	u32 i;

	if (!ch || !isp) {
		mid_log(1, "isp: callbacks for a channel that is not there\n");
		return -1;
	}
	/* Frame done and frame start, set above, and fmode's raw store line hit. */
	DrvIsp_RegisterCallback(isp, 0, NULL, NULL);
	DrvIsp_RegisterCallback(isp, 1, NULL, NULL);
	DrvIsp_RegisterCallback(isp, 4, NULL, NULL);
	for (i = 0; i < ARRAY_SIZE(mid->vif_callback); i++) {
		if (mid->vif_callback[i])
			ISRCB_UnRegisterCallback(mid->vif_callback[i]);
		mid->vif_callback[i] = NULL;
	}
	return 0;
}

/* The YUV-to-Bayer unit of @pipe, for a @width x @height input (halved horizontally on @h_dn). */
void isp_mid_configure_scaler_yuv_to_bayer(u32 dev, u32 pipe, u32 h_dn, u32 enable, u32 width, u32 height, u32 bayer)
{
	struct ispscl_yuv2b_cfg cfg = { 0 };

	if (!width || !height)
		return;
	if (pipe > 15)
		pipe = 0;
	printk("isp: YUV to Bayer dev %u pipe %u halve %u on %u\n", dev, pipe, h_dn, enable);
	DrvIspScl_Yuv2B_H_DN(NULL, pipe, h_dn != 0, 0);
	cfg.input_w = h_dn ? width >> 1 : width;
	cfg.input_h = height;
	cfg.bayer = bayer;
	DrvIspScl_Yuv2B_Settle(NULL, pipe, &cfg, enable != 0);
}
