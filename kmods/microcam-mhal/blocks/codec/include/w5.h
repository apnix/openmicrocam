/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Part "w5": the Wave5 host protocol under both clients — the register window, VPU init / sleep / reset, the command
 * operation, the one instance table, the interrupt decode, frame-buffer geometry, the SRAM line buffers. Spec:
 * mhal-vcodec.md §2.5, §3.2, §3.3, §4, §5.3; chagall-fw.md §6.
 */
#ifndef CODEC_W5_H
#define CODEC_W5_H

#include "codec.h"

#define W5_INSTANCES	64

/* the memory and settings VPU init programs (§2.5, §4.2); core fills it, w5 only reads it */
struct w5_region { u64 vpu; void *va; u32 size; };
struct w5_mem {
	struct w5_region code;		/* firmware image, already read in and flushed by core; VCPU address 0 */
	struct w5_region task;		/* decoder task memory: task_count buffers of task_size */
	u32 task_count, task_size;	/* 3, 0x18000 */
	struct w5_region temp;		/* firmware temp buffer (0x11c / 0x120 and 0x158 / 0x15c) */
	struct w5_region spare;		/* the 0x2000 part of "vcodec_dev" nobody is known to use */
	struct w5_region blk;		/* the 0x1000 block (0x150); the firmware writes its clock into word 0 */
	struct w5_region ramlog;	/* 0x2000 (0x148 / 0x14c) */
	u32 sram_base, sram_size;	/* 0x124 / 0x128 at init */
	u32 vlc_size, cinfo_size;	/* 0x134 / 0x138, both 0 on this build */
	u32 features;			/* 0x13c, 0x10 */
	u32 vcpu_hz;			/* 0x160 = vcpu_hz / 100 kHz */
	u32 mode;			/* 0x164, 3 */
	u32 uart_div;			/* 0x12c bits 31:16 when non-zero (fw_log_ctrl 1) */
};

/* the numbers the w5 parts return and the export owners map (one table; values of the vendor host library) */
enum w5_ret {
	W5_OK			= 0,
	W5_FAIL			= 1,
	W5_BAD_HANDLE		= 2,
	W5_BAD_PARAM		= 3,
	W5_BAD_COMMAND		= 4,
	W5_FRAME_NOT_DONE	= 7,
	W5_BAD_FB		= 8,
	W5_FEW_FB		= 9,
	W5_BAD_STRIDE		= 10,
	W5_WRONG_ORDER		= 11,
	W5_CALLED_BEFORE	= 12,	/* VPU init: already up — success for the caller (§2.7) */
	W5_NOT_INIT		= 13,
	W5_MEMORY_ACCESS	= 15,
	W5_TIMEOUT		= 16,
	W5_NO_RESOURCE		= 17,
	W5_UNSUPPORTED		= 19,
	W5_BS_FULL		= 22,
	W5_QUERY_FAIL		= 24,
	W5_QUEUE_FULL		= 25,	/* 0x19: the firmware's queue is full, retry */
	W5_STILL_RUNNING	= 26,
	W5_NOT_READY		= 27,	/* 0x1b: the report is not ready */
	W5_VLC_FULL		= 28,	/* 0x1c */
};

/* ---- the window ------------------------------------------------------------------------------------------------- */

u32  w5_rd(u32 off);
void w5_wr(u32 off, u32 v);

/*
 * A command operation owns the command window (0x100–0x1ff) from the first argument write to the last result read:
 *	w5_op_begin(inst_word) — takes the window lock (IRQ-saving spinlock; never sleeps) and
 *			   writes 0x110 (CMD_INSTANCE_INFO) := inst_word, the client's (standard << 16) | index; a negative
 *			   inst_word writes nothing (GET_VPU_INFO, INIT_VPU);
 *	  w5_wr(arg) ...  — the client writes its arguments;
 *	w5_op_issue(cmd, opt) — command, host interrupt request, busy wait (bounded poll, no sleep), success / fail word;
 *	  w5_rd(result) ... — the client reads its results;
 *	w5_op_end()       — releases the window.
 * w5_op_issue returns W5_OK, W5_QUEUE_FULL (accepted: no, retry), W5_NOT_READY, W5_TIMEOUT or W5_FAIL with the
 * firmware's reason in *reason. The interrupt pass (codec.h) takes the same lock, so an argument is never written over
 * between its write and the command. Callable in process context and in hard-IRQ (the 0x48 step of §3.2).
 */
void w5_op_begin(int inst_word);
int  w5_op_issue(u32 cmd, u32 opt, u32 *reason);
void w5_op_end(void);
/* one whole operation without arguments or results */
int  w5_cmd(int idx, u32 cmd, u32 opt, u32 *reason);

