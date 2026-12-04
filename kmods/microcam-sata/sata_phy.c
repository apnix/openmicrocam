// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sata — the SATA PHY and the AHCI controller's start: power and clocks, the eFuse trim,
 * the PHY's analog and digital setup, the controller reset, the link speed vote, and the
 * transmitter's signal settings the control files change.
 * The registers and their values: docs/firmware/components/kernel-drivers.md §5.2.
 */
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>

#include "sata.h"

/* The RIU as the kernel maps it: bank b, 16-bit register r. */
#define RIU(b, r)	((void __iomem *)(0xFD000000UL + ((b) << 9) + ((r) << 2)))
#define PHYD(r)		RIU(0x143B, r)	/* SATA PHY, digital */
#define PHYA(r)		RIU(0x143C, r)	/* SATA PHY, analog */

static void rmw(void __iomem *r, u16 clear, u16 set)
{
	writew((readw(r) & ~clear) | set, r);
}

u32 sata_votes[4];
struct sata_signal sata_sig;

/* --- power, clocks, trim --- */

/*
 * The termination and bias trims: from the eFuse word 101F:54 when 101F:55 bit 0 says it is
 * written, else the defaults. Each value goes in before the bit that makes the PHY use it.
 */
static void trim(void)
{
	u16 fuse = readw(RIU(0x101F, 0x54));
	bool fused = readw(RIU(0x101F, 0x55)) & BIT(0);
	const struct {
		const char *name;
		u16 val;
	} line[] = {
		{ "SATA_TX_R50", fused ? fuse & 0x1f : 0x0e },
		{ "SATA_RX_R50", fused ? (fuse >> 5) & 0x1f : 0x11 },
		{ "SATA_TX_R50_IBIAS", fused ? fuse >> 10 : 0x1e },
	};
	unsigned int i;

	rmw(PHYD(0x2a), 0x0f80, line[0].val << 7);
	rmw(PHYD(0x3c), 0x01f0, line[1].val << 4);
	rmw(PHYD(0x50), 0xfc00, line[2].val << 10);
	rmw(PHYD(0x0b), 0, BIT(4));
	rmw(PHYD(0x0e), 0, BIT(2));
	rmw(PHYD(0x46), 0, BIT(13));

	/* The boot log's lines, worded as the stock driver words them. */
	if (!fused)
		printk(KERN_DEFAULT "_MHal_SATA_Trim_init sata\n");
	for (i = 0; i < ARRAY_SIZE(line); i++)
		printk(fused ? KERN_DEFAULT "%s trim=0x%04X\n" : KERN_DEFAULT "%s trim , trim=0x%04X \n",
		       line[i].name, line[i].val);
}

static void isolate(struct sata_dev *sd)
{
	rmw(RIU(0x000E, 0x3d), 0, 0x3f);
	rmw(sd->misc, 0, BIT(12));
}

/*
 * The DT clocks are libahci's: it takes them in its resources and turns them on and off. Here
 * each gets its first parent before it runs.
 */
static int clock_parents(struct ahci_host_priv *hp)
{
	struct clk *clk;
	unsigned int i;

	for (i = 0; (clk = sata_clock(hp, i)); i++) {
		struct clk_hw *parent = clk_hw_get_parent_by_index(__clk_get_hw(clk), 0);
		int rc;

		if (!parent || IS_ERR_OR_NULL(parent->clk))
			return -ENXIO;
		rc = clk_set_parent(clk, parent->clk);
		if (rc)
			return rc;
	}
	return 0;
}

/*
 * Power: the bank out of reset, the trims, the crystal's high-voltage part powered (000E:3D), the MAC
 * interrupts, the clocks.
 */
static int power_on(struct sata_dev *sd)
{
	int rc;

	rmw(sd->misc, BIT(12), 0);
	trim();
	rmw(RIU(0x000E, 0x3d), 0x3f, 0);
	rmw(RIU(0x1433, 0x21), 0x30, 0);		/* the MAC's interrupt mask */
	rc = clock_parents(sd->hp);
	if (!rc)
		rc = ahci_platform_enable_resources(sd->hp);
	if (rc) {
		isolate(sd);
		return rc;
	}
	sd->powered = true;
	pr_info("microcam_sata: power on\n");
	return 0;
}

/* The clocks are off already: libahci's host stop or our suspend turned them off. */
void sata_stop(void *data)
{
	struct sata_dev *sd = data;

	if (!sd->powered)
		return;
	rmw(RIU(0x1038, 0x46), 0x0d0d, 0);
	writew(0x0101, RIU(0x1038, 0x6c));
	writew(0x1111, RIU(0x1038, 0x6e));
	isolate(sd);
	sd->powered = false;
	pr_info("microcam_sata: power off\n");
}

/* --- the PHY --- */

/* One PHY register: mask 0xffff writes val; another mask is the bits cleared before val is set in. */
struct phy_reg {
	u16 bank, reg, mask, val;
};

