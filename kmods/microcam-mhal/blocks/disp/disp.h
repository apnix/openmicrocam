/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP of microcam-mhal (YIZHAN 4K microscope camera, SigmaStar SSC8836 / Mercury6): the contract between its seven
 * parts — core, regpath, output, mop, picture, irq, dma — each in blocks/disp/<part>/.
 *
 * Frozen: a part that finds it short says so in the team journal; the lead changes this file, a part does not.
 * Rules:
 *  1. A fact that more than one part reads is written by core only, stored in the model below before core calls a
 *     part. A part's own state lives inside the part, indexed by the hardware unit, never off a handle.
 *  2. A part calls no other part, except: every part writes through regpath; regpath and output call the mop hooks;
 *     irq reports a VDE fall to regpath (disp_ch_vde_fall).
 *  3. Every register write goes through regpath, the direct ones too.
 *  4. A part's entry returns its verdict: 0 OK, 1 CFGERR, 2 NOTSUP; core reports OK as the export's 1, the others as 0.
 *     A check that fails returns before any write; a partial store before a refusal (DeviceSetConfig with GOPBLENDID)
 *     is kept, as stock does.
 *
 * Specification: docs/firmware/components/mhal-disp.md (§ below).
 */
#ifndef MHAL_DISP_H
#define MHAL_DISP_H

#include <linux/types.h>
#include <mhal/cmdq_if.h>
#include "disp_abi.h"

#define DISP_REG(bank, r)	(((u32)(bank) << 8) | ((u32)(r) << 1))	/* RIU byte address, the CMDQ form */
enum disp_rc { DISP_OK, DISP_CFGERR, DISP_NOTSUP };

#define DISP_DEVS	2
#define DISP_LAYERS	4
#define DISP_PORTS	17		/* per layer: 16 on layers 0 / 2, 1 on layers 1 / 3 */

/* ---- core: the model, written by core only ---- */
struct disp_timing {		/* §7.1 entry; id = HAL timing id (§2.2) */
	u32 id;
	u16 fps;
	u16 htot, hact, hst, hsw, hbp;		/* pixels */
	u16 vtot, vact, vst, vsw, vbp;		/* lines */
	u16 ssc_span, ssc_step;
	u32 us_sync, us_bporch, us_active, us_fporch;	/* a frame's vertical zones in µs */
};
struct disp_dev {
	u8 id;				/* 0 / 1 */
	bool open;			/* DeviceCreateInstance .. DestroyInstance */
	u32 intf;			/* accepted interface mask */
	struct disp_timing t;		/* accepted timing */
	u8 nlayers;			/* bound layers */
	u8 layers[DISP_LAYERS];		/* their ids, in bind order */
};
extern struct disp_dev disp_devs[DISP_DEVS];

/* §6.3: per device, lives without an instance; colour id 1 at start. Core stores it by the flags, partial
 * stores before a refusal included. */
extern MHAL_DISP_DeviceConfig_t disp_cfg[DISP_DEVS];

struct disp_dma {		/* the write-back DMA, §14 */
	bool open;
	s8 src_dev, dst_dev;		/* bound devices, -1 none */
	MHAL_DISP_DmaAttrConfig_t attr;	/* attr.out_h: the line count the DMA flip polls for (1158:4D) */
	MHAL_DISP_DmaBufferAttrConfig_t buf;
};
extern struct disp_dma disp_dma0;

extern u32 disp_dbgmg;		/* sysfs dbgmg / DbgLevel mask; bit 0x200 = the register-shadow prints (regpath) */
#define DISP_WORDS	6
unsigned disp_cut_words(const char *buf, char **w);	/* a sysfs text's words, core/model.c */

/* ---- regpath: the three channels (0 device 0, 1 device 1, 2 write-back DMA), the register shadow (§5.1, kept:
 * its prints under disp_dbgmg 0x200 are behaviour), batches, the flip and wait-done handshakes (§5) ---- */
