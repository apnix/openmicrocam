// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Register programming, shadow cache, clock control, and hardware diagnostics
 * for the Mercury6 LDC engine (RIU banks 12F0 / 12F1, CLKGEN 1038.53, MIU
 * 1012.33).
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of.h>

#include "ldc_priv.h"

struct ldc_block_ctx ldc_ctx;

/* RIU clock-mux lookup table for CLKGEN 1038.53 bits [4:2]. */
struct ldc_clk_mux_row {
	u32 rate_hz;
	u8 mux_code;
};

static const struct ldc_clk_mux_row ldc_clk_mux_table[] = {
	{ 480000000U, 0U },
	{ 432000000U, 1U },
	{ 384000000U, 2U },
	{ 320000000U, 3U },
	{ 288000000U, 4U },
	{ 216000000U, 5U },
	{  86000000U, 6U },
};

/* ---- Low-level register and shadow helpers ---- */

static inline void __iomem *ldc_reg_ptr(u8 bank_idx, u8 reg)
{
	return ldc_ctx.hw.base + ((u32)bank_idx * LDC_BANK_STRIDE) +
	       ((u32)reg << 2);
}

static inline u32 ldc_riu_addr(u16 bank, u8 reg)
{
	return ((u32)bank << 8) | ((u32)reg << 1);
}

static inline u16 ldc_raw_rd(u8 bank_idx, u8 reg)
{
	return readw(ldc_reg_ptr(bank_idx, reg));
}

static inline void ldc_raw_wr(u8 bank_idx, u8 reg, u16 val)
{
	writew(val, ldc_reg_ptr(bank_idx, reg));
}

/* A command that does not fit marks the job, which is then not triggered. */
static void ldc_push_cmdq(struct ldc_inst *inst, u16 bank, u8 reg, u16 val)
{
	if (!inst)
		return;
	if (inst->cmdq_len >= ARRAY_SIZE(inst->cmdq_buf)) {
		inst->bad_parts |= LDC_PART_QUEUE;
		return;
	}
	inst->cmdq_buf[inst->cmdq_len].addr = ldc_riu_addr(bank, reg);
	inst->cmdq_buf[inst->cmdq_len].value = val;
	inst->cmdq_len++;
}

static void ldc_emit_shadow(struct ldc_inst *inst, struct cq_iface *cmdq,
			    u8 bank_idx, u8 reg)
{
	u16 val = ldc_ctx.hw.shadow[bank_idx][reg];
	u16 bank = bank_idx ? LDC_BANK_1 : LDC_BANK_0;

	if (cmdq)
		ldc_push_cmdq(inst, bank, reg, val);
	else
		ldc_raw_wr(bank_idx, reg, val);
}

static void ldc_upd_shadow(struct ldc_inst *inst, struct cq_iface *cmdq,
			   u8 bank_idx, u8 reg, u16 mask, u16 bits)
{
	u16 *slot = &ldc_ctx.hw.shadow[bank_idx][reg];

	*slot = (*slot & ~mask) | (bits & mask);
	ldc_emit_shadow(inst, cmdq, bank_idx, reg);
}

static void ldc_emit_addr27(struct ldc_inst *inst, struct cq_iface *cmdq,
			    u8 bank_idx, u8 lo_reg, u64 pa, u8 shift,
			    u16 hi_mask)
{
	u32 units = (u32)(pa >> shift);

	ldc_upd_shadow(inst, cmdq, bank_idx, lo_reg, 0xFFFFU,
		       (u16)(units & 0xFFFFU));
	ldc_upd_shadow(inst, cmdq, bank_idx, lo_reg + 1U, hi_mask,
		       (u16)((units >> 16) & hi_mask));
}

/* ---- Bank init / deinit ---- */

void ldc_hw_set_base(void __iomem *bank0_va)
{
	ldc_ctx.hw.base = bank0_va;
}

