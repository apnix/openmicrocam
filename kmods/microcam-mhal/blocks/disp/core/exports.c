// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP core: the 73 MHAL_DISP_* exports. Each takes its handle to core's object, does core's check and store, and
 * calls the part that owns the job (disp.h §4.3 for the jobs that cross parts); a part's verdict becomes the
 * export's 1 / 0 (core_ok).
 *
 * Specification: docs/firmware/components/mhal-disp.md §2, §3, §4, §6.3, §7.1, §7.2.
 */
#include <linux/bitops.h>
#include <linux/export.h>
#include <linux/printk.h>
#include <linux/string.h>
#include "core.h"

#define DISP_INTF_HDMI_VGA	0x05
#define DISP_INTF_YPBPR		0x08
#define DISP_INTF_LCD		0x10
#define DISP_INTF_MCU		(0x200000 | 0x800000)

#define CFG_COLORID	BIT(1)
#define CFG_GOPBLENDID	BIT(2)

/* a part's verdict as the export's 1 / 0; a refusal goes to the log under the export's name */
static u8 answer(int v, const char *fn)
{
	if (core_ok(v))
		return 1;
	core_err(fn, "refused (%d)", v);
	return 0;
}

#define ANSWER(v)		answer(v, __func__)
#define REFUSED(fmt, ...)	(core_err(__func__, fmt, ##__VA_ARGS__), 0)
#define NO_HANDLE()		REFUSED("no handle")

static u8 verdict(int v)
{
	return core_ok(v);
}

/* ---- devices ---- */

u8 MHAL_DISP_InitMmapConfig(u32 type, void *info)
{
	return 1;		/* the areas mi_disp hands in are not used */
}
EXPORT_SYMBOL(MHAL_DISP_InitMmapConfig);

u8 MHAL_DISP_DbgLevel(void *level)
{
	if (!level)
		return REFUSED("no level");
	disp_dbgmg = *(u32 *)level;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DbgLevel);

u8 MHAL_DISP_DeviceCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, u32 dev, void **ctx)
{
	struct disp_dev *d;

	if (!mem || dev >= DISP_DEVS || disp_devs[dev].open)
		return 0;
	d = &disp_devs[dev];
	*ctx = d;
	d->open = true;

	if (!ANSWER(disp_out_clk_on(d)) || !ANSWER(disp_ch_open(dev)))
		return 0;
	disp_ch_unmask(disp_ch(dev));
	disp_out_dev_open(d);
	disp_pic_dev_open(d);
	disp_irq_dev_open(d);
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceCreateInstance);

u8 MHAL_DISP_DeviceDestroyInstance(void *ctx)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	if (!d)
		return 0;
	if (!core_ok(disp_irq_dev_close(d)) || !core_ok(disp_out_dev_close(d)) || !core_ok(disp_out_clk_off(d)) ||
	    !core_ok(disp_ch_close(d->id)))
		return 0;
	if (d->intf & DISP_INTF_MCU)
		disp_ch_mcu_reset(d->id);
	d->open = false;
	d->intf = 0;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceDestroyInstance);

u8 MHAL_DISP_DeviceGetInstance(u32 dev, void **ctx)
{
	if (dev >= DISP_DEVS) {
		*ctx = NULL;
		return REFUSED("no device %u", dev);
	}
	*ctx = disp_devs[dev].open ? &disp_devs[dev] : NULL;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetInstance);

u8 MHAL_DISP_DeviceGetHwCount(u32 *n)
{
	if (!n)
		return REFUSED("no place for the count");
	*n = DISP_DEVS;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetHwCount);

u8 MHAL_DISP_DeviceEnable(void *ctx, u8 on)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	return d && ANSWER(disp_out_enable(d, on));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceEnable);

u8 MHAL_DISP_DeviceSetBackGroundColor(void *ctx, u32 bgr)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	return d && ANSWER(disp_out_bgcolor(d, bgr));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetBackGroundColor);

/* §7.2: YPbPr and LCD are refused; two bits only as HDMI with VGA */
static bool intf_ok(u32 intf)
{
	if (intf & (DISP_INTF_YPBPR | DISP_INTF_LCD))
		return false;
	return !(intf & (intf - 1)) || intf == DISP_INTF_HDMI_VGA;
}

