/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP of microcam-mhal (YIZHAN 4K microscope camera, SigmaStar SSC8836 / Mercury6): the interface its callers
 * (mi_disp, fbdev) see — the 80 exports and the structures they pass, as this build lays them out on ARM32.
 * Every MHAL_DISP_* returns 1 on success, 0 on failure.
 *
 * Specification: docs/firmware/components/mhal-disp.md §2. Layouts are checked at build time below; a size
 * marked [I] is not yet confirmed against the vendor's reads and is checked by the core part's test.
 */
#ifndef MHAL_DISP_ABI_H
#define MHAL_DISP_ABI_H

#include <linux/types.h>
#include <linux/stddef.h>

struct cq_iface;

typedef struct {			/* the caller's memory callbacks: stored at allocation, never called (§3.1) */
	int (*alloc)(const char *owner, u32 size, u64 *phy);
	int (*free)(u64 phy);
} MHAL_DISP_AllocPhyMem_t;

typedef struct {			/* the vendor reads up to the u32 at +0x24 */
	u8 sync_mode, interlace, fb_interlace, rsv0;
	u16 vstart, vact, vbb, vfb, hstart, hact, hbb, hfb, hmid, bvact, bvbb, bvfb, hpw, vpw;
	u8 idv, ihs, ivs, rsv1;
	u32 rate;
} MHAL_DISP_SyncInfo_t;

typedef struct {
	u32 timing;			/* MHAL_DISP_DeviceTiming_e: 0..0x26 (0x26 USER), §2.2 */
	MHAL_DISP_SyncInfo_t *sync;	/* read for USER only */
} MHAL_DISP_DeviceTimingInfo_t;

typedef struct { u16 x, y, w, h; } MHAL_DISP_VidWinRect_t;

typedef struct {
	MHAL_DISP_VidWinRect_t win;
	u32 width, height, pixfmt;
} MHAL_DISP_VideoLayerAttr_t;

typedef struct {
	MHAL_DISP_VidWinRect_t win;
	u16 src_w, src_h;
} MHAL_DISP_InputPortAttr_t;

typedef struct {
	u32 pixfmt, compress, tile, rsv0;
	u64 phy[3];			/* +0x10 */
	u32 stride[3];			/* +0x28 */
	u32 rsv1;
} MHAL_DISP_VideoFrameData_t;

typedef struct { u32 rotate; } MHAL_DISP_RotateConfig_t;

typedef struct {			/* the port container's copy, §3.5 +0x60 */
	u8 enable;
	u16 height, start_line;
	u32 access;
} MHAL_DISP_RingBufferAttr_t;

typedef struct { u32 matrix, luma, contrast, hue, saturation; } MHAL_DISP_Csc_t;
typedef struct { MHAL_DISP_Csc_t csc; u32 sharpness; } MHAL_DISP_HdmiParam_t;
typedef struct { MHAL_DISP_Csc_t csc; u32 gain, sharpness; } MHAL_DISP_VgaParam_t;
typedef struct { MHAL_DISP_Csc_t csc; u32 sharpness; } MHAL_DISP_LcdParam_t;
typedef struct { u8 enable; } MHAL_DISP_CvbsParam_t;		/* one byte in this build */

typedef struct {
	u8 enable;
	u16 entries;			/* 0x21 entries per color */
	u8 *r, *g, *b;
} MHAL_DISP_GammaParam_t;

typedef struct { u16 r_off, g_off, b_off, r, g, b; } MHAL_DISP_ColorTemp_t;

typedef struct {
	u16 htotal, vtotal, hde_start, vde_start, width, height;
	u8 interlace, yuv;
} MHAL_DISP_DisplayInfo_t;

typedef struct {
	u32 set;			/* bit 0 BOOTLOGO … 11 RSTFPLL, §2.2 */
	u8 bootlogo, color_id, gop_blend_id, pattern;
	u8 rst_mop, rst_disp, rst_dac, rst_hdmitx, rst_lcd, rst_dac_aff, rst_dac_syn, rst_fpll;
} MHAL_DISP_DeviceConfig_t;

