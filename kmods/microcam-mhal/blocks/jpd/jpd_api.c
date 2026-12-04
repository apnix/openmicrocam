// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * JPD: the 15 MHAL_JPD_* calls mi_jpd makes (devices, instances, parameters, header reading, one decode, the
 * engine's interrupt). Specification: docs/firmware/components/mhal-jpd.md §3, §4.
 */
#include <linux/export.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mutex.h>

#include <mhal/core.h>
#include <mhal/params.h>
#include "jpd.h"

#define JPD_OK		0
#define JPD_BAD_ARG	(-1)

/* MHAL answers */
#define R_NO_DEVICE	1
#define R_NO_MEMORY	3
#define R_BAD_PARAM	3
#define R_FULL		4
#define R_NO_CTX	5
#define R_BAD_HEADER	6
#define R_NOT_READY	0x10

volatile u32 jpd_events;		/* what the interrupt saw since the decode began */
static bool jpd_ready;

#define need(ptr)							\
	do {								\
		if (!(ptr)) {						\
			if (jpd_dbg_level <= 4)				\
				pr_err("jpd: %s: no %s\n", __func__, #ptr); \
			return JPD_BAD_ARG;				\
		}							\
	} while (0)

/* ---- the interrupt ---- */

static u32 status_of(u32 ev)
{
	if (ev & NJ_EV_FAULTS)
		return JPD_ST_ERROR;
	return ev & NJ_EV_DONE ? JPD_ST_DONE : JPD_ST_BUSY;
}

static irqreturn_t jpd_irq(int irq, void *data)
{
	struct jpd_dev *dev = data;
	u32 ev = nj_rd(dev->bank, NJ_EV_STATUS);

	jpd_events |= ev;
	nj_wr(dev->bank, NJ_EV_CLEAR, ev);
	if ((ev & NJ_EV_DONE) && dev->isr_fn)
		dev->isr_fn(dev, status_of(ev));
	return IRQ_HANDLED;
}

static void irq_attach(struct jpd_dev *dev)
{
	u32 eoi = 0;

	dev->irq = irq_of_parse_and_map(dev->np, 0);
	of_property_read_u32(dev->np, "EOI", &eoi);
	dev->want_eoi = eoi == 1;
	nj_wr(dev->bank, NJ_EV_CLEAR, 0xfff);
	if (request_irq(dev->irq, jpd_irq, 0, "JPD_ISR", dev))
		pr_err("jpd: no interrupt %d\n", dev->irq);
}

/* ---- module-wide ---- */

int MHAL_JPD_Init(void *unused)
{
	if (!jpd_ready) {
		jpd_ready = true;
		jpd_set_rate(432000000);
	}
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_Init);

int MHAL_JPD_SetDebugLvl(void *inst)
{
	struct jpd_ctx *ctx = inst;

	need(ctx);
	if (ctx->dbg >= 5)
		return R_BAD_PARAM;	/* the level stays */
	jpd_dbg_level = ctx->dbg;
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_SetDebugLvl);

int MHAL_JPD_Decodetimes(void)
{
	return 0;
}
EXPORT_SYMBOL(MHAL_JPD_Decodetimes);

/* ---- devices ---- */

/* the intermediate buffer: 2 MiB, or what the largest progressive picture allowed needs */
static u32 work_size(void)
{
	u32 cols, rows;

	if (!mhal_param_jpd_prog_support)
		return 0x200000;
	cols = DIV_ROUND_UP(mhal_param_jpd_prog_max_width, 8);
	rows = DIV_ROUND_UP(mhal_param_jpd_prog_max_height, 8);
	return cols * rows * 0x186 + 0x10130;
}

/* the engine first (its clock, then its interrupt, which clears its events), then its memory, then /proc */
int MHAL_JPD_CreateDevice(u32 id, void **out)
{
	struct jpd_dev *dev;

	need(out);
	*out = NULL;
	if (!jpd_ready)
		return R_NOT_READY;
	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return R_NO_MEMORY;
	if (jpd_dev_find_bank(id, &dev->bank, &dev->np)) {
		kfree(dev);
		return R_NO_DEVICE;
	}
	dev->id = id;
	mutex_init(&dev->lock);
	jpd_clock_start(dev);
	irq_attach(dev);
	dev->work.size = work_size();
	jpd_buf_get(id, &dev->work, "interbuf");
	jpd_proc_add(dev);
	*out = dev;
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_CreateDevice);

int MHAL_JPD_DestroyDevice(void *handle)
{
	struct jpd_dev *dev = handle;

	need(dev);
	jpd_proc_remove(dev);
	jpd_buf_put(dev->id, &dev->work);
	if (dev->irq)
		free_irq(dev->irq, dev);
	jpd_clock_stop(dev);
	kfree(dev);
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_DestroyDevice);

int MHAL_JPD_ResetDev(void *handle)
{
	struct jpd_dev *dev = handle;

	need(dev);
	nj_reset_outputs(dev->bank);
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_ResetDev);

int MHAL_JPD_RegisterIsrCallback(void *handle, mhal_jpd_isr_fn fn)
{
	struct jpd_dev *dev = handle;

	need(dev);
	dev->isr_fn = fn;
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_RegisterIsrCallback);

int MHAL_JPD_UnRegisterIsrCallback(void *handle)
{
	struct jpd_dev *dev = handle;

	need(dev);
	dev->isr_fn = NULL;
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_UnRegisterIsrCallback);

/* ---- instances ---- */

int MHAL_JPD_CreateInstance(void *handle, void **out)
{
	struct jpd_dev *dev = handle;
	struct jpd_ctx *ctx;
	u32 slot;

	if (!dev)
		return R_NO_DEVICE;
	need(out);
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return R_NO_CTX;
	mutex_lock(&dev->lock);
	for (slot = 0; slot < JPD_CTX_SLOTS && dev->ctx[slot]; slot++)
		;
	if (slot == JPD_CTX_SLOTS) {
		mutex_unlock(&dev->lock);
		kfree(ctx);
		return R_FULL;
	}
	dev->ctx[slot] = ctx;
	dev->nctx++;
	mutex_unlock(&dev->lock);

	ctx->dev = dev;
	ctx->slot = slot;
	mutex_init(&ctx->lock);
	*out = ctx;
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_CreateInstance);

int MHAL_JPD_DestroyInstance(void *inst)
{
	struct jpd_ctx *ctx = inst;
	struct jpd_dev *dev;

	need(ctx);
	dev = ctx->dev;
	mutex_lock(&dev->lock);
	dev->ctx[ctx->slot] = NULL;
	dev->nctx--;
	mutex_unlock(&dev->lock);
	kfree(ctx);
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_DestroyInstance);

/* ---- parameters ---- */

static int set_mma(const struct mhal_jpd_mma *ops)
{
	if (!ops->alloc || !ops->free || !ops->map || !ops->unmap || !ops->flush) {
		pr_err("jpd: a memory callback is missing\n");
		return 1;
	}
	jpd_mma = *ops;
	return JPD_OK;
}

int MHAL_JPD_SetParam(void *inst, u32 id, void *param)
{
	struct jpd_ctx *ctx = inst;
	const u16 *wh = param;

	need(param);
	if (id == 0xb)
		return set_mma(param);
	if (id > 10 || !(BIT(id) & (BIT(0) | BIT(1) | BIT(4) | BIT(6) | BIT(8) | BIT(9) | BIT(10)))) {
		pr_err("jpd: SetParam %u: no such parameter\n", id);
		return R_BAD_PARAM;
	}
	need(ctx);
	switch (id) {
	case 0:
		ctx->max_w = wh[0];
		ctx->max_h = wh[1];
		break;
	case 1:
		ctx->pmax_w = wh[0];
		ctx->pmax_h = wh[1];
		break;
	case 4:
		ctx->param4 = *(u32 *)param;
		break;
	case 6:
		ctx->in = *(struct mhal_jpd_input *)param;
		break;
	case 8:
		ctx->kind = *(u32 *)param;
		break;
	case 9:
		ctx->lines = *(u8 *)param;
		break;
	default:
		ctx->fpga = *(u8 *)param;
		break;
	}
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_SetParam);

int MHAL_JPD_GetParam(void *inst, u32 id, void *param)
{
	struct jpd_ctx *ctx = inst;
	struct jpd_pic *p;
	u16 *wh = param;
	u32 *v = param;

	need(ctx);
	need(param);
	p = &ctx->pic;
	switch (id) {
	case 0:
		wh[0] = ctx->max_w;
		wh[1] = ctx->max_h;
		break;
	case 1:
		wh[0] = ctx->pmax_w;
		wh[1] = ctx->pmax_h;
		break;
	case 2:
		wh[0] = p->out_w;
		wh[1] = p->out_h;
		break;
	case 3:
		wh[0] = p->width;
		wh[1] = p->height;
		break;
	case 4:
		*v = ctx->param4;
		break;
	case 6:
		*v = p->layout;
		break;
	case 7:
		*v = ctx->mode;
		break;
	default:
		pr_err("jpd: GetParam %u: no such parameter\n", id);
		return R_BAD_PARAM;
	}
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_GetParam);

/* ---- one picture ---- */

int MHAL_JPD_ExtractJpgInfo(void *inst, struct mhal_jpd_input *in, u16 *info)
{
	struct jpd_ctx *ctx = inst;
	int err;

	need(ctx);
	need(in);
	need(info);
	ctx->in = *in;

	mutex_lock(&ctx->lock);
	jpd_pic_reset(ctx);
	mutex_unlock(&ctx->lock);

	err = jpd_read_header(ctx);
	if (err) {
		if (err < 0)
			ctx->err = err;
		pr_err("jpd: not a JPEG the engine takes (%d)\n", err);
		return R_BAD_HEADER;
	}
	err = jpd_finish_header(ctx);
	if (err == JPD_REFUSED)
		return R_BAD_HEADER;
	if (err) {
		if (err < 0)
			ctx->err = err;
		nj_reset_outputs(ctx->dev->bank);
		jpd_pic_free(&ctx->pic);
		return JPD_OK;
	}
	info[0] = ctx->pic.out_w;
	info[1] = ctx->pic.out_h;
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_ExtractJpgInfo);

int MHAL_JPD_StartDecodeOneFrame(void *inst, struct mhal_jpd_frame *frame)
{
	struct jpd_ctx *ctx = inst;
	struct jpd_pic *p;
	u32 in_size;
	int err;

	need(ctx);
	need(frame);
	if (!jpd_ready) {
		pr_err("jpd: decode before MHAL_JPD_Init\n");
		return JPD_OK;
	}
	p = &ctx->pic;
	ctx->in = frame->in;
	ctx->frame = *frame;
	ctx->param4 = frame->param4;
	ctx->out_va = NULL;
	if (ctx->kind != JPD_KIND_IMI)
		ctx->out_va = jpd_mma.map(frame->out_phys[0], frame->out_size, 0);

	in_size = p->progressive ? frame->in.size1 & ~0x1fu : frame->in.size1 * 2;

	mutex_lock(&ctx->lock);
	if (p->progressive) {
		err = jpd_prog_feed(ctx, in_size);
	} else {
		err = jpd_program(ctx, in_size);
		if (err)
			ctx->err = err;
	}
	if (!err && !ctx->err)
		ctx->started = true;
	mutex_unlock(&ctx->lock);
	if (err)
		pr_err("jpd: decode failed (%d)\n", err);

	if (ctx->out_va)
		jpd_mma.unmap(ctx->out_va);
	return JPD_OK;
}
EXPORT_SYMBOL(MHAL_JPD_StartDecodeOneFrame);

int MHAL_JPD_CheckDecodeStatus(void *inst, u32 *status)
{
	struct jpd_ctx *ctx = inst;
	u32 ev, st = 0;

	need(ctx);
	need(status);
	if (ctx->started) {
		ev = nj_rd(ctx->dev->bank, NJ_EV_STATUS);
		st = status_of(ev);
		if (ev & NJ_EV_FAULTS) {
			ctx->err = JE_DECODE;
			jpd_pic_free(&ctx->pic);
			jpd_debug_bus(ctx->dev->bank);
		}
	}
	*status = st;
	return ~st & 1;
}
EXPORT_SYMBOL(MHAL_JPD_CheckDecodeStatus);