u8 MHAL_DISP_DeviceAddOutInterface(void *ctx, u32 intf)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	if (!d)
		return 0;
	if (!intf_ok(intf)) {
		return REFUSED("device %u: interface %#x not supported", d->id, intf);
	}
	d->intf = intf;
	return ANSWER(disp_out_intf(d));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceAddOutInterface);

u8 MHAL_DISP_DeviceSetOutputTiming(void *ctx, u32 intf, MHAL_DISP_DeviceTimingInfo_t *ti)
{
	struct disp_dev *d = core_dev_of(ctx);
	struct disp_timing t;
	int v;

	if (!ctx || !ti)
		return NO_HANDLE();
	if (!d)
		return 0;
	v = ti->timing == DISP_TIMING_USER ? core_timing_user(ti->sync, &t) : core_timing_from_table(ti->timing, &t);
	if (v != DISP_OK || out_timing_check(d->intf, t.id) != DISP_OK)
		return REFUSED("device %u: timing %#x not in the table or not for its interface", d->id, ti->timing);
	d->t = t;
	if (!ANSWER(disp_out_timing(d, disp_pic_pk_sram())))
		return 0;
	disp_pic_timing(d);
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetOutputTiming);

u8 MHAL_DISP_DeviceGetDisplayInfo(void *ctx, MHAL_DISP_DisplayInfo_t *info)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	if (!d) {
		*info = (MHAL_DISP_DisplayInfo_t){ 0 };
		return REFUSED("not a device");
	}
	*info = (MHAL_DISP_DisplayInfo_t){
		.htotal = d->t.htot, .vtotal = d->t.vtot, .hde_start = d->t.hst, .vde_start = d->t.vst,
		.width = d->t.hact, .height = d->t.vact,
	};
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetDisplayInfo);

static u8 param_job(const char *fn, void *ctx, unsigned kind, void *p, bool set)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx || !p) {
		core_err(fn, "no handle or no parameters");
		return 0;
	}
	return d && answer(set ? disp_pic_param_set(d, kind, p) : disp_pic_param_get(d, kind, p), fn);
}

u8 MHAL_DISP_DeviceSetVgaParam(void *ctx, MHAL_DISP_VgaParam_t *p)
{
	if (!param_job(__func__, ctx, DISP_PARAM_VGA, p, true))
		return 0;
	disp_out_dac_trim((s16)p->gain - 50);
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetVgaParam);

u8 MHAL_DISP_DeviceGetVgaParam(void *ctx, MHAL_DISP_VgaParam_t *p)
{
	return param_job(__func__, ctx, DISP_PARAM_VGA, p, false);
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetVgaParam);

u8 MHAL_DISP_DeviceSetHdmiParam(void *ctx, MHAL_DISP_HdmiParam_t *p)
{
	return param_job(__func__, ctx, DISP_PARAM_HDMI, (void *)p, true);
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetHdmiParam);

u8 MHAL_DISP_DeviceGetHdmiParam(void *ctx, MHAL_DISP_HdmiParam_t *p)
{
	return param_job(__func__, ctx, DISP_PARAM_HDMI, p, false);
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetHdmiParam);

u8 MHAL_DISP_DeviceSetLcdParam(void *ctx, MHAL_DISP_LcdParam_t *p)
{
	return param_job(__func__, ctx, DISP_PARAM_LCD, (void *)p, true);
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetLcdParam);

u8 MHAL_DISP_DeviceGetLcdParam(void *ctx, MHAL_DISP_LcdParam_t *p)
{
	return param_job(__func__, ctx, DISP_PARAM_LCD, p, false);
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetLcdParam);

u8 MHAL_DISP_DeviceSetCvbsParam(void *ctx, MHAL_DISP_CvbsParam_t *p)
{
	return param_job(__func__, ctx, DISP_PARAM_CVBS, (void *)p, true);
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetCvbsParam);

u8 MHAL_DISP_DeviceSetColorTempeture(void *ctx, MHAL_DISP_ColorTemp_t *c)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx || !c)
		return NO_HANDLE();
	return d && ANSWER(disp_pic_colortemp(d, c));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetColorTempeture);

u8 MHAL_DISP_DeviceSetGammaParam(void *ctx, MHAL_DISP_GammaParam_t *g)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx || !g)
		return NO_HANDLE();
	return d && ANSWER(disp_pic_gamma(d, g));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetGammaParam);

