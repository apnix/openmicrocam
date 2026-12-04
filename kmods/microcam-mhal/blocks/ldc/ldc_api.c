// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Exported MHAL_LDC_* API for the YIZHAN 4K microscope camera
 * (SigmaStar SSC8836 / Mercury6).
 */
#include <linux/bug.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/mutex.h>

#include "ldc_priv.h"

static struct device_node *ldc_find_dt_node(u32 dev_id)
{
	char compat[24];

	if (dev_id == 0U)
		return of_find_compatible_node(NULL, NULL, "sstar,ldc");

	snprintf(compat, sizeof(compat), "sstar,ldc%u", dev_id);
	return of_find_compatible_node(NULL, NULL, compat);
}

static bool ldc_resolve_dt_resources(u32 dev_id, void __iomem **bank_out,
				     u32 *irq_out)
{
	struct device_node *np = ldc_find_dt_node(dev_id);
	struct resource res;
	unsigned int irq;

	if (!np)
		return false;

	memset(&res, 0, sizeof(res));
	if (of_address_to_resource(np, 0, &res) != 0)
		return false;

	irq = irq_of_parse_and_map(np, 0);
	if (irq == 0U)
		return false;

	*bank_out = (void __iomem *)((u32)res.start - LDC_RIU_PA_TO_VA_DELTA);
	*irq_out = (u32)irq;
	return true;
}

/* Waits for the queue to take n commands; a queue that reports an error is reset while waiting. */
static bool ldc_cmdq_wait_room(struct cq_iface *cmdq, u32 n)
{
	u32 tries;
	u32 status;

	for (tries = 1U; cmdq->check_avail(cmdq, n) == 0U; tries++) {
		if (tries == LDC_CMDQ_ROOM_TRIES)
			return false;
		status = 0U;
		if (cmdq->read_status) {
			cmdq->read_status(cmdq, &status);
			if ((status & LDC_CMDQ_ERR_MASK) && cmdq->reset_eng)
				cmdq->reset_eng(cmdq);
		}
		usleep_range(LDC_CMDQ_ROOM_WAIT_US, LDC_CMDQ_ROOM_WAIT_US + 1000U);
	}
	return true;
}

/* Keep which part of the instance's job is unfit to run, and hand the call's result on. */
static int ldc_note_part(struct ldc_inst *inst, u32 part, int rc)
{
	if (rc == LDC_OK)
		inst->bad_parts &= ~part;
	else
		inst->bad_parts |= part;
	return rc;
}

/* ---- Exported MHAL_LDC_* interface (12 symbols) ---- */

int MHAL_LDC_CreateDevice(u32 dev_id, void **dev_out)
{
	void __iomem *bank_va = NULL;
	u32 irq = 0U;
	struct ldc_dev *dev;

	BUILD_BUG_ON(sizeof(struct ldc_dev_cfg_abi) != 0x0CU);
	BUILD_BUG_ON(sizeof(struct ldc_frame_abi) != 0x40U);
	BUILD_BUG_ON(sizeof(struct ldc_block_abi) != 0x38U);
	BUILD_BUG_ON(sizeof(struct ldc_wdma_abi) != 0x38U);

	if (!dev_out) {
		pr_err("mhal-ldc: CreateDevice output pointer is NULL\n");
		return LDC_ERR_FAIL;
	}
	*dev_out = NULL;

	if (!ldc_resolve_dt_resources(dev_id, &bank_va, &irq)) {
		pr_err("mhal-ldc: DT resources missing for device %u\n", dev_id);
		return LDC_ERR_FAIL;
	}

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return LDC_ERR_FAIL;

	dev->id = dev_id;
	dev->irq = irq;
	mutex_init(&dev->lock);

	ldc_hw_set_base(bank_va);
	DRV_LDC_Init_KernelModule();
	ldc_clk_setup();
	ldc_hw_init_regs();

	memset(ldc_ctx.retrig_cnt, 0, sizeof(ldc_ctx.retrig_cnt));
	ldc_ctx.active_dev = dev;
	*dev_out = dev;
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_CreateDevice);

int MHAL_LDC_DestroyDevice(void *dev_handle)
{
	struct ldc_dev *dev = dev_handle;
	u32 i;

	if (!dev)
		return LDC_ERR_PARAM;

	for (i = 0U; i < LDC_MAX_INST; i++) {
		if (dev->slots[i]) {
			pr_warn("mhal-ldc: destroying device with open instances\n");
			break;
		}
	}

	ldc_hw_uninit_regs();
	ldc_clk_teardown();
	DRV_LDC_DeInit_KernelModule();

	if (ldc_ctx.active_dev == dev)
		ldc_ctx.active_dev = NULL;

	mutex_destroy(&dev->lock);
	kfree(dev);
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_DestroyDevice);

int MHAL_LDC_GetDevConfig(void *dev_handle, u32 cfg_id,
			  struct ldc_dev_cfg_abi *cfg)
{
	struct ldc_dev *dev = dev_handle;
	struct ldc_inst *inst;
	u16 cur_id;

