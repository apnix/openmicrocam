// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP mop: rotation by 90 / 270 degrees (§11.1, §11.2, §11.3). Each MOP has two rotation engines, one for its MOPG
 * (one window at a time) and one for its MOPS. An engine reads the frame from its start in 16-line blocks and writes
 * the turned picture into the IMI; the window then reads the IMI in place of the frame. The source rectangle's
 * offsets inside a block are cut by the engine's crop and by the window's sub-16-byte start.
 *
 * The IMI holds one area per video layer, in layer order, each 24 lines of the rotated pitch (16 of Y, 8 of C). An
 * area's size is taken at its port's flip; a flip lays out its own area and every one after it.
 */
#include <linux/kernel.h>
#include "mop.h"

#define AREAS		(MOPS * 2)

static struct {
	bool set;		/* SetImiAddr called, with any address */
	u32 base;
	u32 pitch[AREAS];
} imi;

void mop_imi_start(u32 addr)
{
	imi.set = true;
	imi.base = addr;
}

u16 mop_scale(u16 src, u16 dst)
{
	return src < dst ? ((u32)src << 12) / dst : 0x1000;
}

/* an engine's register: the MOPG engine's number r, the MOPS engine's 0x20 further */
static u32 eng(const struct disp_port_ref *p, unsigned r)
{
	return DISP_REG(BK_ROT(mop_of(p->layer)), r + (layer_is_s(p->layer) ? 0x20 : 0));
}

enum {
	E_DBF = 0x01, E_Y_W = 0x10, E_Y_H = 0x11, E_Y_RD = 0x14, E_Y_PAD = 0x16, E_Y_WR = 0x17,
	E_C_W = 0x20, E_C_H = 0x21, E_C_RD = 0x24, E_C_PAD = 0x26, E_C_WR = 0x27, E_BLOCKS = 0x29,
	E_CROP_X = 0x2A, E_CROP_XN = 0x2B, E_CROP_Y = 0x2C, E_CROP_YC = 0x2D, E_CROP_H = 0x2E, E_CROP_HC = 0x2F,
};
#define CROP_X_ON	0x8000
#define CROP_Y_ON	0x4000

static void w_addr(struct disp_ch *ch, u32 lo, u32 a)
{
	disp_w16(ch, lo, a >> 4, 0xFFFF);
	disp_w16(ch, lo + 2, a >> 20, 0x0FFF);	/* the next register: DISP_REG counts bytes */
}

/* ---- the rotate call ---- */

/* the DMA thresholds of the unit: lower for a rotated window, which reads the IMI */
static void thresholds(const struct disp_port_ref *p, bool turned)
{
	u8 m = mop_of(p->layer);
	bool s = layer_is_s(p->layer);
	u16 bank = s ? BK_S(m) : BK_G(m);

	disp_w16(p->ch, DISP_REG(bank, G_YTHR), turned ? 0xF8 : 0x30, 0x00FF);
	disp_w16(p->ch, DISP_REG(bank, G_CTHR), turned ? 0xD0 : 0x30, 0x00FF);
	disp_w16(p->ch, DISP_REG(bank, s ? G_FIFO_S : G_FIFO_G), turned ? 0x2020 : 0x4040, 0xFFFF);
}

/* the switch and the direction (set for 270°) of the window's rotation sit in the MOPS bank: MOPG 0A[0] and 51[1],
 * MOPS 51[0] and 51[2]; the engine's own enable is bit 14 / 15 of its register 01, and the same bit of the device
 * top's 20. Off, the engine's crop goes off too. */
static void switches(const struct disp_port_ref *p, u32 mode)
{
	u8 m = mop_of(p->layer);
	bool on = mode != ROT_NONE, cw = mode == ROT_270;
	u32 ms = DISP_REG(BK_S(m), 0x51);
	u16 eng_bit = layer_is_s(p->layer) ? 0x8000 : 0x4000;

	if (layer_is_s(p->layer)) {
		disp_w16(p->ch, ms, (on ? 1 : 0) | (cw ? 4 : 0), 0x5);
	} else {
		disp_w16(p->ch, DISP_REG(BK_S(m), 0x0A), on, 1);
		disp_w16(p->ch, ms, cw ? 2 : 0, 2);
	}
	disp_w16(p->ch, DISP_REG(BK_ROT(m), ROT_DBF), on ? eng_bit : 0, eng_bit);
	disp_w16(p->ch, DISP_REG(BK_TOP(m), TOP_MOP), on ? eng_bit : 0, eng_bit);
	if (!on)
		disp_w16(p->ch, eng(p, E_CROP_X), 0, CROP_X_ON | CROP_Y_ON);
}

static void sub16(const struct disp_port_ref *p, u16 off)
{
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_LB), off << LB_OFFSET_SHIFT, LB_OFFSET);
}

/* the window takes the source turned: its width is the source height */
static void turned_window(const struct disp_port_ref *p, struct mop_win *w, u16 tw, u16 th, u16 sw, u16 sh)
{
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_SRCW), tw - 1, 0x1FFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_SRCH), th - 1, 0x1FFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_HSCALE), mop_scale(sw, w->w), 0x1FFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_VSCALE), mop_scale(sh, w->h), 0x1FFF);
}

/* a rotated line holds a column of the source: as many bytes as the source has lines, in whole 256-byte units */
static u32 turned_pitch(u16 lines)
{
	return ALIGN(lines, 256);
}

static void pitch(const struct disp_port_ref *p, u16 lines)
{
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_PITCH), turned_pitch(lines) >> 4, 0x1FFF);
}

