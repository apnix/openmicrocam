// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Exported MHAL_DIVP API and channel/device state management for the YIZHAN 4K
 * microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/mhal-core.md §8.2–§8.4.
 */
#include <linux/bug.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include <mhal/core.h>
#include "divp_internal.h"

struct dip_engine dip_eng;
struct dip_chan dip_chans[DIP_CHAN_LIMIT];
u32 dip_dbg_mask;
u8 dip_force_dipr;
u32 dip_dda_override_w;
u32 dip_dda_override_h;
u8 dip_clk_rate_en;
u8 dip_irq_en_global;

/* The caller's MI_SYS pixel format codes the block takes; any other is DIP_FMT_NONE. */
static const u8 dip_caller_fmt[20] = {
	[0 ... 19] = DIP_FMT_NONE,
	[0]  = DIP_FMT_YUYV,
	[1]  = DIP_FMT_ARGB8888,
	[2]  = DIP_FMT_ABGR8888,
	[4]  = DIP_FMT_RGB565,
	[11] = DIP_FMT_NV12,
	[12] = DIP_FMT_NV21,
	[14] = DIP_FMT_UYVY,
	[15] = DIP_FMT_YVYU,
	[16] = DIP_FMT_VYUY,
	[19] = DIP_FMT_TILED420,
};

/* A caller's buffer as the engine sees it: the pitch in pixels of the first plane. */
static void dip_take_surface(struct dip_surface *s, const u64 *addr, u16 width,
			     u16 height, u16 stride, u32 mi_fmt)
{
	u32 i;

	s->fmt = mi_fmt < ARRAY_SIZE(dip_caller_fmt) ? dip_caller_fmt[mi_fmt] : DIP_FMT_NONE;
	s->width = width;
	s->height = height;
	s->pitch = stride / dip_fmt_bpp(s->fmt);
	for (i = 0; i < ARRAY_SIZE(s->addr); i++)
		s->addr[i] = (u32)addr[i];
}

/* A crop is on unless it covers the whole input (a zero size stands for whole). */
static u8 dip_crop_on(const struct dip_rect *c, const struct dip_surface *in)
{
	bool whole_w = !c->w || c->w == in->width;
	bool whole_h = !c->h || c->h == in->height;

	return !(whole_w && whole_h && !c->x && !c->y);
}

s32 MHAL_DIVP_Init(u32 dev_id)
{
	if (dev_id >= DIP_DEV_LIMIT) {
		pr_err("mhal-divp: init invalid device %u\n", dev_id);
		return -1;
	}

	dip_eng.inited = 1U;
	dip_eng.isr_clears = 0U;
	dip_os_clock_on(&dip_eng.clk_held);
	dip_hw_init();
	dip_hw_load_hvsp_sram();
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_Init);

s32 MHAL_DIVP_DeInit(u32 dev_id)
{
	if (dev_id >= DIP_DEV_LIMIT) {
		pr_err("mhal-divp: deinit invalid device %u\n", dev_id);
		return -1;
	}

	dip_hw_deinit();
	dip_os_clock_off(&dip_eng.clk_held);
	dip_os_put_node();
	dip_eng.inited = 0U;
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_DeInit);

s32 MHAL_DIVP_GetChipCapbility(u32 dev_id, u32 *caps_out)
{
	if (dev_id >= DIP_DEV_LIMIT) {
		pr_err("mhal-divp: capability invalid device %u\n", dev_id);
		return -1;
	}
	if (!caps_out)
		return -1;

	*caps_out = 7U;
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_GetChipCapbility);

s32 MHAL_DIVP_CreateInstance(u32 dev_id, u16 max_w, u16 max_h,
			     void *alloc_cb, void *free_cb, u32 chn_id,
			     void **ctx_out)
{
	struct dip_chan *ch;

	if (dev_id >= DIP_DEV_LIMIT || !ctx_out)
		return -1;

	for (ch = dip_chans; ch < dip_chans + DIP_CHAN_LIMIT; ch++) {
		if (ch->open)
			continue;
		memset(ch, 0, sizeof(*ch));
		ch->open = 1U;
		dip_eng.open_cnt++;
		*ctx_out = ch;
		return 0;
	}

	pr_err("mhal-divp: device %u channel slots full\n", dev_id);
	return -1;
}
EXPORT_SYMBOL(MHAL_DIVP_CreateInstance);

s32 MHAL_DIVP_DestroyInstance(void *ctx)
{
	struct dip_chan *ch = ctx;

	if (!ch)
		return -1;

	memset(ch, 0, sizeof(*ch));
	/* The last channel closed stops the engine; a count already at 0 stays there. */
	if (!dip_eng.open_cnt || !--dip_eng.open_cnt)
		dip_hw_deinit();
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_DestroyInstance);

s32 MHAL_DIVP_CaptureTiming(void *ctx, void *in_cfg, void *out_cfg,
			    struct cq_iface *cmdq)
{
	pr_err("mhal-divp: capture timing unsupported\n");
	return -1;
}
EXPORT_SYMBOL(MHAL_DIVP_CaptureTiming);

s32 MHAL_DIVP_ProcessDramData(void *ctx, const struct dip_input_desc *in_desc,
			      const struct dip_output_desc *out_desc,
			      struct cq_iface *cmdq)
{
	struct dip_chan *ch = ctx;
	struct dip_job *j;