typedef struct { u32 type; } MHAL_DISP_TimeZone_t;
typedef struct { u16 invalid_area[5]; } MHAL_DISP_TimeZoneConfig_t;

typedef struct { u32 type; struct cq_iface *cmdq; } MHAL_DISP_RegAccessConfig_t;	/* 0 CPU, 1 CMDQ */
typedef struct { u8 enable; struct cq_iface *cmdq; } MHAL_DISP_RegFlipConfig_t;
typedef struct { u32 wait_type; struct cq_iface *cmdq; } MHAL_DISP_RegWaitDoneConfig_t;
typedef struct { struct cq_iface *cmdq; } MHAL_DISP_CmdqInfConfig_t;			/* [I] */

typedef struct { u32 mask, flag; } MHAL_DISP_IrqFlag_t;	/* mask: the types asked; flag: those set */
typedef struct { void *src, *dst; } MHAL_DISP_DmaBindConfig_t;

typedef struct {
	u32 in_type, in_pixfmt, in_compress;
	u16 in_w, in_h;
	u32 out_access, out_mode, out_pixfmt, out_compress;
	u16 out_w, out_h;
} MHAL_DISP_DmaAttrConfig_t;

typedef struct {
	u8 enable;
	u64 phy[3];			/* +0x08 */
	u32 stride[3];			/* +0x20 */
	u16 ring_height, ring_start, frame_idx;	/* +0x2c */
} MHAL_DISP_DmaBufferAttrConfig_t;

typedef struct { u32 flags, size; void *data; } MHAL_DISP_PqConfig_t;

typedef struct {
	u8 panel[0x68];			/* the packed panel description; read by core only */
	u32 timing;			/* +0x68 */
	u32 output_dev;			/* +0x6c */
	u8 valid;			/* +0x70 */
} MHAL_DISP_PanelConfig_t;

/* the layouts, checked at every build */
_Static_assert(!(sizeof(MHAL_DISP_SyncInfo_t) != 0x28), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_VideoLayerAttr_t) != 0x14), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_InputPortAttr_t) != 0xc), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_VideoFrameData_t) != 0x38), "DISP ABI layout");
_Static_assert(!(offsetof(MHAL_DISP_VideoFrameData_t, stride) != 0x28), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_RingBufferAttr_t) != 0xc), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_HdmiParam_t) != 0x18), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_VgaParam_t) != 0x1c), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_GammaParam_t) != 0x10), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_ColorTemp_t) != 0xc), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_DisplayInfo_t) != 0xe), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_DeviceConfig_t) != 0x10), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_DmaAttrConfig_t) != 0x24), "DISP ABI layout");
_Static_assert(!(offsetof(MHAL_DISP_DmaBufferAttrConfig_t, frame_idx) != 0x30), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_DmaBufferAttrConfig_t) != 0x38), "DISP ABI layout");
_Static_assert(!(sizeof(MHAL_DISP_PanelConfig_t) != 0x74), "DISP ABI layout");

/* ---- the 80 exports; a handle is the address of core's object for it (core/core.h). The layer's, port's and DMA's
 * in name order ---- */
u8 MHAL_DISP_InitPanelConfig(MHAL_DISP_PanelConfig_t *cfg, u8 n);
u8 MHAL_DISP_InitMmapConfig(u32 type, void *info);
u8 MHAL_DISP_DbgLevel(void *level);				/* points to the u32 mask */

