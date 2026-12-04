// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_gfx: our 2D engine (GE) driver in place of the vendor mi_gfx.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/gfx-ge.md §3 («spec»); the engine's side in mhal: §4 there.
 *
 * Interface: the vendor one. `/dev/mi_gfx` takes the same 14 ioctls in the same 16-byte wrapper with the same payloads,
 * checks and MI error codes (spec §2.2, §3.4–§3.7), so libmi_gfx and any program written for it work unchanged; the
 * 14 functions the vendor's module exports to other kernel modules (mi_disp uses two) are exported with the same
 * arguments (spec §3.8). The engine is up while anyone holds it: an open file, or an Open without its Close.
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal and mi_sys alone, but
 * where noted «differs».
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/interrupt.h>
#include <linux/proc_fs.h>
#include <linux/log2.h>
#include <linux/sizes.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal's GE API (spec §4.4, §4.13): setters record, a draw call programs the engine ---- */
struct ge_init {		/* GFX_Config */
	u8 miu, dither;
	u32 queue_size;
	u64 queue_addr;
	u8 hk, compat;
} __packed;
struct ge_point { u16 x, y; };
struct ge_surface {		/* GFX_BufferInfo */
	u64 addr;
	u32 w, h, pitch, fmt;
};
struct ge_fill {		/* GFX_RectFillInfo */
	u16 x, y, w, h;
	u32 rsv, fmt, from, to, flags;
};
struct ge_line {		/* GFX_DrawLineInfo */
	u16 x0, y0, x1, y1;
	u32 fmt, from, to, width, gradient;
};
struct ge_blocks { u16 sx, sy, sw, sh, dx, dy, dw, dh; };	/* GFX_DrawRect: source, destination */
enum { GE_OK = 1 };
void MApi_GFX_Init(struct ge_init *c);
int MApi_GFX_SetVCmdBuffer(u64 addr, u32 size_code);
int MApi_GFX_EnableVCmdQueue(u32 on);
int MApi_GFX_EnableAlphaBlending(u32 on);
int MApi_GFX_EnableDFBBlending(u32 on);
int MApi_GFX_SetDFBBldOP(u32 src, u32 dst);
int MApi_GFX_SetDFBBldFlags(u32 flags);
int MApi_GFX_SetDFBBldConstColor(u32 argb);
int MApi_GFX_SetSrcColorKey(u32 on, u32 op, u32 fmt, u32 *from, u32 *to);
int MApi_GFX_SetDstColorKey(u32 on, u32 op, u32 fmt, u32 *from, u32 *to);
int MApi_GFX_SetClip(struct ge_point *from, struct ge_point *to);
int MApi_GFX_SetSrcBufferInfo(struct ge_surface *s, u32 offset);
int MApi_GFX_SetDstBufferInfo(struct ge_surface *s, u32 offset);
int MApi_GFX_SetMirror(u32 x, u32 y);
int MApi_GFX_SetRotate(u32 angle);
int MApi_GFX_BeginDraw(void);
int MApi_GFX_EndDraw(void);
int MApi_GFX_RectFill(struct ge_fill *f);
int MApi_GFX_DrawLine(struct ge_line *l);
int MApi_GFX_BitBlt(struct ge_blocks *b, u32 scale);
int MApi_GFX_SetPaletteOpt(u32 *argb, u16 first, u16 last);
u16 MApi_GFX_SetNextTAGID(void);
int MApi_GFX_WaitForTAGID(u16 tag);
int MApi_GFX_SetAlphaThr_ARGB1555(u8 v);
int MApi_GFX_SetAlpha_ARGB1555(u8 v);
int MApi_GFX_SetScallingCoeff(u16 v);
int MApi_GE_SupportInterrupt(void);
int MAPI_GE_GetIrqNum(u32 *irq);
int MApi_GE_EnableInterrupt(void);
int MApi_GE_DisableInterrupt(u32 unused);
int MApi_GE_ClearInterrupt(void);
u8 MApi_GE_TagIsFinish(u16 tag);
int MApi_GE_Exit(void);

/* ---- mi_sys (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6, §10) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct mmap_item {		/* an mmap.ini item (config_tool.md §2.5) */
	u16 rsv;
	u8 miu, rsv2;
	u32 addr, size;
};
void *mi_sys_RegisterDev(u32 *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *phy);
int mi_sys_MMA_Free(u64 phy);
int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_item **item);

/* ---- the user ABI (spec §2.2, §3.2, §3.4) ---- */
#define E(x) ((int)(0xA00D2000u | (x)))
#define E_PARAM		E(0x003)
#define E_NOT_OPEN	E(0x220)
#define E_NOT_SUPPORT	E(0x221)
#define E_TIMEOUT	E(0x019)	/* MI SYS_TIMEOUT */

#define MOD_GFX		0xD
#define CALLS		14
#define FMT_ARGB1555	7
#define FMT_I8		3
#define QUEUE		0x20000		/* the command queue's block when mmap.ini names none */
#define WAIT_LIMIT	(HZ / 5)	/* a wait for the engine gives up after it */

