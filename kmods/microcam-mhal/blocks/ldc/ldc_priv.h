/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Internal definitions for the lens-distortion-correction (LDC) hardware
 * abstraction block of microcam-mhal on SigmaStar SSC8836 / Mercury6.
 *
 * Specification: docs/firmware/components/ldc-1-stack.md §8, mhal-core.md §4–§7.
 */
#ifndef MHAL_LDC_PRIV_H
#define MHAL_LDC_PRIV_H

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/types.h>

#include <mhal/clocks.h>
#include <mhal/cmdq_if.h>
#include <mhal/core.h>
#include <mhal/params.h>

/* Return status codes of the MHAL LDC interface. */
#define LDC_OK			0
#define LDC_ERR_ISR		2
#define LDC_ERR_FAIL		3
#define LDC_ERR_PARAM		6
#define LDC_ERR_NO_INST		7
#define LDC_ERR_NOMEM		18

/* Engine limits and fixed capabilities. */
#define LDC_MAX_INST		2U
#define LDC_CMDQ_BUF_BYTES	0x38400U
/* Commands a job queues: about 80 at most (frame, block, WDMA, trigger). */
#define LDC_CMDQ_CAP		128U
#define LDC_RETRIG_SLOTS	0x280U
#define LDC_CLK_MAX_PARENTS	7U
#define LDC_CLK_DEFAULT_HZ	432000000U
#define LDC_RIU_PA_TO_VA_DELTA	0x22000000U

/* RIU bank indices. */
#define LDC_BANK_MIU		0x1012U
#define LDC_BANK_CLKGEN		0x1038U
#define LDC_BANK_0		0x12F0U
#define LDC_BANK_1		0x12F1U
#define LDC_BANK_STRIDE		0x200U

/* CMDQ trigger-bus event for LDC block completion. */
#define LDC_CMDQ_WAIT_EVENT	0x1AU
#define LDC_CMDQ_ERR_MASK	0x1700U
/* Room is asked for every 4-5 ms, for about 2 s. */
#define LDC_CMDQ_ROOM_TRIES	500U
#define LDC_CMDQ_ROOM_WAIT_US	4000U
/* Commands after the job: the wait for its end, the end fence and the interrupt clear. */
#define LDC_CMDQ_DONE_CMDS	6U

/* Interrupt status bits in bank 12F1 reg 0x33. */
#define LDC_IRQ_DONE_BIT	BIT(8)
#define LDC_IRQ_ERR_MASK	0x1868U

/* ---- Binary ABI structures shared with callers ---- */

struct ldc_dev_cfg_abi {
	u32 size;
	u16 ver;
	u16 reserved;
	u32 value;
};

struct ldc_frame_abi {
	u32 fmt;
	u32 op_mode;
	u32 kind;
	u32 reserved0;
	u64 y_pa;
	u64 u_pa;
	u64 v_pa;
	u32 stride;
	u32 stride_c;
	u32 reserved1;
	u32 block_count;
	u32 fence;
	u8 first_block;
	u8 pad[3];
};

struct ldc_block_abi {
	s16 in_x, in_y, in_w, in_h;
	s16 out_x, out_y, out_w, out_h;
	s16 scl_x, scl_y, scl_w, scl_h;
	u8 scale_x;
	u8 scale_y;
	u8 delta_x_bits;
	u8 delta_y_bits;
	u8 out_crop_en;
	u8 pad[3];
	u64 cfg_pa;
	u64 delta_pa;
	u64 mask_pa;
};

struct ldc_wdma_abi {
	u32 fmt;
	u32 kind;
	u64 y_pa;
	u64 u_pa;
	u64 v_pa;
	u32 stride_y;
	u32 stride_c;
	u32 reserved0;
	u8 h_mirror;
	u8 v_flip;
	u8 pad[2];
	u32 width;
	u32 height;
};

/* The parts of a job, each set by its own call. */
#define LDC_PART_FRAME		BIT(0)
#define LDC_PART_BLOCK		BIT(1)
#define LDC_PART_WDMA		BIT(2)
#define LDC_PART_QUEUE		BIT(3)	/* the job outgrew its command list */

/* ---- Private driver state ---- */

struct ldc_dev;

struct ldc_inst {
	struct ldc_dev *dev;
	struct mutex lock;
	u32 id;

	/* The job being built, sent by the trigger. */
	struct cq_reg_pair cmdq_buf[LDC_CMDQ_CAP];
	u32 cmdq_len;
	/* LDC_PART_* that are unfit to run: no trigger while any is set */
	u32 bad_parts;

