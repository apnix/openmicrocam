/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * GE (2D graphics engine) block of microcam-mhal for the YIZHAN 4K microscope camera
 * (SigmaStar SSC8836 / Mercury6): private interface between its four parts.
 *   ge_regs.c  the register file: shadow, write-through, waits, fences, interrupt word
 *   ge_draw.c  the primitives: fill, line, blit, trapezoid blit, oval
 *   ge_api.c   the exported MApi_GFX_* / MApi_GE_* calls and the state they record
 *   ge_glue.c  module hooks, device, sysfs geclk, clocks, interrupt number
 * Specification: docs/firmware/components/gfx-ge.md §4.
 */
#ifndef MHAL_GE_H
#define MHAL_GE_H

#include <linux/types.h>
#include <linux/mutex.h>

/* ---- register numbers (16-bit words of RIU bank 0x1409) ---- */
#define GE_BANK			0x1409U
#define GE_NREGS		0x80U

enum ge_reg {
	R_EN = 0x00, R_CFG = 0x01, R_DBG = 0x02, R_TH = 0x03, R_VQ_USED = 0x04, R_VQ_USED_HI = 0x05,
	R_STAT = 0x07, R_PROT0 = 0x08,
	R_ROP = 0x10, R_BLEND = 0x11, R_ALPHA = 0x12, R_AKONST = 0x13,
	R_SKEY_HI_L = 0x14, R_SKEY_HI_H = 0x15, R_SKEY_LO_L = 0x16, R_SKEY_LO_H = 0x17,
	R_DKEY_HI_L = 0x18, R_DKEY_HI_H = 0x19, R_DKEY_LO_L = 0x1a, R_DKEY_LO_H = 0x1b,
	R_KEYOP = 0x1c, R_IRQCTL = 0x1e, R_YUV = 0x1f,
	R_SRC_LO = 0x20, R_SRC_HI = 0x21,
	R_DST_LO = 0x26, R_DST_HI = 0x27, R_VQ_LO = 0x28, R_VQ_HI = 0x29, R_VQ_SIZE = 0x2a,
	R_DFB_FLAGS = 0x2b, R_KONST_RG = 0x2c, R_CLUT_LO = 0x2d, R_CLUT_HI = 0x2e, R_CLUT_SEL = 0x2f,
	R_SRC_PITCH = 0x30, R_TAG = 0x32, R_DST_PITCH = 0x33, R_FMT = 0x34, R_INTENS0 = 0x35,
	R_CLIP_L = 0x55, R_CLIP_R = 0x56, R_CLIP_T = 0x57, R_CLIP_B = 0x58, R_ROT = 0x59,
	R_SCK_LO = 0x5c, R_SCK_HI = 0x5d, R_PHASE_X = 0x5e, R_PHASE_Y = 0x5f,
	R_CMD = 0x60, R_LDELTA = 0x61, R_LSTYLE = 0x62, R_LLEN = 0x63, R_STEP_X = 0x64, R_STEP_Y = 0x65,
	R_ITALIC_OFS = 0x66, R_ITALIC_D = 0x67,
	R_X0 = 0x68, R_Y0 = 0x69, R_X1 = 0x6a, R_Y1 = 0x6b, R_X2 = 0x6c, R_Y2 = 0x6d, R_SRC_W = 0x6e, R_SRC_H = 0x6f,
	R_COLOR_LO = 0x70, R_COLOR_HI = 0x71, R_GRAD = 0x72,	/* 0x72..0x7f: r/g/b dx,dy pairs, then a dx, a dy */
};

