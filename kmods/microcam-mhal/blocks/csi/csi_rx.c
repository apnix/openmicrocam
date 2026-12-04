// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The receivers themselves: clocks, D-PHY and MAC bring-up, the packet
 * filters, and the MAC error interrupt counters.
 *
 * Specification: docs/firmware/components/mhal-csi-snr.md §4.2–§4.9.
 */
#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include <mhal/core.h>
#include "csi.h"

/* Until the DT routes them: receiver 0 as this board wires it, receiver 1 straight through. */
struct csi_rx csi_rxs[CSI_PADS] = {
	{ .chan = { 2, 4, 3, 1, 0 }, .pol = { 1, 1, 1, 1, 1 } },
	{ .chan = { 2, 0, 1, 3, 4 } },
};
void __iomem *csi_clkgen;
u32 csi_sr0_mode;

/* ---- registers ---- */

/*
 * A RIU bank holds 16-bit registers at a 4-byte stride. Bits that stay in one
 * byte are written by a byte access, so the other byte is never touched.
 */
static void update(void __iomem *bank, u8 reg, u16 mask, u16 val)
{
	void __iomem *at = bank + reg * 4;

	val &= mask;
	if (!(mask & 0xff00) || !(mask & 0x00ff)) {
		u8 sh = mask & 0xff ? 0 : 8;

		at += sh / 8;
		writeb((readb(at) & ~(mask >> sh)) | (val >> sh), at);
	} else {
		writew((readw(at) & ~mask) | val, at);
	}
}

static void put(void __iomem *bank, u8 reg, u8 lsb, u8 width, u32 val)
{
	update(bank, reg, (BIT(width) - 1) << lsb, val << lsb);
}

static u16 get(void __iomem *bank, u8 reg)
{
	return readw(bank + reg * 4);
}

static void set16(void __iomem *bank, u8 reg, u16 val)
{
	writew(val, bank + reg * 4);
}

/* ---- register map ---- */

/* MAC (the same on both designs, but the HDR enables) */
#define MAC_CTL		0x00	/* [5:2] data lanes on, [14] YUV422 UY/VY order */
#define MAC_HSYNC	0x01	/* 3 bits per virtual channel: hsync edge */
#define MAC_ERR_MASK	0x03
#define MAC_ERR_CLEAR	0x05
#define MAC_ERR_STATUS	0x0c
#define MAC_CLK		0x18	/* [5:0] mac clock, [12:8] LP-TX clock: gate, invert, divider */
#define MAC_CLK_NS	0x19	/* [4:0] ns clock */
#define MAC_HDR_ID	0x1a
#define MAC_DT_EN	0x1d	/* .1d .1e .1f: one 48-bit enable, bit = data-type index */
#define MAC_FILTER	0x20	/* [2] pass any data type */
#define MAC_UD1		0x3d	/* [0] UD1 8 to 16 bit, [1] embedded data */
#define MAC_HDR		0x4d

#define HSYNC_FOOTER_ALL	0x6db	/* VC 0..3: hsync at the packet footer (3) */
#define DT_EMBEDDED	BIT(2)

/* D-PHY analog */
#define ANA_CTL		0x00	/* [0] out of reset, [1] ns clock gating, [6] LP-TX regulator down */
#define ANA_PWR		0x01	/* [0] HS bias down, [1] whole analog down */
#define ANA_TEST	0x14
#define ANA_SETTLE	0x16	/* [7:0] clock, [15:8] data: cycles skipped entering HS-RX */
#define ANA_HS_CLK	0x18	/* [11:0] HS-RX / BIST clock selects */
#define ANA_LP_SRC	0x19	/* one LP source field per channel from here */

#define ANA_TEST_ON	0x4000
#define ANA_SETTLE_4L	0x1313
#define SETTLE_CYCLES	0x13

/* Per D-PHY channel: the LP / control, HS data and lane select registers. */
static const u8 ch_lp[CSI_CHANNELS]  = { 0x04, 0x08, 0x0c, 0x20, 0x23 };
static const u8 ch_hs[CSI_CHANNELS]  = { 0x05, 0x09, 0x0d, 0x21, 0x24 };
static const u8 ch_sel[CSI_CHANNELS] = { 0x06, 0x0a, 0x0e, 0x22, 0x25 };

/*
 * The LP source of each channel sits in bits [4:2] of a 5-bit field (2-lane: [3:2] of a 4-bit one); the two bits
 * under it are written 0 with it.
 */