struct surface { u64 addr; u32 fmt, w, h, stride; };
struct rect { s32 x, y; u32 w, h; };
struct line { s16 x0, y0, x1, y1; u16 width; u8 gradient, rsv; u32 from, to; };
struct colour_key { u8 on, rsv[3]; u32 op, fmt, from, to; };
struct opt {
	struct rect clip;
	struct colour_key src_key, dst_key;
	u32 src_op, dst_op, mirror, rotate, flags, src_const, dst_const;
};

/* the payloads: the call's arguments in order, the tag it gives back last */
struct wait_args { u8 all, rsv; u16 tag; };
struct fill_args { struct surface s; struct rect r; u32 colour; u16 tag; };
struct line_args { struct surface s; struct line l; u16 tag; };
struct blit_args { struct surface src; struct rect sr; struct surface dst; struct rect dr; struct opt o; u16 tag; };
struct palette_args { u32 argb[256]; u16 first, last; u32 fmt; };
#define PAYLOAD_MAX	sizeof(struct palette_args)

/* MI colour format → the engine's (Utopia GFX_Buffer_Format); past the table, ARGB8888 */
static const u8 ge_fmts[] = {
	0x00, 0x01, 0x02, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0c, 0x0e,
	0x0f, 0x10, 0x11, 0x1f, 0x12, 0x13, 0x14, 0x15, 0x16, 0x1d, 0x1e,
};

static u32 ge_fmt(u32 mi)
{
	return mi < ARRAY_SIZE(ge_fmts) ? ge_fmts[mi] : 0x0f;
}

/* a destination: ARGB1555 is written as the engine's own ARGB1555 destination kind */
static u32 ge_dst_fmt(u32 mi)
{
	return mi == FMT_ARGB1555 ? 0x0c : ge_fmt(mi);
}

/* bytes a pixel of MI format `mi` takes, as the vendor counts them (the index formats as one) */
static u32 pixel_bytes(u32 mi)
{
	switch (mi) {
	case 0 ... 3:
		return 1;
	case 4 ... 10: case 12: case 13: case 15 ... 19:
		return 2;
	case 11: case 14: case 20: case 21:
		return 4;
	}
	return 0xffff;
}

/* the engine's answer as the MI code: 1 is success, 2…11 its failures (spec §3.2), anything else a bad argument */
static const int ge_errors[] = {
	E(0x223), E(0x224), E(0x003), E(0x221), E(0x222), E(0x229), E(0x225), E(0x226), E(0x227), E(0x228),
};

static int mi_code(int ge)
{
	return ge - 2u < ARRAY_SIZE(ge_errors) ? ge_errors[ge - 2] : E_PARAM;
}

/* ---- state ---- */

static DEFINE_MUTEX(gate);	/* every call but WaitAllDone's sleep (the vendor's module mutex, which that sleep holds) */

static struct {
	u8 users;		/* open files and Opens without their Close */
	u32 waiters;		/* WaitAllDone calls asleep: the engine stays up until the last of them wakes */
	bool up;
	u8 thr_1555;		/* what Get… reports: the last value the engine took */
	u8 alpha_1555;
	u16 coeff;
	u64 queue;		/* our command-queue block, 0 when mmap.ini gave one or none was had */
	bool irq_wait;		/* the engine reports done tags by interrupt (mhal says it always does) */
	u32 irq;		/* its line, 0 when mhal gave none */
	bool irq_ours;		/* requested by us */
	void *sys;		/* the mi_sys device: /proc/mi_modules/mi_gfx/mi_gfx0 while up */
	u32 fill_fmt, src_fmt, dst_fmt;	/* the engine formats of the last fill or line, and of the last blit */
} ge = { .coeff = 500 };

/* woken by the engine's interrupt */
static DECLARE_WAIT_QUEUE_HEAD(ge_done);
static struct proc_dir_entry *dir;

static irqreturn_t ge_isr(int irq, void *unused)
{
	MApi_GE_ClearInterrupt();
	wake_up_all(&ge_done);
	return IRQ_HANDLED;
}

/* ---- /proc/mi_modules/mi_gfx/mi_gfx0: read, or the command `getcap` (spec §3.8) ---- */
static int show(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "\n-----------------------------------------Gfx Dev Attr---------------------------------------\n");
	h.print(h, "%9s%24s%20s%25s%21s%22s%23s\n", "InitCnt", "ARGB1555AlphaThreshold", "ARGB1555AlphaValue",
		"ScalingCoefficient", "QuickFillColorFormt", "BitblitSrcColorFormt", "BitblitDstColorFormt");
	h.print(h, "%9d%24d%20d%20d/1000%21d%22d%22d\n", ge.users, ge.thr_1555, ge.alpha_1555, ge.coeff, ge.fill_fmt,
		ge.src_fmt, ge.dst_fmt);
	return 0;
}

static int getcap(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return show(h, dev, usr);
}

static struct dumps dumps = { .dev = show };

