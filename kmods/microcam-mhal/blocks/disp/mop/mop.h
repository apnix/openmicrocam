/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP mop, inside the part: the two MOPs (MOP n feeds device n), each a MOPG of 16 windows (video layer 2n), a
 * MOPS of one window (layer 2n + 1) and a rotation engine; their state and the helpers the part's files share.
 * Specification: docs/firmware/components/mhal-disp.md §3.4, §3.5, §11.
 */
#ifndef DISP_MOP_H
#define DISP_MOP_H

#include <linux/printk.h>
#include "../disp.h"

#define mop_err(fmt, ...)	pr_err("disp: mop: " fmt "\n", ##__VA_ARGS__)

#define MOPS		2
#define MOPG_WINS	16

/* banks of MOP m (§11.1) */
#define BK_G(m)		(0x1170 + 5 * (m))		/* MOPG globals */
#define BK_GWIN(m, w)	(0x1171 + 5 * (m) + ((w) >= 8))	/* MOPG windows 0–7, 8–15 */
#define BK_S(m)		(0x1173 + 5 * (m))		/* MOPS: globals and its one window */
#define BK_ROT(m)	(0x1174 + 5 * (m))
#define ROT_DBF		0x01	/* in BK_ROT: [1:0] double buffer on, [3:2] its strobe; MOPG engine bit 0 / 2, MOPS 1 / 3 */
/* the device top bank of the same index: register 20 holds the merge bit (device 1's) and a copy of MOP m's
 * rotation engine enables */
#define BK_TOP(m)	(0x1150 + 0x10 * (m))
#define TOP_MOP		0x20
#define TOP_MERGE	0x1000

/* a window's registers, at its base: MOPG (w % 8) × 0x10 of its bank, MOPS 0x20 of 1173 */
enum {
	W_EN = 0x0, W_LB = 0x1, W_YLO = 0x2, W_YHI = 0x3, W_CLO = 0x4, W_CHI = 0x5, W_HST = 0x6, W_HEND = 0x7,
	W_VST = 0x8, W_VEND = 0x9, W_PITCH = 0xA, W_SRCW = 0xB, W_SRCH = 0xC, W_HSCALE = 0xD, W_VSCALE = 0xE,
};
#define LB_OFFSET_SHIFT	9		/* reg 01 [12:9]: the address's sub-16-byte offset; [8:0] line-buffer start */
#define LB_OFFSET	0x1E00
#define LB_START	0x01FF

/* a MOPG or MOPS global register */
enum {
	G_RST = 0x00, G_CTRL = 0x01, G_PIPE = 0x03, G_YTHR = 0x04, G_CTHR = 0x05, G_YHPRI = 0x06, G_STRW = 0x07,
	G_STRH = 0x08, G_CHPRI = 0x0B, G_HEXT = 0x15, G_TAPS = 0x40, G_FIFO_G = 0x52, G_FIFO_S = 0x53, G_RING = 0x54,
	G_RINGST = 0x55, G_DBF = 0x7F,
};
#define CTRL_AUTO	0x0C00		/* auto stretch window, auto blanking */
#define DBF_LATCH	0x0100
#define DBF_FORCE	0x0200

/* rotation modes as MHal gives them */
enum { ROT_NONE = 0, ROT_90 = 1, ROT_180 = 2, ROT_270 = 3 };

/* a window as the calls after its SetAttr need it: its place and size on the layer, its source rectangle */
struct mop_win {
	bool used, on;
	u16 x, w, h;
	MHAL_DISP_VidWinRect_t crop;	/* SetAttr sets its size, SetCropAttr all of it */
	u32 rot;
};

struct mop_unit {
	struct mop_win g[MOPG_WINS];
	struct mop_win s;
	u8 order[MOPG_WINS], n_order;	/* every MOPG window opened since load, by hstart (init.c) */
	bool g_rotating;		/* one MOPG window rotates: g_rot_win */
	u8 g_rot_win;
};

extern struct mop_unit mop_units[MOPS];

static inline u8 mop_of(u8 layer)
{
	return layer >> 1;
}

static inline bool layer_is_s(u8 layer)
{
	return layer & 1;
}

struct mop_win *mop_win(u8 layer, u8 port);
u32 mop_wreg(u8 layer, u8 port, unsigned r);

/* init.c */
void mop_rot_init(void);
bool mop_rot_ready(void);
void mop_g_init(void);
void mop_s_init(void);
bool mop_g_in_reset(u8 m);
bool mop_s_in_reset(u8 m);
void mop_lb_open(u8 m, u8 w);
void mop_lb_place(u8 m, u8 w);
void mop_lb_write(struct disp_ch *ch, u8 layer);

/* rotate.c */
u16 mop_scale(u16 src, u16 dst);
int mop_rotate(const struct disp_port_ref *p, u32 mode);
void mop_rot_crop(const struct disp_port_ref *p, struct mop_win *w);
void mop_rot_flip(const struct disp_port_ref *p, struct mop_win *w, u32 y, u32 cb, u32 stride);
void mop_imi_start(u32 addr);

#endif