	/* The caller's layout, checked at build time. */
	BUILD_BUG_ON(offsetof(struct dip_input_desc, width) != 0x1C);
	BUILD_BUG_ON(offsetof(struct dip_input_desc, stride) != 0x20);
	BUILD_BUG_ON(offsetof(struct dip_input_desc, pix_fmt) != 0x30);
	BUILD_BUG_ON(offsetof(struct dip_input_desc, crop) != 0x3C);
	BUILD_BUG_ON(offsetof(struct dip_output_desc, width) != 0x1C);
	BUILD_BUG_ON(offsetof(struct dip_output_desc, stride) != 0x20);
	BUILD_BUG_ON(offsetof(struct dip_output_desc, pix_fmt) != 0x28);
	BUILD_BUG_ON(offsetof(struct cq_iface, write_mask) != 0x18);
	BUILD_BUG_ON(offsetof(struct cq_iface, add_wait) != 0x30);

	if (!ch || !in_desc || !out_desc)
		return -1;

	j = &ch->job;
	j->set = ch->next;
	j->rot90 = j->set.rotate == DIP_ROT_90 || j->set.rotate == DIP_ROT_270;
	j->irq = dip_irq_en_global;
	j->cmdq = cmdq;
	dip_take_surface(&j->src, in_desc->buf_addr, in_desc->width, in_desc->height,
			 in_desc->stride[0], in_desc->pix_fmt);
	dip_take_surface(&j->dst, out_desc->buf_addr, out_desc->width, out_desc->height,
			 out_desc->stride[0], out_desc->pix_fmt);
	j->crop = in_desc->crop;
	j->crop_on = dip_crop_on(&j->crop, &j->src);

	/* The rotator writes the picture turned: its output size is the HVSP's swapped. */
	j->hvsp.in_w = j->crop_on ? j->crop.w : j->src.width;
	j->hvsp.in_h = j->crop_on ? j->crop.h : j->src.height;
	j->hvsp.out_w = j->rot90 ? j->dst.height : j->dst.width;
	j->hvsp.out_h = j->rot90 ? j->dst.width : j->dst.height;
	j->hvsp.h_on = j->hvsp.in_w != j->hvsp.out_w;
	j->hvsp.v_on = j->hvsp.in_h != j->hvsp.out_h;

	if (dip_hw_check(j))
		return 0xFF;

	ch->frames++;
	dip_eng.last_chan = (u8)(ch - dip_chans);
	dip_hw_run(j);
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_ProcessDramData);

s32 MHAL_DIVP_SetAttr(void *ctx, u32 attr_kind, const void *param)
{
	struct dip_chan *ch = ctx;
	struct dip_settings *set;
	u32 v;

	/* CROP carries no value; every other kind reads one. */
	if (!ch || (!param && attr_kind != DIP_ATTR_CROP))
		return -1;
	set = &ch->next;

	switch (attr_kind) {
	case DIP_ATTR_TNR:
	case DIP_ATTR_DI:
		v = *(const u32 *)param;
		if (v) {
			pr_err("mhal-divp: %s mode %u unsupported\n",
			       attr_kind == DIP_ATTR_TNR ? "TNR" : "DI", v);
			return -1;
		}
		return 0;

	case DIP_ATTR_ROTATE:
		v = *(const u32 *)param;
		/* 180 degrees is made by turning both mirror bits over. */
		if ((set->rotate == DIP_ROT_180) != (v == DIP_ROT_180)) {
			set->mirror ^= 1U;
			set->flip ^= 1U;
		}
		set->rotate = v;
		return 0;

	case DIP_ATTR_CROP:
		/* Per-frame crop is carried by dip_input_desc. */
		return 0;

	case DIP_ATTR_MIRROR: {
		const struct dip_mirror_desc *m = param;
		u8 turned = set->rotate == DIP_ROT_180;

		set->mirror = m->horiz ^ turned;
		set->flip = m->vert ^ turned;
		return 0;
	}

	case DIP_ATTR_SRC:
		set->source = *(const u32 *)param;
		return 0;

	default:
		return -1;
	}
}
EXPORT_SYMBOL(MHAL_DIVP_SetAttr);

s32 MHAL_DIVP_EnableFrameDoneIsr(u8 enable)
{
	dip_irq_en_global = enable;
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_EnableFrameDoneIsr);

s32 MHAL_DIVP_CleanFrameDoneIsr(void)
{
	dip_eng.isr_clears++;
	dip_hw_clear_isr(NULL);
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_CleanFrameDoneIsr);

s32 MHAL_DIVP_WaitCmdQFrameDone(struct cq_iface *cmdq, u32 event_id)
{
	s32 ret;

	if (event_id != DIP_CMDQ_DONE_EVENT)
		return -1;
	if (!cmdq || !cmdq->add_wait)
		return -1;

	ret = cmdq->add_wait(cmdq, event_id);
	/* Without the wait in the queue the clear would run too early. */
	if (ret)
		return ret;

	dip_hw_clear_isr(cmdq);
	return 0;
}
EXPORT_SYMBOL(MHAL_DIVP_WaitCmdQFrameDone);

s32 MHAL_DIVP_GetIrqNum(u32 *irq_out)
{
	return dip_os_query_irq(irq_out) ? -1 : 0;
}
EXPORT_SYMBOL(MHAL_DIVP_GetIrqNum);
