/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <mhal/pads.h>

#include "bus.h"

/* Non-CSI input setup: mhal-vif.md §§3, 6, 9–10. */
enum { INPUT_CLOCK = 0x113a, BT_HEIGHT_LIMIT = 0x870 };
enum { BT_FIELD = BIT(10), BT_SWAP_YC = BIT(4), BT_SWAP_UV = BIT(5) };

static struct vif_size bt_size[VIF_CHNS];
static u16 bt_min_height[VIF_GROUPS] = { [0 ... VIF_GROUPS - 1] = BT_HEIGHT_LIMIT };

static void clear_bt_group(u32 group)
{
	memset(&bt_size[group * CHANNELS_PER_GROUP], 0, CHANNELS_PER_GROUP * sizeof(*bt_size));
	bt_min_height[group] = BT_HEIGHT_LIMIT;
}

int vif_bus_dt(struct device_node *node)
{
	u32 group;

	vif_bus_read_pads(node);
	for (group = 0; group < VIF_GROUPS; group++)
		clear_bt_group(group);
	return 0;
}

static void set_input_clock(u32 group, u16 value)
{
	u32 shift = group & 1 ? 8 : 0;

	vif_reg_update(INPUT_CLOCK, 0x28 + group / 2, 0x7f << shift, value << shift);
}

void vif_bus_pclk(u32 ch, u32 pad)
{
	if (ch % CHANNELS_PER_GROUP || ch >= VIF_CHNS)
		return;
	if (pad == 1 || pad == 2)
		pad = 3 - pad;
	set_input_clock(channel_group(ch), pad << 2);
}

static void set_bt_clock(u32 group)
{
	vif_reg_update(INPUT_CLOCK, 0x27, 0xf, 0xc);
	set_input_clock(0, 0x40);
	if (group)
		set_input_clock(group, group == 3 ? 0x40 : 0x60);
}

/* .07: [12] set, [9:8] set, [1] and [0] clear, for BT656 and parallel alike. */
static void set_sync_timing(u32 bank)
{
	vif_reg_update(bank, 0x07, BIT(12) | GENMASK(9, 8) | GENMASK(1, 0), BIT(12) | GENMASK(9, 8));
}

static void setup_bt656_sync(u32 ch)
{
	u32 bank = channel_reg_bank(ch);

	vif_ch_rgb_in(ch, false);
	vif_reg_update(bank, 0x06, GENMASK(9, 7), GENMASK(9, 8));
	set_sync_timing(bank);
	vif_reg_update(bank, 0x30, GENMASK(1, 0), BIT(1));
	vif_reg_update(bank, 0x31, GENMASK(1, 0), 3);
	writew_relaxed(0xffff, mhal_riu_direct(bank, 0x33));
}

int vif_bus_group_cfg(u32 group, const struct vif_group_cfg *cfg)
{
	static const u16 tdm_mux[] = { 0, BIT(8), GENMASK(9, 8) };
	u32 ch = group * CHANNELS_PER_GROUP;
	u32 bank = channel_reg_bank(ch);
	/* The fixed pad map is its own inverse (mhal-vif.md §2.4). */
	u32 pad = channel_group(DrvVif_GetDevIDBySNRPadID(group, 0));
	bool bt656 = cfg->intf == VIF_BT656;
	bool muxed = cfg->mux < ARRAY_SIZE(tdm_mux);
	u16 tdm_mask = BIT(2), tdm = cfg->edge == 2 ? BIT(2) : 0;

	if (cfg->intf == VIF_PARALLEL) {
		vif_fifo_vc(group, false);
		return 0;
	}

	if (mhal_pads_by_block())	/* the ITU input's pad enable, a pad setting */
		vif_reg_update(PAD_TOP, 0x58 + group / 2, BIT(0), BIT(0));
	if (muxed) {
		tdm_mask |= GENMASK(9, 8) | BIT(6);
		tdm |= tdm_mux[cfg->mux] | (cfg->mux ? BIT(6) : 0);
	}
	vif_reg_update(bank, 0x3c, tdm_mask, tdm);
	vif_reg_update(bank, 0x3c, BIT(0), BIT(0));
	DrvVif_SetIOPad(pad, bt656 ? 3 : 4, 0);

	if (muxed) {
		if (cfg->mux)
			vif_fifo_vc(group, true);
		if (cfg->edge == 0 || cfg->edge == 2)
			set_bt_clock(group);
	} else {
		pr_warn("vif: %s has no multiplex mode %u\n",
			bt656 ? "BT656" : "BT1120", cfg->mux);
	}

	vif_reg_update(bank, 0, BIT(1), 0);
	vif_ch_source(ch, bt656 ? 5 : 6);
	if (bt656)
		setup_bt656_sync(ch);
	else
		vif_ch_rgb_in(ch, false);
	return 0;
}