u8 MHAL_DISP_DeviceCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, u32 dev, void **ctx);
u8 MHAL_DISP_DeviceDestroyInstance(void *ctx);
u8 MHAL_DISP_DeviceGetInstance(u32 dev, void **ctx);
u8 MHAL_DISP_DeviceGetHwCount(u32 *n);
u8 MHAL_DISP_DeviceEnable(void *ctx, u8 on);
u8 MHAL_DISP_DeviceSetBackGroundColor(void *ctx, u32 bgr);
u8 MHAL_DISP_DeviceAddOutInterface(void *ctx, u32 intf);
u8 MHAL_DISP_DeviceSetOutputTiming(void *ctx, u32 intf, MHAL_DISP_DeviceTimingInfo_t *t);
u8 MHAL_DISP_DeviceGetDisplayInfo(void *ctx, MHAL_DISP_DisplayInfo_t *info);
u8 MHAL_DISP_DeviceSetVgaParam(void *ctx, MHAL_DISP_VgaParam_t *p);
u8 MHAL_DISP_DeviceGetVgaParam(void *ctx, MHAL_DISP_VgaParam_t *p);
u8 MHAL_DISP_DeviceSetHdmiParam(void *ctx, MHAL_DISP_HdmiParam_t *p);
u8 MHAL_DISP_DeviceGetHdmiParam(void *ctx, MHAL_DISP_HdmiParam_t *p);
u8 MHAL_DISP_DeviceSetLcdParam(void *ctx, MHAL_DISP_LcdParam_t *p);
u8 MHAL_DISP_DeviceGetLcdParam(void *ctx, MHAL_DISP_LcdParam_t *p);
u8 MHAL_DISP_DeviceSetCvbsParam(void *ctx, MHAL_DISP_CvbsParam_t *p);
u8 MHAL_DISP_DeviceSetColorTempeture(void *ctx, MHAL_DISP_ColorTemp_t *c);
u8 MHAL_DISP_DeviceSetGammaParam(void *ctx, MHAL_DISP_GammaParam_t *g);
u8 MHAL_DISP_DeviceSetTimeZoneConfig(void *ctx, MHAL_DISP_TimeZoneConfig_t *c);
u8 MHAL_DISP_DeviceGetTimeZone(void *ctx, MHAL_DISP_TimeZone_t *z);
u8 MHAL_DISP_DeviceSetPqConfig(void *ctx, MHAL_DISP_PqConfig_t *pq);	/* ctx may be NULL, §13.1 */
u8 MHAL_DISP_DeviceSetConfig(u32 dev, MHAL_DISP_DeviceConfig_t *cfg);	/* no instance needed */
u8 MHAL_DISP_DeviceGetConfig(u32 dev, MHAL_DISP_DeviceConfig_t *cfg);
u8 MHAL_DISP_DeviceAttach(void *src_ctx, void *dst_ctx);
u8 MHAL_DISP_DeviceDetach(void *src_ctx, void *dst_ctx);

u8 MHAL_DISP_VideoLayerBind(void *layer_ctx, void *dev_ctx);
u8 MHAL_DISP_VideoLayerCheckBufferFired(void *ctx);
u8 MHAL_DISP_VideoLayerCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, u32 layer, void **ctx);
u8 MHAL_DISP_VideoLayerDestoryInstance(void *ctx);
u8 MHAL_DISP_VideoLayerEnable(void *ctx, u8 on);
u8 MHAL_DISP_VideoLayerGetHwCount(u32 *n);
u8 MHAL_DISP_VideoLayerSetAttr(void *ctx, MHAL_DISP_VideoLayerAttr_t *a);
u8 MHAL_DISP_VideoLayerUnBind(void *layer_ctx, void *dev_ctx);

u8 MHAL_DISP_InputPortAttrBegin(void *layer_ctx);
u8 MHAL_DISP_InputPortAttrEnd(void *layer_ctx);
u8 MHAL_DISP_InputPortCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, void *layer_ctx, u32 port, void **ctx);
u8 MHAL_DISP_InputPortDestroyInstance(void *ctx);
u8 MHAL_DISP_InputPortEnable(void *ctx, u8 on);
u8 MHAL_DISP_InputPortFlip(void *ctx, MHAL_DISP_VideoFrameData_t *f);
u8 MHAL_DISP_InputPortGetHwCount(u32 layer, u32 *n);
u8 MHAL_DISP_InputPortHide(void *ctx);
u8 MHAL_DISP_InputPortRotate(void *ctx, MHAL_DISP_RotateConfig_t *r);
u8 MHAL_DISP_InputPortSetAttr(void *ctx, MHAL_DISP_InputPortAttr_t *a);
u8 MHAL_DISP_InputPortSetCropAttr(void *ctx, MHAL_DISP_VidWinRect_t *c);
u8 MHAL_DISP_InputPortSetImiAddr(void *ctx, u32 addr);
u8 MHAL_DISP_InputPortSetRingBuffAttr(void *ctx, MHAL_DISP_RingBufferAttr_t *r);
u8 MHAL_DISP_InputPortShow(void *ctx);

