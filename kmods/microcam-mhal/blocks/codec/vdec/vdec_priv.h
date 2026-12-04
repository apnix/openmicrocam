/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Part "vdec" of the codec group, private: the decoder instance MHAL_VDEC_* hands out (§8). */
#ifndef CODEC_VDEC_PRIV_H
#define CODEC_VDEC_PRIV_H

#include <mhal/core.h>
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "../include/codec.h"
#include "../include/w5dec.h"

/* MHAL return codes of the decoder exports */
#define VD_OK		0
#define VD_BAD_ARG	3
#define VD_NULL		6
#define VD_STATE	7
#define VD_UNSUPP	8
#define VD_SEQ_STATE	9
#define VD_SRAM		0x11
#define VD_BUSY		0x12

/* the instance's life, as the consumer and the post-reset see it */
enum vd_state { VD_CREATED = 1, VD_STREAMING = 2, VD_SEQ_ISSUED = 3, VD_SEQ_DONE = 4, VD_SEQ_CHANGED = 5,
		VD_STOPPED = 6 };

/* a picture waits for the one before it: its done, or the VLC buffer the firmware asked for while decoding it */
enum vd_wait { VD_NONE, VD_PICTURE, VD_VLC };

#define VD_VLC_BUFS	3
#define VD_VLC_FIRST	0x1000

/* one frame buffer of the decoder: the picture and, for a reference, its MV and compression tables */
struct vd_fb {
	struct codec_buf pic, mv, fbc_y, fbc_c;
};

struct vd_output {			/* SetParam 0x8002000a, mhal-buffer mode only */
	u8 tiled, scale_on, crop_on;	/* the output in 128-column tiles; scaled; cropped */
	u32 scale_w, scale_h;
	u32 crop_x, crop_y, crop_w, crop_h;
};

/* the decoder statistics ctx_info shows (stats.c): host times in ns, firmware times in µs */
enum vd_host_time { VD_T_TOTAL, VD_T_FIRE, VD_T_IRQ, VD_T_WAIT, VD_T_DONE, VD_T_GAP, VD_T_COUNT };
enum vd_fw_time { VD_FW_SEEK, VD_FW_PARSE, VD_FW_DECODE, VD_FW_TOTAL, VD_FW_GAP, VD_FW_SEEK_X, VD_FW_PARSE_X,
		  VD_FW_DECODE_X, VD_FW_COUNT };
#define VD_WINDOWS	4	/* 1, 3, 5, 10 s: rates in all, times in the first two */
#define VD_PEAKS	3	/* the pictures of the longest parsing, decoding, total */

struct vd_window {
	u64 start, frames;
	u64 host[VD_T_GAP];		/* the gap from the last report to a fire is the device's */
	u32 fw[VD_FW_COUNT];
	u32 kind[2];			/* I, P pictures, and their fire-to-interrupt times */
	u64 kind_ns[2];
	u32 fps;			/* frames per 100 s */
	u32 avg_host[VD_T_COUNT], avg_kind[2], avg_fw[VD_FW_COUNT];	/* 10 µs, 10 µs, µs */
};

struct vd_stats {
	u32 fire_calls, fire_mid, fires, fire_out;	/* DecodeOneFrame: entered, its picture checked, a VLC buffer
							   taken, started */
	u32 done_calls, reports, done_out;		/* DecodeFrameDone: entered, a report asked for, one read */
	u32 irqs, done_irqs, seq_irqs, error_irqs;
	u32 seq_calls, seq_issued, complete_calls, complete_done;
	struct vd_window win[VD_WINDOWS];
	u32 last_fw[2][VD_FW_COUNT];			/* the last I and P picture */
	u32 max_fw[VD_PEAKS][VD_FW_COUNT];
};

struct vd_inst {
	struct w5dec_state cmd;		/* the decoder command state w5dec keeps for this instance */
	enum vd_state state;
	u32 codec;			/* enum codec_std */
	struct codec_buf work;		/* "vde_work_<idx>": 0x31000 B, its last 0x1000 the host parameter area */
	void *es_va;
	u8 mhal_bufs;			/* StreamOn byte [0xc]: the frame buffers are mhal's */
	u32 max_ref, extra_disp;	/* StreamOn [0xd], [0xe] */
	u32 inplace, mv_range;		/* SetParam 0x80020001: in-place pictures (0: none), the vertical motion range in lines */
	struct vd_output out;
	u32 ref_count, tab_count, disp_count;	/* registered: reference pictures, their tables, display pictures */
	struct vd_fb ref[W5DEC_FB_MAX];
	struct codec_buf disp[W5DEC_FB_MAX];
	u32 disp_stride, disp_lines;	/* the display pictures' geometry, as registered */
	struct dec_pic pic;		/* the picture of the last DecodeOneFrame */
	bool header_done;		/* a CompletSeqInit succeeded since the last SeqInit: pictures may be decoded */
	enum vd_wait wait;		/* what the instance waits for before its next picture */
	bool stream_end;
	u32 run;			/* ctx_info's decode state: 1 a picture with the firmware, else the kind of the last
				   event (0 picture done, 9 sequence found, 10 VLC wanted); 0 at StreamOn and done */
	u32 pic_type;			/* the last report's picture type: 0 I */
	u32 frames, errors, warnings;	/* reports: decoded, failed (but a sequence change), decoded with a warning */
	struct codec_dump dump[2];	/* dump_dbg's requests: [0] the stream, [1] the pictures */
	struct vd_stats st;
};

