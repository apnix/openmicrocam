// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * gfxexports: the GFX module's 14 kernel functions (gfx-ge.md §3.8), each with good and wrong arguments, called once at
 * load — for gfxcompare.py, which loads it beside the stock mi_gfx.ko and beside microcam_gfx.ko and compares the lines.
 * Each line goes to the kernel log as «gfxk <run>: <call>: rc=<code> <what came back>»; `run` names the run. Unload it
 * after. microcamd holds the engine meanwhile; every setting changed is put back.
 */
#include <linux/module.h>
#include <linux/kernel.h>

/* the camera's kernel exports no __memzero, which our tree's string.h makes memset with 0 call */
void __memzero(void *p, __kernel_size_t n)
{
	(memset)(p, 0, n);
}

struct surf { u64 addr; u32 fmt, w, h, stride; };
struct rect { s32 x, y; u32 w, h; };
struct gline { s16 x0, y0, x1, y1; u16 width; u8 gradient, rsv; u32 from, to; };
struct key { u8 on, rsv[3]; u32 op, fmt, from, to; };
struct opt { struct rect clip; struct key sk, dk; u32 sop, dop, mirror, rotate, flags, sconst, dconst; };
struct pal { u32 argb[256]; u16 first, last; };

int MI_GFX_Open(void);
int MI_GFX_Close(void);
int MI_GFX_WaitAllDone(u32 dev, u8 all, u16 tag);
int MI_GFX_QuickFill(u32 dev, struct surf *s, struct rect *r, u32 colour, u16 *tag);
int MI_GFX_DrawLine(u32 dev, struct surf *s, struct gline *l, u16 *tag);
int MI_GFX_BitBlit(u32 dev, struct surf *src, struct rect *sr, struct surf *dst, struct rect *dr, struct opt *o, u16 *tag);
int MI_GFX_SetPalette(u32 dev, u32 fmt, struct pal *p);
int MI_GFX_GetARGB8888To1555AlphaThreshold(u32 dev, u8 *v);
int MI_GFX_SetARGB8888To1555AlphaThreshold(u32 dev, u8 v);
int MI_GFX_GetARGB1555To8888AlphaValue(u32 dev, u8 *v);
int MI_GFX_SetARGB1555To8888AlphaValue(u32 dev, u8 v);
int MI_GFX_GetInitialScalingCoeff(u32 dev, u16 *v);
int MI_GFX_SetInitialScalingCoeff(u32 dev, u16 v);
int mi_gfx_PendingDone(u32 dev, u16 tag);

int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *phy);
int mi_sys_MMA_Free(u64 phy);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);

static char *run = "-";
module_param(run, charp, 0);

#define SIZE (64 * 32 * 4)
#define DSIZE (SIZE + 4096)	/* the destination's block: its surface and a page past it, where the stock module's lines draw */
static u64 dphy, sphy;
static u8 *dva, *sva;

static void line(const char *what, int rc, const char *more)
{
	pr_info("gfxk %s: %s: rc=%08x%s%s\n", run, what, rc, *more ? " " : "", more);
}

static u64 sum(const u8 *p, u32 n)
{
	u64 s = 0;

	while (n--)
		s = s * 31 + *p++;
	return s;
}

/* the answer, and when it is 0 what the engine left in the destination once the job is done */
static void drawn(const char *what, int rc, u16 tag)
{
	char s[40] = "";

	if (!rc) {
		MI_GFX_WaitAllDone(0, 0, tag);
		snprintf(s, sizeof(s), "px=%016llx", sum(dva, DSIZE));
	}
	line(what, rc, s);
}

static void clear(void)
{
	memset(dva, 0x5a, DSIZE);
}

static void got(const char *what, int rc, u32 v)
{
	char s[16];

	snprintf(s, sizeof(s), "v=%u", v);
	line(what, rc, rc ? "" : s);
}