	if (!dev || !cfg || cfg_id > 7U)
		return LDC_ERR_PARAM;
	if (cfg->size != sizeof(*cfg) || cfg->ver != 1U)
		return LDC_ERR_FAIL;

	if (cfg_id == 0U) {
		cfg->value = dev->irq;
		return LDC_OK;
	}
	if (cfg_id == 1U) {
		cfg->value = LDC_CMDQ_BUF_BYTES;
		return LDC_OK;
	}

	cur_id = ldc_hw_read_exec_inst_id();
	if (cur_id >= LDC_MAX_INST || !dev->slots[cur_id])
		return LDC_ERR_NO_INST;

	inst = dev->slots[cur_id];
	switch (cfg_id) {
	case 2U:
		cfg->value = inst->frm_in_cnt;
		break;
	case 3U:
		cfg->value = inst->frm_done_cnt;
		break;
	case 4U:
		cfg->value = inst->blk_done_cnt;
		break;
	case 5U:
		cfg->value = inst->blk_err_cnt;
		break;
	case 6U:
		cfg->value = inst->isr_done_cnt;
		break;
	case 7U:
		cfg->value = inst->isr_err_cnt;
		break;
	}
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_GetDevConfig);

int MHAL_LDC_CreateInstance(void *dev_handle, void **inst_out)
{
	struct ldc_dev *dev = dev_handle;
	struct ldc_inst *inst;
	u32 slot;

	if (!dev || !inst_out)
		return LDC_ERR_PARAM;

	mutex_lock(&dev->lock);
	for (slot = 0U; slot < LDC_MAX_INST && dev->slots[slot]; slot++)
		;
	if (slot >= LDC_MAX_INST) {
		mutex_unlock(&dev->lock);
		return LDC_ERR_FAIL;
	}

	inst = kzalloc(sizeof(*inst), GFP_KERNEL);
	if (!inst) {
		mutex_unlock(&dev->lock);
		return LDC_ERR_NOMEM;
	}

	inst->dev = dev;
	inst->id = slot;
	inst->prev_mi_fence = ~0U;
	mutex_init(&inst->lock);

	dev->slots[slot] = inst;
	mutex_unlock(&dev->lock);

	*inst_out = inst;
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_CreateInstance);

int MHAL_LDC_DestroyInstance(void *inst_handle)
{
	struct ldc_inst *inst = inst_handle;
	struct ldc_dev *dev;

	if (!inst)
		return LDC_ERR_PARAM;

	dev = inst->dev;
	if (dev) {
		mutex_lock(&dev->lock);
		if (inst->id < LDC_MAX_INST && dev->slots[inst->id] == inst)
			dev->slots[inst->id] = NULL;
		mutex_unlock(&dev->lock);
	}

	mutex_destroy(&inst->lock);
	kfree(inst);
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_DestroyInstance);

int MHAL_LDC_SetFrmAttr(void *inst_handle, const struct ldc_frame_abi *attr,
			struct cq_iface *cmdq)
{
	struct ldc_inst *inst = inst_handle;
	int rc;

	if (!inst || !attr)
		return LDC_ERR_PARAM;

	mutex_lock(&inst->lock);
	inst->cmdq_len = 0U;
	inst->bad_parts &= ~LDC_PART_QUEUE;
	inst->in_fmt = attr->fmt;
	inst->fb_mode = attr->op_mode;

	if (attr->first_block) {
		inst->cur_view_blks = attr->block_count;
		/* a new fence starts a frame; its views add up their blocks */
		if (inst->prev_mi_fence != attr->fence) {
			inst->prev_mi_fence = attr->fence;
			inst->frm_in_cnt++;
			inst->total_blks = 0U;
		}
		inst->total_blks += attr->block_count;
	}

	rc = ldc_note_part(inst, LDC_PART_FRAME,
			   ldc_hw_program_frame(inst, attr, cmdq));
	mutex_unlock(&inst->lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_LDC_SetFrmAttr);

int MHAL_LDC_SetBlkAttr(void *inst_handle, const struct ldc_block_abi *attr,
			struct cq_iface *cmdq)
{
	struct ldc_inst *inst = inst_handle;
	bool mask_en;
	int rc;

	if (!inst || !attr)
		return LDC_ERR_PARAM;

	mutex_lock(&inst->lock);
	mask_en = (mhal_param_ldc_mask_tbl_en != 0);
	inst->mask_en = mask_en ? 1U : 0U;
	rc = ldc_note_part(inst, LDC_PART_BLOCK,
			   ldc_hw_program_block(inst, attr, mask_en, cmdq));
	mutex_unlock(&inst->lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_LDC_SetBlkAttr);

int MHAL_LDC_SetWDmaAttr(void *inst_handle, const struct ldc_wdma_abi *attr,
			 struct cq_iface *cmdq)
{
	struct ldc_inst *inst = inst_handle;
	int rc;

	if (!inst || !attr)
		return LDC_ERR_PARAM;

