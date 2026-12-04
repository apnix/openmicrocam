// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sdmmc — the SoC around the SD IPs: their banks, the bus clock (CLKGEN, the SD PLL, the
 * clock phase block), the pad supply 3.3 / 1.8 V, the pads, the card's power switch and its detect
 * pin, the drive strength; the pads themselves through the border (sd_linux.h). Values: kernel-drivers.md §5.1.4.
 */
#include <linux/kernel.h>
#include <linux/delay.h>
#include "sd.h"

struct sd_ip sd_ips[SD_IPS] = {
	{ .n = 0, .reg = RIU(0x1413, 0), .pll = RIU(0x1419, 0) },
	{ .n = 1, .reg = RIU(0x1410, 0), .pll = RIU(0x141C, 0) },
	{ .n = 2, .reg = RIU(0x1402, 0), .pll = RIU(0x141C, 0) },
};

#define SC_GP_CLK	RIU(0x1133, 0x25)	/* bit 7: IP 0's clock, bit 3: IP 1's */
#define SD0_DRIVE	RIU(0x103C, 0x7e)	/* PAD_SD0 drive, SD 3.0 pads */

static void rmw(void __iomem *r, u16 clear, u16 set)
{
	writew((readw(r) & ~clear) | set, r);
}

/* The CLKGEN register of an IP's clock: bits 6:0 the gate, the inversion and the source. */
static void __iomem *clk_reg(struct sd_ip *ip)
{
	return ip->n == 0 ? RIU(0x1038, 0x43) : ip->n == 1 ? RIU(0x1038, 0x45) : NULL;
}

static u16 gp_bit(struct sd_ip *ip)
{
	return ip->n == 0 ? BIT(7) : BIT(3);
}

void sd_soc_start(struct sd_ip *ip)
{
	void __iomem *vctl = ip->pll + (0x37 << 2);
	u16 v;

	if (ip->n == 0) {
		rmw(ip->pll + (0x1d << 2), BIT(15), 0);
		/* the pad supply block at 3.3 V with its OSP count 0x3000, then its start pulse */
		v = (readw(vctl) & 0xff) | 0x3000;
		writew(v, vctl);
		writew(v | BIT(5), vctl);
		sd_sleep(10);
		rmw(vctl, BIT(5), 0);
		writew(0x400, ip->pll + (0x1a << 2));
	} else if (ip->n == 1) {
		rmw(vctl, BIT(5), 0);
		sd_sleep(10);
		rmw(vctl, 0, BIT(5));
	} else {
		return;
	}
	rmw(clk_reg(ip), 0x7f, 0x40);		/* the clock on, from the default source */
	rmw(SC_GP_CLK, 0, gp_bit(ip));
}

/* --- the bus clock --- */

static const u32 rates_ip0[] = {
	200000000, 100000000, 48000000, 43200000, 40000000, 36000000, 32000000, 20000000,
	12000000, 300000,
};
static const u32 rates_ip1[] = {
	48000000, 43200000, 40000000, 36000000, 32000000, 20000000, 12000000, 300000,
};

/* The fastest rate the IP has at or below hz, else its slowest. */
u32 sd_soc_rate(struct sd_ip *ip, u32 hz)
{
	const u32 *r = ip->n == 0 ? rates_ip0 : rates_ip1;
	int n = ip->n == 0 ? ARRAY_SIZE(rates_ip0) : ARRAY_SIZE(rates_ip1), i;

	for (i = 0; i < n; i++)
		if (r[i] <= hz)
			return r[i];
	return r[n - 1];
}

/* CLKGEN's own sources, bits 5:2: 48 MHz is 0. */
static u16 source_of(u32 hz)
{
	static const u32 src[] = { 48000000, 43200000, 40000000, 36000000, 32000000, 20000000,
				   12000000, 300000 };
	int i;

	for (i = 0; i < ARRAY_SIZE(src); i++)
		if (src[i] == hz)
			return i << 2;
	return 0;
}

/* The clock phase block (MPLL 0x1030:01, bank 0x1039): off, or on for IP 1's 48 MHz phase. */
static void phase_block(bool on)
{
	static const u8 regs[] = { 0x00, 0x01, 0x03, 0x04, 0x33, 0x34, 0x35, 0x36, 0x37 };
	int i;

	writew(0, RIU(0x1030, 0x01));
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		u8 r = regs[i];

		writew(r == 0x34 ? (on ? 3 : 2) : r == 0x01 && on ? 0x48 : 0, RIU(0x1039, r));
	}
}

/*
 * IP 0's UHS clock from the SD PLL: CLKGEN takes the PLL, the PLL is reset, then gets the
 * synthesizer's 24-bit word for the rate (PLL 0x19:0x18) and its fixed dividers.
 */
static void sd_pll(struct sd_ip *ip, u32 hz)
{
	void __iomem *p = ip->pll;
	u32 word = hz == 100000000 ? 0x451eb8 : hz == 200000000 ? 0x2403d8 :
		   hz == 48000000 ? 0x24d944 : 0;

	rmw(RIU(0x1038, 0x44), 0xf000, 0x4000);
	rmw(clk_reg(ip), 0, 0x38);
	rmw(p + (0x06 << 2), 0, BIT(0));
	rmw(p + (0x06 << 2), BIT(0), 0);
	if (word) {
		writew(word >> 16, p + (0x19 << 2));
		writew(word & 0xffff, p + (0x18 << 2));
	}
	writew(6, p + (0x04 << 2));
	rmw(p + (0x05 << 2), 7, 1);
	rmw(p + (0x07 << 2), 0x400, 0);
	udelay(100);
}

