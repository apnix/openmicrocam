/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The codec group of mhal (VCODEC + VENC + VDEC), part "core": the one device, its memory, its interrupt entry and
 * the consumer's callbacks. Spec: docs/firmware/components/mhal-vcodec.md §2, §3.1, §9.
 *
 * Seven parts make up this group (blocks/codec/<part>/); each owns one header here.
 */
#ifndef CODEC_H
#define CODEC_H

#include <linux/types.h>

enum codec_side { CODEC_ENC = 0, CODEC_DEC = 1, CODEC_SIDES };

/* the two coding standards, numbered as the MHAL calls number them (the encoder's MFE / MHE, the decoder's codec) */
enum codec_std { CODEC_AVC = 0, CODEC_HEVC = 1 };

/* ---- memory ---------------------------------------------------------------------------------------------------- */

/*
 * One buffer of the group. Three addresses, never mixed:
 *  cpu_phys  the CPU physical address (what the MMA callbacks hand back);
 *  vpu       the address the VPU is programmed with: the one the MMA callback returned, untranslated;
 *  va        the kernel mapping, NULL when the buffer is not mapped.
 * The part whose buffer name the consumer sees allocates and frees it (§2.5, §7.8, §7.12); the w5 parts only
 * program addresses they are handed.
 */
enum codec_heap { CODEC_HEAP_NONE, CODEC_HEAP_PROTECT, CODEC_HEAP_MMA, CODEC_HEAP_DMA };

struct codec_buf {
	u64 cpu_phys;
	u64 vpu;
	void *va;
	u32 size;		/* the size really taken: it depends on the heap (ven_work 0x31000 / 0x21000) */
	enum codec_heap heap;
	char name[24];		/* the MMA name the consumer sees: "vcodec_dev", "ven_work", "ven_inst_<idx>" ... */
};

#define CODEC_BUF_PROTECT_FIRST	0x1	/* the MIU-protect heap first, then the side's MMA heap (§2.5) */
#define CODEC_BUF_ZERO		0x2
#define CODEC_BUF_MAP		0x4
#define CODEC_BUF_PROTECT_ONLY	0x10	/* fail without a protected allocation, no MMA attempt */
#define CODEC_BUF_DMA_FALLBACK	0x8	/* protect heap absent or full: the DMA allocator, at size_fallback (§7.8) */

/*
 * size is the size taken from the protect / MMA heap; size_fallback the size of the DMA fallback (0: none).
 * Returns 0 or a negative errno; b->heap says where the buffer came from. Process context, may sleep.
 */
int  codec_buf_alloc(enum codec_side s, void *owner, const char *name, u32 size, u32 size_fallback, u32 flags,
		     struct codec_buf *b);
void codec_buf_free(enum codec_side s, void *owner, struct codec_buf *b);
/* the consumer's flush callback over [off, off + len) of b; len 0 = the whole buffer */
void codec_buf_flush(enum codec_side s, const struct codec_buf *b, u32 off, u32 len);

/* ---- device ---------------------------------------------------------------------------------------------------- */

/*
 * The device has one count of users per side and one firmware-loaded flag for both (§2.7, §7.1, §8.1).
 * codec_dev_get: the first user of either side brings the hardware up — MIU protect, clocks and voltage, the
 * bridge preset, the firmware image read into the code region and flushed, then w5_vpu_init, then the version tag.
 * The first user of the decoder side also calls vdec_dev_open ("vde_tmp"). Process context, under codec_lock.
 */
int  codec_dev_get(enum codec_side s);
void codec_dev_put(enum codec_side s);
bool codec_dev_up(enum codec_side s);			/* the side has a user */

/* the device mutex: device lifetime and instance create / destroy. Never taken in hard-IRQ. */
void codec_lock(void);
void codec_unlock(void);

/* limits the parts read; set by SetDevConfig before the device is created (§2.5, §7.9) */
struct codec_limits {
	u32 max_w[CODEC_SIDES], max_h[CODEC_SIDES];	/* each side's own: 4096 x 2176 unless 0x80030016 /
							   0x80020005 set it */
	u32 max_area;			/* 0x2000000 */
	u32 min_w, min_h;		/* 256 x 128 */
	u32 sram_enc, sram_dec;		/* each side's SRAM share for the largest picture (§2.5) */
};
const struct codec_limits *codec_limits(void);
u32  codec_sram_min(enum codec_side s, u32 width);	/* §2.5 formulas */
bool codec_rate_capped(void);				/* the OTP flag, §2.3 */
u32  codec_vpu_hz(void);				/* clock 1's rate: the firmware's ticks run on it */
bool codec_rate_ok(u32 w, u32 h, u32 num, u32 den);	/* venc_check_res_rate's rule, both cap states */

