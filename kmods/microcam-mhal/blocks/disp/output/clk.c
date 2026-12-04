/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP output: clocks (§10.1, §10.2, §8.2). Every clock gate of DISP_GP_CTRL 1137 and CLKGEN 1038 is one field
 * {select << 2 | gate}, gate 1 = off, written straight to the RIU without the shadow.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <mhal/clocks.h>
#include "output.h"

struct clk_field { u16 bank; u8 reg, shift, width; };

static const struct clk_field fields[CK_COUNT] = {
	[CK_ODCLK0] = { B_GP, 0x22, 0, 5 },	[CK_ODCLK1] = { B_GP, 0x22, 8, 5 },
	[CK_MIPI_PIXG] = { B_GP, 0x23, 0, 4 },	[CK_MIPI_PIX] = { B_GP, 0x23, 4, 4 },
	[CK_LCD_SRC] = { B_GP, 0x24, 0, 4 },	[CK_LCD] = { B_GP, 0x24, 8, 4 },
	[CK_FPLL_ODCLK0] = { B_GP, 0x25, 0, 4 }, [CK_FPLL_ODCLK1] = { B_GP, 0x25, 4, 4 },
	[CK_HDMI] = { B_GP, 0x35, 0, 4 },	[CK_TVE] = { B_GP, 0x35, 4, 4 },
	[CK_DAC] = { B_GP, 0x36, 0, 4 },	[CK_DAC_WAFF] = { B_GP, 0x36, 4, 4 },
	[CK_DSI_APB] = { B_GP, 0x37, 0, 4 },
	[CK_MOP0] = { B_CLKGEN, 0x47, 0, 5 },	[CK_MOP1] = { B_CLKGEN, 0x47, 8, 5 },
	[CK_DISP432] = { B_CLKGEN, 0x48, 8, 4 }, [CK_DISP216] = { B_CLKGEN, 0x48, 12, 4 },
	[CK_PIX0] = { B_CLKGEN, 0x49, 0, 6 },	[CK_PIX1] = { B_CLKGEN, 0x49, 8, 6 },
	[CK_DSI] = { B_CLKGEN, 0x5E, 8, 5 },
};

/* the table's clock generator fields by their clocks' names, for where the generator is the clock framework's */
static const char *const gen_names[CK_COUNT] = {
	[CK_MOP0] = "mop0", [CK_MOP1] = "mop1", [CK_DISP432] = "disp_432", [CK_DISP216] = "disp_216",
	[CK_PIX0] = "disp_pixel_0", [CK_PIX1] = "disp_pixel_1", [CK_DSI] = "mipi_tx_dsi",
};
static struct mhal_clk gen[CK_COUNT];

void out_clk_set(enum out_clk c, bool on, unsigned sel)
{
	const struct clk_field *f = &fields[c];
	u16 m = ((1u << f->width) - 1) << f->shift;

	if (f->bank == B_CLKGEN && !mhal_clks_by_block()) {
		if (!mhal_clk_taken(&gen[c])) {
			struct device_node *np = of_find_compatible_node(NULL, NULL, "sstar,disp");

			mhal_clk_get(&gen[c], np, gen_names[c]);
			of_node_put(np);
		}
		mhal_clk_set(&gen[c], sel, on);
		return;
	}

	disp_w16_raw(DISP_REG(f->bank, f->reg), (u16)(((sel << 2) | !on) << f->shift) & m, m);
}

bool out_clk_get(enum out_clk c, unsigned *sel)
{
	const struct clk_field *f = &fields[c];
	u16 v = (disp_r16(DISP_REG(f->bank, f->reg)) >> f->shift) & ((1u << f->width) - 1);

	*sel = v >> 2;
	return !(v & 1);
}

/* ---- the four DT clocks of a device (§10.1): mop0, mop1, disp_432, disp_216 ---- */
static const enum out_clk dt_gate[OUT_DT_CLOCKS] = { CK_MOP0, CK_MOP1, CK_DISP432, CK_DISP216 };

/* a mop clock's rate by its select, the parents of the DT clock tree; a select past the table runs at the first rate */
static const u32 mop_rate[8] = { 384000000, 432000000, 480000000, 320000000, 288000000, 240000000, 216000000,
				 192000000 };
static u32 dt_rate(unsigned i, unsigned sel)
{
	if (i < 2)
		return sel < ARRAY_SIZE(mop_rate) ? mop_rate[sel] : mop_rate[0];
	if (sel)
		return 0;
	return i == 2 ? 432000000 : 216000000;
}