static void engine_height(const struct disp_port_ref *p, u16 h)
{
	disp_w16(p->ch, eng(p, E_Y_H), h, 0x07FF);
	disp_w16(p->ch, eng(p, E_C_H), h / 2, 0x07FF);
}

/* MOPG rotates one window at a time; 90° and 270° only. An angle refused frees the MOPG's rotation. */
static int mode_ok(const struct disp_port_ref *p, u32 mode)
{
	struct mop_unit *u = &mop_units[mop_of(p->layer)];
	bool s = layer_is_s(p->layer);

	if (!s && u->g_rotating && u->g_rot_win != p->port) {
		mop_err("MOPG %u rotates window %u already", mop_of(p->layer), u->g_rot_win);
		return DISP_CFGERR;
	}
	if (mode == ROT_180 || mode > ROT_270) {
		if (!s)
			u->g_rotating = false;
		mop_err("no rotation %u", mode);
		return DISP_NOTSUP;
	}
	return DISP_OK;
}

int mop_rotate(const struct disp_port_ref *p, u32 mode)
{
	struct mop_unit *u = &mop_units[mop_of(p->layer)];
	struct mop_win *w = mop_win(p->layer, p->port);
	int rc = mode_ok(p, mode);

	if (rc)
		return rc;
	w->rot = mode;
	if (!layer_is_s(p->layer)) {
		u->g_rotating = mode != ROT_NONE;
		u->g_rot_win = p->port;
	}
	thresholds(p, mode != ROT_NONE);
	switches(p, mode);
	if (mode != ROT_NONE)
		mop_rot_crop(p, w);
	return DISP_OK;
}

/* ---- a crop while the window rotates: the engine reads whole 16-line blocks from the frame's top and cuts ---- */

void mop_rot_crop(const struct disp_port_ref *p, struct mop_win *w)
{
	const MHAL_DISP_VidWinRect_t *c = &w->crop;
	u16 cols = ALIGN(c->w + (c->x & 0xF), 16), lines = ALIGN(c->h + (c->y & 0xF), 16);
	u16 top = c->y & ~0xF, crop = c->w && c->h ? CROP_X_ON | CROP_Y_ON : 0;

	/* the engine: the block rows it reads, and its cut */
	engine_height(p, ALIGN(c->y + c->h, 16));
	disp_w16(p->ch, eng(p, E_CROP_X), crop | (c->x >> 4), CROP_X_ON | CROP_Y_ON | 0x0FFF);
	disp_w16(p->ch, eng(p, E_CROP_XN), cols >> 4, 0x0FFF);
	disp_w16(p->ch, eng(p, E_CROP_Y), top, 0xFFFF);
	disp_w16(p->ch, eng(p, E_CROP_YC), top / 2, 0xFFFF);
	disp_w16(p->ch, eng(p, E_CROP_H), lines, 0xFFFF);
	disp_w16(p->ch, eng(p, E_CROP_HC), lines / 2, 0xFFFF);
	/* the window: the turned source, and its first column — after the block's bottom padding at 90°, its top
	 * padding at 270° */
	turned_window(p, w, lines, cols, c->h, c->w);
	pitch(p, lines);
	sub16(p, w->rot == ROT_90 ? lines - c->h - (c->y & 0xF) : c->y & 0xF);
}

/* ---- the flip of a rotating window ---- */

/* area a's IMI address, Y and C; the window and the engine of area a both get it */
static void lay_area(const struct disp_port_ref *p, u8 a, u32 at)
{
	struct mop_unit *unit = &mop_units[mop_of(a)];
	u8 port = layer_is_s(a) ? 0 : unit->g_rot_win;
	struct mop_win *w = mop_win(a, port);
	struct disp_port_ref q = { .ch = p->ch, .layer = a, .port = port };
	u32 c = at + imi.pitch[a] * 16;

	if (!w->used || w->rot == ROT_NONE)
		return;
	w_addr(p->ch, eng(&q, E_Y_WR), at);
	w_addr(p->ch, eng(&q, E_C_WR), c);
	w_addr(p->ch, mop_wreg(a, port, W_YLO), at);
	w_addr(p->ch, mop_wreg(a, port, W_CLO), c);
}

void mop_rot_flip(const struct disp_port_ref *p, struct mop_win *w, u32 y, u32 cb, u32 stride)
{
	const MHAL_DISP_VidWinRect_t *c = &w->crop;
	u16 cols = ALIGN(c->x + c->w, 16), pad;
	u32 at = imi.base;
	u8 a;

	if (!imi.set)
		mop_err("rotation with no IMI address");
	imi.pitch[p->layer] = turned_pitch(c->h + (c->y & 0xF));
	for (a = 0; a < p->layer; a++)
		at += imi.pitch[a] * 24;

	/* the engine reads the frame; its left padding of the turned picture: the columns before the source at 90°,
	 * after it at 270° */
	pad = (w->rot == ROT_90 ? c->x : cols - c->x - c->w) & 0xF;
	disp_w16(p->ch, eng(p, E_Y_W), cols, 0x07FF);
	w_addr(p->ch, eng(p, E_Y_RD), y);
	disp_w16(p->ch, eng(p, E_Y_PAD), pad << 12, 0xF000);
	disp_w16(p->ch, eng(p, E_C_W), cols / 2, 0x07FF);
	w_addr(p->ch, eng(p, E_C_RD), cb);
	disp_w16(p->ch, eng(p, E_C_PAD), (pad / 2) << 12, 0x7000);
	disp_w16(p->ch, eng(p, E_BLOCKS), DIV_ROUND_UP(stride, 128), 0x03FF);
	/* its own area and every one after it move with its pitch */
	for (a = p->layer; a < AREAS; a++) {
		lay_area(p, a, at);
		at += imi.pitch[a] * 24;
	}
}
