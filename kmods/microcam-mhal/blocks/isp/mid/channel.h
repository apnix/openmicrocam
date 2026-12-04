/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The channel data mid opens for each channel, and the words of mid's state the other parts read. */
#ifndef MICROCAM_MHAL_ISP_MID_CHANNEL_H
#define MICROCAM_MHAL_ISP_MID_CHANNEL_H

#include <linux/kernel.h>
#include <linux/stddef.h>
#include <microcam_linux.h>
#include <mhal/snr_if.h>
#include "../isp.h"

/* frame's work queue of one channel: its lock and its items. */
struct channel_queue {
	struct isp_mutex lock;
	u32 capacity, next;
	struct channel_item *items;
};

/* The 3DNR engine's rotation and motion settings, as fmode programs them. */
struct fmode_rot_hw_cfg {
	u32 rotation, res_packed, uncomp_flag, parallel_or_mode, block_width, reserved0;
	u32 addr[4];
	u8 miu_req, miu_cycle, ring_mode, pad;
};
struct fmode_mot_hw_cfg {
	u8 enable, pad[3];
	u32 rotation, res_packed;
	u32 addr0[4], addr1[4];
	u16 fixed_param;
	u8 miu_req, miu_cycle, ring_mode, pad2[3];
};

/* The statistics buffers: one DMA area the hardware writes, cut into the regions the readers take. */
enum stats_region {
	STAT_AE, STAT_AE1, STAT_AWB, STAT_HIST0, STAT_HIST1,
	STAT_AF, STAT_AWB_SHORT, STAT_HIST_SHORT, STAT_RGBIR, STAT_NE, STAT_COUNT,
};
struct stats_dma {
	struct isp_stats_area *hardware;
	u32 phys;
	u32 miu;
	u32 size;
	void *pool;
	void *completed;
	void *region[STAT_COUNT];
};

/* A 3DNR buffer: its size, then what isp_mid_alloc_dma gave. */
struct fmode_dnr_buf {
	u32 width;
	u32 height;
	u32 pitch;
	void *va;
	u32 pa;
	u32 miu;
	u32 size;
};

/* The 3DNR engine's setup. */
struct fmode_dnr_cfg {
	u16 width;
	u16 height;
	u32 bayer;
	u32 compress_mode;
	u32 parallel_or_mode;
	u32 block_width;
	u32 reserved0;
	u32 hist_miu;
	u32 ref_miu[4];
	u32 ref_miu2[4];
	u8 ring_mode;
	u8 reserved1[3];
	u16 req_cfg;
	u16 reserved2;
	u32 dram_req;
};

/* The channel's CMDQ index mode. */
struct index_cmd;
struct index_mode {
	u32 enabled;
	u32 *positions;
	u32 count, bytes;
	struct index_cmd *commands;
	void *va;
	u32 pa, miu;
	u8 allocator;
	u32 starts;
};

/* One IQ slot: the IQ handle, the register image it writes, the white-balance and ISP gains of its frame. */
struct isp_channel_iq {
	struct iq_ctx *ctx;
	struct iq_shadow shadow;
	struct isp_wbg_cfg wb;
	u32 main_gain, second_gain, post_gain;
};
#define MID_IQ_SLOTS	3
#define MID_IQ_HISTORY	9

/* One channel's data: mid opens and closes it, the other ISP parts read it by its fields. */
struct isp_channel {
	u32 owner;		/* the memory provider's owner id of the channel's buffers */
	u32 mode;		/* the open mode */
	u32 ctrl;		/* nCtrlFlag: which in-kernel algorithms and statistics run */
	u8 opened;
	struct isp_attr inout;	/* the in/out mode hal programs */
	u32 imi;

	/* The sensor and the VIF. */
	struct snr_plane_info plane;	/* the sensor's, as SNR gives it */
	s32 sensor;		/* sensor pad, -1 none */
	s32 vif;		/* VIF channel, -1 = look it up from the sensor */
	u64 vif_frame;		/* the VIF's frame count at this frame's start */
	u64 vif_frame_done;	/* the same at the last frame done */
	u64 vif_snap, meta_frame, meta_done;

	/* The frame count, the fences and the frame's timing. */
	u64 frame;		/* frames since open */
	u64 exec_frame;
	u32 done, ctx_count;
	u32 fence, done_fence;
	u32 fps_base, fps_frames, fps_start, fps;
	u32 start_time, end_time, frame_time, proc_time, hw_time;