u8 MHAL_DISP_DeviceSetTimeZoneConfig(void *ctx, MHAL_DISP_TimeZoneConfig_t *c)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	return d && ANSWER(disp_irq_timezone_cfg(d, c));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetTimeZoneConfig);

u8 MHAL_DISP_DeviceGetTimeZone(void *ctx, MHAL_DISP_TimeZone_t *z)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	if (d && ANSWER(disp_irq_timezone(d, z)))
		return 1;
	z->type = 0;
	return d ? 0 : REFUSED("not a device");
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetTimeZone);

u8 MHAL_DISP_DeviceSetPqConfig(void *ctx, MHAL_DISP_PqConfig_t *pq)
{
	struct disp_dev *d = core_dev_of(ctx);

	/* §13.1: without a handle only the flags that need no device */
	if (!ctx && pq->flags != 1 && pq->flags != 2 && pq->flags != 4)
		return REFUSED("flag %u needs a device", pq->flags);
	return ANSWER(disp_pic_pq(d, pq));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetPqConfig);

/* §6.3: the flagged fields are stored one by one; a GOP blend id refuses the rest after they are stored */
u8 MHAL_DISP_DeviceSetConfig(u32 dev, MHAL_DISP_DeviceConfig_t *cfg)
{
	MHAL_DISP_DeviceConfig_t *c;
	const u8 *src = &cfg->bootlogo;
	u8 *dst;
	unsigned bit;

	if (dev >= DISP_DEVS)
		return 0;
	c = &disp_cfg[dev];
	dst = &c->bootlogo;
	for (bit = 0; bit < 12; bit++) {
		if (!(cfg->set & BIT(bit)) || bit == 2)
			continue;
		dst[bit] = src[bit];
	}
	if ((cfg->set & CFG_COLORID) && c->color_id > 1)
		c->color_id = 0;
	if (cfg->set & CFG_GOPBLENDID) {
		return REFUSED("device %u: no GOP blend id", dev);
	}
	c->set |= cfg->set;
	return ANSWER(disp_out_cfg(dev, cfg->set));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceSetConfig);

u8 MHAL_DISP_DeviceGetConfig(u32 dev, MHAL_DISP_DeviceConfig_t *cfg)
{
	if (dev >= DISP_DEVS)
		return 0;
	*cfg = disp_cfg[dev];
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DeviceGetConfig);

u8 MHAL_DISP_DeviceAttach(void *src_ctx, void *dst_ctx)
{
	struct disp_dev *s = core_dev_of(src_ctx), *d = core_dev_of(dst_ctx);

	if (!src_ctx || !dst_ctx)
		return NO_HANDLE();
	if (!s || !d)
		return 0;
	return ANSWER(disp_dma_attach(s->id, d->id, true));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceAttach);

u8 MHAL_DISP_DeviceDetach(void *src_ctx, void *dst_ctx)
{
	struct disp_dev *s = core_dev_of(src_ctx), *d = core_dev_of(dst_ctx);

	if (!src_ctx || !dst_ctx)
		return NO_HANDLE();
	if (!s || !d)
		return 0;
	return ANSWER(disp_dma_attach(s->id, d->id, false));
}
EXPORT_SYMBOL(MHAL_DISP_DeviceDetach);

/* ---- video layers ---- */

u8 MHAL_DISP_VideoLayerCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, u32 layer, void **ctx)
{
	struct core_layer *ly;

	if (!mem)
		return 0;
	if (layer >= DISP_LAYERS || core_layer[layer].used) {
		*ctx = NULL;
		return REFUSED("layer %u out of range or in use", layer);
	}
	ly = &core_layer[layer];
	ly->used = true;
	ly->dev = -1;
	ly->id = layer;
	*ctx = ly;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerCreateInstance);

u8 MHAL_DISP_VideoLayerDestoryInstance(void *ctx)
{
	struct core_layer *ly = core_layer_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	if (!ly)
		return 0;
	ly->used = false;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerDestoryInstance);

u8 MHAL_DISP_VideoLayerGetHwCount(u32 *n)
{
	if (!n)
		return REFUSED("no place for the count");
	*n = DISP_LAYERS;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerGetHwCount);

u8 MHAL_DISP_VideoLayerEnable(void *ctx, u8 on)
{
	struct core_layer *ly = core_layer_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	return ly != NULL;		/* the enable is not kept: a layer shows while it is bound */
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerEnable);

