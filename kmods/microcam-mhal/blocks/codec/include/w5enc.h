/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Part "w5enc": the register set of each encoder command (§4.3, §5.3, §7.10; chagall-fw.md §6.2). It programs what
 * the caller hands it: it owns no buffer and no MHAL return-code policy; it returns enum w5_ret.
 */
#ifndef CODEC_W5ENC_H
#define CODEC_W5ENC_H

#include "w5.h"
#include "venc_cfg.h"

struct w5enc_bufs {			/* CREATE_INSTANCE */
	u64 work_vpu; u32 work_size;	/* instance work area */
	u64 task_vpu; u32 task_size;	/* firmware task area */
	u64 param_vpu;			/* the 0x3c-byte parameter area (work VA + 0x20000) */
	u32 sram_base, sram_size;	/* 0x140 / 0x144 */
	u32 queue_depth;		/* 3: CQ_DEPTH_M1 = 2 */
};

struct w5enc_seq {			/* the sequence info after INIT_SEQ */
	u32 min_fb, min_src, max_latency, warn, err;
};

#define W5ENC_FB_MAX	8
struct w5enc_fbs {			/* SET_FB with the ring-reference pools (§5.3) */
	u32 count, stride, height, fb_kind, ring_ref;
	u64 luma[W5ENC_FB_MAX], chroma[W5ENC_FB_MAX];
	u64 fbc_y[W5ENC_FB_MAX], fbc_c[W5ENC_FB_MAX], mv[W5ENC_FB_MAX];
	u64 sub_sampled; u32 sub_sampled_size;
	u32 ring_luma;			/* with ring_ref: the luma bytes the ring wraps in (the chroma ring is half) */
};

struct enc_pic {			/* one ENC_PIC: from SetEncPicParam (§7.11) */
	u64 src_y, src_cb, src_cr;
	u32 src_stride, src_idx, src_end;
	u32 force_idr, force_skip, force_qp_on; s32 force_qp_i, force_qp_p, force_qp_b;
	u32 force_type_on, force_type;
	u64 bs_vpu; u32 bs_size;
	u32 bs_flags;			/* EncParam +0xe8: stream control */
	u32 ring_on, ring_lines, ring_sync_mode, ring_start;
	u32 map_on; u64 map_vpu; u32 map_kinds;	/* QP / mode / lambda maps */
	u64 vui_vpu; u32 vui_len; u64 sei_vpu; u32 sei_len;
	u64 user_vpu; u32 user_len;
	u32 sram_base, sram_size;		/* the per-frame SRAM window (0xe) */
	u64 pts; u32 timestamp_on;
	u32 longterm_ref, longterm_use;
};

struct enc_result {			/* ENC_PIC's result (§7.10), in the order w5enc_result reads it */
	u32 err, warn;
	u64 rd, wr;				/* the stream: its pointers and the bytes this picture added */
	u32 bytes;
	u32 pic_type, nut_vcl, poc, gop_idx, pic_count;	/* the picture and the frames it used */
	u32 recon_idx, src_idx, release_src, skipped;	/* release_src: 0x18c */
	u32 slices, n_intra, n_merge, n_skip, avg_qp;	/* its statistics */
	u32 dist_lo, dist_hi;
	u32 r140, r160, r170, r190;		/* read and passed on, meaning not known */
	u32 tick[7];				/* host cmd, prepare s / e, processing s / e, encode s / e (0x1b8 …) */
	u32 cycle_frame, cycle_prepare, cycle_process, cycle_encode;
};

/*
 * One record in the venc instance. The caller sets idx before create and keeps
 * the configuration alive until destroy. The window lock protects the command
 * state shared by the task and IRQ paths.
 */
struct w5enc_state {
	int idx;
	const struct enc_cfg *cfg;
	u32 task_vpu, task_size;
	u32 sram_base, sram_size;
	u32 queue_status;
	u32 rd, wr;
	u32 last_tick;
	bool first_report;
};

int w5enc_create(struct w5enc_state *e, const struct enc_cfg *c, const struct w5enc_bufs *b);
int w5enc_init_seq(struct w5enc_state *e, const struct enc_cfg *c); /* ENC_SET_PARAM, options 1 and 0 */
int w5enc_seq_info(struct w5enc_state *e, struct w5enc_seq *s);
int w5enc_set_fb(struct w5enc_state *e, const struct w5enc_fbs *f);
int w5enc_sram(struct w5enc_state *e, u32 base, u32 size);	/* selector 0xe */
int w5enc_stream_on(struct w5enc_state *e);			/* selector 0x49 */
int w5enc_queue(struct w5enc_state *e, u32 *pending, u32 *reports);		/* selector 0x46 */
int w5enc_change(struct w5enc_state *e, const struct enc_cfg *c, u64 vui_vpu);
int w5enc_encode(struct w5enc_state *e, const struct enc_pic *p);	/* W5_QUEUE_FULL: caller retry */
int w5enc_result(struct w5enc_state *e, struct enc_result *r);
int w5enc_bs(struct w5enc_state *e, u32 selector, u64 *rd, u64 *wr);		/* IRQ: window lock already held */
int w5enc_bs_update(struct w5enc_state *e, u64 addr, u32 size);
int w5enc_header(struct w5enc_state *e, u32 kind, u64 dst, u32 room);	/* asynchronous; read bytes with w5enc_result */
int w5enc_debug(struct w5enc_state *e, u32 *info);		/* selector 0x4b */
int w5enc_destroy(struct w5enc_state *e);

#endif
