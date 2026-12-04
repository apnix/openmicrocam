/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Part "w5dec": the register set of each decoder command (§4.3, §5.3, §8; chagall-fw.md §6.2). Three numbers are
 * never mixed: the command's enum w5_ret (returned here), the MHAL return code and the eStatus word the caller writes
 * into its descriptor (both vdec's: it turns a firmware status into the other two).
 */
#ifndef CODEC_W5DEC_H
#define CODEC_W5DEC_H

#include "w5.h"

struct dec_open {			/* CREATE_INSTANCE (StreamOn, §8.2) */
	u32 codec;			/* enum codec_std */
	u64 es_vpu; u32 es_size;	/* the ES ring */
	u32 out_mode;			/* 0 caller buffers, ≠ 0 mhal buffers (dopen +0x68) */
	u32 input_mode;			/* dopen +0x40: 2 picture-end input */
	u64 work_vpu; u32 work_size;	/* 0x31000; its last 0x1000 the host parameter area */
	u64 temp_vpu; u32 temp_size;	/* "vde_tmp" share */
	u32 sram_base, sram_size;
	u32 cbcr_interleave, nv21, frame_endian, stream_endian, bwb;
	u32 queue_depth;
};

struct dec_seq {			/* INIT_SEQ's result (§8.2) */
	u32 err, warn, seq_no;
	u32 width, height;
	u32 crop_l, crop_t, crop_r, crop_b;
	u32 chroma_idc, luma_depth, chroma_depth, out_depth;
	u32 min_fb, fb_delay, max_ref_flag, max_ref, max_sub_layers;
	u32 profile, level, tier, interlace;
	u32 fps_num, fps_den, aspect, bitrate;
	u32 vlc_size, param_size;
	u64 rd, wr;
	u8  vui[0x38];			/* the AVC VUI block as the firmware returns it */
};

#define W5DEC_FB_MAX	32

struct w5dec_frame {			/* a decoded frame's report, kept for when its index is shown */
	u32 rect[4];			/* the decoded rectangle: left, top, right, bottom */
	u32 width, height, err_units, total_units;
};

/* vdec embeds this in its owner. The window lock protects command state. */
struct w5dec_state {
	int idx;
	struct dec_open open;
	u32 rd, wr;
	struct dec_seq sequence;
	u32 scale_w, scale_h;		/* the scaler size: SET_FB's, then each picture's output size */
	u32 stream_flags, sram_flags;
	bool rd_pending, seq_pending;
	u32 held;			/* the pictures the firmware holds for display, a bit each: 0x17c of the last
					   sequence, picture or display-flag clear */
	struct w5dec_frame frame[W5DEC_FB_MAX];	/* by frame index, since create */
};

enum { W5DEC_SEQ_ERROR = 31 };

struct dec_fbs {			/* SET_FB, both output modes, ring reference (§5.3) */
	u32 count, disp_count, stride, disp_stride, height, fb_kind, ring_ref;
	u64 luma[W5DEC_FB_MAX], chroma[W5DEC_FB_MAX];
	u64 disp_luma[W5DEC_FB_MAX], disp_chroma[W5DEC_FB_MAX];
	u64 fbc_y[W5DEC_FB_MAX], fbc_c[W5DEC_FB_MAX], mv[W5DEC_FB_MAX];
	u32 scale_w, scale_h;		/* GiveCmdDec 0x28: the scaler size (mhal-buffer mode) */
	u32 mv_range;			/* the vertical motion range, sent with both pools */
};

struct dec_pic {			/* DEC_PIC (DecodeOneFrame, §8.2) */
	u64 out_y, out_c; u32 out_stride, out_idx;	/* caller-buffer mode */
	u32 repeat, skip_mode, thumbnail;
	u64 out_cr;
	u32 out_w, out_h, tiled;
	u32 crop_left, crop_right, crop_top, crop_bottom;
	u32 vlc_vpu, vlc_size;
	u32 sram_base, sram_size;
};

struct dec_result {			/* DEC_PIC's result (§8.2) */
	u32 success, err, err_ext, warn;
	u32 seq_no, seq_changed, stream_end;
	s32 idx_decoded, idx_display, idx_inter;
	u32 pic_type, pic_type_first, nal_type, interlaced, temporal_id;
	u32 long_term;			/* the picture is a long-term reference (0x19c) */
	u32 dec_rect[4], dec_w, dec_h, disp_rect[4], disp_w, disp_h;
	u32 aspect, fps_num, fps_den, ctu_size, out_flag, disp_flags;
	u32 err_mbs, total_mbs, err_mbs_disp, total_mbs_disp;
	u32 ref_missing, slice_short, ps_short, chunk_reuse;
	u64 rd, wr;
	u64 out_y, out_c, out_cr;	/* caller-buffer mode: the planes the shown picture was written to (0x188 …) */
	u32 consumed, byte_start, byte_end;
	u32 vlc_used;			/* the VLC buffer the picture took (0x1ac), the host's to reuse */
	u32 tick[7];			/* host cmd, seek s / e, parse s / e, decode s / e (0x1b8 …) */
	u32 fw_packed[2];		/* 0x1a8, 0x1b0 as read: the statistics unpack stage counts from them */
};

int w5dec_create(struct w5dec_state *d);
int w5dec_bs_set(struct w5dec_state *d, u64 wr, u32 len, bool end);		/* UPDATE_BS: ring write pointer, open end (−1, 0) */
u32 w5dec_bs_room(struct w5dec_state *d, u32 *rd);	/* the ring's free bytes and read pointer; the caller holds the
							   window lock, also in the 0x8000 interrupt */
int w5dec_rd_set(struct w5dec_state *d, u64 rd, bool update_wr);				/* SET_BS_RD_PTR */
int w5dec_init_seq(struct w5dec_state *d);
int w5dec_seq_info(struct w5dec_state *d, struct dec_seq *s);			/* Complete a pending INIT_SEQ or read the last sequence. */
int w5dec_set_fb(struct w5dec_state *d, const struct dec_fbs *f);
int w5dec_linear(struct w5dec_state *d, const struct dec_pic *p);	/* the output words of DEC_PIC, alone */
int w5dec_decode(struct w5dec_state *d, const struct dec_pic *p);		/* W5_QUEUE_FULL: the caller's 0x12 */
int w5dec_result(struct w5dec_state *d, struct dec_result *r);
int w5dec_wait_irq(u32 timeout_ms, u32 *reason);
void w5dec_clear_irq(u32 reason);
int w5dec_flush(struct w5dec_state *d);
int w5dec_disp_flag(struct w5dec_state *d, u32 set, u32 clear);		/* UPDATE_DISP_FLAG, under the display-flag mutex */
int w5dec_vlc(struct w5dec_state *d, u64 vlc_vpu, u32 size);			/* the VLC hand-over (§5.2) */
int w5dec_vlc_info(struct w5dec_state *d, u64 *vlc_vpu, u32 *size);
int w5dec_destroy(struct w5dec_state *d);

#endif