/* §3.3: layers 2 / 3 belong to device 1's MOP */
u8 MHAL_DISP_VideoLayerBind(void *layer_ctx, void *dev_ctx)
{
	struct core_layer *ly = core_layer_of(layer_ctx);
	struct disp_dev *d = core_dev_of(dev_ctx);

	if (!layer_ctx || !dev_ctx)
		return NO_HANDLE();
	if (!ly || !d || d->nlayers >= DISP_LAYERS)
		return 0;
	if (ly->dev >= 0)
		return REFUSED("layer %u is bound to device %d", ly->id, ly->dev);
	if (ly->id >= 2 && d->id == 0)
		return REFUSED("layer %u belongs to device 1", ly->id);
	ly->dev = d->id;
	d->layers[d->nlayers++] = ly->id;
	disp_mop_bind(disp_ch(d->id), d);
	if (d->nlayers > 2)
		disp_out_merge_odclk(d, true);
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerBind);

u8 MHAL_DISP_VideoLayerUnBind(void *layer_ctx, void *dev_ctx)
{
	struct core_layer *ly = core_layer_of(layer_ctx);
	struct disp_dev *d = core_dev_of(dev_ctx);
	unsigned i, k;

	if (!layer_ctx || !dev_ctx)
		return NO_HANDLE();
	if (!ly || !d)
		return 0;
	if (ly->dev != d->id)
		return REFUSED("layer %u is not bound to device %u", ly->id, d->id);
	for (i = k = 0; i < d->nlayers; i++)
		if (d->layers[i] != ly->id)
			d->layers[k++] = d->layers[i];
	d->nlayers = k;
	ly->dev = -1;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerUnBind);

u8 MHAL_DISP_VideoLayerSetAttr(void *ctx, MHAL_DISP_VideoLayerAttr_t *a)
{
	struct core_layer *ly = core_layer_of(ctx);

	if (!ctx || !a)
		return NO_HANDLE();
	return ly && ANSWER(disp_mop_layer_attr(core_ch_of(ctx), ly->dev, ly->id, a));
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerSetAttr);

u8 MHAL_DISP_VideoLayerCheckBufferFired(void *ctx)
{
	struct core_layer *ly = core_layer_of(ctx);

	if (!ctx)
		return NO_HANDLE();
	return ly && ANSWER(disp_mop_layer_fired(core_ch_of(ctx), ly->id));
}
EXPORT_SYMBOL(MHAL_DISP_VideoLayerCheckBufferFired);

/* ---- input ports ---- */

static unsigned ports_of(u32 layer)
{
	return layer & 1 ? 1 : 16;
}

u8 MHAL_DISP_InputPortGetHwCount(u32 layer, u32 *n)
{
	*n = layer < DISP_LAYERS ? ports_of(layer) : 0;
	if (layer >= DISP_LAYERS) {
		return REFUSED("layer %u out of range", layer);
	}
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_InputPortGetHwCount);

u8 MHAL_DISP_InputPortCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, void *layer_ctx, u32 port, void **ctx)
{
	struct core_layer *ly = core_layer_of(layer_ctx);
	struct disp_port_ref ref;

	if (!mem || !layer_ctx)
		return NO_HANDLE();
	if (!ly || port >= ports_of(ly->id) || ly->port[port].used) {
		*ctx = NULL;
		return REFUSED("port %u out of range or in use", port);
	}
	ly->port[port].used = true;
	*ctx = &ly->port[port];
	core_port_of(*ctx, &ref);
	return verdict(disp_mop_port_open(&ref));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortCreateInstance);

u8 MHAL_DISP_InputPortDestroyInstance(void *ctx)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	if (!core_port_of(ctx, &ref))
		return 0;
	disp_mop_port_close(&ref);
	core_layer[ref.layer].port[ref.port].used = false;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_InputPortDestroyInstance);

u8 MHAL_DISP_InputPortEnable(void *ctx, u8 on)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_enable(&ref, on));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortEnable);

u8 MHAL_DISP_InputPortSetAttr(void *ctx, MHAL_DISP_InputPortAttr_t *a)
{
	struct disp_port_ref ref;

	if (!ctx || !a)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_attr(&ref, a));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortSetAttr);