/* ---- the consumer's callbacks (per side, as SetDevConfig handed them in) ----------------------------------------- */

/*
 * The record of one interrupt for the consumer's event callback, called as fn(irq, rec) in hard-IRQ and only while the
 * side has a user (§3.2). Core builds it on its stack, the consumer reads all 12 words, core reads nothing back; a word
 * the action does not write keeps what the stack held (w1 and w11 always). The kind by reason — encoder: 0x100 → 0 a
 * picture done, 0x8000 → 1 the bitstream full, 0x2000 → 3 a low-latency piece, 0x800 → 7 a partial output; kind 0
 * leaves in / out / bytes zero, 1 and 3 fill all three, 7 only in. Decoder: 0x100 → 0 a picture done, 0x40 → 9 a
 * sequence found, w7 / w8 the picture's width / height (the firmware's 0x1f8), 0x800 → 10 a VLC buffer wanted (the
 * consumer answers with AddVlcBuffer); every word but kind, w7 / w8 and owner zero.
 */
struct codec_event {
	u32 kind;
	u32 w1;			/* not written */
	u64 in;			/* the input picture's Y address as the consumer gave it (mi_venc matches it, §7.5) */
	u64 out;		/* the bitstream write position */
	u32 bytes;		/* the bytes produced by this piece */
	u32 w7, w8, w9;		/* zero; decoder kind 9: w7 width, w8 height */
	void *owner;		/* the instance: the handle CreateInstance returned; the consumer finds its channel by
				   comparing it and reads nothing inside it */
	u32 w11;		/* not written */
};

/*
 * The record on the reset callback, called as fn(irq or 0, rec) (§3.1, §9): the one record the consumer changes, so
 * core reads its phase again after the call. The phases:
 *  reason 0x1000 (hard-IRQ): 2 to the owner's side, 1 to the other side, owner = the instance handle;
 *  a pre-reset of one side: 3 to the other side, which answers 4 there (go ahead) or leaves it (busy); answered, the
 *  other side then gets 4 when the VPU is down and, at the post-reset, 5 when it is up again; owner 0 in all three.
 * The pre-reset asks only while the other side has an instance and a reset callback, and only once per VPU start: a
 * VPU init arms the question, an answered 4 disarms it. Unanswered, both the pre- and the post-reset report retry
 * (out word 2) and leave the VPU up; answered, both report done (1). The post-reset of the side the 0x1000 reason came
 * for resumes the VPU instead (w5_sw_reset, then a zeroed record to each side), unless a pre-reset took the VPU down
 * since. Core calls it with the w5 window lock released and, from the pre- / post-reset, with codec_lock held; the
 * consumer's calls back from it (mi_venc: STREAM_OFF on 4, STREAM_ON on 5, mi_venc.md §10.3) take no codec_lock.
 */
struct codec_reset {
	u32 w0, w1;		/* not written on any path */
	u32 phase;
	void *owner;
};

/*
 * The seven MMA / MIU-protect callbacks, in this order: SetDevConfig 0x80030014 (encoder) is a bare table of the seven
 * pointers, 0x80020003 (decoder) the same seven after a {0x24, 2} header. A buffer callback gets the owner first: 0 for
 * the device's buffers — encoder vcodec_dev, and ven_work at its allocation; decoder vcodec_dev, vde_tmp_0…2 (the VLC
 * buffers, 4 KiB each until AddVlcBuffer takes one at the firmware's size) and vde_work_<idx> — and the handle
 * CreateInstance returned for an instance's (ven_inst_, ven_rec_, ven_mv_, ven_fcty_, ven_fctc_, ven_rdo_; vde_rec_,
 * vde_mv_, vde_fcty_, vde_fctc_); ven_work is freed with the instance as owner. heap names the protect heap for the
 * device buffers taken from it (vcodec_dev, ven_work, vde_work_), NULL for the rest. mi_vdec finds its channel by
 * comparing the owner.
 */
struct codec_mma_ops {
	int (*alloc)(void *owner, const char *heap, const char *name, u32 size, u64 *phys);	/* 0: ok */
	int (*free)(void *owner, u64 phys);		/* phys in r2:r3; r1 carries nothing */
	void *(*map)(u64 phys, u32 size, int cached);	/* cached: 0 on every call */
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
	int (*heap_name)(char *name, u32 len, u32 kind, u32 size);	/* (buf, 0x40, 0, size) */
	int (*miu_protect)(const char *heap, const u32 *clients, u32 n, u32 enable);	/* (name, {0x20, 0x21, 0x70, 0x73}, 4, 1) */
};

