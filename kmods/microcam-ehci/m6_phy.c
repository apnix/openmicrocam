/*
 * The UTMI PHY of Mercury6's (SSC8836) two USB 2.0 ports, from reset to the host controller: the part of
 * ehci-hcd that brings the PHY up, kept apart so that a kernel without our EHCI can bring the device port's PHY up
 * the same way (usbphy.c). Included into the driver that uses it.
 * The hardware: docs/firmware/components/kernel-drivers.md §4.2. GPL-2.0.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/printk.h>

/* RIU bank virtual bases (static IO map: 0xFD000000 + bank * 0x200) */
#define M6_RIU_BASE		0xFD000000UL
#define M6_RIU_BANK(b)		(M6_RIU_BASE + ((unsigned long)(b) << 9))

#define M6_PORT1_UTMI_BASE	M6_RIU_BANK(0x1421)	/* 0xFD284200 */
#define M6_PORT1_BC_BASE	M6_RIU_BANK(0x1422)	/* 0xFD284400 */
#define M6_PORT1_USBC_BASE	M6_RIU_BANK(0x1423)	/* 0xFD284600 */
#define M6_PORT1_UHC_BASE	M6_RIU_BANK(0x1424)	/* 0xFD284800 */

#define M6_PORT2_UTMI_BASE	M6_RIU_BANK(0x1429)	/* 0xFD285200 */
#define M6_PORT2_BC_BASE	M6_RIU_BANK(0x1430)	/* 0xFD286000 */
#define M6_PORT2_USBC_BASE	M6_RIU_BANK(0x1431)	/* 0xFD286200 */
#define M6_PORT2_UHC_BASE	M6_RIU_BANK(0x1432)	/* 0xFD286400 */

/* Convert an 8-bit RIU register byte offset into its 32-bit-strided CPU byte offset */
static inline unsigned int m6_riu_off(unsigned int reg8)
{
	return ((reg8 & ~1U) << 1) | (reg8 & 1U);
}

/* A UHC port: its four RIU banks. */
struct m6_port {
	unsigned int n;
	unsigned long utmi, bc, usbc, uhc;
};

static const struct m6_port m6_ports[] = {
	{ 1, M6_PORT1_UTMI_BASE, M6_PORT1_BC_BASE, M6_PORT1_USBC_BASE, M6_PORT1_UHC_BASE },
	{ 2, M6_PORT2_UTMI_BASE, M6_PORT2_BC_BASE, M6_PORT2_USBC_BASE, M6_PORT2_UHC_BASE },
};

/* --- the PHY --- */

/* The PHY banks take 8-bit registers, two to a 32-bit RIU word. */
static void __iomem *m6_reg(unsigned long bank, unsigned int r)
{
	return (void __iomem *)bank + m6_riu_off(r);
}

static void m6_set(unsigned long bank, unsigned int r, u8 clear, u8 set)
{
	writeb((readb(m6_reg(bank, r)) & ~clear) | set, m6_reg(bank, r));
}

/* The PHY's analog tuning and Mercury6's fixes, by bank: register, bits cleared, bits set. */
struct m6_tune {
	u8 reg, clear, set;
};

static const struct m6_tune m6_utmi_tuning[] = {
	{ 0x03, 0x38, 0x2c },	/* the disconnect window */
	{ 0x04, 0x00, 0x60 },
	{ 0x06, 0x60, 0x40 },	/* HS transmit current */
	{ 0x07, 0x02, 0x00 },	/* CDR off */
	{ 0x09, 0x00, 0x81 },
	{ 0x0b, 0x00, 0x80 },	/* TX latch */
	{ 0x15, 0x00, 0x60 },	/* the chirp source */
	{ 0x2a, 0xff, 0x62 },	/* the disconnect level */
	{ 0x2c, 0x00, 0x10 },	/* the eye */
	{ 0x2d, 0x00, 0x02 },
	{ 0x2f, 0x00, 0x81 },
	{ 0x3f, 0x00, 0x80 },
	{ 0x40, 0x10, 0x00 },
};