u8 MHAL_DISP_DmaBind(void *ctx, MHAL_DISP_DmaBindConfig_t *b);
u8 MHAL_DISP_DmaCreateInstance(MHAL_DISP_AllocPhyMem_t *mem, u32 dma, void **ctx);
u8 MHAL_DISP_DmaDestoryInstance(void *ctx);
u8 MHAL_DISP_DmaSetAttr(void *ctx, MHAL_DISP_DmaAttrConfig_t *a);
u8 MHAL_DISP_DmaSetBufferAttr(void *ctx, MHAL_DISP_DmaBufferAttrConfig_t *b);
u8 MHAL_DISP_DmaUnBind(void *ctx, MHAL_DISP_DmaBindConfig_t *b);

/* IRQ: irq is the Linux IRQ number, checked against the slot; flag / mask are event bits (§9.2) */
u8 MHAL_DISP_GetDevIrq(void *ctx, u32 *irq);
u8 MHAL_DISP_GetDevIrqById(u32 dev, u32 *irq);
u8 MHAL_DISP_EnableDevIrq(void *ctx, u32 irq, u8 on);
u8 MHAL_DISP_GetDevIrqFlag(void *ctx, MHAL_DISP_IrqFlag_t *f);
u8 MHAL_DISP_ClearDevInterrupt(void *ctx, MHAL_DISP_IrqFlag_t *f);
u8 MHAL_DISP_GetLcdIrq(void *ctx, u32 *irq);
u8 MHAL_DISP_EnableLcdIrq(void *ctx, u32 irq, u8 on);
u8 MHAL_DISP_GetLcdIrqFlag(void *ctx, MHAL_DISP_IrqFlag_t *f);
u8 MHAL_DISP_ClearLcdInterrupt(void *ctx, MHAL_DISP_IrqFlag_t *f);
u8 MHAL_DISP_GetDmaIrq(void *ctx, u32 *irq);
u8 MHAL_DISP_EnableDmaIrq(void *ctx, u32 irq, u8 on);
u8 MHAL_DISP_GetDmaIrqFlag(void *ctx, MHAL_DISP_IrqFlag_t *f);
u8 MHAL_DISP_ClearDmaInterrupt(void *ctx, MHAL_DISP_IrqFlag_t *f);

u8 MHAL_DISP_SetRegAccessConfig(void *ctx, MHAL_DISP_RegAccessConfig_t *c);
u8 MHAL_DISP_SetRegFlipConfig(void *ctx, MHAL_DISP_RegFlipConfig_t *c);
u8 MHAL_DISP_SetRegWaitDoneConfig(void *ctx, MHAL_DISP_RegWaitDoneConfig_t *c);
u8 MHAL_DISP_SetCmdqInterface(u32 dev, MHAL_DISP_CmdqInfConfig_t *c);

/* the OS helpers: thin CamOs wrappers no module imports; task = {s32 state; thread handle}. [I] the
 * argument shapes of GetSystemTime / GetSystemTimeStamp / MemAlloc / MsSleep: core checks them against the
 * vendor's run (CreateTask: CamOsThreadCreate(task + 4, {prio 0x32, stack arg4}, entry, arg), woken when start). */
u8 DrvDispOsCreateTask(void *task, void *entry, void *arg, void *name, u8 start);
u8 DrvDispOsDestroyTask(void *task);
u32 DrvDispOsGetSystemTime(void);
u64 DrvDispOsGetSystemTimeStamp(void);
void *DrvDispOsMemAlloc(u32 size);
void DrvDispOsMemRelease(void *p);
void DrvDispOsMsSleep(u32 ms);

#endif