/* The shadow starts from the registers the block writes under a mask. */
static void ldc_load_shadow(u8 bank_idx, u8 last)
{
	u16 r;

	for (r = 0; r <= last; r++)
		ldc_ctx.hw.shadow[bank_idx][r] = ldc_raw_rd(bank_idx, (u8)r);
}

/* The interrupt groups: the frame-done interrupt the CPU takes, and the one the command queue waits on. */
struct ldc_irq_group {
	u8 mask;
	u8 clear;
	u8 enable;
};

static const struct ldc_irq_group ldc_irq_groups[] = {
	{ 0x30U, 0x35U, 0x34U },
	{ 0x36U, 0x3BU, 0x3AU },
};

void ldc_hw_init_regs(void)
{
	size_t i;

	memset(ldc_ctx.hw.shadow, 0, sizeof(ldc_ctx.hw.shadow));
	ldc_load_shadow(0U, 0x50U);
	ldc_load_shadow(1U, 0x13U);

	/* Idle clock gating, DMA burst and watermarks. */
	ldc_upd_shadow(NULL, NULL, 0U, 0x00U, 0x7FF5U, 0x0FF5U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x1BU, 0x000FU, 0x000CU);
	ldc_upd_shadow(NULL, NULL, 0U, 0x20U, 0x0003U, 0x0000U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x36U, 0xFFFFU, 0x0000U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x38U, 0xFFFFU, 0x0000U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x3DU, 0xFFFFU, 0x3800U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x40U, 0xFFFFU, 0x2020U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x41U, 0x00FFU, 0x0040U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x51U, 0xFFFFU, 0x3838U);

	/* No job: the job id and the frame fence at zero. */
	ldc_raw_wr(1U, 0x2FU, 0x0000U);
	ldc_raw_wr(1U, 0x53U, 0x0000U);
	ldc_raw_wr(1U, 0x54U, 0x0000U);

	/* Each group: old flags cleared before its done bit is let through. */
	for (i = 0; i < ARRAY_SIZE(ldc_irq_groups); i++) {
		ldc_raw_wr(1U, ldc_irq_groups[i].clear, 0xFFFFU);
		ldc_raw_wr(1U, ldc_irq_groups[i].mask, (u16)~LDC_IRQ_DONE_BIT);
		ldc_raw_wr(1U, ldc_irq_groups[i].enable, 0x0001U);
	}
}

void ldc_hw_uninit_regs(void)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(ldc_irq_groups); i++) {
		ldc_raw_wr(1U, ldc_irq_groups[i].mask, 0xFFFFU);
		ldc_raw_wr(1U, ldc_irq_groups[i].clear, 0xFFFFU);
		ldc_raw_wr(1U, ldc_irq_groups[i].enable, 0x0000U);
	}
	ldc_raw_wr(1U, 0x2FU, 0x0000U);
	ldc_upd_shadow(NULL, NULL, 0U, 0x00U, 0x7FF5U, 0x01F0U);
}

/* ---- Per-block hardware programming ---- */

int ldc_hw_program_frame(struct ldc_inst *inst, const struct ldc_frame_abi *f,
			 struct cq_iface *cmdq)
{
	u16 line_buf_span;

	if ((f->y_pa >> 5) == 0ULL || (f->u_pa >> 5) == 0ULL) {
		pr_err("mhal-ldc: invalid input plane address\n");
		return LDC_ERR_PARAM;
	}
	if (f->fmt == 1U && (f->v_pa >> 5) == 0ULL) {
		pr_err("mhal-ldc: invalid input V plane address\n");
		return LDC_ERR_PARAM;
	}

	/* The engine is reset for the frame; a queued job also carries its frame fence. */
	if (cmdq) {
		ldc_push_cmdq(inst, LDC_BANK_1, 0x00U, 0x0000U);
		ldc_push_cmdq(inst, LDC_BANK_1, 0x54U, (u16)f->fence);
	} else {
		ldc_upd_shadow(inst, NULL, 1U, 0x00U, BIT(0), 0U);
		ldc_upd_shadow(inst, NULL, 1U, 0x00U, BIT(0), BIT(0));
	}