/* ---- the engine held and let go (spec §3.3) ---- */

/* the queue's size as the engine counts it: 0 for 4 KiB, doubling to 7 for 512 KiB and more */
static u32 queue_code(u32 size)
{
	return min_t(u32, ilog2(size >> 12), 7);
}

static int ge_hold(void)
{
	static u32 rec[0x298 / 4];	/* mi_sys's device record: only the module id, no channels or ports */
	struct ge_init cfg = { .hk = 1, .compat = 1 };
	struct mmap_item *item = NULL;
	u32 irq = 0;

	ge.users++;
	if (ge.up)
		return 0;
	ge.queue = 0;
	MI_SYSCFG_GetMmapInfo("E_MMAP_ID_GE_VQ", &item);
	if (item) {
		cfg.miu = item->miu;
		cfg.queue_addr = item->addr;
		cfg.queue_size = item->size;
	} else if (!mi_sys_MMA_Alloc(NULL, "gfx_vq", QUEUE, &ge.queue)) {
		cfg.queue_addr = ge.queue;
		cfg.queue_size = QUEUE;
	} else {
		pr_warn("microcam_gfx: no media-heap block for the command queue, the engine runs without one\n");
	}
	MApi_GFX_Init(&cfg);
	MApi_GFX_EnableVCmdQueue(cfg.queue_size >= SZ_4K &&
				 MApi_GFX_SetVCmdBuffer(cfg.queue_addr, queue_code(cfg.queue_size)) == GE_OK);
	MApi_GFX_EnableAlphaBlending(0);
	MApi_GFX_SetDFBBldOP(0xb, 6);
	MApi_GFX_EnableDFBBlending(1);
	ge.up = true;
	ge.thr_1555 = 1;	/* reported, not given to the engine */
	memset(rec, 0, sizeof(rec));
	rec[0] = MOD_GFX;
	ge.sys = mi_sys_RegisterDev(rec, NULL, &dumps, dir);
	if (ge.sys)
		mi_sys_RegistCommand("getcap", 0, getcap, ge.sys);
	ge.irq_wait = MApi_GE_SupportInterrupt();
	ge.irq = 0;
	ge.irq_ours = false;
	if (ge.irq_wait) {
		MAPI_GE_GetIrqNum(&irq);
		if (irq) {
			ge.irq = irq;
			MApi_GE_EnableInterrupt();
			/* the vendor's CamOsIrqRequest flags: a line shared with an mhal handler takes only these */
			ge.irq_ours = !request_irq(irq, ge_isr, IRQF_SHARED | IRQF_ONESHOT, "microcam_gfx", &ge);
			if (!ge.irq_ours)
				pr_warn("microcam_gfx: interrupt %u not had, waits run out their time\n", irq);
		}
	}
	return 0;
}

static void ge_down(void)
{
	if (ge.irq) {
		MApi_GE_DisableInterrupt(0);
		/* differs: the vendor's frees the line also when its request failed */
		if (ge.irq_ours)
			free_irq(ge.irq, &ge);
	}
	MApi_GFX_EnableVCmdQueue(0);
	MApi_GE_Exit();
	if (ge.queue)
		mi_sys_MMA_Free(ge.queue);
	ge.queue = 0;
	if (ge.sys)
		mi_sys_UnRegisterDev(ge.sys);
	ge.sys = NULL;
	ge.up = false;
}

static int ge_let_go(void)
{
	/* differs: a Close with the engine not held is refused before the count is touched; the vendor's takes one off
	 * first, so from 0 the count wraps to 255 and the engine then stays up after every file's last close */
	if (!ge.up || !ge.users)
		return E_NOT_OPEN;
	if (!--ge.users && !ge.waiters)
		ge_down();
	return 0;
}

/* ---- the checks (spec §3.5); the vendor's arithmetic, unsigned where it is ---- */

static bool surface_ok(struct surface *s)
{
	return s->w - 1 < 0x1fff && s->h - 1 < 0x1fff;
}

/* differs: the ends are summed wide; the vendor's sums them in 32 bits, so a rectangle ending past 2^32 wraps inside */
static bool inside(struct surface *s, s32 x, s32 y, u32 w, u32 h)
{
	return w && h && x >= 0 && x < s->w && (u64)x + w <= s->w && y >= 0 && y < s->h && (u64)y + h <= s->h;
}

static int rect_ok(struct surface *s, struct rect *r)
{
	if (!s || !r || !surface_ok(s))
		return E_PARAM;
	return inside(s, r->x, r->y, r->w, r->h) ? 0 : E_PARAM;
}

/* `r` within the engine's 16-bit coordinates: it is given the rectangle's parts as they are */
static bool fits(struct rect *r)
{
	return r->x >= 0 && r->y >= 0 && (s64)r->x + r->w <= 0x10000 && (s64)r->y + r->h <= 0x10000;
}

