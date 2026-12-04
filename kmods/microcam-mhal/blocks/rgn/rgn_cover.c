// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Solid-rectangle cover engine abstraction for the RGN mhal block
 * on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Maps 7 cover engines across RIU banks 0x1214..0x1219 (4 layers each),
 * caching geometry, colour, and enable state to skip redundant writes.
 *
 * Specification: docs/firmware/components/rgn-gop.md §4.2, §4.5, §4.6, §4.8.
 */
#include <linux/export.h>
#include <linux/kernel.h>

#include <mhal/core.h>
#include "rgn_priv.h"

/* Cover layer register stride and byte offsets from engine bank base. */
#define COV_BANK_FIRST		0x1214U
#define COV_BANK_LAST		0x1219U	/* shared by the DIVP and VPE_PORT5 engines */
#define COV_REG_BASE		0x40U
#define COV_LAYER_STEP		0x10U
#define COV_OFF_CTRL		0x00U
#define COV_OFF_HSTART		0x02U
#define COV_OFF_HEND		0x04U
#define COV_OFF_VSTART		0x06U
#define COV_OFF_VEND		0x08U
#define COV_OFF_COL01		0x0AU
#define COV_OFF_COL2		0x0CU

struct cov_hw_entry {
	u8 hw_slot;
	u16 bank;
	u8 cmdq_ch;
};

/* Maps public cover engine id (0..6) to hardware slot, RIU bank, and CMDQ id. */
static const struct cov_hw_entry cov_map[RGN_COVER_COUNT] = {
	[0] = { .hw_slot = 0, .bank = 0x1214U, .cmdq_ch = 0 }, /* VPE_PORT0 */
	[1] = { .hw_slot = 1, .bank = 0x1215U, .cmdq_ch = 0 }, /* VPE_PORT1 */
	[2] = { .hw_slot = 2, .bank = 0x1216U, .cmdq_ch = 0 }, /* VPE_PORT2 */
	[3] = { .hw_slot = 3, .bank = 0x1217U, .cmdq_ch = 0 }, /* VPE_PORT3 */
	[4] = { .hw_slot = 6, .bank = 0x1219U, .cmdq_ch = 1 }, /* DIVP */
	[5] = { .hw_slot = 4, .bank = 0x1218U, .cmdq_ch = 0 }, /* VPE_PORT4 */
	[6] = { .hw_slot = 5, .bank = 0x1219U, .cmdq_ch = 0 }, /* VPE_PORT5 */
};

static struct rgn_cover_state cov_cache[RGN_COVER_COUNT];

static inline u32 cov_layer_addr(u16 bank, u32 layer, u32 off)
{
	return ((u32)bank << 8) | (COV_REG_BASE + layer * COV_LAYER_STEP + off);
}

static void cov_write_enable(u16 bank, u32 layer, u8 en, u32 ch)
{
	HalRgnWrite2ByteMsk(cov_layer_addr(bank, layer, COV_OFF_CTRL),
			    en ? 1U : 0U, 0x0001U, ch);
}

static void cov_write_rect(u16 bank, u32 layer,
			   const struct rgn_rect_u16 *rect, u32 ch)
{
	HalRgnWrite2Byte(cov_layer_addr(bank, layer, COV_OFF_HSTART),
			 rect->x, ch);
	HalRgnWrite2Byte(cov_layer_addr(bank, layer, COV_OFF_HEND),
			 (u16)(rect->x + rect->w), ch);
	HalRgnWrite2Byte(cov_layer_addr(bank, layer, COV_OFF_VSTART),
			 rect->y, ch);
	HalRgnWrite2Byte(cov_layer_addr(bank, layer, COV_OFF_VEND),
			 (u16)(rect->y + rect->h), ch);
}

static void cov_write_color(u16 bank, u32 layer, u8 c0, u8 c1, u8 c2, u32 ch)
{
	HalRgnWrite2Byte(cov_layer_addr(bank, layer, COV_OFF_COL01),
			 ((u16)c1 << 8) | c0, ch);
	HalRgnWrite2ByteMsk(cov_layer_addr(bank, layer, COV_OFF_COL2),
			    c2, 0x00FFU, ch);
}