	line_buf_span = (f->op_mode <= 4U) ? (u16)(0x10U << f->op_mode) : 0x80U;

	ldc_upd_shadow(inst, cmdq, 0U, 0x01U, 0x0070U,
		       (u16)((f->op_mode & 7U) << 4));
	ldc_upd_shadow(inst, cmdq, 0U, 0x12U, 0x1FFFU, line_buf_span);
	ldc_upd_shadow(inst, cmdq, 0U, 0x1AU, 0x9FFFU, 0x8080U);
	ldc_upd_shadow(inst, cmdq, 1U, 0x02U, BIT(4),
		       f->fmt ? BIT(4) : 0U);

	ldc_emit_addr27(inst, cmdq, 1U, 0x05U, f->y_pa, 5U, 0x07FFU);
	ldc_emit_addr27(inst, cmdq, 1U, 0x07U, f->u_pa, 5U, 0x07FFU);
	ldc_emit_addr27(inst, cmdq, 1U, 0x09U, f->v_pa, 5U, 0x07FFU);
	ldc_upd_shadow(inst, cmdq, 1U, 0x0BU, 0x1FFFU,
		       (u16)(f->stride & 0x1FFFU));
	return LDC_OK;
}

/* A block needs its config and delta tables, and its mask table when masking is on; without them nothing is written. */
int ldc_hw_program_block(struct ldc_inst *inst, const struct ldc_block_abi *b,
			 bool mask_en, struct cq_iface *cmdq)
{
	u8 reg;
	u16 delta_cfg;

	if ((b->cfg_pa >> 5) == 0ULL || (b->delta_pa >> 5) == 0ULL ||
	    (mask_en && (b->mask_pa >> 5) == 0ULL)) {
		pr_err("mhal-ldc: block table address missing\n");
		return LDC_ERR_PARAM;
	}

	/* Output geometry, bank 0. */
	ldc_upd_shadow(inst, cmdq, 0U, 0x01U, BIT(2), 0U);
	for (reg = 0x02U; reg <= 0x09U; reg++)
		ldc_upd_shadow(inst, cmdq, 0U, reg, 0x1FFFU, 0U);
	ldc_upd_shadow(inst, cmdq, 0U, 0x0AU, 0x0FF3U,
		       0x0002U | (b->out_crop_en ? 1U : 0U));
	ldc_upd_shadow(inst, cmdq, 0U, 0x0BU, 0x1FFFU, (u16)b->in_w);
	ldc_upd_shadow(inst, cmdq, 0U, 0x0CU, 0x1FFFU, (u16)b->in_h);
	ldc_upd_shadow(inst, cmdq, 0U, 0x0DU, 0x1FFFU, (u16)b->out_x);
	ldc_upd_shadow(inst, cmdq, 0U, 0x0EU, 0x1FFFU, (u16)b->out_y);
	ldc_upd_shadow(inst, cmdq, 0U, 0x0FU, 0x1FFFU, (u16)b->out_w);
	ldc_upd_shadow(inst, cmdq, 0U, 0x10U, 0x1FFFU, (u16)b->out_h);
	ldc_upd_shadow(inst, cmdq, 0U, 0x11U, 0x00FFU, 0x0006U);

	delta_cfg = (u16)(((u16)(b->delta_y_bits & 7U) << 13) |
			  ((u16)(b->delta_x_bits & 7U) << 10) | 1U);
	ldc_upd_shadow(inst, cmdq, 0U, 0x13U, 0xFFF3U, delta_cfg);
	for (reg = 0x14U; reg <= 0x19U; reg++)
		ldc_upd_shadow(inst, cmdq, 0U, reg, 0xFFFFU,
			       (reg & 1U) ? 0x00FFU : 0x0000U);

	/* Input window and tables, bank 1. */
	ldc_upd_shadow(inst, cmdq, 1U, 0x02U, 0x7F03U,
		       0x2400U | BIT(1) | (mask_en ? BIT(0) : 0U));
	ldc_emit_addr27(inst, cmdq, 1U, 0x03U, b->delta_pa, 5U, 0x07FFU);
	ldc_upd_shadow(inst, cmdq, 1U, 0x0CU, 0x1FFFU, (u16)b->in_x);
	ldc_upd_shadow(inst, cmdq, 1U, 0x0DU, 0x1FFFU, (u16)b->in_y);
	ldc_upd_shadow(inst, cmdq, 1U, 0x0EU, 0x1FFFU, (u16)b->in_w);
	ldc_upd_shadow(inst, cmdq, 1U, 0x0FU, 0x1FFFU, (u16)b->in_h);
	ldc_emit_addr27(inst, cmdq, 1U, 0x10U, b->cfg_pa, 5U, 0x07FFU);
	if (mask_en)
		ldc_emit_addr27(inst, cmdq, 1U, 0x12U, b->mask_pa, 5U, 0x07FFU);
	return LDC_OK;
}