u8 MHAL_DISP_InputPortShow(void *ctx)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_show(&ref, true));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortShow);

u8 MHAL_DISP_InputPortHide(void *ctx)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_show(&ref, false));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortHide);

u8 MHAL_DISP_InputPortAttrBegin(void *layer_ctx)
{
	struct core_layer *ly = core_layer_of(layer_ctx);

	if (!layer_ctx)
		return NO_HANDLE();
	return ly && ANSWER(disp_mop_port_batch(core_ch_of(layer_ctx), ly->id, true));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortAttrBegin);

u8 MHAL_DISP_InputPortAttrEnd(void *layer_ctx)
{
	struct core_layer *ly = core_layer_of(layer_ctx);

	if (!layer_ctx)
		return NO_HANDLE();
	return ly && ANSWER(disp_mop_port_batch(core_ch_of(layer_ctx), ly->id, false));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortAttrEnd);

u8 MHAL_DISP_InputPortFlip(void *ctx, MHAL_DISP_VideoFrameData_t *f)
{
	struct disp_port_ref ref;

	if (!ctx || !f)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_flip(&ref, f));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortFlip);

u8 MHAL_DISP_InputPortRotate(void *ctx, MHAL_DISP_RotateConfig_t *r)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_rotate(&ref, r));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortRotate);

u8 MHAL_DISP_InputPortSetCropAttr(void *ctx, MHAL_DISP_VidWinRect_t *c)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_crop(&ref, c));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortSetCropAttr);

u8 MHAL_DISP_InputPortSetRingBuffAttr(void *ctx, MHAL_DISP_RingBufferAttr_t *r)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_ring(&ref, r));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortSetRingBuffAttr);

u8 MHAL_DISP_InputPortSetImiAddr(void *ctx, u32 addr)
{
	struct disp_port_ref ref;

	if (!ctx)
		return NO_HANDLE();
	return core_port_of(ctx, &ref) && ANSWER(disp_mop_port_imi(&ref, addr));
}
EXPORT_SYMBOL(MHAL_DISP_InputPortSetImiAddr);

/* ---- the write-back DMA (§14): the model disp_dma0; its channel is regpath's ---- */

u8 MHAL_DISP_DmaCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, u32 dma, void **ctx)
{
	*ctx = NULL;		/* mem is not used */
	if (disp_dma0.open)
		return REFUSED("the DMA is open already");
	if (disp_dma_create(dma))
		return 0;
	disp_dma0.open = true;
	disp_dma0.src_dev = disp_dma0.dst_dev = -1;
	*ctx = &disp_dma0;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DmaCreateInstance);

u8 MHAL_DISP_DmaDestoryInstance(void *ctx)
{
	if (!ctx)
		return NO_HANDLE();
	if (!core_is_dma(ctx))
		return 0;
	disp_dma_destroy();
	disp_dma0.open = false;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_DmaDestoryInstance);

/* the model takes a new setting only when dma accepts it */
static u8 dma_job(const char *fn, int (*job)(const struct disp_dma *), const struct disp_dma *m)
{
	if (!answer(job(m), fn))
		return 0;
	disp_dma0 = *m;
	return 1;
}

u8 MHAL_DISP_DmaBind(void *ctx, MHAL_DISP_DmaBindConfig_t *b)
{
	struct disp_dev *s = core_dev_of(b->src), *d = core_dev_of(b->dst);
	struct disp_dma m = disp_dma0;

	if (!ctx)
		return NO_HANDLE();
	if (!core_is_dma(ctx))
		return 0;
	if ((b->dst && m.dst_dev >= 0) || (b->src && m.src_dev >= 0))
		return REFUSED("the DMA is bound already");
	if (!s || !d)
		return REFUSED("no device at an end");
	if (s == d)
		return REFUSED("device %u is both source and destination", s->id);
	m.src_dev = s->id;
	m.dst_dev = d->id;
	return dma_job(__func__, disp_dma_bind, &m);
}
EXPORT_SYMBOL(MHAL_DISP_DmaBind);

