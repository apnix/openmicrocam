/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <microcam_linux.h>
#include "frame.h"

/* WDMA bank and engine layout: mhal-vif.md §4. */
static const u16 dma_banks[] = { 0x1308, 0x130b, 0x1348, 0x1349 };
static const u8 fence_reg[] = { 0x18, 0x38, 0x1a, 0x3a };

static void __iomem *engine(u32 ring, u32 reg)
{
	return mhal_riu_direct(dma_banks[ring / 4], (ring % 4) * 0x20 + reg);
}

static void __iomem *shared(u32 ring, u32 reg)
{
	return mhal_riu_direct(dma_banks[ring / 4], reg);
}

static void update_byte(void __iomem *addr, u8 mask, u8 value)
{
	writeb_relaxed((readb_relaxed(addr) & ~mask) | (value & mask), addr);
}

static void field(void __iomem *addr, u16 mask, u16 value)
{
	if (mask & 0xff)
		update_byte(addr, mask, value);
	if (mask >> 8)
		update_byte(addr + 1, mask >> 8, value >> 8);
}

static void raw_store(u32 ring, bool on)
{
	u32 shift = ring < 8 ? (ring % 4) * 4 : ring - 8;
	u32 reg = ring < 4 ? 0x10 : ring < 8 ? 0x12 : 0x13;

	vif_reg_update(0x1302, reg, BIT(shift), on ? BIT(shift) : 0);
	if (ring == 7)
		vif_reg_update(0x1303, 1, BIT(0), 0);
}

void frame_dma_trigger(u32 ring)
{
	void __iomem *reg = engine(ring, 0x10);

	update_byte(reg, BIT(1), BIT(1));
	update_byte(reg, BIT(0), BIT(0));
}

/* A base in 16-byte units; no address leaves the empty marker (§4.2). */
static void set_base(u32 ring, bool second, u32 addr)
{
	u32 units = (addr & 0x7fffffff) >> 4;
	void __iomem *base = engine(ring, second ? 0x0e : 0x08);

	writew_relaxed(units ? units : second ? 0xff : 0, base);
	writew_relaxed(units ? units >> 16 : BIT(15), base + 4);
}

static void clear_bases(u32 ring)
{
	set_base(ring, false, 0);
	set_base(ring, true, 0);
}

static void fbc_enable(u32 ring, bool enabled)
{
	u8 bit = BIT(4 + ring % 4);

	update_byte(shared(ring, 0x78), bit, enabled ? bit : 0);
}

static void fbc_width(u32 ring, u32 width)
{
	field(shared(ring, 0x58 + ring % 4), 0x1fff, width - 1);
}

void frame_dma_fbc_off(u32 ring)
{
	fbc_enable(ring, false);
	fbc_width(ring, 0);
}

void frame_dma_index(u32 ring, u32 mode)
{
	field(engine(ring, 3), 0x30, mode << 4);
}

void frame_dma_stop(u32 ring)
{
	field(engine(ring, 0), BIT(4), 0);
}

void frame_dma_raw_off(u32 ring)
{
	field(engine(ring, 0), BIT(0), 0);
	clear_bases(ring);
	raw_store(ring, false);
	frame_dma_trigger(ring);
}

static u32 line_pitch(u32 width, u32 code)
{
	switch (code) {
	case 5:
		return DIV_ROUND_UP(width, 64) * 5;
	case 6:
		return DIV_ROUND_UP(width, 8);
	case 7:
		return DIV_ROUND_UP(width, 32) * 3;
	default:
		return DIV_ROUND_UP(width, 16);
	}
}


int frame_dma_config(u32 ring, u32 width, u32 height, u32 input,
		     bool fbc, bool fields)
{
	u32 code, package, burst = 0x40, threshold = 0x1e;
	u32 shift = (ring % 4) * 4;
	void __iomem *layout = shared(ring, 0x79);

	if (input > 3 && input != 10)
		return -1;
	code = input == 10 ? 10 : input + 4;

	/* The frame: format, line pitch, width, height; no buffer yet. */
	field(engine(ring, 0), 0x0f80, (code == 10 ? 6 : code) << 8);
	field(engine(ring, 1), 0x1fff, min(line_pitch(width, code), 0xfffU));
	writew_relaxed(DIV_ROUND_UP(width, fbc ? 8 : 4) - 1, engine(ring, 4));
	field(engine(ring, 5), 0x9fff, BIT(15) | (height - 1));
	field(layout, 7 << shift, (input & 3) << shift | (code == 6 ? 0 : BIT(shift + 2)));
	clear_bases(ring);
	fbc_enable(ring, fbc);
	if (fbc)
		fbc_width(ring, width);
	raw_store(ring, true);

	/* The bus: request threshold and burst by package. */
	package = mc_package_type();
	if (package == 2 || package == 0x30) {
		threshold = 0x11;
		burst = 0x3e;
	} else if (width == 0x500 && fbc) {
		threshold = 0x14;
		burst = 0x30;
	}
	field(engine(ring, 0x0c), 0x3fff, 15 << 8 | threshold);
	field(engine(ring, 0x0d), 0xff, burst);
	field(engine(ring, 0x16), BIT(15), BIT(15));
	field(engine(ring, 0x12), BIT(15), 0);
	frame_dma_trigger(ring);
	if (fields)
		frame_dma_index(ring, 3);
	return 0;
}

static void set_fence(u32 ring, u16 index)
{
	writew_relaxed(index, shared(ring, fence_reg[ring % 4]));
}

void frame_dma_arm(u32 ring, u32 addr, u32 field_addr, u16 pitch, u8 index,
		   bool fields, bool first)
{
	set_base(ring, false, addr);
	if (fields)
		set_base(ring, true, field_addr);
	else
		set_fence(ring, index);
	field(engine(ring, 1), 0x1fff, pitch);
	field(engine(ring, 0), 0x3000, (addr >> 31) << 12);
	if (first)
		field(engine(ring, 0), BIT(0), BIT(0));
	frame_dma_trigger(ring);
}

void frame_dma_invalidate(u32 ring)
{
	set_base(ring, false, 0);
	set_fence(ring, 0xff);
}

u32 frame_dma_fence(u32 ring)
{
	return readw_relaxed(shared(ring, fence_reg[ring % 4] + 1));
}

u32 frame_dma_done(u32 ring)
{
	void __iomem *base = engine(ring, 0x14);

	return (readw_relaxed(base) | (readw_relaxed(base + 4) & 0xfff) << 16) << 4;
}

void frame_dma_size(u32 ring, struct vif_size *size)
{
	size->width = readw_relaxed(engine(ring, 4));
	size->height = readw_relaxed(engine(ring, 5)) & 0x1fff;
}
