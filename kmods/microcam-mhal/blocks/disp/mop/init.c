// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP mop: bringing a MOP and its rotation engine out of reset at the first input port, and the MOPG line-buffer
 * order (§11.1, §11.2). The hardware tells whether a unit is set up — its reset bit, the rotation's RDMA word — so a
 * MOP that U-Boot already set up is left as it is.
 */
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "mop.h"

struct mop_unit mop_units[MOPS];

struct mop_win *mop_win(u8 layer, u8 port)
{
	struct mop_unit *u = &mop_units[mop_of(layer)];

	return layer_is_s(layer) ? &u->s : &u->g[port];
}

u32 mop_wreg(u8 layer, u8 port, unsigned r)
{
	u8 m = mop_of(layer);

	if (layer_is_s(layer))
		return DISP_REG(BK_S(m), 0x20 + r);
	return DISP_REG(BK_GWIN(m, port), (port % 8) * 0x10 + r);
}

/* ---- rotation engines: both set up together, when the first one's RDMA word still reads 0 ---- */

#define ROT_RDMA0	0x12		/* four RDMA groups, 0x10 registers apart */

bool mop_rot_ready(void)
{
	return disp_r16(DISP_REG(BK_ROT(0), ROT_RDMA0)) != 0;
}

void mop_rot_init(void)
{
	static const struct { u8 r; u16 v, m; } rdma[] = {
		{ 0, 0x0820, 0x3F3F }, { 1, 0xA01F, 0xBFFF }, { 4, 0x0800, 0x0F07 },
	};
	u8 m, g, k;

	for (m = 0; m < MOPS; m++) {
		u32 dbf = DISP_REG(BK_ROT(m), ROT_DBF);

		for (g = 0; g < 4; g++)
			for (k = 0; k < ARRAY_SIZE(rdma); k++)
				disp_w16_now(DISP_REG(BK_ROT(m), ROT_RDMA0 + 0x10 * g + rdma[k].r), rdma[k].v, rdma[k].m);
		disp_w16_now(dbf, 0x3, 0x3);
		disp_w16_now(dbf, 0xC, 0xC);
		disp_w16_now(dbf, 0, 0xC);
	}
}

/* ---- MOPG / MOPS: still in reset means never set up ---- */

static bool in_reset(u16 bank)
{
	return disp_r16(DISP_REG(bank, G_RST)) & 1;
}

bool mop_g_in_reset(u8 m)
{
	return in_reset(BK_G(m));
}

bool mop_s_in_reset(u8 m)
{
	return in_reset(BK_S(m));
}

/* a reset pulse, then the defaults, of the MOPGs or the MOPSs of both MOPs; the double-buffer latch is left set */
static void units_init(u16 bank0, u8 fifo)
{
	static const struct { u8 r; u16 v, m; } set[] = {
		{ G_CTRL, 0x0F00, 0x0F00 },	/* gated MIU / GOP clocks, auto stretch, auto blanking */
		{ G_PIPE, 0x000A, 0x001F }, { G_YTHR, 0x0030, 0x00FF }, { G_CTHR, 0x0030, 0x00FF },
		{ G_YHPRI, 0x00F0, 0x00FF }, { G_CHPRI, 0x00F0, 0x00FF }, { G_HEXT, 0x0080, 0x1FFF },
		{ G_TAPS, 0x0689, 0x07FF },
	};
	unsigned i, m;

	for (m = 0; m < MOPS; m++) {
		u16 bank = bank0 + 5 * m;

		disp_w16_now(DISP_REG(bank, G_RST), 1, 1);
		disp_w16_now(DISP_REG(bank, G_RST), 0, 1);
		for (i = 0; i < ARRAY_SIZE(set); i++)
			disp_w16_now(DISP_REG(bank, set[i].r), set[i].v, set[i].m);
		disp_w16_now(DISP_REG(bank, fifo), 0x4040, 0xFFFF);
		disp_w16_now(DISP_REG(bank, G_DBF), DBF_LATCH, DBF_LATCH);
	}
}

void mop_g_init(void)
{
	units_init(BK_G(0), G_FIFO_G);
}

void mop_s_init(void)
{
	units_init(BK_S(0), G_FIFO_S);
}

/* ---- the MOPG line-buffer start. Every window opened since load keeps its place in a list sorted by hstart; an
 * open puts it first at hstart 0, a SetAttr before the first other window at or past its new hstart. The shown
 * windows take ranks along the list, one more at each new hstart; rank 0 starts at 0, rank r at hstart / 8 + 2r. ---- */

static void lb_take(struct mop_unit *u, u8 w)
{
	u8 i, k;

	for (i = k = 0; i < u->n_order; i++)
		if (u->order[i] != w)
			u->order[k++] = u->order[i];
	u->n_order = k;
}

static void lb_put(struct mop_unit *u, u8 at, u8 w)
{
	memmove(&u->order[at + 1], &u->order[at], u->n_order - at);
	u->order[at] = w;
	u->n_order++;
}

void mop_lb_open(u8 m, u8 w)
{
	struct mop_unit *u = &mop_units[m];

	lb_take(u, w);
	lb_put(u, 0, w);
}

void mop_lb_place(u8 m, u8 w)
{
	struct mop_unit *u = &mop_units[m];
	u8 at;

	lb_take(u, w);
	for (at = 0; at < u->n_order && u->g[u->order[at]].x < u->g[w].x; at++)
		;
	lb_put(u, at, w);
}

void mop_lb_write(struct disp_ch *ch, u8 layer)
{
	struct mop_unit *u = &mop_units[mop_of(layer)];
	struct mop_win *prev = NULL;
	u8 i, rank = 0;

	if (layer_is_s(layer))
		return;
	for (i = 0; i < u->n_order; i++) {
		u8 w = u->order[i];
		struct mop_win *win = &u->g[w];

		if (!win->on)
			continue;
		if (prev && win->x != prev->x)
			rank++;
		prev = win;
		disp_w16(ch, mop_wreg(layer, w, W_LB), rank ? win->x / 8 + 2 * rank : 0, LB_START);
	}
}
