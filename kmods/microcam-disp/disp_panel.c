// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_disp: what DISP takes from the SYSCFG panel records of /misc/config.ini (config_tool.md §5.2): mhal's timing
 * table at the first open (spec §4.3 step 2), the sync of the interfaces that do not bring their own (§4.6.2), and the
 * panel instances of BT656 / BT1120 (§4.2.4, §4.6.3). A record is read by its byte offsets.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "disp.h"

#define TIMINGS		0x27	/* mhal's timing enum, USER included */
#define ENTRY		0x74	/* MHAL_DISP_PanelConfig_t */
#define SLOTS		100
#define PNL_CFG		0xd4	/* MhalPnlUnifiedParamConfig_t */

static u8 *slots[SLOTS];	/* 0x1f0 each: +0 the MhalPnl instance, +8 its link type, +0x11c the config it was given */

static u32 r8(const u8 *r, u32 off)
{
	return r[off];
}

static u32 r16(const u8 *r, u32 off)
{
	return r[off] | r[off + 1] << 8;
}

static u32 r32(const u8 *r, u32 off)
{
	return r16(r, off) | r16(r, off + 2) << 16;
}

static void w16(u8 *c, u32 off, u32 v)
{
	c[off] = v;
	c[off + 1] = v >> 8;
}

static void w32(u8 *c, u32 off, u32 v)
{
	w16(c, off, v);
	w16(c, off + 2, v >> 16);
}

/* ---- mhal's timing table ---- */

/* the SYSCFG timing id of each mhal timing; 0 = none */
static const u8 table_ids[TIMINGS] = {
	0x04, 0x02, 0, 0, 0x0a, 0x0b, 0x0c, 0x07, 0x09, 0x0e, 0x11, 0x0f, 0x12, 0x05, 0x03, 0, 0, 0x2e, 0x31, 0x2f,
	0x32, 0x30, 0x34, 0, 0x33, 0, 0x1b, 0, 0x24, 0x26, 0x10, 0x0d, 0x08, 0x06, 0x13, 0x14, 0x22, 0x23, 0,
};

/* the link type mhal is told: 0 / 0x11 as 0, the parallel and LVDS ones as they are, anything else as 8 */
static u32 table_link(u32 link)
{
	if (link == 0 || link == 0x11)
		return 0;
	if (link - 1 < 7 || link == 9 || link == 10)
		return link;
	return 8;
}

/* each mhal timing's porches and clocks from its DAC record (interlaced ones from DAC_I, the rest DAC_P); handed to
 * mhal also when none was found */
void panel_table(void)
{
	u8 *t = kzalloc(TIMINGS * ENTRY, GFP_KERNEL), *e, *r;
	u32 i;

	if (!t)
		return;
	for (i = 0; i < TIMINGS; i++) {
		if (!table_ids[i])
			continue;
		r = MI_SYSCFG_GetPanelInfo(i < 2 || i == 9 || i == 10 ? 7 : 8, table_ids[i]);
		if (!r)
			continue;
		e = t + i * ENTRY;
		*(u8 **)e = r + 2;		/* the record's name */
		e[8] = (r8(r, 0x82) & 1) | table_link(r32(r, 0x84)) << 1;
		if (r8(r, 0x8d))		/* polarities */
			e[0xb] = (r8(r, 0xc4) & 1) | (r8(r, 0xc5) & 1) << 1 | (r8(r, 0xc6) & 1) << 2 |
				 (r8(r, 0xc7) & 1) << 3;
		if (r8(r, 0x8c))		/* timing: 14 sizes and porches, 3 clocks */
			memcpy(e + 0x18, r + 0x9c, 0x28);
		if (r8(r, 0x8f)) {		/* spread spectrum */
			w16(e, 0x42, r16(r, 0xcc));
			w16(e, 0x44, r16(r, 0xce));
		}
		if (r8(r, 0x90))		/* output bit mode */
			w32(e, 0x54, min_t(u32, r32(r, 0xd0), 2));
		w32(e, 0x68, i);
		e[0x70] = 1;
	}
	MHAL_DISP_InitPanelConfig(t, TIMINGS);
	kfree(t);
}

/* ---- records by interface ---- */

/* the SYSCFG link type of an MI interface */
static u32 intf_link(u32 intf)
{
	switch (intf) {
	case INTF_BT656:
		return 0xc;
	case INTF_BT1120:
		return 0xe;
	case 9:
		return 0;
	case 10:
		return 0xb;
	case 11:
		return 0x11;
	case 12:
		return 0x10;
	case 13:
	case 14:
		return 0xf;
	}
	return 8;
}

