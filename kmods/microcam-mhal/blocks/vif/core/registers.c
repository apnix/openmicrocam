/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <microcam_linux.h>

#include "capture.h"

/* RIU register layout: mhal-vif.md §§3–5, 7.1, 15. */
static DEFINE_SPINLOCK(register_lock);

static void __iomem *reg_addr(u32 bank, u32 reg)
{
	return mhal_riu_direct(bank, reg);
}

u16 vif_read(u32 bank, u32 reg)
{
	return readw_relaxed(reg_addr(bank, reg));
}

static void put_word(u32 bank, u32 reg, u16 value)
{
	writew_relaxed(value, reg_addr(bank, reg));
}

static void put_byte(void __iomem *addr, u8 mask, u8 value)
{
	writeb_relaxed((readb_relaxed(addr) & ~mask) | (value & mask), addr);
}

static void update(u32 bank, u32 reg, u16 mask, u16 value)
{
	void __iomem *addr = reg_addr(bank, reg);

	if (mask & 0xff)
		put_byte(addr, mask, value);
	if (mask >> 8)
		put_byte(addr + 1, mask >> 8, value >> 8);
}

void vif_reg_update(u32 bank, u32 reg, u16 mask, u16 value)
{
	unsigned long flags;

	spin_lock_irqsave(&register_lock, flags);
	update(bank, reg, mask, value);
	spin_unlock_irqrestore(&register_lock, flags);
}

static void main_control(u32 ch, u32 reg, u16 mask, bool on)
{
	if (!channel_slot(ch))
		vif_reg_update(channel_bank(ch), reg, mask, on ? mask : 0);
}

void vif_ch_rgb_in(u32 ch, bool on)
{
	main_control(ch, 0x06, BIT(12), on);
}

void vif_ch_enable(u32 ch, bool on)
{
	main_control(ch, 0, BIT(15), on);
}

void vif_ch_sw_reset(u32 ch, bool release)
{
	main_control(ch, 0, BIT(0), release);
}

/*
 * The source of a group's main channel (mhal-vif.md §3.1). Sources 5 and 6 are the TDM inputs: both select 4, and 5
 * also sets the TDM routing word .34, whose bit 3 marks channels 4 and 8.
 */
void vif_ch_source(u32 ch, u32 source)
{
	u32 bank = channel_bank(ch);
	bool tdm = source == 5 || source == 6;
	unsigned long flags;

	if (channel_slot(ch))
		return;
	spin_lock_irqsave(&register_lock, flags);
	update(bank, 0, 0x1f00, (tdm ? 4 : source) << 8);
	update(bank, 0x3c, BIT(1), source == 6 ? BIT(1) : 0);
	if (source == 5)
		update(bank, 0x34, 0xfffa, ch == 4 || ch == 8 ? BIT(3) : 0);
	spin_unlock_irqrestore(&register_lock, flags);
}

static void settle_window(u32 bank, unsigned int writes)
{
	while (writes--)
		update(bank, 0x3e, 0xfffe, 0);
}

/*
 * The indirect window (§3.2): .40 names a table and the channel's slot; [15] loads that slot into .46–.49, [8] stores
 * .42–.45 into it. Nothing reports the end of an access, so settle writes follow it.
 */
static void window_open(u32 ch, u8 table)
{
	update(channel_bank(ch), 0x40, 0x1e0f, (u16)table << 8 | channel_slot(ch));
}

static void window_load(u32 ch, u8 table, u16 *data, unsigned int words, unsigned int settle)
{
	u32 bank = channel_bank(ch);
	unsigned int i;

	window_open(ch, table);
	update(bank, 0x40, BIT(15), BIT(15));
	settle_window(bank, settle);
	for (i = 0; i < words; i++)
		data[i] = vif_read(bank, 0x46 + i);
}

static void window_store(u32 ch, u8 table, const u16 *data, unsigned int words)
{
	u32 bank = channel_bank(ch);
	unsigned int i;

	for (i = 0; i < words; i++)
		put_word(bank, 0x42 + i, data[i]);
	window_open(ch, table);
	update(bank, 0x40, BIT(8), BIT(8));
	settle_window(bank, 3);
}