struct disp_ch;
struct device_node;
struct disp_ch *disp_ch(unsigned id);				/* NULL when not open */
int  disp_ch_open(unsigned id);					/* §6.1 GetInfo, §14 bind */
int  disp_ch_close(unsigned id);
bool disp_ch_is_cmdq(const struct disp_ch *ch);
void disp_ch_unmask(struct disp_ch *ch);	/* 1150:41 := 0xfffd (1160:41), at once */
void disp_w16(struct disp_ch *ch, u32 reg, u16 val, u16 mask);	/* batch in CMDQ mode, now in CPU mode */
void disp_w8(struct disp_ch *ch, u32 reg, u8 val, u8 mask);
void disp_w16_cmdq_now(struct disp_ch *ch, u32 reg, u16 val, u16 mask);	/* one CMDQ write now, else CPU */
void disp_w16_now(u32 reg, u16 val, u16 mask);			/* RIU now, any mode; the shadow updated (its prints under 0x200) */
void disp_w16_raw(u32 reg, u16 val, u16 mask);			/* RIU now, no shadow */
void disp_w8_raw(u32 reg, u8 val, u8 mask);
u16  disp_r16(u32 reg);
int  disp_kick(struct disp_ch *ch);
void disp_mark_delay(struct disp_ch *ch, u32 units);		/* records in the batch, CMDQ mode */
void disp_mark_poll(struct disp_ch *ch, u32 reg, u16 val, u16 mask, u32 ns, bool eq);
void disp_mark_frame(struct disp_ch *ch);
void disp_delay(struct disp_ch *ch, u32 units);			/* §5.3 AddDelayCmd */
void disp_wait_event(struct disp_ch *ch);			/* §5.3 AddWaitCmd: event 0x1f / 0x20 */
int  disp_poll(struct disp_ch *ch, u32 reg, u16 val, u16 mask, u32 ns, bool eq);
void disp_frames(struct disp_ch *ch, unsigned n);		/* §5.3: n frame ends, each event cleared after it; CPU: a sleep */
int  disp_ch_access(struct disp_ch *ch, const MHAL_DISP_RegAccessConfig_t *c);
int  disp_ch_flip(struct disp_ch *ch, u8 dev, u32 intf, const MHAL_DISP_RegFlipConfig_t *c);
int  disp_ch_waitdone(struct disp_ch *ch, u8 dev, u32 intf, const MHAL_DISP_RegWaitDoneConfig_t *c);
/* §5.4 DMA context, by the DMA's id: DMA 0 has channel 2; any other DMA has none, and each lookup says so */
int  disp_ch_open_dma(u32 dma);					/* DmaCreateInstance; CFGERR: no channel */
void disp_ch_close_dma(u32 dma);
struct disp_ch *disp_ch_of_dma(u32 dma);			/* NULL: no channel (a DMA past 0 is logged) */
bool disp_ch_is_dma(const struct disp_ch *ch);
int  disp_ch_dma_access(u32 dma, const MHAL_DISP_RegAccessConfig_t *c);
int  disp_ch_dma_waitdone(u32 dma);
/* the DMA's own channel kicks, the source device's registers are polled */
int  disp_ch_dma_flip(u32 dma, u8 src_dev, u16 out_h, const MHAL_DISP_RegFlipConfig_t *c);
int  disp_ch_set_iface(u32 dev, const MHAL_DISP_CmdqInfConfig_t *c);
void disp_ch_mcu_reset(u8 dev);					/* §6.1 deinit of an MCU device */
/* the flip / wait-done / sync counts: regpath owns them; dbgmg reads them consistently */
struct disp_ch_counts { u16 flip, waitdone, sync; u8 sync_on; };
void disp_ch_counts(unsigned id, struct disp_ch_counts *out);
void disp_ch_vde_fall(unsigned id);	/* from the time-zone IRQ (§9.4), may not sleep: SyncCnt++ when on */

/* ---- output ---- */
int  disp_out_module_clk_on(void);		/* module init: DrvDispIfClkOn */
void disp_out_module_clk_off(void);		/* module exit */
void disp_out_module_init(void);		/* §10.1 CLK_INIT */
int  disp_out_clk_on(struct disp_dev *d);	/* §10.1: DT clocks, else the HAL path */
int  disp_out_clk_off(struct disp_dev *d);
/* §6.1: GP control off, MACE source and DAC down at once, reset release, frame and window colours, the factory
 * DAC trim read once */