/* EN */
#define EN_ENGINE	BIT(0)
#define EN_DITHER	BIT(1)
#define EN_BLEND	BIT(2)
#define EN_SALPHAKEY	BIT(3)
#define EN_DALPHAKEY	BIT(4)
#define EN_ROP		BIT(5)
#define EN_SKEY		BIT(6)
#define EN_DKEY		BIT(7)
#define EN_LINEPAT	BIT(8)
#define EN_DFB		BIT(10)
#define EN_ACMP		BIT(11)
#define EN_SRC_WH	BIT(13)
#define EN_BURST	BIT(14)
#define EN_ONEPIX	BIT(15)
/* CFG */
#define CFG_CMDQ	BIT(0)
#define CFG_VQ		BIT(1)
#define CFG_STRETCH	BIT(4)
#define CFG_ITALIC	BIT(6)
#define CFG_LEN_LIMIT	BIT(7)
#define CFG_PROT0	BIT(10)
#define CFG_SPLIT	BIT(14)
#define CFG_CLKGATE	BIT(15)
/* CMD */
#define CMD_LINE	0x0010U
#define CMD_RECT	0x0030U
#define CMD_BLIT	0x0040U
#define CMD_SRC_XREV	BIT(7)
#define CMD_SRC_YREV	BIT(8)
#define CMD_DST_XREV	BIT(9)
#define CMD_DST_YREV	BIT(10)
#define CMD_LINE_GRAD	BIT(11)
#define CMD_GRAD_H	BIT(12)
#define CMD_GRAD_V	BIT(13)
#define CMD_NEAREST	BIT(14)
#define CMD_CLAMP	BIT(15)

/* ---- how a primitive draws: chosen by the API, read by the primitives ---- */
#define F_GRAD_X	BIT(0)		/* colour gradient along x / y (fill), along the line */
#define F_GRAD_Y	BIT(1)
#define F_LINE_GRAD	BIT(2)
#define F_STRETCH	BIT(3)		/* scale the source to the target */
#define F_OWN_STEPS	BIT(4)		/* the caller gives the scale steps */
#define F_NEAREST	BIT(5)		/* nearest source pixel, not the filter */
#define F_OVERLAP	BIT(6)		/* source and target may share pixels: walk so the copy does not eat itself */
#define F_ITALIC	BIT(7)
#define F_SRC_MIRROR_X	BIT(8)
#define F_SRC_MIRROR_Y	BIT(9)
#define F_DST_MIRROR_X	BIT(10)
#define F_DST_MIRROR_Y	BIT(11)
#define F_ROT_SHIFT	12		/* quarter turns, 0..3 */
#define F_ROT_MASK	(3U << F_ROT_SHIFT)
#define F_TRAP_X	BIT(14)		/* the target is a trapezoid with horizontal / vertical parallel edges */
#define F_TRAP_Y	BIT(15)

/* ---- what a primitive answers; only GE_OK is success ---- */
enum ge_res {
	GE_OK, GE_NOTHING_DRAWN, GE_BAD_PARAM, GE_BAD_FORMAT, GE_BAD_ADDR, GE_BAD_PITCH, GE_BAD_STRETCH,
	GE_BAD_OVERLAP, GE_BAD_ITALIC, GE_UNSUPPORTED,
};

/* ---- geometry the primitives take ---- */
struct ge_box {
	u16 x, y, w, h;
};

struct ge_trap {		/* a trapezoid: two parallel edges, their start and their lengths */
	u16 x0, y0, x1, y1, len0, len1;
};

struct ge_steps {		/* fixed-point source step and start phase per axis */
	u32 phase_x, phase_y, step_x, step_y;
};

struct ge_oval {
	struct ge_box box;
	u32 fmt;
	u32 argb;
	u32 line_w;
};

/* ---- the engine and driver state ---- */
struct ge_dev {
	u16 shadow[GE_NREGS];		/* last value written to each register */
	u16 fence;			/* last fence value handed out; never 0 */
	bool up;			/* the driver was initialised (GetConfig answers) */
	u32 vq_bytes;
	u64 vq_phys;
	u8 cfg_hk, cfg_compat;
	int depth;			/* nesting of ge_hold() */
	bool lock_ok;
	struct mutex lock;
	bool clamp_scale;		/* clamp too-strong down-scaling instead of failing */
	u16 clip_l, clip_t, clip_r, clip_b;
	u64 src_phys, dst_phys;
	u32 palette[256];
	bool pal_dirty, pal_wanted;
	u32 sem, sem_at_init;
};

extern struct ge_dev ge;
extern u16 ge_scale_coeff;
extern bool ge_irq_masked_once;