/*
 * The part of `r` inside `clip` lies in `s`; `r` itself need not. Differs: `r` and `clip` must fit the engine's
 * coordinates; the vendor's takes a destination starting left of or above 0, or ending past 0xffff, and gives the
 * engine its wrapped 16-bit parts (one starting above its surface was refused by the engine; the camera reset a minute
 * later).
 */
static int clip_ok(struct surface *s, struct rect *r, struct rect *clip)
{
	s32 x0, y0;
	u32 x1, y1;

	if (!s || !r || !clip || !r->w || !r->h || !clip->w || !clip->h || !fits(r) || !fits(clip))
		return E_PARAM;
	x0 = max(r->x, clip->x);
	y0 = max(r->y, clip->y);
	x1 = min(r->x + r->w - 1, clip->x + clip->w - 1);
	y1 = min(r->y + r->h - 1, clip->y + clip->h - 1);
	if (y0 > (s32)y1 || x0 > (s32)x1 || !surface_ok(s))
		return E_PARAM;
	return inside(s, x0, y0, x1 + 1 - x0, y1 + 1 - y0) ? 0 : E_PARAM;
}

static int line_ok(struct surface *s, struct line *l)
{
	if (!s || !l || !surface_ok(s))
		return E_PARAM;
	return l->x0 >= 0 && l->x0 < s->w && l->y0 >= 0 && l->y0 < s->h &&
	       l->x1 >= 0 && l->x1 <= s->w && l->y1 >= 0 && l->y1 <= s->h ? 0 : E_PARAM;
}

/* ---- the operations (spec §3.6, §3.7), under `gate` ---- */

static void to_engine(struct surface *s, u32 fmt, struct ge_surface *g)
{
	*g = (struct ge_surface){ s->addr, s->w, s->h, s->stride, fmt };
}

/* the drawn job's tag, or the engine's failure */
static int drawn(int ge_result, u16 *tag)
{
	if (ge_result == GE_OK) {
		*tag = MApi_GFX_SetNextTAGID();
		MApi_GFX_EndDraw();
		return 0;
	}
	MApi_GFX_EndDraw();
	return mi_code(ge_result);
}

/*
 * a fill or a line writes its colour as it is: no blending, no colour keys, the whole surface its clip. Differs: the
 * clip's end is inclusive, so it is the last column and row; the vendor's ends it at (w, h), and its lines draw one row
 * and one column past the surface.
 */
static void plain(struct surface *s, struct ge_surface *g)
{
	struct ge_point from = { 0, 0 }, to = { s->w - 1, s->h - 1 };
	u32 none = 0;

	MApi_GFX_EnableAlphaBlending(1);
	MApi_GFX_SetDFBBldOP(1, 0);
	MApi_GFX_SetDFBBldFlags(0);
	MApi_GFX_EnableDFBBlending(1);
	MApi_GFX_SetSrcColorKey(0, 4, 0xf, &none, &none);
	MApi_GFX_SetDstColorKey(0, 4, 0xf, &none, &none);
	MApi_GFX_BeginDraw();
	MApi_GFX_SetClip(&from, &to);
	to_engine(s, ge_dst_fmt(s->fmt), g);
	MApi_GFX_SetDstBufferInfo(g, 0);
}

static int fill(struct surface *s, struct rect *r, u32 colour, u16 *tag)
{
	struct ge_surface g;
	struct ge_fill f;
	int err;

	if (!ge.up)
		return E_NOT_OPEN;
	if (!tag)
		return E_PARAM;
	err = rect_ok(s, r);
	if (err)
		return err;
	plain(s, &g);
	f = (struct ge_fill){ r->x, r->y, r->w, r->h, 0, g.fmt, colour, colour, 0 };
	ge.fill_fmt = g.fmt;
	return drawn(MApi_GFX_RectFill(&f), tag);
}

static int draw_line(struct surface *s, struct line *l, u16 *tag)
{
	struct ge_surface g;
	struct ge_line gl;
	int err;

	if (!ge.up)
		return E_NOT_OPEN;
	if (!tag)
		return E_PARAM;
	err = line_ok(s, l);
	if (err)
		return err;
	plain(s, &g);
	gl = (struct ge_line){ l->x0, l->y0, l->x1, l->y1, g.fmt, l->from, l->to, l->width, l->gradient != 0 };
	ge.fill_fmt = g.fmt;
	return drawn(MApi_GFX_DrawLine(&gl), tag);
}

/*
 * The job `tag` done, waited for up to WAIT_LIMIT on the interrupt; without one mhal's own wait, which does not wait
 * on this engine (spec §4.7). Done is the check seen true once: it also counts an idle engine as past the tag, so a
 * second look, after other jobs were queued, can say not done of a job the wait saw done.
 */
static bool engine_done(bool irq_wait, u16 tag)
{
	if (irq_wait)
		return wait_event_timeout(ge_done, MApi_GE_TagIsFinish(tag), WAIT_LIMIT) != 0;
	MApi_GFX_WaitForTAGID(tag);
	return MApi_GE_TagIsFinish(tag);
}

static u32 blend_op(u32 op)
{
	return op - 1 < 10 ? op : 0;
}