void disp_out_dev_open(struct disp_dev *d);
int  disp_out_dev_close(struct disp_dev *d);	/* §6.1 deinit Set: resets, before the clocks and the channel */
int  disp_out_enable(struct disp_dev *d, bool on);
int  disp_out_bgcolor(struct disp_dev *d, u32 bgr);
int  disp_out_intf(struct disp_dev *d);		/* §7.2 Set, from d->intf */
int  out_timing_check(u32 intf, u32 id);			/* §7.3: does the output have a timing column? */
int  disp_out_timing(struct disp_dev *d, bool pk_sram);	/* §7.3 steps 1–6, from d->t; pk_sram: disp_pic_pk_sram() */
int  disp_out_cfg(u8 dev, u32 set_bits);	/* §6.3 Set, from disp_cfg[dev]; no instance needed */
void disp_out_merge_odclk(struct disp_dev *d, bool on);
void disp_out_dac_trim(int delta);		/* §12.6, after the VGA param: delta = (s16)gain − 50 */
ssize_t disp_out_clk_show(char *buf);
ssize_t disp_out_clk_store(const char *buf, size_t n);
ssize_t disp_out_turndrv_show(char *buf);
ssize_t disp_out_turndrv_store(const char *buf, size_t n);

/* ---- mop: core resolves port → layer → device → channel and passes them; ch is NULL when the layer is not
 * bound, and mop does then what the vendor does ---- */
struct disp_port_ref { struct disp_ch *ch; u8 dev, layer, port; };
int  disp_mop_layer_attr(struct disp_ch *ch, u8 dev, u8 layer, const MHAL_DISP_VideoLayerAttr_t *a);
int  disp_mop_layer_fired(struct disp_ch *ch, u8 layer);
/* after each successful VideoLayerBind: merge and the automatic window size from d's current binds (§3.3);
 * UnBind has no hardware half */
void disp_mop_bind(struct disp_ch *ch, const struct disp_dev *d);
int  disp_mop_port_open(const struct disp_port_ref *p);		/* §11.2 INPUTPORT_INIT */
void disp_mop_port_close(const struct disp_port_ref *p);
int  disp_mop_port_enable(const struct disp_port_ref *p, bool on);
int  disp_mop_port_attr(const struct disp_port_ref *p, const MHAL_DISP_InputPortAttr_t *a);
int  disp_mop_port_show(const struct disp_port_ref *p, bool show);
int  disp_mop_port_batch(struct disp_ch *ch, u8 layer, bool begin);
int  disp_mop_port_flip(const struct disp_port_ref *p, const MHAL_DISP_VideoFrameData_t *f);
int  disp_mop_port_rotate(const struct disp_port_ref *p, const MHAL_DISP_RotateConfig_t *r);
int  disp_mop_port_crop(const struct disp_port_ref *p, const MHAL_DISP_VidWinRect_t *c);
int  disp_mop_port_ring(const struct disp_port_ref *p, const MHAL_DISP_RingBufferAttr_t *r);
int  disp_mop_port_imi(const struct disp_port_ref *p, u32 addr);
void disp_mop_latch(struct disp_ch *ch, u8 dev);		/* hook: §5.4 flip post-act double-buffer strobe */
void disp_mop_force_write(struct disp_ch *ch, u8 dev, bool on);	/* hook: §5.4 REG_ACCESS */
void disp_mop_hold(struct disp_ch *ch, u8 dev, bool on);	/* hook: §6.3 RSTMOP */