/* ---- the VPU ------------------------------------------------------------------------------------------------------ */
int  w5_vpu_init(const struct w5_mem *m);	/* remap, init block, VINT_ENABLE, INIT_VPU, GET_VPU_INFO; a VPU that runs is reset
							   without sleep and started again, 0 */
void w5_vpu_deinit(void);
void w5_reset_begin(void);			/* the VPU goes down for a reset: the instances' closes leave the firmware
						   alone until the next w5_vpu_init (§9) */
bool w5_in_reset(void);
int  w5_sw_reset(void);
int  w5_sleep_wake(bool wake, const struct w5_mem *m);	/* wake re-sends 0x134–0x15c */
bool w5_vpu_on(void);				/* VCPU PC (host register 0x4) non-zero */
void w5_fw_query(u32 opt);			/* QUERY without an instance for the proc fw-debug writer: 0x60 the queue
						   report, 0x63 the flush; the answer is not read */
u32  w5_fw_version(void);			/* 0x118 of GET_VPU_INFO */

struct w5_info {				/* GET_VPU_INFO (§4.5): two constants, then the answer by register */
	u32 product_code;			/* 0x5210 */
	u32 product_id;				/* 6: set, not read (§4.6) */
	u32 fw_version;				/* 0x118 */
	char name[4];				/* 0x11c */
	u32 product_version;			/* 0x120 */
	u32 std_def0, std_def1;			/* 0x124, 0x128 */
	u32 conf_feature, conf_date, conf_revision, conf_type;	/* 0x12c … 0x138 */
	u32 customer_id;			/* 0x140 */
};
const struct w5_info *w5_info(void);

/* ---- the instance table: one for both clients -------------------------------------------------------------------- */
int  w5_inst_get(enum codec_side kind, void *owner);	/* index 0 … 63, or < 0 */
void w5_inst_put(int idx);				/* under the window lock (codec.h «interrupt») */
void *w5_inst_owner(int idx, enum codec_side *kind);	/* hard-IRQ; NULL when the slot is free */

/* ---- the interrupt ---------------------------------------------------------------------------------------------- */
#define W5_IRQ_INIT_SEQ		0x0040
#define W5_IRQ_PIC		0x0100
#define W5_IRQ_SET_PARAM	0x0200
#define W5_IRQ_PARTIAL		0x0800
#define W5_IRQ_QUEUE_DONE	0x1000
#define W5_IRQ_LOW_LATENCY	0x2000
#define W5_IRQ_BS		0x8000
#define W5_IRQ_ENABLED		0xbd40

struct w5_irq {
	u32 status;		/* VPU_INT_STS (0x44); 0: nothing pending, the pass ends */
	u32 reason;		/* the one reason this pass serves (priority of §3.2) */
	u32 all;		/* VINT_REASON as read */
	u32 inst_reg;		/* 0x1e4 / 0x1e8 / 0x1f0 / 0x1fc; 0 when the reason has none */
	u32 inst_word;		/* the instance register as read */
	int slot;		/* 0 … 2; −1: the register names no slot, and the index is 0 */
	int idx;		/* the instance index; −1: none */
};
int  w5_irq_take(struct w5_irq *q);		/* hard-IRQ, window lock held; 0 = nothing pending */
void w5_irq_ack(const struct w5_irq *q);	/* hard-IRQ */
void w5_irq_done(const struct w5_irq *q);	/* hard-IRQ */
void w5_bridge_pulse(void);			/* bridge 1629 reg 0x23 bit 0, at the head of each pass */

/* ---- geometry and secondary AXI ---------------------------------------------------------------------------- */
/* 8-bit 4:2:0, Cb / Cr interleaved: the only frame format the clients use */
enum w5_fb_kind { W5_FB_LINEAR, W5_FB_COMPRESSED };
u32 w5_stride(u32 width, enum w5_fb_kind kind);
u32 w5_fb_size(u32 stride, u32 height, enum w5_fb_kind kind);
u64 w5_fb_chroma(u64 luma, u32 stride, u32 height);	/* the chroma plane: after the luma plane in both kinds */

/*
 * The line buffers an instance places in the SRAM window [base, base + size) for a picture of this width; std is the
 * instance word's standard (0x110 >> 16). The answer: W5_SA_LINE(n) for each of the four line buffers that fits, and
 * for an encoder W5_SA_ENC when its own buffers fit after them.
 */
#define W5_SA_LINE(n)	(1u << (n))
#define W5_SA_ENC	(1u << 4)
u32 w5_secaxi(u32 std, u32 width, u32 base, u32 size);

/* ---- debug (errors and timeouts only) ------------------------------------------------------------------------- */
void w5_dump(void);

#endif