static unsigned dt_sel(unsigned i, u32 rate)
{
	unsigned k, best = 0;

	if (i >= 2)
		return 0;
	for (k = 1; k < ARRAY_SIZE(mop_rate); k++)
		if (mop_rate[best] < rate ? mop_rate[k] > mop_rate[best] :
		    mop_rate[k] >= rate && mop_rate[k] < mop_rate[best])
			best = k;
	return best;
}

u32 out_dt_get(unsigned i, bool *on)
{
	unsigned sel;

	*on = out_clk_get(dt_gate[i], &sel);
	return dt_rate(i, sel);
}

/* the sysfs set of one clock: its gate and select */
void out_dt_store(unsigned which, u8 en, u32 rate)
{
	out_clk_set(dt_gate[which], en, dt_sel(which, rate));
}

/* CCF counts belong to their callers. A raw gate read cannot tell who owns a reference. */
static DEFINE_MUTEX(dt_lock);
static unsigned long dt_owned;

/*
 * Where the generator is the clock framework's, each of the four is its one hold in gen[], the same the sysfs file's
 * single clock sets: the four run while a device is open or the file's tree starts them.
 */
static unsigned long dev_users;

static void dt_holds(bool on, const u32 rate[OUT_DT_CLOCKS])
{
	unsigned i;

	for (i = 0; i < OUT_DT_CLOCKS; i++) {
		if (on)
			out_clk_set(dt_gate[i], true, dt_sel(i, rate[i]));
		else
			mhal_clk_stop(&gen[dt_gate[i]]);
	}
}

/* the rates a device's clocks are set to when it turns them on (§10.1) */
static const u32 dt_default[OUT_DT_CLOCKS] = { 384000000, 384000000, 432000000, 216000000 };

/* CCF: all four on at these rates, a reference taken for each one off before (or each when tree); or all four off */
static int dt_clocks(bool on, bool tree, const u32 rate[OUT_DT_CLOCKS])
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sstar,disp");
	unsigned i;
	int ret = DISP_OK;

	if (!np || of_clk_get_parent_count(np) < OUT_DT_CLOCKS) {
		of_node_put(np);
		return DISP_CFGERR;
	}
	mutex_lock(&dt_lock);
	for (i = 0; i < OUT_DT_CLOCKS; i++) {
		struct clk *c = of_clk_get(np, i);
		bool gate_on;

		if (IS_ERR(c)) {
			ret = DISP_CFGERR;
			break;
		}
		if (on) {
			out_dt_get(i, &gate_on);
			clk_set_rate(c, clk_round_rate(c, rate[i]) + 1000000);
			if (!(dt_owned & BIT(i)) && (tree || !gate_on)) {
				if (clk_prepare_enable(c))
					ret = DISP_CFGERR;
				else
					dt_owned |= BIT(i);
			}
		} else if (dt_owned & BIT(i)) {
			clk_disable_unprepare(c);
			dt_owned &= ~BIT(i);
		}
		clk_put(c);
	}
	mutex_unlock(&dt_lock);
	of_node_put(np);
	return ret;
}

/* the sysfs clock tree: all four on at these rates, or all four off */
int out_dt_tree(bool on, const u32 rate[OUT_DT_CLOCKS])
{
	if (!mhal_clks_by_block()) {
		dt_holds(on, rate);
		return DISP_OK;
	}
	return dt_clocks(on, true, rate);
}

/* a device's clocks; where CCF refuses them, their gates and selects are written straight */
static int dev_clocks(struct disp_dev *d, bool on)
{
	unsigned i;

	if (!mhal_clks_by_block()) {
		if (on)
			dev_users |= BIT(d->id);
		else
			dev_users &= ~BIT(d->id);
		if (on || !dev_users)
			dt_holds(on, dt_default);
		return DISP_OK;
	}
	if (dt_clocks(on, false, dt_default) != DISP_OK)
		for (i = 0; i < OUT_DT_CLOCKS; i++)
			out_clk_set(dt_gate[i], on, dt_sel(i, dt_default[i]));
	return DISP_OK;
}

int disp_out_clk_on(struct disp_dev *d)
{
	return dev_clocks(d, true);
}

int disp_out_clk_off(struct disp_dev *d)
{
	return dev_clocks(d, false);
}