/* Bits [11:8] of the format word are the frame mask; they come from the last load of the window. */
void vif_ch_format(u32 ch, u8 a, u8 b, u8 c)
{
	unsigned long flags;
	u16 word;

	spin_lock_irqsave(&register_lock, flags);
	word = (vif_read(channel_bank(ch), 0x46) & 0xf00) | a | b << 2 | c << 4;
	window_store(ch, 2, &word, 1);
	spin_unlock_irqrestore(&register_lock, flags);
}

void vif_ch_frame_mask(u32 ch, u32 selection)
{
	static const u16 patterns[] = { 0, 0x800, 0, 0x200, 0xc00 };
	unsigned long flags;
	u16 word;

	if (selection == 2 || selection >= ARRAY_SIZE(patterns))
		pr_warn("vif: invalid frame mask %u\n", selection);
	spin_lock_irqsave(&register_lock, flags);
	update(channel_bank(ch), 0x4a, 0xffff, 0);
	window_load(ch, 2, &word, 1, 3);
	word &= ~0xf00;
	if (selection < ARRAY_SIZE(patterns))
		word |= patterns[selection];
	window_store(ch, 2, &word, 1);
	spin_unlock_irqrestore(&register_lock, flags);
}

void vif_write_crop(u32 ch, u16 x, u16 y, u16 width, u16 height, bool enable)
{
	const u16 rect[] = { x, x + width - 1, y, y + height - 1 };
	u32 bank = channel_bank(ch);
	unsigned long flags;

	spin_lock_irqsave(&register_lock, flags);
	window_store(ch, 4, rect, ARRAY_SIZE(rect));
	if (enable)
		put_word(bank, 0x4b, vif_read(bank, 0x4b) | BIT(channel_slot(ch)));
	spin_unlock_irqrestore(&register_lock, flags);
}

void vif_ch_crop(u32 ch, u16 x, u16 y, u16 width, u16 height)
{
	vif_write_crop(ch, x, y, width, height, true);
}

/*
 * Table 6 holds both line counts and the pixel count, and the writer puts the other words back. As in stock, they are
 * loaded before table 6 is named, so they come from the table named last (mhal-vif.md §3.2).
 */
static void set_line(u32 ch, unsigned int line_index, u16 line)
{
	u32 bank = channel_bank(ch);
	unsigned long flags;
	u16 counts[4];
	unsigned int i;

	spin_lock_irqsave(&register_lock, flags);
	update(bank, 0x40, BIT(15), BIT(15));
	for (i = 0; i < ARRAY_SIZE(counts); i++)
		counts[i] = vif_read(bank, 0x46 + i);
	counts[line_index] = line;
	window_store(ch, 6, counts, ARRAY_SIZE(counts));
	spin_unlock_irqrestore(&register_lock, flags);
}

void vif_ch_line0(u32 ch, u16 line)
{
	set_line(ch, 0, line);
}

void vif_write_line1(u32 ch, u16 line)
{
	set_line(ch, 1, line);
}

void vif_ch_received(u32 ch, struct vif_size *size)
{
	u32 bank = channel_bank(ch);

	size->width = vif_read(bank, 0x54) & 0x1fff;
	size->height = vif_read(bank, 0x55) & 0x1fff;
}

void HalVif_GetInfo(u32 ch, struct vif_ch_info *info)
{
	unsigned long flags;
	u32 bank = channel_bank(ch);
	u16 ctl, fmt, crop[4];

	if (ch >= VIF_CHNS || !info)
		return;
	spin_lock_irqsave(&register_lock, flags);
	ctl = vif_read(bank, 0);
	window_load(ch, 2, &fmt, 1, 5);
	window_load(ch, 4, crop, ARRAY_SIZE(crop), 5);
	info->enabled = !!(ctl & BIT(15));
	info->source = (ctl >> 8) & 0x1f;
	info->rgb = !!(vif_read(bank, 6) & BIT(12));
	info->precision = (fmt >> 4) & 3;
	info->source_copy = info->source;
	info->crop_width = crop[1] + 1 - crop[0];
	info->crop_height = crop[3] + 1 - crop[2];
	info->pixel_count = vif_read(bank, 0x50) & 0x1fff;
	info->line_count = vif_read(bank, 0x51) & 0x1fff;
	info->crop_x = crop[0];
	info->crop_y = crop[2];
	spin_unlock_irqrestore(&register_lock, flags);
}
EXPORT_SYMBOL(HalVif_GetInfo);