	/* What the job was set with, shown by inst_table_info. */
	u32 in_fmt;
	u32 fb_mode;
	u32 mask_en;
	u32 out_fmt;
	u8 h_mirror;
	u8 v_flip;

	/* Frames: the fence that opened the current one, its views' blocks. */
	u32 prev_mi_fence;
	u32 frm_in_cnt;
	u32 frm_done_cnt;
	u32 cur_view_blks;
	u32 total_blks;
	u32 blk_fence;

	/* Blocks and interrupts. */
	u32 blk_done_cnt;
	u32 blk_err_cnt;
	u32 isr_done_cnt;
	u32 isr_err_cnt;
};

struct ldc_dev {
	u32 id;
	struct mutex lock;
	u32 irq;
	struct ldc_inst *slots[LDC_MAX_INST];
};

struct ldc_hw_state {
	void __iomem *base;
	u16 shadow[2][128];
};

struct ldc_clk_state {
	bool ready;
	struct clk *clk;
	u32 parent_rates[LDC_CLK_MAX_PARENTS];
	u32 parent_count;
	u32 cur_rate;
	u32 enabled;		/* the clock as the sysfs file shows it */
	bool held;		/* the LDC holds its DT clock running */
};

struct ldc_kmod_state {
	atomic_t refs;
	dev_t devt;
	struct cdev cdev;
	struct class *cls;
	struct device *dev;
	u32 selected_inst;
};

struct ldc_block_ctx {
	struct ldc_hw_state hw;
	struct ldc_clk_state clk;
	struct ldc_kmod_state kmod;
	struct ldc_dev *active_dev;
	u32 retrig_cnt[LDC_RETRIG_SLOTS];
};

extern struct ldc_block_ctx ldc_ctx;

/* ldc_hw.c */
void ldc_hw_set_base(void __iomem *bank0_va);
void ldc_hw_init_regs(void);
void ldc_hw_uninit_regs(void);
int ldc_hw_program_frame(struct ldc_inst *inst, const struct ldc_frame_abi *f,
			 struct cq_iface *cmdq);
int ldc_hw_program_block(struct ldc_inst *inst, const struct ldc_block_abi *b,
			 bool mask_en, struct cq_iface *cmdq);
int ldc_hw_program_wdma(struct ldc_inst *inst, const struct ldc_wdma_abi *w,
			struct cq_iface *cmdq);
void ldc_hw_trigger(struct ldc_inst *inst, struct cq_iface *cmdq);
void ldc_hw_retrigger(void);
int ldc_hw_handle_isr(void);
u16 ldc_hw_read_exec_inst_id(void);
u16 ldc_hw_read_frame_fence(void);
void ldc_hw_read_block_fences(u16 *start_out, u16 *done_out);
void ldc_hw_probe_dbg_bus(u16 out[4]);
u32 ldc_hw_read_sram(u8 sel, u16 addr);
void ldc_hw_set_work_div(int div);
void ldc_hw_set_idle_div(int div);

void ldc_clk_setup(void);
void ldc_clk_teardown(void);
void ldc_clk_apply_rate(u32 rate_hz, bool direct_reg);
void ldc_clk_gate_off(bool direct_reg);

/* ldc_sysfs.c */
int DRV_LDC_Init_KernelModule(void);
int DRV_LDC_DeInit_KernelModule(void);
int DRV_LDC_GetFileSize(struct file *fp);

/* ldc_api.c */
struct cq_iface;
int MHAL_LDC_CreateDevice(u32 dev_id, void **dev_out);
int MHAL_LDC_DestroyDevice(void *dev_handle);
int MHAL_LDC_GetDevConfig(void *dev_handle, u32 cfg_id, struct ldc_dev_cfg_abi *cfg);
int MHAL_LDC_CreateInstance(void *dev_handle, void **inst_out);
int MHAL_LDC_DestroyInstance(void *inst_handle);
int MHAL_LDC_SetFrmAttr(void *inst_handle, const struct ldc_frame_abi *attr, struct cq_iface *cmdq);
int MHAL_LDC_SetBlkAttr(void *inst_handle, const struct ldc_block_abi *attr, struct cq_iface *cmdq);
int MHAL_LDC_SetWDmaAttr(void *inst_handle, const struct ldc_wdma_abi *attr, struct cq_iface *cmdq);
int MHAL_LDC_SetBlkFence(void *inst_handle, u32 fence);
int MHAL_LDC_Trigger(void *inst_handle, struct cq_iface *cmdq);
int MHAL_LDC_ReTrigger(void *inst_handle);
int MHAL_LDC_IsrProc(void *dev_handle);

#endif /* MHAL_LDC_PRIV_H */