/* ---- picture ---- */
/* §6.1: luma / contrast / hue / saturation := 50, the engines, the CSC default, PQ or HDTV */
void disp_pic_dev_open(struct disp_dev *d);
int  disp_pic_param_set(struct disp_dev *d, unsigned kind, const void *p);	/* HDMI / VGA / LCD / CVBS */
int  disp_pic_param_get(struct disp_dev *d, unsigned kind, void *p);
enum { DISP_PARAM_HDMI, DISP_PARAM_VGA, DISP_PARAM_LCD, DISP_PARAM_CVBS };
int  disp_pic_colortemp(struct disp_dev *d, const MHAL_DISP_ColorTemp_t *c);
int  disp_pic_gamma(struct disp_dev *d, const MHAL_DISP_GammaParam_t *g);
int  disp_pic_pq(struct disp_dev *d, const MHAL_DISP_PqConfig_t *c);	/* d may be NULL: §13.1 */
void disp_pic_timing(struct disp_dev *d);	/* §7.3 step 7 */
bool disp_pic_pk_sram(void);			/* §7.3: the peaking SRAM enable the last PQ table load left */
ssize_t disp_pic_pq_show(char *buf);
ssize_t disp_pic_pq_store(const char *buf, size_t n);

/* ---- irq: src = which slot family; virq is the Linux IRQ number the caller passes (checked against the slot),
 * type / flag / mask are event bits (§9.2). The flag and clear entries run in mi_disp's ISR: no sleep. ---- */
enum { DISP_IRQ_DEV, DISP_IRQ_DMA, DISP_IRQ_LCD, DISP_IRQ_DEV_BYID };	/* BYID: GetDevIrqById, its own prints */
int  disp_irq_probe(struct device_node *np);	/* §9.1 slots */
int  disp_irq_dev_open(struct disp_dev *d);	/* §9.4 time-zone ISR; after the device is current */
int  disp_irq_dev_close(struct disp_dev *d);
int  disp_irq_get(unsigned src, u8 dev, u32 *virq);
int  disp_irq_enable(unsigned src, u8 dev, u32 virq, bool on);
int  disp_irq_flag(unsigned src, u8 dev, MHAL_DISP_IrqFlag_t *f);
int  disp_irq_clear(unsigned src, u8 dev, const MHAL_DISP_IrqFlag_t *f);
int  disp_irq_timezone(struct disp_dev *d, MHAL_DISP_TimeZone_t *z);
int  disp_irq_timezone_cfg(struct disp_dev *d, const MHAL_DISP_TimeZoneConfig_t *c);

/* ---- dma: core passes the model disp_dma0; dma asks regpath for the DMA's channel at each setting ---- */
int  disp_dma_create(u32 id);			/* DmaCreateInstance: the DMA's id and channel, before any other dma call */
int  disp_dma_bind(const struct disp_dma *m);
int  disp_dma_unbind(const struct disp_dma *m);
int  disp_dma_attr(const struct disp_dma *m);
int  disp_dma_buffer(const struct disp_dma *m);	/* also unbound: dma refuses */
int  disp_dma_attach(u8 src_dev, u8 dst_dev, bool on);
int  disp_dma_destroy(void);			/* DmaDestoryInstance: the DMA clock off, its channel closed */

/*
 * Sequences core calls (§4.3 of the design):
 *  DeviceCreateInstance: record → disp_out_clk_on → disp_ch_open → disp_ch_unmask → disp_out_dev_open →
 *    disp_pic_dev_open → disp_irq_dev_open (its result not taken): clocks, the channel, the device's interrupts
 *    unmasked, the output, the picture engines, the interrupt line. A refusal of the clocks or the channel ends the
 *    export with 0 and leaves the handle published.
 *  DeviceDestroyInstance: disp_irq_dev_close → disp_out_dev_close → disp_out_clk_off → disp_ch_close
 *    (+ disp_ch_mcu_reset for MCU); each failure ends the export with 0.
 *  DeviceSetOutputTiming: lookup / USER build, out_timing_check, store → disp_pic_pk_sram → disp_out_timing →
 *    disp_pic_timing.
 *  DeviceAddOutInterface: check, store → disp_out_intf.  DeviceSetConfig: store by the flags → disp_out_cfg.
 *  VideoLayerBind: bind → disp_mop_bind → when nlayers > 2, disp_out_merge_odclk.  UnBind: unbind only.
 *  InputPortCreate / Destroy: object → disp_mop_port_open / _close.
 *  DeviceSetVgaParam: disp_pic_param_set → disp_out_dac_trim.
 *  Module init (§10.3): mdisp and its sysfs → DT node → disp_irq_probe → disp_out_module_clk_on;
 *  module exit: disp_out_module_clk_off.
 */

#endif
