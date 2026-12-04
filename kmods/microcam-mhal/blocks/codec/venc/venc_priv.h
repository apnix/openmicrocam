/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef CODEC_VENC_PRIV_H
#define CODEC_VENC_PRIV_H

#include <mhal/core.h>
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/kernel.h>
#include "../include/w5enc.h"

enum { VE_NEW = 1, VE_WORK, VE_OPEN, VE_WAIT, VE_SEQUENCE, VE_STREAMING };
enum {
	VE_OK = 0, VE_NULL = 6, VE_ARG = 3, VE_REPORT = 4, VE_UNSUPPORTED = 8,
	VE_NO_CHANNEL = 9, VE_SRAM = 12, VE_STATE = 16, VE_QUEUE = 18,
};

#define VE_USER_MAX 4
#define VE_USER_BYTES 1024
#define VE_USER_AREA 0x620
#define VE_FW_PARAM 0x20000
#define VE_FW_WORK 0x21000		/* the firmware's work area; the protect heap's buffer adds the task area */
#define VE_REF_MAX 5		/* reference frames an instance takes: a sequence asking for more is refused */
/* what one encoder channel adds to dev_info's mem_cnt (codec_mem_count), mhal-vcodec.md §2.8 */
#define VE_MEM_CNT_CHANNEL 3

struct ve_user {
	u16 len;
	u8 data[VE_USER_BYTES];
};

enum { VE_DT_TOTAL, VE_DT_FIRE, VE_DT_IRQ, VE_DT_WAIT, VE_DT_DONE, VE_DT_NEXT, VE_DT_I, VE_DT_P, VE_DT_COUNT };
/* a frame's firmware times (us), in the order ctx_info prints them in pairs; each _X is a value packed in registers
 * 0x160 / 0x140 whose meaning is not known */
enum { VE_FW_SEEK, VE_FW_SEEK_X, VE_FW_ENCODE, VE_FW_ENCODE_X, VE_FW_PACKAGE, VE_FW_PACKAGE_X, VE_FW_TOTAL, VE_FW_GAP,
       VE_FW_COUNT };

struct ve_sample {
	u32 host[VE_DT_COUNT], fw[VE_FW_COUNT];
	u32 bytes;
	bool drop;
};

struct ve_period {
	u32 start, frames, drops;
	u64 bytes;
	u64 host[VE_DT_COUNT], fw[VE_FW_COUNT];
	u32 rate, fps, drop_fps;
	u32 avg_host[VE_DT_COUNT], avg_fw[VE_FW_COUNT];
};

struct ve_inst {
	struct enc_cfg cfg;
	struct w5enc_state cmd;
	struct codec_buf work, task, common;
	struct codec_buf recon[W5ENC_FB_MAX], mv, fbc_y, fbc_c, rdo;
	struct ve_user *user[VE_USER_MAX];
	u8 user_count;
	u8 state, phase;
	u8 bs_selector;		/* the last bitstream query's selector: a partial piece asks with it again */
	bool ring_ref, drop, output_full, force_next_idr;
	u32 input_hint;
	u32 fires, fire_tries, fire_calls, fire_mid, reports, done_calls, interrupts, done_irqs, error_irqs, cancel;
	u32 fire_start, fire_end, irq_time, last_done, start_gap;
	u32 gop_bytes, last_gop_bytes;
	struct ve_period periods[4];
	u32 last_fw[2][VE_FW_COUNT], max_fw[3][VE_FW_COUNT];
	u32 since_i, submitted_gop, last_type, last_qp, last_size;
	u64 last_input, bs_start;
	u32 map_cb[2], map_sum, map_frames;
	/* the dumps' share of mem_cnt (mhal-vcodec.md §2.8): one for a dump's path from its first frame to its last,
	 * one for each output piece of a frame fired while an ES dump is asked for */
	bool yuv_path, es_path, es_on;	/* es_on: the ES dump has met its first I frame */
	u32 es_pieces;
	struct codec_dump dump[2];	/* dump_dbg's requests: [0] the input pictures, [1] the stream */
};

static inline u32 ve_get(const void *p, unsigned int off)
{
	return get_unaligned_le32((const u8 *)p + off);
}

static inline u64 ve_get64(const void *p, unsigned int off)
{
	return get_unaligned_le64((const u8 *)p + off);
}

static inline void ve_put(void *p, unsigned int off, u32 value)
{
	put_unaligned_le32(value, (u8 *)p + off);
}

static inline bool ve_header(const void *p, u32 size, u16 version)
{
	return ve_get(p, 0) == size && get_unaligned_le16((const u8 *)p + 4) == version;
}

static inline u32 ve_vui_area(const struct ve_inst *v)
{
	return v->cfg.codec == CODEC_AVC ? 0x110 : 0x170;
}

/* the OTP rate rule on the frame rate fps_info holds: numerator, denominator - 1 */
static inline bool ve_rate_ok(const struct enc_cfg *cfg)
{
	return codec_rate_ok(cfg->width, cfg->height, cfg->fps_info & 0xffff, (cfg->fps_info >> 16) + 1);
}

struct ve_inst *ve_at(int idx);
int ve_create(void *dev, void **out, u32 codec);
int ve_destroy(struct ve_inst *v);
int ve_start(struct ve_inst *v);
int ve_stop(struct ve_inst *v);
int ve_take_inst_buf(struct ve_inst *v);
void ve_write_vui(struct ve_inst *v);
void ve_write_sei(struct ve_inst *v, u32 type);
void ve_clear_user(struct ve_inst *v);
u32 ve_now(void);
void ve_record(struct ve_inst *v, u32 start, const struct enc_result *r, bool drop);
int ve_set(struct ve_inst *v, u32 id, const void *p);
int ve_get_param(struct ve_inst *v, u32 id, void *p);
int ve_encode(struct ve_inst *v, void *p);
int ve_done(struct ve_inst *v, void *p);
void ve_es_piece(struct ve_inst *v, bool more);
int ve_add_output(void *dev, const void *p);
int ve_poll(void *dev, struct codec_event *event);
int MHAL_NEON_VENC_ACCMAP(const u8 *map, u32 size, u32 *out);

#endif