/* Before the synthesizer load strobe: the combo PHY to SATA, then the PLL and the receiver. */
static const struct phy_reg phy_analog[] = {
	{ 0x1524, 0x03, 0xffff, 0x0000 },
	{ 0x143C, 0x04, 0xffff, 0x0002 }, { 0x143C, 0x20, 0xffff, 0x0100 },
	{ 0x143C, 0x30, 0x000f, 0x1008 }, { 0x143C, 0x33, 0xffff, 0x0500 },
	{ 0x143C, 0x3E, 0xffff, 0x8000 }, { 0x143C, 0x60, 0xffff, 0x0002 },
	{ 0x143C, 0x70, 0xffff, 0x0062 },
};

/* After it: the digital side's transmitter and receiver, then the analog side's enables. */
static const struct phy_reg phy_digital[] = {
	{ 0x143B, 0x0A, 0xffff, 0x440A }, { 0x143B, 0x26, 0xffff, 0x1905 },
	{ 0x143B, 0x3E, 0xffff, 0xB659 }, { 0x143B, 0x40, 0xffff, 0xD819 },
	{ 0x143B, 0x61, 0xffff, 0x4000 }, { 0x143B, 0x64, 0xffff, 0x0044 },
	{ 0x143C, 0x15, 0x0000, 0x0004 }, { 0x143C, 0x54, 0x0000, 0x8000 },
	{ 0x143C, 0x58, 0x0000, 0x0100 },
};

static void phy_load(const struct phy_reg *r, unsigned int n)
{
	for (; n; n--, r++) {
		if (r->mask == 0xffff)
			writew(r->val, RIU(r->bank, r->reg));
		else
			rmw(RIU(r->bank, r->reg), r->mask, r->val);
	}
}

static void phy_setup(struct sata_dev *sd)
{
	u16 sld;

	phy_load(phy_analog, ARRAY_SIZE(phy_analog));
	sld = readw(PHYA(0x44));			/* the synthesizer load strobe */
	writew(sld | BIT(0), PHYA(0x44));
	writew(sld & ~BIT(0), PHYA(0x44));

	writew(sd->phy_setting ? sd->phy_setting : 0x4200, PHYD(0x12));
	phy_load(phy_digital, ARRAY_SIZE(phy_digital));
	if (sd->phy_mode > 2)
		pr_err("microcam_sata: phy_mode %u unknown, Gen3 used\n", sd->phy_mode);
	writew(min(sd->phy_mode, 2u), PHYA(0x05));
}

/*
 * The whole start, at probe and at resume: power, PHY, then the controller reset (up to 500 ms),
 * AHCI mode (5 tries) and port 0 as the only port.
 */
int sata_start(struct sata_dev *sd)
{
	void __iomem *ctl = sd->hba + 0x04;
	int ms, tries, rc;
	u32 v;

	rc = power_on(sd);
	if (rc)
		return rc;
	phy_setup(sd);

	writew(BIT(0), ctl);				/* HOST_RESET */
	for (ms = 0; readl(ctl) & BIT(0); ) {
		msleep(1);
		if (++ms > 500) {
			pr_err("microcam_sata: the controller did not leave reset\n");
			ahci_platform_disable_resources(sd->hp);
			sata_stop(sd);
			return -ETIMEDOUT;
		}
	}
	v = readl(ctl);
	for (tries = 0; !(v & BIT(31)) && tries < 5; tries++) {	/* AHCI_EN */
		writel(v | BIT(31), ctl);
		v = readl(ctl);
		if (!(v & BIT(31)))
			msleep(10);
	}
	writel(0, sd->hba + 0x00);			/* CAP */
	writel(1, sd->hba + 0x0c);			/* PI: port 0 */
	writel(0, sd->port + 0x18);			/* PxCMD */
	pr_info("microcam_sata: controller ready\n");
	return 0;
}

/*
 * Five link resets 500 ms apart; each round votes for the speed PxSSTS shows when a device is
 * there and the link active, else for 0. The answer: the fastest speed with the most votes.
 */
u32 sata_vote_speed(struct sata_dev *sd)
{
	u32 best = 0, i;

	memset(sata_votes, 0, sizeof(sata_votes));
	for (i = 0; i < 5; i++) {
		u32 st, spd;

		writel(0, sd->port + 0x18);
		writel(0x31, sd->port + 0x2c);		/* PxSCTL: DET 1, Gen3 at most */
		udelay(1);
		writel(0x30, sd->port + 0x2c);
		msleep(500);
		st = readl(sd->port + 0x28);
		spd = (st & 0x10f) == 0x103 ? (st >> 4) & 0xf : 0;
		if (spd > 3) {
			pr_warn("microcam_sata: link speed %u unknown\n", spd);
			spd = 0;
		}
		sata_votes[spd]++;
	}
	for (i = 1; i < 4; i++)
		if (sata_votes[i] >= sata_votes[best])
			best = i;
	return best;
}

/* --- the transmitter's signal --- */

void sata_set_gen(u32 gen)
{
	rmw(PHYD(0x2a), 0x000c, gen << 2);
}