static const u8 lp_src_wide[CSI_CHANNELS][2]   = { { 0x19, 0 }, { 0x19, 8 }, { 0x1a, 0 }, { 0x1a, 8 }, { 0x1b, 0 } };
static const u8 lp_src_narrow[CSI_CHANNELS][2] = { { 0x19, 0 }, { 0x19, 4 }, { 0x19, 8 } };

/* D-PHY digital: the active-low software reset */
#define DIG_RST_WIDE	0x40
#define DIG_RST_NARROW	0x00

/* 2-lane pin mux */
#define MUX_DATA	0x0e
#define MUX_CLK		0x11

/* Clock generator fields of each receiver: { reg, lsb } of LP-TX, MAC, ns. */
static const u8 clkgen_at[CSI_PADS][3][2] = {
	{ { 0x58, 0 }, { 0x58, 8 }, { 0x59, 0 } },
	{ { 0x5b, 0 }, { 0x5b, 8 }, { 0x5c, 0 } },
	{ { 0x59, 8 }, { 0x5a, 0 }, { 0x5a, 8 } },
	{ { 0x5d, 0 }, { 0x5d, 8 }, { 0x5e, 0 } },
};

#define CLK_GATE	BIT(0)		/* the clock fields: [0] gate, [1] invert, [4:2] source */

static const char *const err_names[CSI_ERR_BITS] = {
	"ERR_INT_DT", "ERR_INT_PA_LENS", "ERR_INT_PH_LENS", "ERR_INT_ECC_ONEBIT", "ERR_INT_FRAME_START",
	"ERR_INT_FRAME_END", "ERR_INT_ECC_TWOBIT", "ERR_INT_CRC", "ERR_INT_PA_WC_EQ0", "ERR_INT_RAW10_LENS",
	"ERR_INT_CON_FE", "ERR_INT_CON_FS", "ERR_INT_LE", "ERR_INT_LS", "ERR_INT_OVERRUN",
};

static struct csi_rx *rx_of(u32 pad)
{
	if (pad >= CSI_PADS) {
		pr_err("csi: no receiver %u\n", pad);
		return NULL;
	}
	return &csi_rxs[pad];
}

static unsigned int channels(const struct csi_rx *rx)
{
	return rx->wide ? CSI_CHANNELS : 3;
}

/* ---- D-PHY channels ---- */

/*
 * Whether a channel's LP and HS receivers run: given to the lane state machine
 * ([7] / [11] = 0), or held off by software ([7] / [11] = 1 with the enables
 * [6] / [10] = 0).
 */
static void chan_run(struct csi_rx *rx, u32 c, bool run)
{
	if (c >= channels(rx))
		return;
	put(rx->ana, ch_lp[c], 6, 2, run ? 0 : 2);
	put(rx->ana, ch_hs[c], 10, 2, run ? 0 : 2);
}

/*
 * A channel's select register: [0] its polarity, [14:12] (2-lane: [13:12])
 * the lane it carries, 0 = the clock lane; the lane override [1] / [4:2] and
 * the bit swap [15] off.
 */
static void chan_select(struct csi_rx *rx, u32 c, u32 lane)
{
	u16 field = rx->wide ? 7 : 3;

	update(rx->ana, ch_sel[c], BIT(15) | field << 12 | field << 2 | BIT(1) | BIT(0),
	       (lane & field) << 12 | (rx->pol[c] & 1));
}

static void lp_source(struct csi_rx *rx, u32 c, u32 src)
{
	if (rx->wide)
		put(rx->ana, lp_src_wide[c][0], lp_src_wide[c][1], 5, (src & 7) << 2);
	else
		put(rx->ana, lp_src_narrow[c][0], lp_src_narrow[c][1], 4, (src & 3) << 2);
}

static void settle(struct csi_rx *rx, u8 clk_cycles, u8 data_cycles)
{
	set16(rx->ana, ANA_SETTLE, rx->wide ? ANA_SETTLE_4L : data_cycles << 8 | clk_cycles);
}

/* ---- MAC ---- */

/* The MAC takes data from its first n lanes; 0 = from none. */
static void mac_lanes(struct csi_rx *rx, unsigned int n)
{
	put(rx->mac, MAC_CTL, 2, 4, BIT(n) - 1);
}

static void mac_hsync(struct csi_rx *rx, u32 vc, u16 mode)
{
	if (vc < 4)
		put(rx->mac, MAC_HSYNC, vc * 3, 3, mode);
}