/* ge_regs.c */
void ge_write(unsigned int r, u16 v);
u16 ge_read(unsigned int r);
void ge_wait_room(u32 slots);
void ge_wait_idle(void);
void ge_set_bits(unsigned int r, u16 mask, bool on);
u16 ge_next_fence(bool step);
void ge_write_fence(u16 tag);
void ge_irq_enable(void);
void ge_irq_disable(void);
void ge_irq_clear(void);
bool ge_fence_done(u16 tag);
bool ge_wait_fence(u16 tag);
void ge_vq_program(u64 phys, u32 code);
u32 ge_vq_code(u32 bytes);
void ge_engine_reset_state(void);
void ge_engine_init(u32 vq_bytes, u64 vq_phys);
void ge_load_shadow(void);
void ge_load_palette(void);
void ge_hold(void);
void ge_unhold(void);
u32 ge_fixdiv(s16 num, s16 den, u8 int_bits, u8 frac_bits);
u32 ge_fixdiv_scaled(s16 num, s16 den, u8 frac_bits, u16 per_mille);
u32 ge_engine_addr(u64 addr, bool *miu2);
u16 ge_hw_fmt(u32 fmt);
u8 ge_fmt_bytes(u32 fmt, bool is_src);
void ge_one_pixel(bool on);

/* ge_draw.c */
int ge_set_buffer(bool is_src, u32 fmt, u64 addr, u16 pitch);
void ge_set_clip(u16 x, u16 y, u16 w, u16 h);
int ge_fill(const struct ge_box *b, u32 c0, u32 c1, u32 flags);
int ge_line(u16 x0, u16 y0, u16 x1, u16 y1, u32 c0, u32 c1, u32 flags, u32 width);
int ge_blit(const struct ge_box *src, struct ge_box *dst, u32 flags, const struct ge_steps *own);
int ge_trap_blit(const struct ge_box *src, const struct ge_trap *t, u32 flags, const struct ge_steps *own);
int ge_oval_draw(const struct ge_oval *o);

/* ge_glue.c */
void ge_clock_on(u32 rate_hz);
void ge_clock_off(void);
u32 ge_irq_number(void);