/* the SYSCFG timing id of an MI output timing (spec §4.6.4); USER the first record of the link type */
static u32 syscfg_id(u32 t)
{
	static const u8 ids[T_USER + 1] = {
		0x04, 0x02, 0x39, 0x39, 0x39, 0x39, 0x03, 0x05, 0x07, 0x09, 0x0a, 0x0b, 0x0c, 0x0e, 0x11, 0x0f, 0x12,
		0x39, 0x39, 0x2e, 0x31, 0x2f, 0x32, 0x30, 0x34, 0x39, 0x33, 0x39, 0x1b, 0x13, 0x14, 0x39, 0x22, 0x24,
		0x26, 0x10, 0x0d, 0x08, 0x39, 0x23, 0x38,
	};

	return t <= T_USER ? ids[t] : 0x39;
}

/* the sync of an interface whose timing is SYSCFG's: from the first record of its link type, by the timing's own for
 * BT656 / BT1120; all zero when there is none (spec §4.6.2) */
int panel_sync(u32 intf, u32 t, struct sync_info *s)
{
	u32 id = intf == INTF_BT656 || intf == INTF_BT1120 ? syscfg_id(t) : 0x38;
	u8 *r = MI_SYSCFG_GetPanelInfo(intf_link(intf), id);
	u32 htotal, vtotal;

	memset(s, 0, sizeof(*s));
	if (!r)
		return BAD;
	/* the record's u16 at 0x9c…: HSync width, HBP, VSync width, VBP, HStart, VStart, width, height, …, HTotal (0xae),
	 * …, VTotal (0xb4), …, the clock (0xbc) */
	s->vstart = r16(r, 0xa6);
	s->vact = r16(r, 0xaa);
	s->vbb = r16(r, 0xa2);
	s->vfb = r16(r, 0xb4) - r16(r, 0xa2) - (r16(r, 0xaa) + r16(r, 0xa0));
	s->hstart = r16(r, 0xa4);
	s->hact = r16(r, 0xa8);
	s->hbb = r16(r, 0x9e);
	s->hfb = r16(r, 0xae) - r16(r, 0x9e) - (r16(r, 0xa8) + r16(r, 0x9c));
	s->hpw = r16(r, 0x9c);
	s->vpw = r16(r, 0xa0);
	htotal = r16(r, 0xae);
	vtotal = r16(r, 0xb4);
	/* differs: totals of 0 give a rate of 0; the vendor's divides by zero */
	s->rate = htotal && vtotal ? r32(r, 0xbc) / (htotal * vtotal) : 0;
	return 0;
}

/* ---- BT656 / BT1120 panel instances ---- */

/* all destroyed; a failure stops there */
int panels_drop(void)
{
	u32 i;

	for (i = 0; i < SLOTS; i++) {
		if (!slots[i])
			continue;
		if (!MhalPnlDestroyInstance(*(void **)slots[i]))
			return BAD;
		kfree(slots[i]);
		slots[i] = NULL;
	}
	return 0;
}

/* MhalPnlUnifiedParamConfig_t from a record: each group only when the record has its flag, with the clamps of
 * config_tool.md §5.2 */