int ldc_hw_program_wdma(struct ldc_inst *inst, const struct ldc_wdma_abi *w,
			struct cq_iface *cmdq)
{
	u32 fmt = (w->fmt <= 6U) ? w->fmt : 0U;
	bool is_rgb = (fmt == 5U || fmt == 6U);
	u16 reg20 = 0x8000U;
	u16 reg21 = 0x0000U;
	u16 reg22 = 0x8400U;
	u16 stride_y = (u16)w->stride_y;
	u16 stride_c = (u16)w->stride_c;
	u16 reg50 = 0U;

	if ((w->y_pa >> 3) == 0ULL) {
		pr_err("mhal-ldc: invalid WDMA Y address\n");
		return LDC_ERR_PARAM;
	}

	if (fmt == 2U) {
		reg20 |= 0x4000U;
		stride_y = (u16)(w->stride_y >> 1);
		stride_c = 0U;
	} else if (is_rgb) {
		reg20 |= 0x1000U;
		reg21 = (fmt == 5U) ? 0x0021U : 0x001EU;
		stride_y = (u16)(w->stride_y >> 2);
		stride_c = 0U;
	}

	if (fmt <= 2U)
		reg22 |= 0x0800U;
	if (fmt == 1U)
		reg22 |= 0x0001U;
	else if (fmt == 3U)
		reg22 |= 0x0002U;
	else if (fmt == 4U)
		reg22 |= 0x0004U;

	if (w->h_mirror)
		reg50 |= BIT(2);
	if (w->v_flip)
		reg50 |= BIT(3);
	if (is_rgb)
		reg50 |= BIT(4);

	ldc_upd_shadow(inst, cmdq, 0U, 0x20U, 0xD000U, reg20);
	ldc_upd_shadow(inst, cmdq, 0U, 0x21U, 0x003FU, reg21);
	ldc_upd_shadow(inst, cmdq, 0U, 0x22U, 0x8F27U, reg22);

	ldc_emit_addr27(inst, cmdq, 0U, 0x24U, w->y_pa, 3U, 0x0FFFU);
	ldc_emit_addr27(inst, cmdq, 0U, 0x26U, w->u_pa, 3U, 0x0FFFU);
	ldc_emit_addr27(inst, cmdq, 0U, 0x28U, w->v_pa, 3U, 0x0FFFU);

	ldc_upd_shadow(inst, cmdq, 0U, 0x3CU, 0x00D8U, 0x0000U);
	ldc_upd_shadow(inst, cmdq, 0U, 0x3EU, 0xFFFFU, (u16)w->width);
	ldc_upd_shadow(inst, cmdq, 0U, 0x3FU, 0xFFFFU, (u16)w->height);
	ldc_upd_shadow(inst, cmdq, 0U, 0x43U, BIT(7), BIT(7));
	ldc_upd_shadow(inst, cmdq, 0U, 0x4CU, 0xFFFFU, stride_y);
	ldc_upd_shadow(inst, cmdq, 0U, 0x4DU, 0xFFFFU, stride_c);
	ldc_upd_shadow(inst, cmdq, 0U, 0x50U, 0x001FU, reg50);
	return LDC_OK;
}