static int __init gfxexports_init(void)
{
	struct surf d, s;
	struct rect r = { 8, 4, 16, 8 };
	struct gline l = { 0, 0, 63, 31, 1, 0, 0, 0xffff0000, 0xffff0000 };
	struct opt o;
	static struct pal p;
	u16 tag = 0, v16 = 0;
	u8 v8 = 0;
	int i;

	/* uncached mappings: what the engine wrote is read as it is */
	if (mi_sys_MMA_Alloc(NULL, "gfxexports", DSIZE, &dphy) || mi_sys_MMA_Alloc(NULL, "gfxexports", SIZE, &sphy))
		return -ENOMEM;
	dva = mi_sys_Vmap(dphy, DSIZE, 0);
	sva = mi_sys_Vmap(sphy, SIZE, 0);
	if (!dva || !sva)
		return -ENOMEM;
	for (i = 0; i < SIZE; i++)
		sva[i] = i * 13 + 7;
	d = (struct surf){ dphy, 11, 64, 32, 256 };
	s = (struct surf){ sphy, 11, 128, 16, 512 };

	line("Open", MI_GFX_Open(), "");
	line("Close", MI_GFX_Close(), "");
	line("PendingDone", mi_gfx_PendingDone(0, 3), "");
	line("WaitAllDone all", MI_GFX_WaitAllDone(0, 1, 0), "");

	clear();
	tag = 0;
	line("QuickFill no surface", MI_GFX_QuickFill(0, NULL, &r, 1, &tag), "");
	clear();
	drawn("QuickFill", MI_GFX_QuickFill(0, &d, &r, 0xff336699, &tag), tag);
	clear();
	drawn("QuickFill no rect: the whole surface", MI_GFX_QuickFill(0, &d, NULL, 0xff112233, &tag), tag);
	clear();
	line("QuickFill no tag", MI_GFX_QuickFill(0, &d, &r, 0xff112233, NULL), "");
	MI_GFX_WaitAllDone(0, 1, 0);
	r.w = 0;
	line("QuickFill rect w 0", MI_GFX_QuickFill(0, &d, &r, 1, &tag), "");
	r.w = 16;

	line("DrawLine no line", MI_GFX_DrawLine(0, &d, NULL, &tag), "");
	line("DrawLine no surface", MI_GFX_DrawLine(0, NULL, &l, &tag), "");
	clear();
	drawn("DrawLine", MI_GFX_DrawLine(0, &d, &l, &tag), tag);
	l.x0 = 64;
	line("DrawLine from the edge", MI_GFX_DrawLine(0, &d, &l, &tag), "");

	memset(&o, 0, sizeof(o));
	o.clip = (struct rect){ 0, 0, 64, 32 };
	o.sop = 1;
	line("BitBlit no source", MI_GFX_BitBlit(0, NULL, NULL, &d, NULL, &o, &tag), "");
	line("BitBlit no destination", MI_GFX_BitBlit(0, &s, NULL, NULL, NULL, &o, &tag), "");
	line("BitBlit no options", MI_GFX_BitBlit(0, &s, NULL, &d, NULL, NULL, &tag), "");
	clear();
	drawn("BitBlit no rects: the whole surfaces", MI_GFX_BitBlit(0, &s, NULL, &d, NULL, &o, &tag), tag);
	clear();
	r = (struct rect){ 0, 0, 32, 16 };
	o.mirror = 3;
	drawn("BitBlit mirrored, scaled", MI_GFX_BitBlit(0, &s, &r, &d, NULL, &o, &tag), tag);
	/* the source rectangle stays the caller's */
	{
		char t[48];

		snprintf(t, sizeof(t), "sr=%d,%d,%ux%u", r.x, r.y, r.w, r.h);
		line("BitBlit leaves the rect", 0, t);
	}
	clear();
	r = (struct rect){ 0, 0, 100, 16 };
	o.mirror = 0;
	{
		struct rect dr = { 0, 0, 21, 16 };

		drawn("BitBlit down 4.8x (the first shrink)", MI_GFX_BitBlit(0, &s, &r, &d, &dr, &o, &tag), tag);
	}

	for (i = 0; i < 256; i++)
		p.argb[i] = 0xff000000u | (i * 0x010305u);
	p.first = 0;
	p.last = 255;
	line("SetPalette no palette", MI_GFX_SetPalette(0, 3, NULL), "");
	line("SetPalette format 4", MI_GFX_SetPalette(0, 4, &p), "");
	line("SetPalette I4", MI_GFX_SetPalette(0, 2, &p), "");
	line("SetPalette", MI_GFX_SetPalette(0, 3, &p), "");
	p.last = 256;
	line("SetPalette last 256", MI_GFX_SetPalette(0, 3, &p), "");
	p.first = 9;
	p.last = 3;
	line("SetPalette first past last", MI_GFX_SetPalette(0, 3, &p), "");

	line("Get threshold nowhere", MI_GFX_GetARGB8888To1555AlphaThreshold(0, NULL), "");
	got("Get threshold", MI_GFX_GetARGB8888To1555AlphaThreshold(0, &v8), v8);
	line("Set threshold 0x80", MI_GFX_SetARGB8888To1555AlphaThreshold(0, 0x80), "");
	got("Get threshold after", MI_GFX_GetARGB8888To1555AlphaThreshold(0, &v8), v8);
	line("Set threshold 1", MI_GFX_SetARGB8888To1555AlphaThreshold(0, 1), "");
	line("Get alpha nowhere", MI_GFX_GetARGB1555To8888AlphaValue(0, NULL), "");
	got("Get alpha", MI_GFX_GetARGB1555To8888AlphaValue(0, &v8), v8);
	line("Set alpha 0x40", MI_GFX_SetARGB1555To8888AlphaValue(0, 0x40), "");
	got("Get alpha after", MI_GFX_GetARGB1555To8888AlphaValue(0, &v8), v8);
	line("Set alpha 0", MI_GFX_SetARGB1555To8888AlphaValue(0, 0), "");
	line("Get coefficient nowhere", MI_GFX_GetInitialScalingCoeff(0, NULL), "");
	got("Get coefficient", MI_GFX_GetInitialScalingCoeff(0, &v16), v16);
	line("Set coefficient 0", MI_GFX_SetInitialScalingCoeff(0, 0), "");
	line("Set coefficient 1000", MI_GFX_SetInitialScalingCoeff(0, 1000), "");
	line("Set coefficient 999", MI_GFX_SetInitialScalingCoeff(0, 999), "");
	got("Get coefficient after", MI_GFX_GetInitialScalingCoeff(0, &v16), v16);
	line("Set coefficient 500", MI_GFX_SetInitialScalingCoeff(0, 500), "");
	line("end", 0, "");
	return 0;
}

static void __exit gfxexports_exit(void)
{
	if (dva)
		mi_sys_UnVmap(dva);
	if (sva)
		mi_sys_UnVmap(sva);
	if (dphy)
		mi_sys_MMA_Free(dphy);
	if (sphy)
		mi_sys_MMA_Free(sphy);
}

module_init(gfxexports_init);
module_exit(gfxexports_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: calls of the GFX module's kernel functions, for gfxcompare.py");