static void unified(const u8 *r, u8 *c)
{
	static const u8 links[] = { 0, 1, 0xb, 0xc, 0xe, 0xf, 0x10, 0x11 };
	u32 v, i;

	memset(c, 0, PNL_CFG);
	*(const u8 **)c = r + 2;
	v = r32(r, 0x84);
	for (i = 0; i < ARRAY_SIZE(links) && links[i] != v; i++)
		;
	w32(c, 4, i < ARRAY_SIZE(links) ? v : 0);
	if (r8(r, 0x8c)) {			/* timing */
		c[8] = r8(r, 0x8c);
		memcpy(c + 0x18, r + 0x9c, 0x10);
		w16(c, 0x28, r16(r, 0xae));
		w16(c, 0x2a, r16(r, 0xb4));
		w32(c, 0x2c, r32(r, 0xbc));
	}
	if (r8(r, 0x8d)) {			/* polarities */
		c[9] = r8(r, 0x8d);
		w32(c, 0x34, r32(r, 0xc4));
	}
	if (r8(r, 0x8f)) {			/* spread spectrum */
		c[0xd] = r8(r, 0x8f);
		w32(c, 0x46, r32(r, 0xcc));
	}
	if (r8(r, 0x90)) {			/* output bit mode */
		c[0xb] = r8(r, 0x90);
		v = r32(r, 0xd0);
		w32(c, 0x3c, v > 3 ? 2 : v);
	}
	if (r8(r, 0x94)) {
		c[0x13] = r8(r, 0x94);
		w32(c, 0x78, r32(r, 0x160));
		c[0x74] = r8(r, 0x164);
	}
	if (r8(r, 0x95)) {
		c[0x14] = r8(r, 0x95);
		w32(c, 0x7c, r32(r, 0x168));
		w32(c, 0x80, r32(r, 0x16c));
	}
	if (r8(r, 0x91)) {
		c[0xc] = r8(r, 0x91);
		w32(c, 0x40, r32(r, 0xd4));
	}
	if (r8(r, 0x92)) {
		c[0xe] = r8(r, 0x92);
		w16(c, 0x4a, r16(r, 0xd8));
	}
	if (r8(r, 0x8e)) {			/* RGB swap: R 3, G 2, B 1 unless set */
		c[0xa] = r8(r, 0x8e);
		v = r8(r, 0xc8);
		c[0x38] = v == 1 || v == 2 ? v : 3;
		v = r8(r, 0xc9);
		c[0x39] = v == 1 || v == 3 ? v : 2;
		v = r8(r, 0xca);
		c[0x3a] = v - 1 < 3 ? v : 1;
		c[0x3b] = r8(r, 0xcb);
	}
	if (r8(r, 0x93)) {			/* MIPI DSI */
		c[0x15] = r8(r, 0x93);
		for (i = 0; i < 14; i++)
			c[0x84 + i] = r8(r, 0x104 + 2 * i);
		for (i = 0; i < 5; i++)
			w32(c, 0x92 + 4 * i, r32(r, 0x120 + 4 * i));
		v = r32(r, 0x134);
		w32(c, 0xa8, v - 1 < 4 ? v : 1);
		v = r32(r, 0x138);
		w32(c, 0xac, v > 3 ? 3 : v);
		v = r32(r, 0x13c);
		w32(c, 0xb0, v > 3 ? 1 : v);
		w32(c, 0xb4, r32(r, 0x140));
		w32(c, 0xb8, r32(r, 0x144));
		c[0xbc] = r8(r, 0x148);
		for (i = 0; i < 4; i++)
			w32(c, 0xbe + 4 * i, r32(r, 0x14a + 4 * i));
		w16(c, 0xce, r16(r, 0x15a));
		v = r32(r, 0x15c);
		w32(c, 0xd0, v < 2 ? v : 0);
	}
	if (r8(r, 0x99)) {			/* MCU */
		c[0x12] = r8(r, 0x99);
		c[0xf] = r8(r, 0x96);
		c[0x10] = r8(r, 0x97);
		c[0x11] = r8(r, 0x98);
		w16(c, 0x4c, r16(r, 0xda));
		c[0x4e] = r8(r, 0xdc);
		w32(c, 0x50, r32(r, 0xe0));
		w32(c, 0x54, r32(r, 0xe4));
		w16(c, 0x58, r16(r, 0xe8));
		c[0x5a] = r8(r, 0xea);
		v = r32(r, 0xec);
		w32(c, 0x5c, v < 2 ? v : 0);
		v = r32(r, 0xf0);
		w32(c, 0x60, v > 0x12 ? 0 : v);
		for (i = 0; i < 4; i++)
			w32(c, 0x64 + 4 * i, r32(r, 0xf4 + 4 * i));
	}
}

/* a panel instance for the interface of device `dev`, set up from its record; one per link type */
int panel_add(u32 dev, u32 intf, u32 t)
{
	static const u8 known[] = { 0, 1, 0xb, 0xc, 0xe, 0xf, 0x10, 0x11 };
	u32 link = intf == 2 || intf == 5 ? 8 : intf_link(intf), seek = 0, i;
	u8 *r, *s;

	for (i = 0; i < SLOTS; i++)
		if (slots[i] && *(u32 *)(slots[i] + 8) == link)
			return 0;
	for (i = 0; i < SLOTS && slots[i]; i++)
		;
	if (i == SLOTS)
		return 0;	/* no free slot */
	s = kzalloc(0x1f0, GFP_KERNEL);
	if (!s)
		return BAD;
	if (memchr(known, link, sizeof(known)))
		seek = link;	/* any other is looked up as TTL */
	r = MI_SYSCFG_GetPanelInfo(seek, syscfg_id(t));
	if (!r || !MhalPnlCreateInstanceEx((void **)s, link, dev)) {
		kfree(s);
		return BAD;
	}
	*(u32 *)(s + 8) = link;
	slots[i] = s;
	unified(r, s + 0x11c);
	MhalPnlSetUnifiedParamConfig(*(void **)s, s + 0x11c);
	return 0;
}