/* ---- Trigger, re-trigger, ISR, and fence readbacks ---- */

void ldc_hw_trigger(struct ldc_inst *inst, struct cq_iface *cmdq)
{
	void __iomem *miu33 = mhal_riu_direct(LDC_BANK_MIU, 0x33U);
	u16 miu_val = readw(miu33) & (u16)~BIT(9);
	int i;

	if (cmdq) {
		/* the labels the interrupt and the retrigger read: which job, which block */
		ldc_push_cmdq(inst, LDC_BANK_1, 0x53U, (u16)inst->id);
		ldc_push_cmdq(inst, LDC_BANK_0, 0x36U, (u16)inst->blk_fence);
		ldc_push_cmdq(inst, LDC_BANK_1, 0x3BU, 0xFFFFU);
		ldc_push_cmdq(inst, LDC_BANK_MIU, 0x33U, miu_val);
	} else {
		ldc_raw_wr(1U, 0x3BU, 0xFFFFU);
		writew(miu_val, miu33);
	}

	ldc_ctx.hw.shadow[1][0x00] |= BIT(0);
	for (i = 0; i < 5; i++)
		ldc_emit_shadow(inst, cmdq, 1U, 0x00U);

	/* Start pulse: write bit 0 = 1 once, clear bit 0 only in shadow. */
	ldc_ctx.hw.shadow[1][0x01] |= BIT(0);
	ldc_emit_shadow(inst, cmdq, 1U, 0x01U);
	ldc_ctx.hw.shadow[1][0x01] &= (u16)~BIT(0);
}

void ldc_hw_retrigger(void)
{
	void __iomem *miu33 = mhal_riu_direct(LDC_BANK_MIU, 0x33U);
	u16 saved = readw(miu33);
	int i;

	writew(saved | (u16)BIT(9), miu33);

	ldc_ctx.hw.shadow[1][0x00] &= (u16)~BIT(0);
	for (i = 0; i < 5; i++)
		ldc_emit_shadow(NULL, NULL, 1U, 0x00U);

	ldc_ctx.hw.shadow[1][0x00] |= BIT(0);
	for (i = 0; i < 5; i++)
		ldc_emit_shadow(NULL, NULL, 1U, 0x00U);

	writew(saved, miu33);

	ldc_ctx.hw.shadow[1][0x01] |= BIT(0);
	ldc_emit_shadow(NULL, NULL, 1U, 0x01U);
	ldc_ctx.hw.shadow[1][0x01] &= (u16)~BIT(0);
}

int ldc_hw_handle_isr(void)
{
	u16 sts = ldc_raw_rd(1U, 0x33U);

	ldc_raw_wr(1U, 0x30U, 0xFFFFU);
	ldc_raw_wr(1U, 0x35U, 0xFFFFU);
	ldc_raw_wr(1U, 0x30U, 0xFEFFU);

	if (sts & LDC_IRQ_DONE_BIT)
		return LDC_OK;
	if (sts & LDC_IRQ_ERR_MASK)
		return LDC_ERR_ISR;
	return LDC_OK;
}

u16 ldc_hw_read_exec_inst_id(void)
{
	return ldc_raw_rd(1U, 0x53U);
}

u16 ldc_hw_read_frame_fence(void)
{
	return ldc_raw_rd(1U, 0x54U);
}

void ldc_hw_read_block_fences(u16 *start_out, u16 *done_out)
{
	if (start_out)
		*start_out = ldc_raw_rd(0U, 0x36U);
	if (done_out)
		*done_out = ldc_raw_rd(0U, 0x38U);
}

/* ---- Hardware diagnostics & clock dividers ---- */