u8 DrvVif_GetSensorInputFmt(u32 ch)
{
	struct vif_ch_info info;

	if (ch >= VIF_CHNS)
		return 0;
	HalVif_GetInfo(ch, &info);
	return info.rgb;
}
EXPORT_SYMBOL(DrvVif_GetSensorInputFmt);

void vif_ch_irq(u32 ch, u8 bits, bool mask)
{
	u32 bank = channel_bank(ch);
	u16 field = (u16)(bits & 0xf) << (4 * channel_slot(ch));
	unsigned long flags;

	spin_lock_irqsave(&register_lock, flags);
	if (mask)
		update(bank, 0x64, 0xf, 0xf);
	update(bank, 0x60, field, mask ? field : 0);
	spin_unlock_irqrestore(&register_lock, flags);
}

void vif_ch_irq_clear(u32 ch, u8 bits)
{
	put_word(channel_bank(ch), 0x6a, (u16)(bits & 0xf) << (4 * channel_slot(ch)));
}

void vif_block_irqs(void)
{
	u32 ch;

	for (ch = 0; ch < VIF_CHNS; ch++)
		vif_ch_irq(ch, 0xf, true);
}

int DrvVif_EnableInterrupt(u32 ch, u32 on)
{
	u32 bank = channel_bank(ch);
	unsigned long flags;

	if (ch < VIF_CHNS && !channel_slot(ch)) {
		spin_lock_irqsave(&register_lock, flags);
		update(bank, 0x5b, 0x1ff, 0xff);
		if (on) {
			update(bank, 0x5d, 0x1ff, 0xff);
			update(bank, 0x5d, 0x1ff, 0);
			update(bank, 0x5b, 0x1ff, 0);
		}
		spin_unlock_irqrestore(&register_lock, flags);
	}
	return 1;
}
EXPORT_SYMBOL(DrvVif_EnableInterrupt);

void vif_fifo_select(u32 fifo, u32 ch, bool vc)
{
	vif_reg_update(VIF_ROUTE_BANK, 8 + fifo, 0x1f0f,
		       ch / 4 | ((channel_slot(ch) | (vc ? 0x10 : 0)) << 8));
}

void vif_fifo_vc(u32 fifo, bool on)
{
	vif_reg_update(VIF_ROUTE_BANK, 8 + fifo, 0x1f00, on ? BIT(12) : 0);
}

void vif_fifo_merge(u32 fifo, u32 mode)
{
	u16 bit;

	if (fifo >= 4)
		return;
	bit = fifo < 2 ? BIT(0) : BIT(4);
	vif_reg_update(VIF_ROUTE_BANK, 0, bit, ((fifo & 1) || !mode) ? bit : 0);
}

void vif_route_pipe(u32 pipe, u32 ch, bool on)
{
	u16 sel = on ? (ch / 4 | (channel_slot(ch) << 8)) : 0x304;

	vif_reg_update(VIF_ROUTE_BANK, 0x10 + pipe, 0x307, sel);
	WRITE_ONCE(vif.pipe[pipe].ch, on ? ch : VIF_UNROUTED);
}

static void pulse(u32 bank, u32 reg, u16 bit, u16 restore)
{
	update(bank, reg, bit, 0);
	update(bank, reg, bit, restore);
}

static void pulse_aff(u32 group)
{
	u16 bit = BIT(8 + group);

	pulse(VIF_DMA_RESET_BANK, 9, bit, bit);
}

void vif_aff_reset(u32 group)
{
	unsigned long flags;

	if (group >= VIF_GROUPS)
		return;
	spin_lock_irqsave(&register_lock, flags);
	pulse_aff(group);
	update(VIF_DMA_RESET_BANK, 0x18, BIT(group), BIT(group));
	spin_unlock_irqrestore(&register_lock, flags);
}

