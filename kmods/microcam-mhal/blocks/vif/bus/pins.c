/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/io.h>
#include <linux/module.h>
#include <mhal/clocks.h>
#include <mhal/dt.h>
#include <mhal/pads.h>

#include "bus.h"

/* Sensor pins and clocks: mhal-vif.md §6, DT keys in mhal-core.md §7. */
enum { PAD_INPUT = 0x103e, CHIP_TOP = 0x101e, MCLK = 0x1038 };
enum pad_bus { PAD_PARALLEL, PAD_CSI, PAD_BT656 = 3, PAD_BT1120 };

/*
 * A pad's settings, one block per bus. Inside a block: the sensor's power-down and reset lines, its clock, then
 * the data lines; the pins are set in this order.
 */
enum pad_option {
	CSI_DOWN, CSI_RESET, CSI_CLOCK, CSI_CONTROL, CSI_INPUT,
	PAR_DOWN, PAR_RESET, PAR_CLOCK, PAR_INPUT,
	BT656_CLOCK, BT656_INPUT, BT1120_INPUT, PAD_OPTIONS,
	CSI_PINS = CSI_INPUT + 1, PAR_PINS = PAR_INPUT + 1 - PAR_DOWN,
};

#define PAD_KEY(pad, suffix) "vif_sr" #pad "_" suffix
#define CSI_KEYS(pad) \
	[CSI_DOWN] = PAD_KEY(pad, "mipi_pdn_mode"), \
	[CSI_RESET] = PAD_KEY(pad, "mipi_rst_mode"), \
	[CSI_CLOCK] = PAD_KEY(pad, "mipi_mclk_mode"), \
	[CSI_CONTROL] = PAD_KEY(pad, "mipi_ctrl_mode"), \
	[CSI_INPUT] = PAD_KEY(pad, "mipi_mode")
#define PAR_KEYS(pad) \
	[PAR_DOWN] = PAD_KEY(pad, "par_pdn_mode"), \
	[PAR_RESET] = PAD_KEY(pad, "par_rst_mode"), \
	[PAR_CLOCK] = PAD_KEY(pad, "par_mclk_mode"), \
	[PAR_INPUT] = PAD_KEY(pad, "par_mode"), \
	[BT656_CLOCK] = PAD_KEY(pad, "bt656_mclk_mode"), \
	[BT656_INPUT] = PAD_KEY(pad, "bt656_mode"), \
	[BT1120_INPUT] = PAD_KEY(pad, "bt1120_mode")

static const char *const pad_keys[VIF_GROUPS][PAD_OPTIONS] = {
	{ CSI_KEYS(0), PAR_KEYS(0) }, { CSI_KEYS(1), PAR_KEYS(1) },
	{ CSI_KEYS(2) }, { CSI_KEYS(3) },
};

static const char *const fractional_keys[] = {
	PAD_KEY(0, "mclk_37p125"), PAD_KEY(1, "mclk_37p125"),
	PAD_KEY(2, "mclk_37p125"), PAD_KEY(3, "mclk_37p125"),
};

/* each sensor pad's MCLK by its name in the clock generator */
static const char *const mclk_names[VIF_GROUPS] = { "sr00_mclk", "sr1_mclk", "sr01_mclk", "sr2_mclk" };

static u8 pad_modes[VIF_GROUPS][PAD_OPTIONS];
static u8 fractional_clock[VIF_GROUPS];
static struct mhal_pads vif_pads;
static struct mhal_clk mclks[VIF_GROUPS];

void vif_bus_read_pads(struct device_node *node)
{
	u32 pad, key, value;

	for (pad = 0; pad < VIF_GROUPS; pad++) {
		for (key = 0; key < PAD_OPTIONS; key++) {
			const char *name = pad_keys[pad][key];

			if (name && !mhal_dt_u32(node, name, &value))
				pad_modes[pad][key] = value;
		}
	}
	for (pad = 0; pad < VIF_GROUPS; pad++) {
		if (!mhal_dt_u32(node, fractional_keys[pad], &value))
			fractional_clock[pad] = value;
	}
	mhal_pads_get(&vif_pads, node);
	if (!mhal_clks_by_block())
		for (pad = 0; pad < VIF_GROUPS; pad++)
			mhal_clk_get(&mclks[pad], node, mclk_names[pad]);
}