/* Where each generation's amplitude field (bits 5:0 at a shift) and its driver select (3 bits) are. */
static const struct {
	u8 reg, shift, sel_shift, top;
} amp_field[3] = {
	{ 0x26, 8, 0, 4 }, { 0x3e, 0, 3, 5 }, { 0x40, 0, 6, 7 },
};

static u16 driver_select(u32 level)
{
	return min(level + 1, 7u);
}

/* Amplitude only: 0.4 V + 0.1 V a level, up to the generation's top level. */
static void set_amplitude(u32 gen, u32 level)
{
	rmw(PHYD(0x0a), BIT(1), 0);
	rmw(PHYD(0x2f), 0xc000, 0x8000);
	if (level > amp_field[gen].top) {
		pr_warn("microcam_sata: Gen%u has no level %u\n", gen + 1, level);
		return;
	}
	rmw(PHYD(amp_field[gen].reg), 0x3f << amp_field[gen].shift,
		 (20 + 5 * level) << amp_field[gen].shift);
	rmw(PHYD(0x45), 7 << amp_field[gen].sel_shift,
		 driver_select(level) << amp_field[gen].sel_shift);
}

/* Gen3 with de-emphasis: the main amplitude and the 6-bit emphasis for each dB step and level. */
static const u8 deemph_amp[3][8] = {
	{ 0x13, 0x17, 0x1c, 0x20, 0x25, 0x29, 0x2e, 0x33 },
	{ 0x12, 0x16, 0x1a, 0x1f, 0x23, 0x27, 0x2c, 0x30 },
	{ 0x11, 0x14, 0x19, 0x1d, 0x21, 0x26, 0x2a, 0x2e },
};
static const u8 deemph_emp[3][8] = {
	{ 3, 4, 5, 6, 7, 8, 9, 10 },
	{ 5, 6, 8, 9, 10, 11, 13, 14 },
	{ 7, 8, 10, 11, 13, 15, 17, 19 },
};

static void set_deemphasis(u32 db, u32 level)
{
	u16 emp = deemph_emp[db][level];

	rmw(PHYD(0x40), 0xffc0, (emp & 0xf) << 12 | deemph_amp[db][level] << 6);
	rmw(PHYD(0x41), 0x0003, emp >> 4);
	rmw(PHYD(0x45), 0x01c0, driver_select(level) << 6);
}

/* sata_sig's level: de-emphasis puts the generator on Gen3; amplitude-only stays on sata_sig.gen. */
void sata_set_level(void)
{
	if (sata_sig.deemph == 1) {
		rmw(PHYD(0x0a), BIT(1), 0);
		rmw(PHYD(0x2f), 0xc000, 0x4000);
		sata_sig.gen = 2;
		sata_set_gen(2);
		set_deemphasis(sata_sig.db, sata_sig.level);
	} else {
		sata_set_gen(sata_sig.gen);
		set_amplitude(sata_sig.gen, sata_sig.level);
	}
}

/* The compliance test patterns: the PHY-A 0x7C word, the PHY-A 0x7D mode, the PHY-D 0x46 control. */
static const u16 cts[5][3] = {
	{ 0x5555, 0x15, 0x2802 },	/* HFTP */
	{ 0x3333, 0x13, 0x2802 },	/* MFTP */
	{ 0x8e1c, 0x17, 0x2802 },	/* LFTP */
	{ 0x2c2c, 0x00, 0x6802 },	/* LBP */
	{ 0x32b3, 0x15, 0x2802 },	/* SSOP */
};
static const u16 cts_rate[3] = { 0x0205, 0x0105, 0x0005 };	/* PHY-A 0x21 */

void sata_set_pattern(void)
{
	u32 p = sata_sig.pattern, rate = sata_sig.gen;

	rmw(PHYD(0x0a), 0, BIT(8));
	rmw(PHYD(0x0b), 0, BIT(0));
	rmw(PHYD(0x29), 0, BIT(1));
	writew(cts[p][2], PHYD(0x46));
	writew(cts[p][0], PHYA(0x7c));
	writew(cts[p][1], PHYA(0x7d));
	writew(cts_rate[rate], PHYA(0x21));
}

/* The DT's gen1_gen2_Vpp and gen3_de_emphasis: a value out of range leaves that setting alone. */
void sata_apply_dt_signal(const u32 vpp[2], const u32 deemph[3])
{
	if (vpp[0] <= amp_field[0].top)
		set_amplitude(0, vpp[0]);
	if (vpp[1] <= amp_field[1].top)
		set_amplitude(1, vpp[1]);
	if (deemph[0] == 0 && deemph[2] <= amp_field[2].top) {
		set_amplitude(2, deemph[2]);
	} else if (deemph[0] == 1) {
		if (deemph[1] > 2 || deemph[2] > 7) {
			pr_err("microcam_sata: DT gen3_de_emphasis %u %u out of range\n",
			       deemph[1], deemph[2]);
			return;
		}
		sata_sig.deemph = 1;
		sata_sig.db = deemph[1];
		sata_sig.level = deemph[2];
		sata_set_level();
		sata_sig.level_set = true;
	}
}