/* the blend flags the engine is given: those that scale by the constant colour only when it is not 0 */
static u32 blend_flags(u32 f, u32 constant)
{
	u32 scaled = 0x4 | 0x10;

	return f & 0xff & ~(constant ? 0 : scaled);
}

/* one blit as asked; a mirror moves the source rectangle's start to its far edge, in the caller's payload */
static int blit_once(struct surface *src, struct rect *sr, struct surface *dst, struct rect *dr, struct opt *o, u16 *tag)
{
	struct ge_point from, to;
	struct ge_surface g;
	struct ge_blocks b;
	u32 key_from, key_to, dkey_from, dkey_to, src_key_op = 0, op;

	if (!ge.up)
		return E_NOT_OPEN;
	if (!src || !sr || !dst || !dr || !o || !tag)
		return E_PARAM;
	MApi_GFX_BeginDraw();
	key_from = key_to = dkey_from = dkey_to = 0;
	if (o->src_key.on == 1) {
		src_key_op = o->src_key.op <= 5 ? o->src_key.op : 0;
		key_from = o->src_key.from;
		key_to = o->src_key.to;
		MApi_GFX_SetSrcColorKey(1, src_key_op, ge_fmt(o->src_key.fmt), &key_from, &key_to);
	} else {
		MApi_GFX_SetSrcColorKey(0, 4, 0xf, &key_from, &key_to);
	}
	if (o->dst_key.on == 1) {
		/* an operation past 5 takes the source key's, as the vendor's does */
		op = o->dst_key.op <= 5 ? o->dst_key.op : src_key_op;
		dkey_from = o->dst_key.from;
		dkey_to = o->dst_key.to;
		MApi_GFX_SetDstColorKey(1, op, ge_fmt(o->dst_key.fmt), &dkey_from, &dkey_to);
	} else {
		MApi_GFX_SetDstColorKey(0, 4, 0xf, &dkey_from, &dkey_to);
	}
	/* both operations 0xb: the blending the engine was left with stays */
	if (o->src_op != 0xb || o->dst_op != 0xb) {
		MApi_GFX_EnableAlphaBlending(1);
		MApi_GFX_SetDFBBldOP(blend_op(o->src_op), blend_op(o->dst_op));
		MApi_GFX_EnableDFBBlending(1);
		MApi_GFX_SetDFBBldConstColor(o->src_const);
		MApi_GFX_SetDFBBldFlags(blend_flags(o->flags, o->src_const));
	}
	MApi_GFX_SetRotate(o->rotate);
	if (o->mirror == 1 || o->mirror == 3)
		sr->x += sr->w - 1;
	if (o->mirror == 2 || o->mirror == 3)
		sr->y += sr->h - 1;
	MApi_GFX_SetMirror(o->mirror == 1 || o->mirror == 3, o->mirror == 2 || o->mirror == 3);
	to_engine(src, ge_fmt(src->fmt), &g);
	ge.src_fmt = g.fmt;
	MApi_GFX_SetSrcBufferInfo(&g, 0);
	ge.dst_fmt = ge_fmt(dst->fmt);
	to_engine(dst, ge_dst_fmt(dst->fmt), &g);
	MApi_GFX_SetDstBufferInfo(&g, 0);
	from = (struct ge_point){ o->clip.x, o->clip.y };
	to = (struct ge_point){ o->clip.x + o->clip.w - 1, o->clip.y + o->clip.h - 1 };
	MApi_GFX_SetClip(&from, &to);
	b = (struct ge_blocks){ sr->x, sr->y, sr->w, sr->h, dr->x, dr->y, dr->w, dr->h };
	return drawn(MApi_GFX_BitBlt(&b, sr->w != dr->w || sr->h != dr->h), tag);
}

/*
 * A source shrunk across by more than 4 and at most 5 times is first shrunk by a fifth's step into a block of ours, which
 * then stands as the source (the vendor's work-around, spec §3.7 [I: an engine limit]). 0 and `*block` 0 when not
 * needed; else the first blit's answer, -1 when no block was had; `*done` false when the engine had not finished it.
 */
static int shrink_first(struct surface *src, struct rect *sr, struct rect *dr, u64 *block, bool *done)
{
	u32 w = sr->w, h = sr->h, narrow, bytes;
	struct surface mid;
	struct rect all;
	struct opt o;
	u16 tag = 0;
	int r;

	*block = 0;
	if (!(w > dr->w && w > dr->w * 4 && w <= dr->w * 5 && w - 5 > 4))
		return 0;
	narrow = (w - 5) / 5;
	bytes = pixel_bytes(src->fmt);
	if (mi_sys_MMA_Alloc(NULL, "MI_GFX_BitBlit_Patch_00", bytes * narrow * h, block))
		return -1;
	mid = (struct surface){ *block, src->fmt, narrow, h, bytes * narrow };
	all = (struct rect){ 0, 0, narrow, h };
	memset(&o, 0, sizeof(o));
	o.clip = all;
	o.src_op = 1;
	o.src_const = o.dst_const = 0xff000000;
	r = blit_once(src, sr, &mid, &all, &o, &tag);
	/* a pass not queued leaves nothing running */
	*done = engine_done(ge.irq_wait, tag) || r;
	*src = mid;
	*sr = all;
	return r;
}