void vif_bus_put_pads(void)
{
	u32 pad;

	mhal_pads_put(&vif_pads);
	for (pad = 0; pad < VIF_GROUPS; pad++)
		mhal_clk_put(&mclks[pad]);
}

struct pin_field {
	u8 reg, lo, hi;
};

static void set_field(u32 bank, const struct pin_field *field, u16 value)
{
	vif_reg_update(bank, field->reg, GENMASK(field->hi, field->lo),
		       value << field->lo);
}

/* The pin fields in the order of their options. */
static const struct pin_field csi_pins[VIF_GROUPS][CSI_PINS] = {
	{ { 0x69, 8, 9 }, { 0x69, 7, 7 }, { 0x69, 6, 6 }, { 0x69, 4, 5 }, { 0x69, 0, 2 } },
	{ { 0x75, 12, 13 }, { 0x75, 8, 8 }, { 0x75, 4, 4 }, { 0x75, 0, 1 }, { 0x6b, 8, 10 } },
	{ { 0x69, 15, 15 }, { 0x69, 13, 14 }, { 0x7a, 4, 5 }, { 0x7a, 0, 1 }, { 0x69, 10, 10 } },
	{ { 0x76, 12, 12 }, { 0x76, 8, 9 }, { 0x76, 4, 5 }, { 0x76, 0, 1 }, { 0x6b, 12, 12 } },
};

static const struct pin_field parallel_pins[2][PAR_PINS] = {
	{ { 0x69, 8, 9 }, { 0x69, 7, 7 }, { 0x69, 6, 6 }, { 0x6a, 4, 5 } },
	{ { 0x75, 12, 13 }, { 0x75, 8, 8 }, { 0x75, 4, 4 }, { 0x6b, 4, 6 } },
};

static void set_pins(u32 pad, const struct pin_field *pins, u32 first, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++)
		set_field(PAD_TOP, &pins[i], pad_modes[pad][first + i]);
}

/* Disable the other input paths on the balls selected for CSI. */
static void isolate_csi_pins(u32 pad)
{
	static const struct { u8 start, last; } ranges[] = {
		[1] = { 0x1d, 0x26 }, [2] = { 0x21, 0x26 },
		[3] = { 0x1b, 0x20 }, [4] = { 0x1d, 0x22 },
	};
	const struct pin_field *mux = &csi_pins[pad][CSI_INPUT];
	u16 selection = readw_relaxed(mhal_riu_direct(PAD_TOP, mux->reg));
	u8 mode = (selection & GENMASK(mux->hi, mux->lo)) >> mux->lo;
	u8 reg, last, offset = (pad & 1) ? 0x14 : 0;

	if (pad >= 2 && mode)
		mode = 3;
	if (!mode || mode >= ARRAY_SIZE(ranges))
		return;

	last = ranges[mode].last + offset;
	for (reg = ranges[mode].start + offset; reg <= last; reg++) {
		vif_reg_update(PAD_INPUT, reg, BIT(4) | BIT(6), 0);
	}
}


static void setup_bt_pins(u32 pad, bool wide)
{
	u32 pin_set = pad & 1;
	u32 wide_reg = pin_set ? 0x77 : 0x6a;
	u32 wide_shift = pin_set ? 0 : 8;

	set_field(PAD_TOP, &csi_pins[pin_set][CSI_CONTROL], 0);
	vif_reg_update(PAD_TOP, wide_reg, 3 << wide_shift,
		       wide ? pad_modes[pin_set][BT1120_INPUT] << wide_shift : 0);
	vif_reg_update(PAD_TOP, pin_set ? 0x6b : 0x6a, 0xf,
		       wide ? 0 : pad_modes[pin_set][BT656_INPUT]);
	if (!wide && pad < 2)
		set_field(PAD_TOP, &csi_pins[pad][CSI_CLOCK], pad_modes[pad][BT656_CLOCK]);
}