/*
 * The bus clock for hz: IP 0 above 50 MHz timing from the SD PLL, IP 1's 48 MHz through the phase
 * block when the board asks for its phases, else a CLKGEN source.
 */
void sd_soc_clock(struct sd_ip *ip, u32 hz)
{
	void __iomem *r = clk_reg(ip);
	bool sdpll = ip->n == 0 && ip->timing != SD_BUS_DEFAULT;
	bool phased = ip->n == 1 && hz == 48000000 && ip->clk_phase;
	u16 set = 0x40;

	if (!r)
		return;
	if (ip->clk_phase)
		phase_block(phased);
	if (phased)
		set |= 0x2120 | (ip->tx_phase & 3) << 9 | (ip->rx_phase & 3) << 11;
	else if (!sdpll)
		set |= source_of(hz);
	rmw(r, ip->clk_phase ? 0x7fff : 0x7f, set);
	rmw(SC_GP_CLK, 0, gp_bit(ip));
	if (sdpll)
		sd_pll(ip, hz);
}

/* Suspend keeps the clock source and gate; resume starts the IP again and puts them back. */
void sd_soc_suspend(struct sd_ip *ip)
{
	ip->pm_gp = readw(SC_GP_CLK);
	if (clk_reg(ip))
		ip->pm_clk = readw(clk_reg(ip));
}

void sd_soc_resume(struct sd_ip *ip)
{
	sd_soc_start(ip);
	writew(ip->pm_gp, SC_GP_CLK);
	if (ip->n == 0)
		sd_soc_vdd(ip, false, 1);
	if (clk_reg(ip))
		writew(ip->pm_clk, clk_reg(ip));
}

/* The pad supply: PLL 0x37 bits 4 and 2 set for 1.8 V; 0x10 bit 13 (1.8) or 12 (3.3) says ready. */
int sd_soc_vdd(struct sd_ip *ip, bool v18, unsigned int ms)
{
	void __iomem *ctl = ip->pll + (0x37 << 2);
	u16 ready = v18 ? BIT(13) : BIT(12);
	int n, err = 1;

	rmw(ctl, v18 ? 0 : BIT(4) | BIT(2), v18 ? BIT(4) | BIT(2) : 0);
	for (n = 0; n < 20; n++) {
		if (readw(ip->pll + (0x10 << 2)) & ready) {
			err = 0;
			break;
		}
		sd_sleep(1);
	}
	if (err)
		pr_err("microcam_sdmmc: IP%u pads did not reach %s\n", ip->n, v18 ? "1.8 V" : "3.3 V");
	sd_sleep(ms);
	return err;
}

/* --- drive strength --- */

/* PAD_SD0: a 3-bit level spread over bits 0, 2, 4 (data) or 1, 3, 5 (clock and command). */
static void sd0_drive(bool clk_cmd, int level)
{
	u16 lv = min(level, 7) & 7, bits = 0;
	int i;

	for (i = 0; i < 3; i++)
		if (lv & BIT(i))
			bits |= BIT(2 * i + clk_cmd);
	rmw(SD0_DRIVE, clk_cmd ? 0x2a : 0x15, bits);
}

/* IP 1's pins by pad order: clock, command, D0..D3, and their top level. */
struct pin_set {
	u8 clk, cmd, d[4], top;
};

static const struct pin_set ip1_pins[] = {
	{ 151, 152, { 150, 149, 154, 153 }, 3 },
	{ 32, 33, { 40, 41, 35, 34 }, 1 },
	{ 98, 99, { 97, 96, 101, 100 }, 1 },
	{ 113, 114, { 112, 111, 116, 115 }, 1 },
	{ 46, 47, { 45, 44, 49, 48 }, 1 },
};

bool sd_soc_clk_cmd_tied(struct sd_ip *ip, unsigned int pad_order)
{
	return ip->n == 0 && pad_order <= 1;
}

/* The DT's or the control file's levels; -1 leaves a pin. */
void sd_soc_drive(struct sd_ip *ip, unsigned int pad_order)
{
	int i, top;

	if (ip->n == 0) {
		if (pad_order > 1)
			return;
		if (ip->drv_clk != -1 || ip->drv_cmd != -1)
			sd0_drive(true, min(ip->drv_clk, ip->drv_cmd));
		if (ip->drv_data != -1)
			sd0_drive(false, ip->drv_data);
	} else if (ip->n == 1) {
		struct pin_set pins;

		if (pad_order >= ARRAY_SIZE(ip1_pins))
			return;
		pins = ip1_pins[pad_order];
		top = pins.top;
		if (ip->drv_clk != -1)
			sd_pads_drive(pins.clk, min(ip->drv_clk, top));
		if (ip->drv_cmd != -1)
			sd_pads_drive(pins.cmd, min(ip->drv_cmd, top));
		if (ip->drv_data != -1)
			for (i = 0; i < 4; i++)
				sd_pads_drive(pins.d[i], min(ip->drv_data, top));
	}
}

/* --- power, card detect --- */

void sd_soc_power(struct sd_ip *ip, bool on)
{
	if (ip->n > 1) {
		pr_err("microcam_sdmmc: IP%u has no power switch\n", ip->n);
		return;
	}
	sd_pads_power(&ip->pads, on, ip->pwr_high);
}

/* The detect pin reads 0 with a card in. */
bool sd_soc_cdz_low(struct sd_ip *ip)
{
	if (ip->n > 1) {
		pr_err("microcam_sdmmc: IP%u has no card detect\n", ip->n);
		return false;
	}
	return sd_pads_cd_low(&ip->pads);
}