static int blit(struct blit_args *a)
{
	struct surface src = a->src;
	struct rect sr = a->sr;
	bool done = true;
	u16 tag = 0;
	u64 block;
	int r;

	r = rect_ok(&a->src, &a->sr);
	if (!r)
		r = clip_ok(&a->dst, &a->dr, &a->o.clip);
	if (r)
		return r;
	r = shrink_first(&src, &sr, &a->dr, &block, &done);
	if (!r) {
		r = blit_once(&src, &sr, &a->dst, &a->dr, &a->o, &tag);
		if (block && !engine_done(ge.irq_wait, tag) && !r)
			done = false;
	}
	/* the source the engine read, the way the vendor's leaves it in the payload */
	a->src = src;
	a->sr = sr;
	/* differs: a block the engine may still be reading or writing is kept; the vendor's frees it whatever its wait found */
	if (block && done)
		mi_sys_MMA_Free(block);
	else if (block)
		pr_warn("microcam_gfx: the engine did not finish a shrink in time, its block %llx is kept\n", block);
	if (!r)
		a->tag = tag;
	return r;
}

static int palette(struct palette_args *a)
{
	int r;

	if (!ge.up)
		return E_NOT_OPEN;
	if (a->fmt != FMT_I8)
		return E_NOT_SUPPORT;
	/* differs: the vendor's reads its entries from `first` whatever it is, past the payload's 256 */
	if (a->last > 0xff || a->first > a->last)
		return E_PARAM;
	MApi_GFX_BeginDraw();
	r = MApi_GFX_SetPaletteOpt(&a->argb[a->first], a->first, a->last);
	MApi_GFX_EndDraw();
	return r == GE_OK ? 0 : mi_code(r);
}

/* a Set the engine was given: kept for Get when it took it */
static int kept(int ge_result, void *keep, const void *v, size_t n)
{
	if (ge_result != GE_OK)
		return E_PARAM;
	memcpy(keep, v, n);
	return 0;
}

static int reading(void *out, const void *v, size_t n)
{
	if (!ge.up)
		return E_NOT_OPEN;
	memcpy(out, v, n);
	return 0;
}

/* call `nr` (spec §3.4) on its payload `p`, under `gate` */
static int run(unsigned int nr, void *p)
{
	struct fill_args *fa = p;
	struct line_args *la = p;
	u16 tag = 0;
	int r;

	if (nr == 0)
		return ge_hold();
	if (nr == 1)
		return ge_let_go();
	/* differs: the vendor's reads a payload that is not there */
	if (!p)
		return E_PARAM;
	switch (nr) {
	case 2:
		return ge.up ? 0 : E_NOT_OPEN;
	case 4:
		r = fill(&fa->s, &fa->r, fa->colour, &tag);
		if (!r)
			fa->tag = tag;
		return r;
	case 5:
		r = draw_line(&la->s, &la->l, &tag);
		if (!r)
			la->tag = tag;
		return r;
	case 6:
		return reading(p, &ge.thr_1555, 1);
	case 7:
		return ge.up ? kept(MApi_GFX_SetAlphaThr_ARGB1555(*(u8 *)p), &ge.thr_1555, p, 1) : E_NOT_OPEN;
	case 8:
		return blit(p);
	case 9:
		return palette(p);
	case 0xa:
		return reading(p, &ge.alpha_1555, 1);
	case 0xb:
		return ge.up ? kept(MApi_GFX_SetAlpha_ARGB1555(*(u8 *)p), &ge.alpha_1555, p, 1) : E_NOT_OPEN;
	case 0xc:
		return reading(p, &ge.coeff, 2);
	case 0xd:
		return ge.up ? kept(MApi_GFX_SetScallingCoeff(*(u16 *)p), &ge.coeff, p, 2) : E_NOT_OPEN;
	}
	return -EIO;
}

static int locked(unsigned int nr, void *p)
{
	int r;

	mutex_lock(&gate);
	r = run(nr, p);
	mutex_unlock(&gate);
	return r;
}

/*
 * WaitAllDone (call 3, spec §3.6). Differs: it lets `gate` go while it sleeps, so the calls of other threads and
 * processes go on meanwhile (the vendor's sleeps holding its mutex); the engine stays up for it, also past the last
 * Close; and a job not done when the wait runs out is answered TIMEOUT (the vendor's answers 0).
 */
static int wait_all_done(struct wait_args *a)
{
	bool irq_wait, done;
	u16 tag = a->tag;

	mutex_lock(&gate);
	if (!ge.up) {
		mutex_unlock(&gate);
		return E_NOT_OPEN;
	}
	if (a->all == 1)
		tag = MApi_GFX_SetNextTAGID();
	irq_wait = ge.irq_wait;
	ge.waiters++;
	mutex_unlock(&gate);
	done = engine_done(irq_wait, tag);
	mutex_lock(&gate);
	if (!--ge.waiters && !ge.users)
		ge_down();
	mutex_unlock(&gate);
	return done ? 0 : E_TIMEOUT;
}