u8 MHAL_DISP_DmaUnBind(void *ctx, MHAL_DISP_DmaBindConfig_t *b)
{
	struct disp_dev *s = core_dev_of(b->src), *d = core_dev_of(b->dst);
	int v;

	if (!ctx)
		return NO_HANDLE();
	if (!core_is_dma(ctx))
		return 0;
	if (b->src && b->dst && (!s || !d || s->id != disp_dma0.src_dev || d->id != disp_dma0.dst_dev))
		return REFUSED("not the DMA's devices");
	v = disp_dma_unbind(&disp_dma0);
	disp_dma0.src_dev = disp_dma0.dst_dev = -1;
	return ANSWER(v);
}
EXPORT_SYMBOL(MHAL_DISP_DmaUnBind);

u8 MHAL_DISP_DmaSetAttr(void *ctx, MHAL_DISP_DmaAttrConfig_t *a)
{
	struct disp_dma m = disp_dma0;

	if (!core_is_dma(ctx))
		return 0;
	m.attr = *a;
	return dma_job(__func__, disp_dma_attr, &m);
}
EXPORT_SYMBOL(MHAL_DISP_DmaSetAttr);

u8 MHAL_DISP_DmaSetBufferAttr(void *ctx, MHAL_DISP_DmaBufferAttrConfig_t *b)
{
	struct disp_dma m = disp_dma0;

	if (!core_is_dma(ctx))
		return 0;
	m.buf = *b;
	return dma_job(__func__, disp_dma_buffer, &m);
}
EXPORT_SYMBOL(MHAL_DISP_DmaSetBufferAttr);

/* ---- interrupts: the handle names the device; the DMA's source family has one unit ---- */

static bool irq_unit(const char *fn, void *ctx, unsigned src, u8 *dev)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (!ctx) {
		core_err(fn, "no handle");
		return false;
	}
	if (src == DISP_IRQ_DMA) {
		*dev = 0;
		return core_is_dma(ctx);
	}
	*dev = d ? d->id : 0;
	return d;
}

static u8 irq_get(const char *fn, void *ctx, unsigned src, u32 *irq)
{
	u8 dev;

	return irq_unit(fn, ctx, src, &dev) && verdict(disp_irq_get(src, dev, irq));
}

static u8 irq_enable(const char *fn, void *ctx, unsigned src, u32 irq, u8 on)
{
	u8 dev;

	return irq_unit(fn, ctx, src, &dev) &&
	       answer(disp_irq_enable(src, dev, irq, on), fn);
}

static u8 irq_flag(const char *fn, void *ctx, unsigned src, MHAL_DISP_IrqFlag_t *f)
{
	u8 dev;

	return irq_unit(fn, ctx, src, &dev) && verdict(disp_irq_flag(src, dev, f));
}

static u8 irq_clear(const char *fn, void *ctx, unsigned src, MHAL_DISP_IrqFlag_t *f)
{
	u8 dev;

	return irq_unit(fn, ctx, src, &dev) && verdict(disp_irq_clear(src, dev, f));
}