void ldc_hw_probe_dbg_bus(u16 out[4])
{
	ldc_upd_shadow(NULL, NULL, 0U, 0x00U, 0x7000U, 0x1000U);
	out[0] = ldc_raw_rd(0U, 0x54U);
	out[1] = ldc_raw_rd(0U, 0x55U);

	ldc_upd_shadow(NULL, NULL, 0U, 0x00U, 0x7000U, 0x2000U);
	out[2] = ldc_raw_rd(0U, 0x54U);
	out[3] = ldc_raw_rd(0U, 0x55U);

	ldc_upd_shadow(NULL, NULL, 0U, 0x00U, 0x7000U, 0x0000U);
}

/* One SRAM word of the table memory a selects: the low half in 12F1.4B, the high half in 12F1.4C. */
u32 ldc_hw_read_sram(u8 sel, u16 addr)
{
	u16 lo;

	ldc_upd_shadow(NULL, NULL, 1U, 0x41U, 0x001FU, sel & 0x000FU);
	ldc_upd_shadow(NULL, NULL, 1U, 0x42U, 0xFFFFU, addr);
	ldc_upd_shadow(NULL, NULL, 1U, 0x40U, BIT(0), BIT(0));
	lo = ldc_raw_rd(1U, 0x4BU);
	return ((u32)ldc_raw_rd(1U, 0x4CU) << 16) | lo;
}

/*
 * A divider is four bits of 12F0.00.  The shadow takes it too, so that a later write from the
 * shadow keeps it.
 */
static void ldc_hw_set_div(unsigned int shift, int div)
{
	u16 mask = (u16)(0x000FU << shift);
	u16 bits = (u16)(((u32)div << shift) & mask);
	u16 *slot = &ldc_ctx.hw.shadow[0][0x00];

	*slot = (*slot & (u16)~mask) | bits;
	ldc_raw_wr(0U, 0x00U, (ldc_raw_rd(0U, 0x00U) & (u16)~mask) | bits);
}

void ldc_hw_set_work_div(int div)
{
	ldc_hw_set_div(4U, div);
}

void ldc_hw_set_idle_div(int div)
{
	ldc_hw_set_div(8U, div);
}

/* ---- Clock control: the DT clock through the clock framework; the sysfs file on 4.9 by CLKGEN 1038.53 ---- */

/* 4.9: the sysfs file writes the clock's field itself, the clock framework's count left as it is */
static void ldc_clk_riu_rate(u32 rate_hz)
{
	void __iomem *reg = mhal_riu_direct(LDC_BANK_CLKGEN, 0x53U);
	u16 cur = readw(reg);
	u8 code = 1U;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(ldc_clk_mux_table); i++) {
		if (ldc_clk_mux_table[i].rate_hz == rate_hz) {
			code = ldc_clk_mux_table[i].mux_code;
			break;
		}
	}
	/* a rate opens the gate that a rate of 0 closed */
	writew((cur & (u16)~(0x001CU | BIT(0))) | (u16)((u16)code << 2), reg);
}

static int ldc_clk_find_parent_idx(u32 rate_hz)
{
	u32 i;

	for (i = 0; i < ldc_ctx.clk.parent_count; i++) {
		if (ldc_ctx.clk.parent_rates[i] == rate_hz)
			return (int)i;
	}
	return -1;
}

static void ldc_clk_probe_dt(void)
{
	struct device_node *np;
	struct clk *clk;
	struct clk_hw *hw;
	u32 i;

	memset(&ldc_ctx.clk, 0, sizeof(ldc_ctx.clk));

	np = of_find_compatible_node(NULL, NULL, "sstar,ldc");
	if (!np)
		return;

	ldc_ctx.clk.ready = true;

	clk = of_clk_get(np, 0);
	if (IS_ERR_OR_NULL(clk)) {
		pr_err("mhal-ldc: DT clock 0 lookup failed\n");
		return;
	}

	ldc_ctx.clk.clk = clk;
	hw = __clk_get_hw(clk);
	ldc_ctx.clk.parent_count = LDC_CLK_MAX_PARENTS;
	for (i = 0; i < LDC_CLK_MAX_PARENTS; i++) {
		struct clk_hw *phw = hw ? clk_hw_get_parent_by_index(hw, i) : NULL;

		ldc_ctx.clk.parent_rates[i] =
			(phw && phw->clk) ? (u32)clk_get_rate(phw->clk) : 0U;
	}
}