/* the VLC buffers "vde_tmp_0…2", the device's (owner 0); each picture takes a free one */
#define VD_VLC_FREE	(-1)
extern struct codec_buf vd_vlc[VD_VLC_BUFS];
extern int vd_vlc_holder[VD_VLC_BUFS];	/* the instance index a picture decodes with it for, or VD_VLC_FREE */
int  vd_vlc_fill(void);
void vd_vlc_drop(void);
void vd_vlc_release(int idx);
void vd_vlc_back(u32 vpu);

/* the exports one export runs */
int MHAL_VDEC_StreamOff(void *inst);
int MHAL_VDEC_SeqDeinit(void *inst);
/* frame.c */
u32  vd_warn_status(u32 warn, u32 codec);
u32  vd_err_status(u32 err, u32 codec, bool seq_change);
int  vd_check_picture(struct vd_inst *v, const u8 *p, bool decode);
/* stats.c */
struct seq_file;
u64  vd_stat_now(void);
void vd_stat_fire_begin(struct vd_inst *v);
void vd_stat_fired(struct vd_inst *v);
void vd_stat_irq(struct vd_inst *v, u32 reason);
void vd_stat_report(struct vd_inst *v, const struct dec_result *r, u64 entered);
void vd_stat_show(struct seq_file *s, const struct vd_inst *v);
/* seq.c */
int  vd_fb_counts(struct vd_inst *v);
int  vd_fb_register(struct vd_inst *v, bool change);
void vd_fb_release(struct vd_inst *v, bool pictures);

static inline u32 vd_u32(const void *p, u32 off)
{
	return *(const u32 *)((const u8 *)p + off);
}

static inline void vd_put(void *p, u32 off, u32 v)
{
	*(u32 *)((u8 *)p + off) = v;
}

/* an MHAL parameter struct opens with its size and its version, a word each */
static inline bool vd_param_is(const void *p, u32 size, u32 version)
{
	return vd_u32(p, 0) == size && vd_u32(p, 4) == version;
}

/* frame.c */
int MHAL_VDEC_DecodeOneFrame(void *inst, void *p);
int MHAL_VDEC_DecodeFrameDone(void *inst, void *r);
int MHAL_VDEC_AddVlcBuffer(void *inst);
int MHAL_VDEC_SetBSRdPtr(void *inst, u32 rd, u32 update_wr);
int MHAL_VDEC_UpdateBSBuffer(void *inst, u32 len);
int MHAL_VDEC_GetBSBuffer(void *inst, void *p);
int MHAL_VDEC_FlushBSBuffer(void *inst, void *p);
int MHAL_VDEC_ClearDispFlag(void *inst, u32 idx);

/* inst.c */
int MHAL_VDEC_CreateInstance(void *dev, u32 codec, void **inst);
int MHAL_VDEC_DestroyInstance(void *inst);
int MHAL_VDEC_StreamOn(void *inst, void *p);
int MHAL_VDEC_SetParam(void *inst, u32 id, void *p);
int MHAL_VDEC_GetParam(void *inst, u32 id, void *p);
int MHAL_VDEC_QueryBufSize(void *inst, void *p);
int MHAL_VDEC_GetEngStatus(void *inst, void *p);
int MHAL_VDEC_DecodeAddInBuff(void *inst, void *p);
int MHAL_VDEC_DecodeCancel(void *inst);
int MHAL_VDEC_CheckInstanceStatus(void *inst, void *p);

/* seq.c */
int MHAL_VDEC_SeqInit(void *inst, void *p);
int MHAL_VDEC_CompletSeqInit(void *inst, void *out);
int MHAL_VDEC_SeqChange(void *inst, void *out);
int MHAL_VDEC_UpdateSeqChange(void *inst, void *p);

#endif