static const struct m6_tune m6_usbc_tuning[] = {
	{ 0x02, 0x00, 0x40 },	/* power noise */
	{ 0x03, 0xff, 0x05 },
	{ 0x0a, 0x00, 0x40 },
	{ 0x0b, 0x1e, 0x00 },
	{ 0x0f, 0x00, 0x08 },
	{ 0x10, 0x00, 0x03 },
	{ 0x11, 0x00, 0x02 },
	{ 0x13, 0x00, 0x01 },
	{ 0x20, 0x00, 0x07 },
};

static const struct m6_tune m6_uhc_tuning[] = {
	{ 0x34, 0x00, 0x80 },
	{ 0x81, 0x00, 0x8f },
	{ 0x83, 0x00, 0x10 },
	{ 0x8c, 0x00, 0x01 },
};

static void m6_tune(unsigned long bank, const struct m6_tune *t, int n)
{
	for (; n--; t++)
		m6_set(bank, t->reg, t->clear, t->set);
}

/* The MIU windows the UHC's DMA may reach, and the MIU base taken off its addresses. */
static void m6_miu_window(unsigned long usbc)
{
	writeb(0x70, m6_reg(usbc, 0x14));
	writeb(0xe8, m6_reg(usbc, 0x16));
	writeb(0xef, m6_reg(usbc, 0x17));
	writeb(0xef, m6_reg(usbc, 0x18));
	m6_set(usbc, 0x19, 0, BIT(0));
	m6_set(usbc, 0x0f, 0, BIT(0));
}

static int m6_calibrate(unsigned long utmi)
{
	void __iomem *reg = m6_reg(utmi, 0x3c);
	u8 status;
	u16 ca;
	int rc;

	m6_set(utmi, 0x3c, 0, BIT(0));
	mdelay(1);
	m6_set(utmi, 0x3c, BIT(0), 0);
	rc = readb_poll_timeout(reg, status, status & BIT(1), 0, 10000);
	if (rc) {
		pr_err("ehci-hcd: UTMI calibration timed out\n");
		return rc;
	}
	ca = readw(reg) & 0xfff0;
	if (!ca || ca == 0xfff0)
		pr_warn("ehci-hcd: UTMI calibration failed (%04x)\n", ca);
	return 0;
}

static void m6_release_override(unsigned long utmi)
{
	m6_set(utmi, 0x00, 0xc2, 0);
	m6_set(utmi, 0x52, 0x3f, 0);
}

/*
 * The port from reset to host: the UHC's MIU windows; the UTMI held in register override while the UHC's bus
 * interface and the squelch are set and the clock is calibrated; the port then given to the UHC with VBUS on, the
 * override released, the tuning written.
 */
static int m6_phy_start(const struct m6_port *p, bool dpdm_swap)
{
	int rc;

	m6_miu_window(p->usbc);
	writew(0x0001, m6_reg(p->utmi, 0x00));
	writew(0x0c2f, m6_reg(p->utmi, 0x08));
	m6_set(p->utmi, 0x00, 0, 0xc2);			/* pull-downs and termination held */
	m6_set(p->utmi, 0x52, 0, 0x3f);
	writeb(0x0a, m6_reg(p->usbc, 0x00));		/* the UHC's bus interface: reset, then on */
	writeb(0x28, m6_reg(p->usbc, 0x00));
	writeb(0x02, m6_reg(p->utmi, 0x2a));		/* the first squelch level */
	rc = m6_calibrate(p->utmi);
	if (rc) {
		m6_release_override(p->utmi);
		return rc;
	}
	if (dpdm_swap)
		m6_set(p->utmi, 0x0b, 0, BIT(5));

	m6_set(p->usbc, 0x02, 0x03, 0x01);		/* the port to the UHC */
	m6_set(p->uhc, 0x40, BIT(4), 0);
	udelay(1);
	m6_set(p->uhc, 0x40, 0, BIT(3));		/* VBUS on */
	m6_release_override(p->utmi);

	m6_tune(p->utmi, m6_utmi_tuning, ARRAY_SIZE(m6_utmi_tuning));
	m6_tune(p->usbc, m6_usbc_tuning, ARRAY_SIZE(m6_usbc_tuning));
	m6_tune(p->uhc, m6_uhc_tuning, ARRAY_SIZE(m6_uhc_tuning));
	return 0;
}