/* The receiver's own clock gates in the MAC bank: open, undivided, or closed. */
static void mac_clocks(struct csi_rx *rx, u32 v)
{
	put(rx->mac, MAC_CLK, 0, 6, v);
	put(rx->mac, MAC_CLK, 8, 5, v);
	put(rx->mac, MAC_CLK_NS, 0, 5, v);
}

/* ---- bring-up ---- */

/*
 * Board option sr0_mipi_mode 2: a 2-lane sensor on channels 1..3 of receiver 0
 * in place of the DT routing. What channels 0..2 carry, the LP source of each
 * channel, and the channels in lane order (the first three run).
 */
static const u32 sr0_sel[3] = { 2, 1, 3 };
static const u32 sr0_lp[CSI_CHANNELS] = { 2, 1, 3, 0, 0 };
static const u32 sr0_order[CSI_CHANNELS] = { 1, 2, 3, 0, 4 };

/* The MAC deaf, every channel held off, the analog PHY powered down. */
static void rx_stop(struct csi_rx *rx)
{
	unsigned int c;

	mac_lanes(rx, 0);
	for (c = 0; c < CSI_CHANNELS; c++)
		chan_run(rx, rx->chan[c], false);
	put(rx->ana, ANA_CTL, 6, 1, 1);
	put(rx->ana, ANA_PWR, 0, 2, 3);
}

/*
 * The digital PHY is reset first. The MAC stays deaf and every channel held off
 * while the analog PHY is powered and routed; then the sensor's channels run
 * and the MAC takes its lanes, last.
 */
int Drv_CSISetLane(u32 pad, u16 lanes, u8 on)
{
	struct csi_rx *rx = rx_of(pad);
	const u32 *lp, *order;
	u32 sel[CSI_CHANNELS];
	unsigned int c, used;
	u8 rst;

	if (!rx)
		return 0;
	if (lanes != 1 && lanes != 2 && lanes != 4) {
		pr_err("csi: %u lanes not supported\n", lanes);
		return -2;
	}
	if (!on) {
		rx_stop(rx);
		return 0;
	}

	memcpy(sel, rx->chan, sizeof(sel));
	lp = order = rx->chan;
	used = lanes == 4 ? CSI_CHANNELS : lanes + 1;
	if (pad == 0 && lanes == 2 && csi_sr0_mode == 2) {
		memcpy(sel, sr0_sel, sizeof(sr0_sel));
		lp = sr0_lp;
		order = sr0_order;
	}

	rst = rx->wide ? DIG_RST_WIDE : DIG_RST_NARROW;
	put(rx->dig, rst, 0, 1, 0);
	put(rx->dig, rst, 0, 1, 1);

	mac_lanes(rx, 0);
	for (c = 0; c < CSI_CHANNELS; c++)
		chan_run(rx, order[c], false);

	update(rx->ana, ANA_CTL, BIT(6) | BIT(1) | BIT(0), BIT(0));
	put(rx->ana, ANA_PWR, 0, 2, 0);
	put(rx->ana, ANA_HS_CLK, 0, 12, 0);
	set16(rx->ana, ANA_TEST, ANA_TEST_ON);
	settle(rx, SETTLE_CYCLES, SETTLE_CYCLES);
	for (c = 0; c < channels(rx); c++) {
		chan_select(rx, c, sel[c]);
		lp_source(rx, c, lp[c]);
	}
	if (!rx->wide && lanes != 4) {
		put(rx->mux, MUX_DATA, 0, 1, 1);
		put(rx->mux, MUX_CLK, 0, 2, 2);
	}

	mac_clocks(rx, 0);
	put(rx->mac, MAC_FILTER, 2, 1, 0);
	put(rx->mac, MAC_HSYNC, 0, 12, HSYNC_FOOTER_ALL);

	for (c = 0; c < used; c++)
		chan_run(rx, order[c], true);
	mac_lanes(rx, lanes);
	return 0;
}

/* ---- clocks ---- */