int vif_bus_group_on(u32 group, bool on)
{
	u32 first = group * CHANNELS_PER_GROUP;

	if (!on)
		vif_ch_enable(first, false);
	vif_ch_sw_reset(first, on);
	if (!on)
		clear_bt_group(group);
	return 0;
}

void vif_bus_bt_size(u32 ch, struct vif_size *size)
{
	*size = bt_size[ch];
}

u8 vif_bus_field(u32 ch)
{
	if (ch % CHANNELS_PER_GROUP || ch >= VIF_CHNS)
		return 0;
	return !!(readw_relaxed(mhal_riu_direct(channel_reg_bank(ch), 0x30)) & BT_FIELD);
}

u32 vif_bus_yc_swap(u32 ch)
{
	return !!(readw_relaxed(mhal_riu_direct(channel_reg_bank(ch), 0x3c)) & BT_SWAP_YC);
}

static void set_bt_order(u32 ch, u32 pixel)
{
	u32 bank = channel_reg_bank(ch);
	u16 order;

	switch (pixel) {
	case 0:    order = BT_SWAP_YC; break;
	case 0xe:  order = 0; break;
	case 0xf:  order = BT_SWAP_UV | BT_SWAP_YC; break;
	case 0x10: order = BT_SWAP_UV; break;
	default:   return;
	}
	vif_reg_update(bank, 0x3c, BT_SWAP_UV | BT_SWAP_YC, order);
}

static void configure_bt_device(u32 ch, const struct vif_dev_cfg *cfg)
{
	u32 group = channel_group(ch);
	u32 first = group * CHANNELS_PER_GROUP;
	u32 slot, height, margin;
	u16 line;

	bt_size[ch] = (struct vif_size) { cfg->width, cfg->height };
	vif_ch_frame_mask(ch, 0);
	if (cfg->height && cfg->height < bt_min_height[group])
		bt_min_height[group] = cfg->height;
	height = bt_min_height[group];
	margin = height < 480 ? 3 : height < 720 ? 4 : 5;
	line = height - height * margin / 10;

	for (slot = 0; slot < CHANNELS_PER_GROUP; slot++) {
		vif_ch_format(first + slot, 0, 1, 2);
		vif_ch_line0(first + slot, line);
	}
	set_bt_order(ch, cfg->pixel);
	vif_ch_frame_mask(ch, cfg->frame_mask);
}

static void set_parallel_clock(u32 ch, u32 pad)
{
	u32 group = channel_group(ch);
	u16 value;

	if (pad >= 2)
		return;
	value = pad ? 0x18 : 0x10;
	vif_reg_update(INPUT_CLOCK, 0x27, 0xf << (8 * pad), 0xc << (8 * pad));
	set_input_clock(0, value);
	if (group == 1 || group == 2)
		set_input_clock(group, value);
}

static int configure_parallel_device(u32 ch, const struct vif_dev_cfg *cfg)
{
	static const s8 precision_code[] = { 0, 1, 3, -1, 2 };
	u32 bank = channel_reg_bank(ch);
	u8 pad = READ_ONCE(vif.group[channel_group(ch)].pad);

	if (cfg->precision >= ARRAY_SIZE(precision_code) || precision_code[cfg->precision] < 0) {
		pr_warn("vif: parallel input rejects precision code %u\n", cfg->precision);
		return -1;
	}

	set_parallel_clock(ch, pad);
	vif_ch_rgb_in(ch, true);
	vif_ch_frame_mask(ch, 0);
	vif_ch_format(ch, 0, 0, precision_code[cfg->precision]);

	if (ch % CHANNELS_PER_GROUP == 0) {
		vif_reg_update(bank, 0x06, GENMASK(9, 8), 0);
		set_sync_timing(bank);
	}
	vif_ch_crop(ch, cfg->x, cfg->y, cfg->width, cfg->height);
	vif_ch_source(ch, 3);
	vif_ch_line0(ch, cfg->height - cfg->height / 10);
	return 0;
}

int vif_bus_dev_cfg(u32 dev, const struct vif_dev_cfg *cfg)
{
	if (vif.group[channel_group(dev)].intf == VIF_PARALLEL)
		return configure_parallel_device(dev, cfg);
	configure_bt_device(dev, cfg);
	return 0;
}