	mutex_lock(&inst->lock);
	inst->out_fmt = (attr->fmt <= 6U) ? attr->fmt : 0U;
	inst->h_mirror = attr->h_mirror;
	inst->v_flip = attr->v_flip;
	rc = ldc_note_part(inst, LDC_PART_WDMA,
			   ldc_hw_program_wdma(inst, attr, cmdq));
	mutex_unlock(&inst->lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_LDC_SetWDmaAttr);

int MHAL_LDC_SetBlkFence(void *inst_handle, u32 fence)
{
	struct ldc_inst *inst = inst_handle;

	if (!inst)
		return LDC_ERR_PARAM;

	/* the engine counts the frame's blocks across its views: a later view's fence is taken past the earlier views */
	mutex_lock(&inst->lock);
	if (inst->total_blks < inst->cur_view_blks)
		inst->blk_fence = fence;
	else
		inst->blk_fence = inst->total_blks - inst->cur_view_blks + fence;
	mutex_unlock(&inst->lock);
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_SetBlkFence);

int MHAL_LDC_Trigger(void *inst_handle, struct cq_iface *cmdq)
{
	struct ldc_inst *inst = inst_handle;

	if (!inst)
		return LDC_ERR_PARAM;

	mutex_lock(&inst->lock);
	if (inst->bad_parts) {
		pr_err("mhal-ldc: job not triggered, parts %#x unfit to run\n",
		       (unsigned int)inst->bad_parts);
		mutex_unlock(&inst->lock);
		return LDC_ERR_FAIL;
	}

	if (cmdq) {
		u16 bf = (u16)inst->blk_fence;
		u32 job_len = inst->cmdq_len;

		ldc_hw_trigger(inst, cmdq);
		if (inst->bad_parts) {
			pr_err("mhal-ldc: job not triggered, it outgrew its command list\n");
			mutex_unlock(&inst->lock);
			return LDC_ERR_FAIL;
		}
		if (!ldc_cmdq_wait_room(cmdq, inst->cmdq_len + LDC_CMDQ_DONE_CMDS)) {
			/* the job stays as it was set, for a later trigger */
			inst->cmdq_len = job_len;
			pr_err("mhal-ldc: no room in the command queue\n");
			mutex_unlock(&inst->lock);
			return LDC_ERR_FAIL;
		}
		cmdq->write_multi(cmdq, inst->cmdq_buf, inst->cmdq_len);
		/* the block's end: its done fence, then the queue's interrupt cleared */
		cmdq->poll_bits(cmdq, (LDC_BANK_1 << 8) | (0x38U << 1),
				0x0400U, 0x0400U, 1U);
		cmdq->add_wait(cmdq, LDC_CMDQ_WAIT_EVENT);
		cmdq->write_reg(cmdq, (LDC_BANK_0 << 8) | (0x38U << 1),
				(u16)(bf + 1U));
		cmdq->write_reg(cmdq, (LDC_BANK_1 << 8) | (0x36U << 1),
				0xFFFFU);
		cmdq->write_reg(cmdq, (LDC_BANK_1 << 8) | (0x3BU << 1),
				0xFFFFU);
		cmdq->write_reg(cmdq, (LDC_BANK_1 << 8) | (0x36U << 1),
				0xFEFFU);
	} else {
		ldc_hw_trigger(inst, NULL);
	}

	mutex_unlock(&inst->lock);
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_Trigger);

int MHAL_LDC_ReTrigger(void *inst_handle)
{
	struct ldc_inst *inst = inst_handle;
	u16 frm_fence;
	u16 bf_start = 0U;
	u16 bf_done = 0U;

	frm_fence = ldc_hw_read_frame_fence();
	ldc_hw_read_block_fences(&bf_start, &bf_done);
	pr_warn("mhal-ldc: retrigger check frame=%u fences=%u/%u\n",
		(unsigned int)frm_fence, (unsigned int)bf_start,
		(unsigned int)bf_done);

	if (bf_start < LDC_RETRIG_SLOTS)
		ldc_ctx.retrig_cnt[bf_start]++;

	if (!inst)
		return LDC_OK;

	mutex_lock(&inst->lock);
	if (bf_start == bf_done)
		ldc_hw_retrigger();
	mutex_unlock(&inst->lock);
	return LDC_OK;
}
EXPORT_SYMBOL(MHAL_LDC_ReTrigger);

int MHAL_LDC_IsrProc(void *dev_handle)
{
	struct ldc_dev *dev = dev_handle;
	struct ldc_inst *inst;
	u16 cur_id;
	int rc;

	if (!dev)
		return LDC_OK;

	cur_id = ldc_hw_read_exec_inst_id();
	if (cur_id >= LDC_MAX_INST || !dev->slots[cur_id])
		return LDC_ERR_NO_INST;

	rc = ldc_hw_handle_isr();
	inst = dev->slots[cur_id];
	if (rc == LDC_OK) {
		inst->blk_done_cnt++;
		inst->isr_done_cnt++;
	} else {
		inst->blk_err_cnt++;
		inst->isr_err_cnt++;
	}

	if (inst->total_blks != 0U &&
	    inst->blk_done_cnt + inst->blk_err_cnt >= inst->total_blks) {
		inst->frm_done_cnt++;
		inst->blk_done_cnt = 0U;
		inst->blk_err_cnt = 0U;
	}
	return rc;
}
EXPORT_SYMBOL(MHAL_LDC_IsrProc);