	/* The 3A algorithms, their results and debug records. */
	struct isp_ae *ae;
	struct isp_ae_init ae_init;	/* the sensor's limits AE starts from */
	struct isp_ae_out ae_out;
	u32 ae_debug[2];	/* the AE's debug record: on, then its word */
	struct isp_awb *awb;
	struct isp_awb_out awb_out;
	u32 awb_debug[9];	/* the AWB's debug record, as the AE's */
	u32 awb_gains[4];	/* the last AWB result's gains */
	u32 af_debug;
	u32 cus3a;		/* the channel's copy of the user 3A flags */
	u8 cus3a_taken;		/* a user AE or AWB result was taken in */
	/* Which frames run each algorithm: frame % period picks a bit of each mask. */
	u32 algo_period, ae_phases, awb_phases;
	u32 awb_settled;	/* from this frame on AWB runs at phase 2 only */
	u32 iq_phases;
	/* Frames between a result and the work that applies it. */
	u32 shutter_offset, gain_offset, dgain_offset, shadow_offset;
	u32 dgain_applied;
	u32 history_slot;	/* the entry of the six-frame 3A history in use */
	u32 shutter_history[6], gain_history[6], ct_history[6];

	/* The IQ slots and how they are applied. */
	struct iq_cfg *iq_cfg;	/* the loaded IQ file */
	struct isp_channel_iq iq[MID_IQ_SLOTS];
	u32 iq_slot;		/* the slot in use */
	u32 iq_history;		/* the gain history entry in use */
	struct iq_bank black_level_history[MID_IQ_HISTORY][2];	/* a slot's black-level banks, per frame */
	u32 iq_applied0, iq_applied1;
	u32 iq_fs_count, iq_fs_lost;	/* IQ applies at frame start, and those lost */
	u32 iq_fe_count, iq_fe_lost;	/* and at frame end */
	u8 ne_out[0x1fc];	/* the 3DNR noise estimate the IQ reads */
	s16 debug_freeze;	/* a debug value here freezes the IQ or the shadow apply */

	/* MLOAD. */
	struct isp_mload *mload;
	s32 mload_slot;		/* the MLoad frame in use, -1 none */
	s32 mload_status;
	u32 mload_ok, mload_lost;

	/* The statistics. */
	struct stats_dma stats;
	u32 stats_get, stats_put;	/* frame mode: statistics taken and given back */
	u8 tool_ext_req;
	u32 tool_ext_addr;

	/* HDR. */
	u8 hdr_state[0x10];
	u16 hdr_align[0x10];
	u32 hdr_awb, hdr_awb_src;
	u32 hdr_histogram, hdr_hist_src;
	u32 hdr_stats_frame;

	/* 3DNR and WDR. */
	u32 dnr_level;
	struct fmode_dnr_cfg dnr_cfg;
	struct fmode_rot_hw_cfg dnr_rot;
	struct fmode_mot_hw_cfg dnr_motion;
	struct fmode_dnr_buf dnr_bufs[3];
	struct mid_dma_buf wdr;

	/* frame's work queue, the CMDQ index mode, the raw capture. */
	struct channel_queue work;
	struct index_mode index;	/* frame's CMDQ index mode */
	u32 raw_state;		/* the raw capture: bit 31 armed, below it the steps done */
	u32 raw_addr, raw_steps;
};


/* dbg's debug switches, which mid, frame, fmode and api obey; bit 0: no sensor-to-VIF lookup. */
extern u32 isp_skip_flags;
/* isp_api_set_3a_bypass: bit 0 AE, 1 AWB, 2 AF kept off; bits 3-5 freeze the AE, AWB and AF windows. */
extern u32 isp_cus3a_bypass;
/* What the IQ and fmode need of the chip, read once at mid's start. */
struct isp_mid_chip {
	u32 id, revision;
	struct mc_dram dram;
	u16 resolution;
};
extern struct isp_mid_chip isp_mid_chip;

/* mid's channel kinds (query.c), which the IQ's pipe rule below asks. */
int isp_mid_uses_hdr_pipe(u32 hdr);
int isp_mid_uses_yuv(u32 pixel, const struct isp_channel *ch);
int isp_mid_is_rgbir(u32 bayer);

/* The IQ's pipe kinds: which of its tables a channel takes. */
enum { IQ_PIPE_BAYER, IQ_PIPE_HDR, IQ_PIPE_HDR_INPUT, IQ_PIPE_RGBIR, IQ_PIPE_SIMPLE, IQ_PIPE_YUV };

/* A channel's IQ pipe, for its start (mid) and for every frame (frame): the first rule that holds. */
static inline u32 isp_iq_pipe(const struct isp_channel *ch)
{
	if (ch->inout.simple_bayer)
		return IQ_PIPE_SIMPLE;
	if (isp_mid_uses_yuv(U32_MAX, ch) && (ch->ctrl & BIT(1)))
		return IQ_PIPE_YUV;
	if (isp_mid_is_rgbir(ch->inout.bayer_order))
		return IQ_PIPE_RGBIR;
	if (isp_mid_uses_hdr_pipe(ch->mode))
		return IQ_PIPE_HDR;
	if (ch->inout.hdr >= 1 && ch->inout.hdr <= 4)
		return IQ_PIPE_HDR_INPUT;
	return IQ_PIPE_BAYER;
}

#endif