int Drv_CSISetClk(u32 pad, u32 khz)
{
	struct csi_rx *rx;
	u32 v;
	int f;

	/* Only 216 MHz (source 0, undivided) and off are built; the other rates the ABI names are not. */
	switch (khz) {
	case 216000:
		v = 0;
		break;
	case 0:
		v = CLK_GATE;
		break;
	case 240000: case 172000: case 144000: case 86000: case 40000:
		pr_err("csi: %u kHz is not implemented\n", khz);
		return -2;
	default:
		pr_err("csi: %u kHz is not supported\n", khz);
		return -2;
	}

	rx = rx_of(pad);
	if (!rx)
		return 0;
	mac_clocks(rx, v);
	for (f = 0; f < 3; f++)
		if (mhal_clks_by_block())
			put(csi_clkgen, clkgen_at[pad][f][0], clkgen_at[pad][f][1], 5, v);
		else
			mhal_clk_set(&rx->clk[f], 0, !(v & CLK_GATE));
	return 0;
}

/* ---- packets ---- */

int Drv_CSISetLongPacket(u32 pad, u16 dt0, u16 dt1, u16 dt2)
{
	struct csi_rx *rx = rx_of(pad);

	if (!rx)
		return 0;
	set16(rx->mac, MAC_DT_EN, dt0);
	set16(rx->mac, MAC_DT_EN + 1, dt1);
	set16(rx->mac, MAC_DT_EN + 2, dt2);
	if (dt0 & DT_EMBEDDED)
		put(rx->mac, MAC_UD1, 1, 1, 1);
	return 0;
}

int Drv_CSISetClkDataSkip(u32 pad, u8 clk_skip, u8 data_skip)
{
	struct csi_rx *rx = rx_of(pad);

	if (rx)
		settle(rx, clk_skip, data_skip);
	return 0;
}

int Drv_CSISetHDRMode(u16 pad, u32 type, u8 on)
{
	struct csi_rx *rx = rx_of(pad);

	if (!rx)
		return 0;
	switch (type) {
	case 1:		/* Sony DOL: VC / ID pairing in .1a */
		put(rx->mac, MAC_HDR, 0, 1, on);
		put(rx->mac, MAC_HDR_ID, 0, 8, on ? 0x21 : 0);
		return 0;
	case 2: case 3: case 4:	/* RAW8 / 10 / 12 with embedded lines; the 2-lane MAC has them one bit higher */
		put(rx->mac, MAC_HDR, rx->wide ? type - 1 : type, 1, on);
		break;
	case 5:
		put(rx->mac, MAC_UD1, 0, 1, on);
		break;
	default:
		return 0;
	}
	put(rx->mac, MAC_HDR_ID, 0, 8, 0);
	return 0;
}

int Drv_CSISetYUVOrderSwap(u32 pad, u8 swap)
{
	struct csi_rx *rx = rx_of(pad);

	if (rx)
		put(rx->mac, MAC_CTL, 14, 1, swap);
	return 0;
}

int Drv_CSIQueryLaneNum(u32 pad, u8 *lanes)
{
	*lanes = pad < CSI_PADS ? csi_rxs[pad].lanes : 0;
	return 0;
}

int csirx_set_hsync_mode(u16 pad, u32 vc, u16 mode)
{
	struct csi_rx *rx = rx_of(pad);

	if (rx)
		mac_hsync(rx, vc, mode);
	return 0;
}

/* ---- MAC error interrupt ---- */

void csirx_service_errors(void)
{
	u32 pad;

	for (pad = 0; pad < CSI_PADS; pad++) {
		struct csi_rx *rx = &csi_rxs[pad];
		u16 seen = get(rx->mac, MAC_ERR_STATUS) & (BIT(CSI_ERR_BITS) - 1);
		unsigned int b;

		for (b = 0; b < CSI_ERR_BITS; b++)
			if (seen & BIT(b))
				rx->errors[b]++;
		/* a status bit holds until a 1 is written to its clear bit */
		put(rx->mac, MAC_ERR_CLEAR, 0, CSI_ERR_BITS, seen);
		put(rx->mac, MAC_ERR_CLEAR, 0, CSI_ERR_BITS, 0);
	}
}

int csirx_print_errors(u32 pad, char *buf, int room)
{
	int n = 0, b;

	for (b = 0; b < CSI_ERR_BITS; b++)
		n += snprintf(buf + n, room - n, "%s            : %d\n", err_names[b], csi_rxs[pad].errors[b]);
	return n;
}

u16 csirx_err_mask(u32 pad)
{
	return get(csi_rxs[pad].mac, MAC_ERR_MASK) & (BIT(CSI_ERR_BITS) - 1);
}

void csirx_set_err_mask(u32 pad, u16 mask)
{
	put(csi_rxs[pad].mac, MAC_ERR_MASK, 0, CSI_ERR_BITS, mask);
}