static void pulse_pipe(u32 pipe)
{
	u16 bit = BIT(pipe);

	pulse(VIF_PIPE_RESET_BANK, 0x46, bit,
	      vif_read(VIF_PIPE_RESET_BANK, 0x46) & bit);
}

void vif_wdma_reset(u32 dma)
{
	unsigned long flags;
	u32 index;
	u16 bit;
	bool reset_all;

	if (dma >= VIF_RINGS)
		return;
	bit = BIT(3 + dma / 4);
	reset_all = dma < 4 && mc_chip_revision() == 1;
	spin_lock_irqsave(&register_lock, flags);
	pulse(VIF_DMA_RESET_BANK, 9, bit, bit);
	if (reset_all) {
		for (index = 4; index <= 6; index++)
			update(VIF_DMA_RESET_BANK, 9, BIT(index), 0);
		for (index = 4; index <= 6; index++)
			update(VIF_DMA_RESET_BANK, 9, BIT(index), BIT(index));
	}
	if (dma >= 8)
		pulse_pipe(dma - 8);
	spin_unlock_irqrestore(&register_lock, flags);
}

bool vif_hw_mask(u32 ch)
{
	return !!(vif_read(channel_bank(ch), 8 + channel_slot(ch)) & 1);
}

static bool group_masked(u32 ch)
{
	u32 first = ch & ~3u, i;

	for (i = 0; i < VIF_CHNS / VIF_GROUPS; i++)
		if (!vif_hw_mask(first + i))
			return false;
	return true;
}

/*
 * A masked input that comes back restarts its datapath (mhal-vif.md §3.3): the async FIFOs that take its group when
 * the whole group was masked, then the live pipes those FIFOs feed from its slot.
 */
static void recover_channel(u32 ch)
{
	u32 slot = channel_slot(ch), group = ch / 4;
	bool whole_group = group_masked(ch);
	u16 live = vif_read(VIF_PIPE_RESET_BANK, 0x41);
	u32 fifo, pipe;
	u8 feeding = 0;

	for (fifo = 0; fifo < VIF_GROUPS; fifo++) {
		if ((vif_read(VIF_ROUTE_BANK, 8 + fifo) & 0xf) != group)
			continue;
		feeding |= BIT(fifo);
		if (whole_group)
			pulse_aff(fifo);
	}
	for (pipe = 0; pipe < VIF_PIPES; pipe++) {
		u16 route = vif_read(VIF_ROUTE_BANK, 0x10 + pipe);

		if (!(route & 4) && (feeding & BIT(route & 3)) &&
		    (route >> 8 & 3) == slot && (live & BIT(pipe)))
			pulse_pipe(pipe);
	}
}

int vif_hw_set_mask(u32 ch, bool on)
{
	unsigned long flags;
	bool old;

	spin_lock_irqsave(&register_lock, flags);
	old = vif_hw_mask(ch);
	if (old && !on)
		recover_channel(ch);
	update(channel_bank(ch), 8 + channel_slot(ch), 1, on);
	spin_unlock_irqrestore(&register_lock, flags);
	return old;
}

u16 vif_efuse(u32 bank_reg)
{
	return readw_relaxed((void __iomem *)(MHAL_RIU_VIRT_BASE +
					    ((bank_reg << 1) & 0x1fffffe)));
}

static bool full_otp(void)
{
	u16 primary = vif_read(0x101f, 0x2e) & 3;
	u16 secondary = vif_read(0x101f, 0x2f) & 3;

	if (primary == 0)
		return true;
	if (primary == 3)
		return secondary == 0 || secondary == 3 ||
		       !(vif_read(0x101f, 0x2c) & 0x800);
	return !(vif_read(0x101f, 0x26) & 0x800);
}

bool vif_otp_pipe(u32 pipe)
{
	return pipe < 6 || full_otp();
}

bool vif_otp_port(u32 port)
{
	return port == 0 || full_otp();
}