/* ---- module init / exit (§10.1 CLK_INIT): the output clocks keep their selection; init turns them on, exit off ---- */
static void odclk_again(bool on)
{
	unsigned sel;

	out_clk_get(CK_ODCLK0, &sel);
	out_clk_set(CK_ODCLK0, on, sel);
	out_clk_get(CK_ODCLK1, &sel);
	out_clk_set(CK_ODCLK1, on, sel);
}

void disp_out_module_init(void)
{
	odclk_again(true);
}

int disp_out_module_clk_on(void)
{
	disp_out_module_init();
	return DISP_OK;
}

void disp_out_module_clk_off(void)
{
	unsigned c;

	if (dt_owned)
		dt_clocks(false, false, NULL);
	odclk_again(false);
	for (c = 0; c < CK_COUNT; c++)
		mhal_clk_put(&gen[c]);
	dev_users = 0;
}

/* ---- GP control (§10.2): the output clocks from the paths of both devices ---- */
enum out_path out_path[DISP_DEVS];

static enum out_path path(unsigned dev)		/* a plain interface takes no output clock */
{
	return out_path[dev] == OUT_PLAIN ? OUT_NONE : out_path[dev];
}

static bool on_path(enum out_path p, enum out_path want)
{
	return p == want || (p == OUT_HDMI_VGA && (want == OUT_HDMI || want == OUT_VGA));
}

static int dev_on(enum out_path want)		/* the device on that path, device 1 first; -1 none */
{
	return on_path(path(1), want) ? 1 : on_path(path(0), want) ? 0 : -1;
}

/* the ODCLK source of a path; LCD, DSI and none differ per device */
static unsigned odclk_sel(enum out_path p, unsigned dev)
{
	switch (p) {
	case OUT_HDMI: case OUT_HDMI_VGA: return 0;
	case OUT_VGA: return 1;
	case OUT_CVBS: return 4;
	default: return dev ? 3 : 2;
	}
}

struct gate { bool on; u8 sel; };

static struct gate pixel_clock(unsigned dev)
{
	switch (path(dev)) {
	case OUT_LCD: return (struct gate){ true, path(!dev) == OUT_DSI ? 10 : 9 };
	case OUT_DSI: return (struct gate){ true, 1 };
	default: return (struct gate){ false, 0 };
	}
}

/* a gate on for the device on a path, selecting that device */
static struct gate by_dev(int dev)
{
	return (struct gate){ dev >= 0, max(dev, 0) };
}

/* every GP clock, in register order; the four DT clocks between them are not GP */
void out_gp_apply(void)
{
	int dsi = dev_on(OUT_DSI), lcd = dev_on(OUT_LCD), vga = dev_on(OUT_VGA);
	struct gate g[CK_COUNT] = {
		[CK_ODCLK0] = { path(0) != OUT_NONE, odclk_sel(path(0), 0) },
		[CK_ODCLK1] = { path(1) != OUT_NONE, odclk_sel(path(1), 1) },
		[CK_MIPI_PIXG] = by_dev(dsi),	[CK_MIPI_PIX] = by_dev(dsi),
		[CK_LCD_SRC] = by_dev(lcd),	[CK_LCD] = by_dev(lcd),
		[CK_FPLL_ODCLK0] = by_dev(vga),	[CK_FPLL_ODCLK1] = by_dev(lcd),
		[CK_HDMI] = { dev_on(OUT_HDMI) >= 0 },	[CK_TVE] = { dev_on(OUT_CVBS) >= 0 },
		[CK_DAC] = { vga >= 0 },	[CK_DAC_WAFF] = { vga >= 0, vga >= 0 },
		[CK_DSI_APB] = { dsi >= 0 },	[CK_DSI] = { dsi >= 0 },
		[CK_PIX0] = pixel_clock(0),	[CK_PIX1] = pixel_clock(1),
	};
	unsigned c;

	for (c = 0; c < CK_COUNT; c++)
		if (c < CK_MOP0 || c > CK_DISP216)
			out_clk_set(c, g[c].on, g[c].sel);
}

/*
 * More than two layers on a device: ODCLK0 takes the source of device 1's path, whichever device the layers are on;
 * HDMI with VGA, a plain interface and none select 2 here (§10.2).
 */
void disp_out_merge_odclk(struct disp_dev *d, bool on)
{
	enum out_path p = out_path[1];
	bool two = p == OUT_NONE || p == OUT_PLAIN || p == OUT_HDMI_VGA;

	out_clk_set(CK_ODCLK0, p != OUT_NONE, two ? 2 : odclk_sel(p, 1));
}