/* ---- the device file: the MI ioctl wrapper (mi-user-abi.md §3.1, mi_sys-2-interfaces.md §1.3) ---- */

struct wrap {
	u32 len, pad;
	u64 ptr;
};

static long gfx_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	void __user *user;
	struct wrap w;
	void *p;
	long r;

	if (_IOC_TYPE(cmd) != 'i' || nr >= CALLS)
		return -EIO;
	if (!arg)
		return locked(nr, NULL);
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(dir & (_IOC_READ | _IOC_WRITE)) || ((dir & _IOC_WRITE) && !w.len))
		return -EINVAL;
	/* differs: never shorter than the call's payload, and zeroed past what the caller wrote */
	p = kzalloc(max_t(size_t, w.len, PAYLOAD_MAX), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	user = (void __user *)(uintptr_t)w.ptr;
	if ((dir & _IOC_WRITE) && copy_from_user(p, user, w.len)) {
		kfree(p);
		return -EFAULT;
	}
	r = nr == 3 ? wait_all_done(p) : locked(nr, p);
	/* the payload goes back whatever the answer */
	if ((dir & _IOC_READ) && copy_to_user(user, p, w.len))
		r = -EFAULT;
	kfree(p);
	return r;
}

/* each open file holds the engine, as an Open does; only a file open for reading and writing, as the vendor's device
 * frame takes */
static int gfx_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	locked(0, NULL);
	return 0;
}

static int gfx_release(struct inode *i, struct file *f)
{
	locked(1, NULL);
	return 0;
}

static const struct file_operations gfx_fops = {
	.owner = THIS_MODULE,
	.open = gfx_open,
	.unlocked_ioctl = gfx_ioctl,
	.release = gfx_release,
};

static struct miscdevice gfx_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_gfx",
	.fops = &gfx_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules (spec §3.8): the library's argument handling, then the same calls ---- */

/* the exported interface, the vendor's */
int MI_GFX_Open(void);
int MI_GFX_Close(void);
int mi_gfx_PendingDone(u32 dev, u16 tag);
int MI_GFX_WaitAllDone(u32 dev, u8 all, u16 tag);
int MI_GFX_QuickFill(u32 dev, struct surface *s, struct rect *r, u32 colour, u16 *tag);
int MI_GFX_DrawLine(u32 dev, struct surface *s, struct line *l, u16 *tag);
int MI_GFX_BitBlit(u32 dev, struct surface *src, struct rect *sr, struct surface *dst, struct rect *dr, struct opt *o,
		   u16 *tag);
int MI_GFX_SetPalette(u32 dev, u32 fmt, struct palette_args *pal);
int MI_GFX_GetARGB8888To1555AlphaThreshold(u32 dev, u8 *v);
int MI_GFX_SetARGB8888To1555AlphaThreshold(u32 dev, u8 v);
int MI_GFX_GetARGB1555To8888AlphaValue(u32 dev, u8 *v);
int MI_GFX_SetARGB1555To8888AlphaValue(u32 dev, u8 v);
int MI_GFX_GetInitialScalingCoeff(u32 dev, u16 *v);
int MI_GFX_SetInitialScalingCoeff(u32 dev, u16 v);

int MI_GFX_Open(void)
{
	return locked(0, NULL);
}
EXPORT_SYMBOL(MI_GFX_Open);

int MI_GFX_Close(void)
{
	return locked(1, NULL);
}
EXPORT_SYMBOL(MI_GFX_Close);

int mi_gfx_PendingDone(u32 dev, u16 tag)
{
	return locked(2, &tag);
}
EXPORT_SYMBOL(mi_gfx_PendingDone);

int MI_GFX_WaitAllDone(u32 dev, u8 all, u16 tag)
{
	struct wait_args a = { .all = all, .tag = tag };

	return wait_all_done(&a);
}
EXPORT_SYMBOL(MI_GFX_WaitAllDone);

static struct rect whole(struct surface *s, struct rect *r)
{
	return r ? *r : (struct rect){ 0, 0, s->w, s->h };
}

int MI_GFX_QuickFill(u32 dev, struct surface *s, struct rect *r, u32 colour, u16 *tag)
{
	struct fill_args a = { .colour = colour };
	int ret;

	if (!s)
		return E_PARAM;
	a.s = *s;
	a.r = whole(s, r);
	ret = locked(4, &a);
	if (!ret && tag)
		*tag = a.tag;
	return ret;
}
EXPORT_SYMBOL(MI_GFX_QuickFill);

int MI_GFX_DrawLine(u32 dev, struct surface *s, struct line *l, u16 *tag)
{
	struct line_args a = { };
	int ret;

	if (!s || !l)
		return E_PARAM;
	a.s = *s;
	a.l = *l;
	ret = locked(5, &a);
	if (!ret && tag)
		*tag = a.tag;
	return ret;
}
EXPORT_SYMBOL(MI_GFX_DrawLine);