u8 MHAL_DISP_GetDevIrq(void *ctx, u32 *irq) { return irq_get(__func__, ctx, DISP_IRQ_DEV, irq); }
EXPORT_SYMBOL(MHAL_DISP_GetDevIrq);
u8 MHAL_DISP_EnableDevIrq(void *ctx, u32 irq, u8 on) { return irq_enable(__func__, ctx, DISP_IRQ_DEV, irq, on); }
EXPORT_SYMBOL(MHAL_DISP_EnableDevIrq);
u8 MHAL_DISP_GetDevIrqFlag(void *ctx, MHAL_DISP_IrqFlag_t *f) { return irq_flag(__func__, ctx, DISP_IRQ_DEV, f); }
EXPORT_SYMBOL(MHAL_DISP_GetDevIrqFlag);
u8 MHAL_DISP_ClearDevInterrupt(void *ctx, MHAL_DISP_IrqFlag_t *f) { return irq_clear(__func__, ctx, DISP_IRQ_DEV, f); }
EXPORT_SYMBOL(MHAL_DISP_ClearDevInterrupt);
u8 MHAL_DISP_GetLcdIrq(void *ctx, u32 *irq) { return irq_get(__func__, ctx, DISP_IRQ_LCD, irq); }
EXPORT_SYMBOL(MHAL_DISP_GetLcdIrq);
u8 MHAL_DISP_EnableLcdIrq(void *ctx, u32 irq, u8 on) { return irq_enable(__func__, ctx, DISP_IRQ_LCD, irq, on); }
EXPORT_SYMBOL(MHAL_DISP_EnableLcdIrq);
u8 MHAL_DISP_GetLcdIrqFlag(void *ctx, MHAL_DISP_IrqFlag_t *f) { return irq_flag(__func__, ctx, DISP_IRQ_LCD, f); }
EXPORT_SYMBOL(MHAL_DISP_GetLcdIrqFlag);
u8 MHAL_DISP_ClearLcdInterrupt(void *ctx, MHAL_DISP_IrqFlag_t *f) { return irq_clear(__func__, ctx, DISP_IRQ_LCD, f); }
EXPORT_SYMBOL(MHAL_DISP_ClearLcdInterrupt);
u8 MHAL_DISP_GetDmaIrq(void *ctx, u32 *irq) { return irq_get(__func__, ctx, DISP_IRQ_DMA, irq); }
EXPORT_SYMBOL(MHAL_DISP_GetDmaIrq);
u8 MHAL_DISP_EnableDmaIrq(void *ctx, u32 irq, u8 on) { return irq_enable(__func__, ctx, DISP_IRQ_DMA, irq, on); }
EXPORT_SYMBOL(MHAL_DISP_EnableDmaIrq);
u8 MHAL_DISP_GetDmaIrqFlag(void *ctx, MHAL_DISP_IrqFlag_t *f) { return irq_flag(__func__, ctx, DISP_IRQ_DMA, f); }
EXPORT_SYMBOL(MHAL_DISP_GetDmaIrqFlag);
u8 MHAL_DISP_ClearDmaInterrupt(void *ctx, MHAL_DISP_IrqFlag_t *f) { return irq_clear(__func__, ctx, DISP_IRQ_DMA, f); }
EXPORT_SYMBOL(MHAL_DISP_ClearDmaInterrupt);

u8 MHAL_DISP_GetDevIrqById(u32 dev, u32 *irq)
{
	return verdict(disp_irq_get(DISP_IRQ_DEV_BYID, dev, irq));	/* the slot check is the irq part's */
}
EXPORT_SYMBOL(MHAL_DISP_GetDevIrqById);

/* ---- the register path (§5.4) ---- */

u8 MHAL_DISP_SetRegAccessConfig(void *ctx, MHAL_DISP_RegAccessConfig_t *c)
{
	struct disp_ch *ch = core_ch_of(ctx);

	if (core_is_dma(ctx))
		return ANSWER(disp_ch_dma_access(0, c));
	return ch && ANSWER(disp_ch_access(ch, c));
}
EXPORT_SYMBOL(MHAL_DISP_SetRegAccessConfig);

/* a layer's or a port's handle is taken and sends nothing */
static bool reg_nothing(void *ctx)
{
	struct disp_port_ref ref;

	return core_layer_of(ctx) || core_port_of(ctx, &ref);
}

u8 MHAL_DISP_SetRegFlipConfig(void *ctx, MHAL_DISP_RegFlipConfig_t *c)
{
	struct disp_dev *d = core_dev_of(ctx);

	/* an unbound DMA's flip still sends its batch; device 0 stands in as the source it polls */
	if (core_is_dma(ctx))
		return ANSWER(disp_ch_dma_flip(0, disp_dma0.src_dev < 0 ? 0 : disp_dma0.src_dev,
							   disp_dma0.attr.out_h, c));
	if (reg_nothing(ctx))
		return 1;
	return d && ANSWER(disp_ch_flip(disp_ch(d->id), d->id, d->intf, c));
}
EXPORT_SYMBOL(MHAL_DISP_SetRegFlipConfig);

u8 MHAL_DISP_SetRegWaitDoneConfig(void *ctx, MHAL_DISP_RegWaitDoneConfig_t *c)
{
	struct disp_dev *d = core_dev_of(ctx);

	if (core_is_dma(ctx))
		return ANSWER(disp_ch_dma_waitdone(0));
	if (reg_nothing(ctx))
		return 1;
	return d && ANSWER(disp_ch_waitdone(disp_ch(d->id), d->id, d->intf, c));
}
EXPORT_SYMBOL(MHAL_DISP_SetRegWaitDoneConfig);

u8 MHAL_DISP_SetCmdqInterface(u32 dev, MHAL_DISP_CmdqInfConfig_t *c)
{
	return ANSWER(disp_ch_set_iface(dev, c));
}
EXPORT_SYMBOL(MHAL_DISP_SetCmdqInterface);