/* ge_api.c */
struct gfx_blit;
struct gfx_buf;
struct gfx_config;
struct gfx_fill;
struct gfx_line;
struct gfx_point;
struct gfx_scale;
void MApi_GFX_Init(struct gfx_config *cfg);
void MApi_GE_Exit(void);
u32 MApi_GFX_SetSrcBufferInfo(const struct gfx_buf *b, u32 flags);
u32 MApi_GFX_SetDstBufferInfo(const struct gfx_buf *b, u32 flags);
u32 MApi_GFX_GetBufferInfo(struct gfx_buf *src, struct gfx_buf *dst);
u32 MApi_GFX_SetClip(const struct gfx_point *a, const struct gfx_point *b);
u32 MApi_GFX_GetClip(struct gfx_point *a, struct gfx_point *b);
u32 MApi_GFX_SetSrcColorKey(u8 on, u32 op, u32 fmt, const u32 *from, const u32 *to);
u32 MApi_GFX_SetDstColorKey(u8 on, u32 op, u32 fmt, const u32 *from, const u32 *to);
u32 MApi_GFX_EnableDFBBlending(u8 on);
u32 MApi_GFX_SetDFBBldFlags(u16 flags);
u32 MApi_GFX_SetDFBBldOP(u32 src_op, u32 dst_op);
u32 MApi_GFX_SetDFBBldConstColor(u32 argb);
u32 MApi_GFX_EnableAlphaBlending(u8 on);
u32 MApi_GFX_SetAlphaSrcFrom(u32 from);
u32 MApi_GFX_SetAlphaBlending(u32 factor, u8 konst);
u32 MApi_GFX_SetAlpha(u8 on, u32 factor, u32 from, u8 konst);
u32 MApi_GFX_SetAlphaCmp(u8 on, u32 mode);
u32 MApi_GFX_SetMirror(u8 x, u8 y);
u32 MApi_GFX_SetDstMirror(u8 x, u8 y);
u32 MApi_GFX_SetRotate(u32 angle);
u32 MApi_GFX_SetDC_CSC_FMT(u32 mode, u32 yuv_out, u32 in_range, u32 src_order, u32 dst_order);
u32 MApi_GFX_SetStrBltSckType(u32 type, const u32 *argb);
u32 MApi_GFX_SetDither(u8 on);
u32 MApi_GFX_RectFill(const struct gfx_fill *f);
u32 MApi_GFX_DrawLine(const struct gfx_line *l);
u32 MApi_GFX_BitBlt(const struct gfx_blit *r, u32 draw_flags);
u32 MApi_GFX_BitBltEx(const struct gfx_blit *r, u32 draw_flags, const struct gfx_scale *sc);
u32 MApi_GFX_BitbltByTwoSourceBuffer(const struct gfx_buf *dst, const void *rects, u32 draw_flags);
u32 MApi_GFX_DrawOval(const struct ge_oval *o);
u32 MApi_GFX_BeginDraw(void);
u32 MApi_GFX_EndDraw(void);
u32 MApi_GFX_FlushQueue(void);
u32 MApi_GFX_PowerOn(void);
u32 MApi_GFX_PowerOff(void);
u32 MApi_GFX_SetOnePixelMode(u8 on);
u32 MApi_GFX_SetIntensity(u32 idx, u32 fmt, const u32 *argb);
u32 MApi_GFX_GetIntensity(u32 idx, u32 *argb);
u32 MApi_GFX_SetROP2(u8 on, u32 rop);
u32 MApi_GFX_Line_Pattern_Reset(void);
u32 MApi_GFX_Set_Line_Pattern(u8 on, u8 pattern, u8 repeat);
u32 MApi_GFX_SetItalic(u8 on, u8 first_line, u8 first_offset, u8 delta);
u32 MApi_GFX_SetPaletteOpt(const u32 *argb, u16 first, u16 last);
u32 MApi_GFX_WriteProtect(u8 miu, u64 lo, u64 hi, u32 type);
u32 MApi_GFX_SetConfig(u32 type, const void *list, u32 len);
u32 MApi_GFX_GetConfig(u32 type, struct gfx_config *out, u32 len);
u32 MApi_GFX_SetTAGID(u16 tag);
u32 MApi_GFX_GetTAGID(u16 *tag);
u16 MApi_GFX_SetNextTAGID(void);
u16 MApi_GFX_GetNextTAGID(u8 step);
u32 MApi_GFX_WaitForTAGID(u16 tag);
u32 MApi_GFX_EnableVCmdQueue(u16 on);
u32 MApi_GFX_SetVCmdBuffer(u64 addr, u32 code);
u32 MApi_GE_SetVCmd_R_Thread(u8 t);
u32 MApi_GE_SetVCmd_W_Thread(u8 t);
u32 MApi_GFX_SetAlpha_ARGB1555(u8 a);
u32 MApi_GFX_GetAlpha_ARGB1555(u8 *a);
u32 MApi_GFX_SetAlphaThr_ARGB1555(u8 t);
u32 MApi_GFX_GetAlphaThr_ARGB1555(u8 *t);
u32 MApi_GFX_SetScallingCoeff(u16 c);
u32 MApi_GFX_GetScallingCoeff(u16 *c);
u32 MApi_GFX_SetTLBMode(u32 mode);
u32 MApi_GFX_SetTLBBaseADDR(u64 src, u64 dst);
u32 MApi_GFX_SetTLBFlushTable(u8 on);
u32 MApi_GFX_SetTLBTag(u16 tag);
u32 MApi_GFX_GetGECaps(u32 cap, void *out, u32 size);
u32 MApi_GFX_GetAlignCaps(void *info);
u32 MApi_GFX_QueryDFBBldCaps(u16 *flags);
u32 MApi_GFX_GetInfo(void *out);
u32 MApi_GFX_GetStatus(u8 *busy_free);
void MApi_GFX_SetDbgLevel(u32 level);
u32 MApi_GFX_SetHK(u8 hk);
u32 MApi_GFX_GetHK(u8 *hk);
u32 MApi_GE_SupportInterrupt(void);
u32 MAPI_GE_GetIrqNum(u32 *irq);
u32 MApi_GE_EnableInterrupt(void);
u32 MApi_GE_DisableInterrupt(void);
u32 MApi_GE_ClearInterrupt(void);
u32 MApi_GE_TagIsFinish(u16 tag);

#endif /* MHAL_GE_H */