/*
 * The rate on the LDC's one hold of its DT clock, started once. Where the generator is the clock framework's the
 * sysfs file sets the same hold: a second one would keep the clock running after the file stops it.
 */
void ldc_clk_apply_rate(u32 rate_hz, bool direct_reg)
{
	struct clk_hw *hw, *phw;
	int idx;

	if (!ldc_ctx.clk.ready) {
		pr_err("mhal-ldc: clock controller not initialized\n");
		return;
	}

	ldc_ctx.clk.cur_rate = rate_hz;
	idx = ldc_clk_find_parent_idx(rate_hz);
	if (idx < 0) {
		pr_err("mhal-ldc: unsupported clock rate %u Hz\n", rate_hz);
		return;
	}

	if (direct_reg && mhal_clks_by_block()) {
		ldc_clk_riu_rate(rate_hz);
		ldc_ctx.clk.enabled = 1U;
		return;
	}
	if (!ldc_ctx.clk.clk)
		return;

	hw = __clk_get_hw(ldc_ctx.clk.clk);
	phw = hw ? clk_hw_get_parent_by_index(hw, (u8)idx) : NULL;
	if (phw && phw->clk)
		clk_set_parent(ldc_ctx.clk.clk, phw->clk);
	clk_set_rate(ldc_ctx.clk.clk, rate_hz);
	if (!ldc_ctx.clk.held) {
		if (clk_prepare(ldc_ctx.clk.clk) != 0)
			goto refused;
		if (clk_enable(ldc_ctx.clk.clk) != 0) {
			clk_unprepare(ldc_ctx.clk.clk);
			goto refused;
		}
		ldc_ctx.clk.held = true;
	}
	ldc_ctx.clk.enabled = 1U;
	return;

refused:
	/* a clock that would not start is given back: nothing is left to gate off */
	pr_err("mhal-ldc: the clock did not start\n");
	clk_put(ldc_ctx.clk.clk);
	ldc_ctx.clk.clk = NULL;
}

/* The clock stopped: on 4.9 the sysfs file's gate in the register, else the LDC's hold. */
void ldc_clk_gate_off(bool direct_reg)
{
	if (direct_reg && mhal_clks_by_block()) {
		void __iomem *reg = mhal_riu_direct(LDC_BANK_CLKGEN, 0x53U);

		writew(readw(reg) | (u16)BIT(0), reg);
		ldc_ctx.clk.enabled = 0U;
		return;
	}

	if (ldc_ctx.clk.held) {
		clk_disable(ldc_ctx.clk.clk);
		clk_unprepare(ldc_ctx.clk.clk);
		ldc_ctx.clk.held = false;
		ldc_ctx.clk.enabled = 0U;
	}
}

/*
 * The rate asked for at load: the preset rate, else the clock parent the preset index names, else
 * the default (index -1).  An index that names no parent is refused.
 */
void ldc_clk_setup(void)
{
	int idx = mhal_param_ldc_clk_idx;
	u32 rate;

	ldc_clk_probe_dt();

	if (mhal_param_ldc_clk_rate != 0) {
		rate = (u32)mhal_param_ldc_clk_rate;
	} else if (idx == -1) {
		rate = LDC_CLK_DEFAULT_HZ;
	} else if (idx >= 0 && (u32)idx < ldc_ctx.clk.parent_count) {
		rate = ldc_ctx.clk.parent_rates[idx];
	} else {
		pr_err("mhal-ldc: no clock parent %d\n", idx);
		return;
	}

	ldc_clk_apply_rate(rate, false);
}

void ldc_clk_teardown(void)
{
	ldc_clk_gate_off(false);
	if (ldc_ctx.clk.clk) {
		clk_put(ldc_ctx.clk.clk);
		ldc_ctx.clk.clk = NULL;
	}
	ldc_ctx.clk.ready = false;
	ldc_ctx.clk.parent_count = 0U;
}