int MI_GFX_BitBlit(u32 dev, struct surface *src, struct rect *sr, struct surface *dst, struct rect *dr, struct opt *o,
		   u16 *tag)
{
	struct blit_args a = { };
	int ret;

	if (!src || !dst)
		return E_PARAM;
	a.src = *src;
	a.sr = whole(src, sr);
	a.dst = *dst;
	a.dr = whole(dst, dr);
	if (o)
		a.o = *o;
	ret = locked(8, &a);
	if (!ret && tag)
		*tag = a.tag;
	return ret;
}
EXPORT_SYMBOL(MI_GFX_BitBlit);

int MI_GFX_SetPalette(u32 dev, u32 fmt, struct palette_args *pal)
{
	struct palette_args *a;
	int ret;

	if (!pal || fmt > FMT_I8 || pal->last > 0xff || pal->first > pal->last)
		return E_PARAM;
	a = kmalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	memcpy(a, pal, offsetof(struct palette_args, fmt));
	a->fmt = fmt;
	ret = locked(9, a);
	kfree(a);
	return ret;
}
EXPORT_SYMBOL(MI_GFX_SetPalette);

/* a Get: the value only when it answers 0 */
static int got(unsigned int nr, void *out, size_t n)
{
	u16 v = 0;
	int ret;

	if (!out)
		return E_PARAM;
	ret = locked(nr, &v);
	if (!ret)
		memcpy(out, &v, n);
	return ret;
}

int MI_GFX_GetARGB8888To1555AlphaThreshold(u32 dev, u8 *v)
{
	return got(6, v, 1);
}
EXPORT_SYMBOL(MI_GFX_GetARGB8888To1555AlphaThreshold);

int MI_GFX_SetARGB8888To1555AlphaThreshold(u32 dev, u8 v)
{
	return locked(7, &v);
}
EXPORT_SYMBOL(MI_GFX_SetARGB8888To1555AlphaThreshold);

int MI_GFX_GetARGB1555To8888AlphaValue(u32 dev, u8 *v)
{
	return got(0xa, v, 1);
}
EXPORT_SYMBOL(MI_GFX_GetARGB1555To8888AlphaValue);

int MI_GFX_SetARGB1555To8888AlphaValue(u32 dev, u8 v)
{
	return locked(0xb, &v);
}
EXPORT_SYMBOL(MI_GFX_SetARGB1555To8888AlphaValue);

int MI_GFX_GetInitialScalingCoeff(u32 dev, u16 *v)
{
	return got(0xc, v, 2);
}
EXPORT_SYMBOL(MI_GFX_GetInitialScalingCoeff);

int MI_GFX_SetInitialScalingCoeff(u32 dev, u16 v)
{
	if (v - 1u >= 999)
		return E_PARAM;
	return locked(0xd, &v);
}
EXPORT_SYMBOL(MI_GFX_SetInitialScalingCoeff);

/* ---- load ---- */

static int __init microcam_gfx_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct ge_init) != 0x10 || sizeof(struct ge_surface) != 0x18);
	BUILD_BUG_ON(sizeof(struct ge_fill) != 0x1c || sizeof(struct ge_line) != 0x1c || sizeof(struct ge_blocks) != 0x10);
	BUILD_BUG_ON(sizeof(struct surface) != 0x18 || sizeof(struct line) != 0x14 || sizeof(struct opt) != 0x54);
	BUILD_BUG_ON(offsetof(struct opt, src_op) != 0x38 || offsetof(struct opt, dst_const) != 0x50);
	BUILD_BUG_ON(offsetof(struct fill_args, tag) != 0x2c || sizeof(struct fill_args) != 0x30);
	BUILD_BUG_ON(offsetof(struct line_args, tag) != 0x2c || sizeof(struct line_args) != 0x30);
	BUILD_BUG_ON(offsetof(struct blit_args, o) != 0x50 || offsetof(struct blit_args, tag) != 0xa4 ||
		     sizeof(struct blit_args) != 0xa8);
	BUILD_BUG_ON(sizeof(struct palette_args) != 0x408 || sizeof(struct wait_args) != 4);
	/* mi_sys puts the device's file in it */
	dir = proc_mkdir("mi_modules/mi_gfx", NULL);
	if (!dir)
		return -ENOENT;
	r = misc_register(&gfx_dev);
	if (r)
		proc_remove(dir);
	return r;
}

/* no open file is left (each holds the module); an Open of another module without its Close is let go here */
static void __exit microcam_gfx_exit(void)
{
	misc_deregister(&gfx_dev);
	mutex_lock(&gate);
	if (ge.up)
		ge_down();
	mutex_unlock(&gate);
	proc_remove(dir);
}

module_init(microcam_gfx_init);
module_exit(microcam_gfx_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: 2D engine (GE) driver in place of mi_gfx");