/* Every layer of the six cover banks off, its window and colour zero, straight to the registers. */
static void cov_reset_all_engines(void)
{
	static const struct rgn_rect_u16 zero_rect;
	u16 bank;
	u32 layer;

	memset(cov_cache, 0, sizeof(cov_cache));
	for (bank = COV_BANK_FIRST; bank <= COV_BANK_LAST; bank++) {
		for (layer = 0; layer < RGN_COVER_LAYERS; layer++) {
			cov_write_enable(bank, layer, 0, RGN_CMDQ_DIRECT);
			cov_write_rect(bank, layer, &zero_rect, RGN_CMDQ_DIRECT);
			cov_write_color(bank, layer, 0, 0, 0, RGN_CMDQ_DIRECT);
		}
	}
}

const struct rgn_cover_state *rgn_cover_get_state(u32 hw_cover)
{
	if (hw_cover >= RGN_COVER_COUNT)
		return NULL;
	return &cov_cache[hw_cover];
}

/* ---- Exported cover interface ---- */

/* Starts the bus again also when a GOP user has started it: the installed queues are dropped. */
int MHAL_RGN_CoverInit(void)
{
	rgn_bus_init();
	rgn_active_bits |= RGN_ACTIVE_COVER;
	cov_reset_all_engines();
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_CoverInit);

int MHAL_RGN_CoverDeinit(void)
{
	cov_reset_all_engines();
	/* What waits in the queues goes out before the last user drops them. */
	rgn_bus_flush();

	rgn_active_bits &= ~RGN_ACTIVE_COVER;
	if (rgn_active_bits == 0)
		rgn_bus_deinit();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_CoverDeinit);

int MHAL_RGN_CoverSetColor(u32 cover_id, u32 layer, u32 color)
{
	const struct cov_hw_entry *hw;
	struct rgn_cover_layer *st;
	u8 c0, c1, c2;

	if (cover_id >= RGN_COVER_COUNT)
		return -1;
	if (layer >= RGN_COVER_LAYERS)
		goto out;

	hw = &cov_map[cover_id];
	st = &cov_cache[hw->hw_slot].layers[layer];
	c0 = (color >> 16) & 0xFFU;
	c1 = (color >> 8) & 0xFFU;
	c2 = color & 0xFFU;

	if (st->c0 != c0 || st->c1 != c1 || st->c2 != c2) {
		st->c0 = c0;
		st->c1 = c1;
		st->c2 = c2;
		cov_write_color(hw->bank, layer, c0, c1, c2, hw->cmdq_ch);
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_CoverSetColor);

int MHAL_RGN_CoverSetWindow(u32 cover_id, u32 layer, u32 x, u32 y, u32 w, u32 h)
{
	const struct cov_hw_entry *hw;
	struct rgn_cover_layer *st;
	struct rgn_rect_u16 next;

	if (cover_id >= RGN_COVER_COUNT)
		return -1;
	if (layer >= RGN_COVER_LAYERS)
		goto out;

	hw = &cov_map[cover_id];
	st = &cov_cache[hw->hw_slot].layers[layer];
	next.x = (u16)x;
	next.y = (u16)y;
	next.w = (u16)w;
	next.h = (u16)h;

	if (st->win.x != next.x || st->win.y != next.y ||
	    st->win.w != next.w || st->win.h != next.h) {
		st->win = next;
		cov_write_rect(hw->bank, layer, &next, hw->cmdq_ch);
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_CoverSetWindow);

int MHAL_RGN_CoverEnable(u32 cover_id, u32 layer)
{
	const struct cov_hw_entry *hw;
	struct rgn_cover_layer *st;

	if (cover_id >= RGN_COVER_COUNT)
		return -1;
	if (layer >= RGN_COVER_LAYERS)
		goto out;

	hw = &cov_map[cover_id];
	st = &cov_cache[hw->hw_slot].layers[layer];
	if (!st->enabled) {
		st->enabled = 1;
		cov_write_enable(hw->bank, layer, 1, hw->cmdq_ch);
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_CoverEnable);

int MHAL_RGN_CoverDisable(u32 cover_id, u32 layer)
{
	const struct cov_hw_entry *hw;
	struct rgn_cover_layer *st;

	if (cover_id >= RGN_COVER_COUNT)
		return -1;
	if (layer >= RGN_COVER_LAYERS)
		goto out;

	hw = &cov_map[cover_id];
	st = &cov_cache[hw->hw_slot].layers[layer];
	if (st->enabled) {
		st->enabled = 0;
		cov_write_enable(hw->bank, layer, 0, hw->cmdq_ch);
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_CoverDisable);

int MHAL_RGN_CoverCheckAvailable(u32 cover_id)
{
	return cover_id < RGN_COVER_COUNT ? 0 : -1;
}
EXPORT_SYMBOL(MHAL_RGN_CoverCheckAvailable);