/* Where the pads are pinctrl's: those of a sensor pad and bus are the VIF node's state sr<pad>-<bus>. */
static int select_pad_state(u32 pad, u32 bus)
{
	static const char *const buses[] = {
		[PAD_PARALLEL] = "parallel", [PAD_CSI] = "mipi", [PAD_BT656] = "bt656", [PAD_BT1120] = "bt1120",
	};
	char state[16];

	/* the buses no sensor pad has, and the parallel and BT1120 inputs pads 2 and 3 do not have */
	if (bus >= ARRAY_SIZE(buses) || !buses[bus] || (pad >= 2 && (bus == PAD_PARALLEL || bus == PAD_BT1120)))
		return -2;
	snprintf(state, sizeof(state), "sr%u-%s", pad, buses[bus]);
	if (mhal_pads_select(&vif_pads, state)) {
		pr_warn("vif: no %s pads of sensor pad %u in the device tree\n", buses[bus], pad);
		return -2;
	}
	return 0;
}

int DrvVif_SetIOPad(u32 pad, u32 bus, u32 cfg)
{
	if (pad >= VIF_GROUPS)
		return -2;

	/* All pads in off; where the pads are pinctrl's the IPL turned it off and nothing turns it on. */
	if (mhal_pads_by_block())
		vif_reg_update(CHIP_TOP, 0x50, BIT(15), 0);
	if (pad == 3)
		vif_fifo_merge(3, 1);
	if (!mhal_pads_by_block())
		return select_pad_state(pad, bus);

	switch (bus) {
	case PAD_CSI:
		set_pins(pad, csi_pins[pad], CSI_DOWN, CSI_PINS);
		isolate_csi_pins(pad);
		return 0;
	case PAD_BT656:
		setup_bt_pins(pad, false);
		return 0;
	case PAD_BT1120:
		if (pad < 2) {
			setup_bt_pins(pad, true);
			return 0;
		}
		break;
	case PAD_PARALLEL:
		if (pad < 2) {
			set_pins(pad, parallel_pins[pad], PAR_DOWN, PAR_PINS);
			return 0;
		}
		break;
	}
	return -2;
}
EXPORT_SYMBOL(DrvVif_SetIOPad);

static int clock_source(u32 khz)
{
	static const u32 frequencies[] = {
		27000, 72000, 61700, 54000, 48000, 43200,
		36000, 24000, 21600, 12000, 5400, 37125,
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(frequencies); i++)
		if (frequencies[i] == khz)
			return i;
	return -1;
}

int DrvVif_SetMclk(u32 pad, u32 on, u32 khz)
{
	static const struct pin_field outputs[] = {
		{ 0x62, 8, 13 }, { 0x65, 8, 13 }, { 0x65, 0, 5 }, { 0x66, 8, 13 },
	};
	int source = clock_source(khz);
	u16 clock = on && source >= 0 ? source << 2 : 1;

	/* where the generator is the clock framework's, the clock is; 1038.62[3:0] is no clock of it and is left */
	if (!mhal_clks_by_block()) {
		if (pad < VIF_GROUPS)
			mhal_clk_set(&mclks[pad], on && source >= 0 ? source : 0, on && source >= 0);
		return 0;
	}
	vif_reg_update(MCLK, 0x62, 0xf, 0);
	if (pad < ARRAY_SIZE(outputs))
		set_field(MCLK, &outputs[pad], clock);
	return 0;
}
EXPORT_SYMBOL(DrvVif_SetMclk);

int DrvVif_QueryMCLK(u32 pad, u32 khz)
{
	if (khz == 37125)
		return pad < VIF_GROUPS && fractional_clock[pad] ? 0 : -1;
	return clock_source(khz) < 0 ? -1 : 0;
}
EXPORT_SYMBOL(DrvVif_QueryMCLK);

int MHal_VIF_SetMclk(u32 reserved, u32 channel)
{
	if (channel >= 6)
		pr_warn("vif: BT656 clock channel %u is out of range\n", channel);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_SetMclk);

static int drive_sensor_pin(u32 pad, u32 level, u16 bit)
{
	u32 ch = DrvVif_GetDevIDBySNRPadID(pad, 0);

	if (ch >= VIF_CHNS)
		return -1;
	vif_reg_update(channel_reg_bank(ch), 0, bit, level ? 0 : bit);
	return 0;
}

int DrvVif_SensorReset(u32 pad, u32 level)
{
	return drive_sensor_pin(pad, level, BIT(2));
}
EXPORT_SYMBOL(DrvVif_SensorReset);

int DrvVif_SensorPdwn(u32 pad, u32 level)
{
	return drive_sensor_pin(pad, level, BIT(3));
}
EXPORT_SYMBOL(DrvVif_SensorPdwn);