/* the consumer's own record, one per side: what SetDevConfig stored, read by core only */
struct codec_consumer {
	struct codec_mma_ops mma;
	void (*event)(u32 irq, struct codec_event *rec);
	void (*reset)(u32 irq, struct codec_reset *rec);
	char fw_path[0x80];			/* 0x80030019 */
};

/* ---- interrupt ------------------------------------------------------------------------------------------------- */

/*
 * One pass of the interrupt, in this order (§3.2), the same for the interrupt handler and for GetEngStatus's
 * polling form:
 *  1. w5_irq_take   status, reason by priority, the first valid slot, its instance index;    (w5)
 *  2. w5_inst_owner the live owner of the index and its side; none: log, return, no ack;    (core asks w5)
 *  3. w5_irq_ack    the slot written back (index 0xff, its valid bit cleared, the others kept);(w5)
 *  4. *_on_irq      the reason's action for that side, filling the event record;             (venc / vdec)
 *  5. w5_irq_done   VINT_REASON_CLR = reason, VINT_CLEAR = 1;                                  (w5)
 *  6. the consumer's callback with the record (reason 0x1000: the reset channel of both sides). (core)
 * Steps 1–5 run under the w5 window lock (an IRQ-saving spinlock); step 6 runs after it is released.
 * An index is released (w5_inst_put) under the same lock, so step 2 never returns a freed owner.
 * Ours holds the w5 lock in steps 1–5 on every path.
 */
struct w5_irq;
int  codec_irq_run(bool polling, struct codec_event *rec);	/* hard-IRQ or polling; returns the side served or < 0 */

/* ---- defined by venc / vdec, called by core -------------------------------------------------------------------- */
int  venc_on_irq(void *owner, const struct w5_irq *q, struct codec_event *rec);	/* hard-IRQ, w5 lock held */
int  vdec_on_irq(void *owner, const struct w5_irq *q, struct codec_event *rec);	/* hard-IRQ, w5 lock held */
bool venc_busy(void);
bool vdec_busy(void);				/* post-reset refuses while a side is busy (§9) */
int  vdec_dev_open(void);			/* "vde_tmp", taken by MHAL_VDEC_CreateDevice */
void vdec_dev_close(void);
void vdec_reset_done(void);			/* after the decoder's post-reset: no picture holds a VLC buffer */
ssize_t venc_param_ctrl_show(char *buf);
ssize_t venc_param_ctrl_store(const char *buf, size_t n);
/* /proc/mhe/ctx_info: the blocks of the device's instance ctx (-1: every instance), under DevId dev_id; how many */
int  venc_proc_ctx_show(void *seq_file, int dev_id, long ctx);
int  vdec_proc_ctx_show(void *seq_file, int dev_id, long ctx);
int  venc_proc_dev_show(void *seq_file, int dev_id);	/* /proc/mhe/dev_info: the encoder's channels' lines under its head */
int  vdec_proc_dev_show(void *seq_file, int dev_id);	/* /proc/mhe/dev_info: the decoder's channels' lines under its head */
/* fw_dbg 3: each instance's firmware buffers to "<dir>/fw_<kind>_<chn>.data", the channels in order */
void venc_fw_dump(const char *dir);
void vdec_fw_dump(const char *dir);
/* the min-QP scaling values venc_param_ctrl sets: venc owns them, vdec's StreamOn reads them */
void venc_minqp_scaling(u16 *mhe, u16 *mfe);

/* ---- debug dumps, the log table and what JPE calls -------------------------------------------------------------- */
/*
 * /proc/mhe/dump_dbg: "<tag> <dev> <chn> <count> <path>" gives instance chn of the first device the request of its
 * kind; venc / vdec dump a buffer of that kind while its count is not 0. codec_dump_take returns the count before
 * the decrement, the directory in dir, or 0. Process context.
 */
struct codec_dump { int left; char dir[0x84]; };
int  codec_dump_take(struct codec_dump *d, char *dir, u32 len);
int  codec_dump_left(struct codec_dump *d);
void codec_dump_set(struct codec_dump *d, const struct codec_dump *req);
bool venc_dump_set(u32 chn, bool out, const struct codec_dump *req);	/* false: no such instance */
bool vdec_dump_set(u32 chn, bool out, const struct codec_dump *req);

int  codec_log_on(u32 mod, u32 level);		/* the ven_log_filters table, shared with JPE (§2.8) */
/* JPE calls these by these names and signatures (blocks/jpe/jpe_priv.h); core defines them */
int VcodecDumpBuffer(const char *path, u32 size, u64 phys_addr, u32 va, u32 total_size);
extern int codec_mem_count;

#endif
