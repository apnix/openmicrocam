// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * MIPI CSI-2 transmitter (MIPITX) hardware abstraction block for the YIZHAN 4K
 * microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Configures the LPLL synthesizer (RIU bank 1033), shared MIPI D-PHY (bank
 * 1535), CSI-2 packet/DMA engine and interrupts (bank 1536), clock gate/mux
 * (bank 1038 / CCF), and output pads (banks 103C, 103E, 1132).
 *
 * Specification: docs/firmware/components/panel-mipitx.md §7.
 */
#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <mhal/clocks.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/string.h>
#include <linux/math64.h>

#include <mhal/core.h>
#include <mhal/pads.h>
#include "mipitx.h"

/* RIU register banks touched by the CSI-2 transmitter. */
#define BANK_LPLL		0x1033U
#define BANK_CLKGEN		0x1038U
#define BANK_PADTOP		0x103CU
#define BANK_PAD_IO		0x103EU
#define BANK_MISC_1132		0x1132U
#define BANK_DPHY		0x1535U
#define BANK_CSI_MAC		0x1536U

/* Fixed hardware defaults. */
#define TX_CLK_HZ		288000000U
#define TX_CLK_ROUND_BUMP_HZ	1000000U
#define TX_CLKGEN_288M		0x1800U	/* 1038.5C[12:8]: the 288 MHz source */
#define TX_CLKGEN_GATED		0x0100U
#define TX_DEFAULT_BC_SEL	512U
#define TX_DEFAULT_HSYNC_BLANK	0x0078U
#define TX_DEFAULT_L2S_BLANK	0x0010U
#define TX_IRQ_ALL_MASK		0x0FFFU
#define TX_IRQ_DONE_BIT		BIT(1)

/* Data-type descriptor: CSI-2 packet header ID, MAC mode, and bytes/pixel ratio. */
struct csi_fmt_desc {
	u32 fmt_id;
	u8 csi_dt;
	u8 mac_mode;
	u8 bpp_num;
	u8 bpp_den;
};

static const struct csi_fmt_desc csi_fmt_table[] = {
	{ 4U, 0x1EU, 4U, 2U, 1U }, /* YUV422 */
	{ 5U, 0x2AU, 5U, 1U, 1U }, /* RAW8 */
	{ 6U, 0x2BU, 5U, 5U, 4U }, /* RAW10 */
	{ 8U, 0x2CU, 5U, 3U, 2U }, /* RAW12 */
	{ 9U, 0x2DU, 5U, 7U, 4U }, /* RAW14 */
};

/* LPLL operating range table (kbps in (min_kbps, max_kbps]). */
struct lpll_range_cfg {
	u32 min_kbps;
	u32 max_kbps;
	u32 loop_div;
	u16 reg42;
	u16 reg43;
};

static const struct lpll_range_cfg lpll_ranges[] = {
	{ 100000U,  200000U,  2U, 0x0083U, 3U },
	{ 200000U,  400000U,  4U, 0x0043U, 2U },
	{ 400000U,  800000U,  8U, 0x0042U, 1U },
	{ 800000U, 1500000U, 16U, 0x0041U, 0U },
};

/* Burst-count selector presets mapping bc_sel -> (default buf_thd, reg 1536.40); the last is the default bc_sel's,
 * also taken for a bc_sel not listed. */
struct burst_preset {
	u16 bc_sel;
	u8 thd;
	u8 sel_bits;
};

static const struct burst_preset burst_presets[] = {
	{ 0x0080U, 0x78U, 0x01U },
	{ 0x0100U, 0x70U, 0x00U },
	{ 0x0400U, 0x40U, 0x20U },
	{ TX_DEFAULT_BC_SEL, 0x60U, 0x10U },
};

/* Per-channel D-PHY lane select / polarity register indices in bank 1535. */
static const u8 dphy_lane_regs[5] = { 0x06U, 0x0AU, 0x0EU, 0x22U, 0x25U };

/* Descriptor for the 9 D-PHY timing bytes in bank 1535 regs 0x60..0x64. */
struct dphy_timing_desc {
	u8 reg;
	u8 shift;
	u16 mask;
};

static const struct dphy_timing_desc dphy_timing_map[9] = {
	{ 0x60U, 0U, 0x001FU }, /* Lpx */
	{ 0x60U, 8U, 0x0F00U }, /* ClkHsPrpr */
	{ 0x61U, 0U, 0x003FU }, /* ClkZero */
	{ 0x61U, 8U, 0x0300U }, /* ClkHsPre */
	{ 0x62U, 0U, 0x001FU }, /* ClkHsPost */
	{ 0x62U, 8U, 0x0F00U }, /* ClkTrail */
	{ 0x63U, 0U, 0x000FU }, /* HsPrpr */
	{ 0x63U, 8U, 0x0F00U }, /* HsZero */
	{ 0x64U, 0U, 0x000FU }, /* HsTrail */
};

struct mipitx_instance {
	struct mipitx_param_abi param;
	struct mipitx_timing_abi timing;
};

struct mipitx_ctrl {
	bool started;
	dev_t devt;
	struct class *cls;
	struct device *dev;
	struct device_node *dt_node;
	u32 irq_num;

	bool inst_open;
	struct mipitx_instance inst;

	u16 hsync_blank;
	u16 l2s_blank;
	u16 bc_sel;
	u8 buf_thd;
	u32 dbg_level;
};

static struct mipitx_ctrl tx_ctrl = {
	.hsync_blank = TX_DEFAULT_HSYNC_BLANK,
	.l2s_blank = TX_DEFAULT_L2S_BLANK,
	.bc_sel = TX_DEFAULT_BC_SEL,
};

/* ---- Low-level RIU register accessors ---- */

static inline u16 tx_rd16(u16 bank, u8 reg)
{
	return readw(mhal_riu_direct(bank, reg));
}

static inline void tx_wr16(u16 bank, u8 reg, u16 val)
{
	writew(val, mhal_riu_direct(bank, reg));
}

static inline void tx_rmw16(u16 bank, u8 reg, u16 mask, u16 val)
{
	void __iomem *addr = mhal_riu_direct(bank, reg);
	u16 cur = readw(addr);

	writew((cur & ~mask) | (val & mask), addr);
}

/* ---- Lookup & clamping helpers ---- */

static const struct csi_fmt_desc *find_csi_fmt(u32 fmt_id)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(csi_fmt_table); i++) {
		if (csi_fmt_table[i].fmt_id == fmt_id)
			return &csi_fmt_table[i];
	}
	return NULL;
}

static u32 clamp_lane_count(u32 lanes)
{
	return (lanes >= 1U && lanes <= 4U) ? lanes : 0U;
}

static u32 clamp_lane_slot(u32 slot)
{
	return (slot <= 3U) ? slot : 4U;
}

static bool valid_instance(const void *ctx)
{
	return tx_ctrl.inst_open && ctx == &tx_ctrl.inst;
}

/* ---- Clock control (CCF primary, RIU fallback when DT clock is absent) ---- */

/* where the generator is the clock framework's, a node without the clock leaves it alone */
static void tx_clk_riu_set(bool enable)
{
	if (mhal_clks_by_block())
		tx_rmw16(BANK_CLKGEN, 0x5CU, 0x1F00U, enable ? TX_CLKGEN_288M : TX_CLKGEN_GATED);
	else
		pr_warn_once("mipitx: no clock mipi_tx_csi in the device tree\n");
	tx_rmw16(BANK_CSI_MAC, 0x6BU, BIT(8), enable ? BIT(8) : 0U);
}

static void tx_clk_enable(void)
{
	if (tx_ctrl.dt_node && of_clk_get_parent_count(tx_ctrl.dt_node) == 1) {
		struct clk *clk = of_clk_get(tx_ctrl.dt_node, 0);

		if (!IS_ERR(clk)) {
			long rounded = clk_round_rate(clk, TX_CLK_HZ);

			clk_set_rate(clk, (unsigned long)rounded + TX_CLK_ROUND_BUMP_HZ);
			clk_prepare_enable(clk);
			clk_put(clk);
			return;
		}
	}
	tx_clk_riu_set(true);
}

static void tx_clk_disable(void)
{
	if (tx_ctrl.dt_node && of_clk_get_parent_count(tx_ctrl.dt_node) == 1) {
		struct clk *clk = of_clk_get(tx_ctrl.dt_node, 0);

		if (!IS_ERR(clk)) {
			clk_disable_unprepare(clk);
			clk_put(clk);
			return;
		}
	}
	tx_clk_riu_set(false);
}

/* ---- Hardware programming routines ---- */

static const struct burst_preset *burst_preset_for(u16 bc_sel)
{
	size_t i;

	for (i = 0; i + 1U < ARRAY_SIZE(burst_presets); i++) {
		if (burst_presets[i].bc_sel == bc_sel)
			break;
	}
	return &burst_presets[i];
}

/*
 * The engine set up with every interrupt source masked first, then the pads handed to the transmitter; where the pads
 * are pinctrl's, the transmitter has none in the device tree: it is not wired here.
 */
static void tx_hw_init(void)
{
	const struct burst_preset *burst = burst_preset_for(tx_ctrl.bc_sel);
	u8 reg;

	tx_wr16(BANK_CSI_MAC, 0x70U, TX_IRQ_ALL_MASK);
	tx_rmw16(BANK_CSI_MAC, 0x01U, BIT(1), BIT(1));
	tx_wr16(BANK_CSI_MAC, 0x14U, 0x0002U);
	tx_rmw16(BANK_CSI_MAC, 0x40U, 0x003FU, burst->sel_bits);
	tx_rmw16(BANK_CSI_MAC, 0x47U, 0x00FFU, tx_ctrl.buf_thd ? tx_ctrl.buf_thd : burst->thd);
	tx_wr16(BANK_CSI_MAC, 0x68U, 0x0001U);

	tx_wr16(BANK_MISC_1132, 0x01U, 0x0000U);
	if (!mhal_pads_by_block()) {
		pr_warn_once("mipitx: no transmitter pads in the device tree\n");
		return;
	}
	tx_rmw16(BANK_PADTOP, 0x64U, 0x0003U, 0x0001U);
	for (reg = 0x43U; reg <= 0x4CU; reg++)
		tx_rmw16(BANK_PAD_IO, reg, 0x00FFU, 0x0004U);
}

static const struct lpll_range_cfg *lpll_band(u32 kbps)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(lpll_ranges); i++) {
		if (kbps > lpll_ranges[i].min_kbps && kbps <= lpll_ranges[i].max_kbps)
			return &lpll_ranges[i];
	}
	return NULL;
}

/* The band's dividers first, when the rate has a band; the synthesizer word always, last. */
static void tx_program_lpll(u32 bit_rate_hz)
{
	u32 kbps = bit_rate_hz / 1000U;
	const struct lpll_range_cfg *band = lpll_band(kbps);
	u64 loop_div = band ? band->loop_div : 16U;
	u32 synth = kbps ? (u32)((div_u64(0x36ULL << 32, kbps) * loop_div * 1000ULL) >> 10) : 0U;

	if (band) {
		tx_wr16(BANK_LPLL, 0x40U, 0x2201U);
		tx_wr16(BANK_LPLL, 0x41U, 0x0420U);
		tx_wr16(BANK_LPLL, 0x42U, band->reg42);
		tx_wr16(BANK_LPLL, 0x43U, band->reg43);
		tx_rmw16(BANK_LPLL, 0x44U, 0x0F00U, 0x0500U);
		tx_wr16(BANK_LPLL, 0x4AU, 0x0001U);
		tx_wr16(BANK_LPLL, 0x4BU, 0x0000U);
	}
	tx_wr16(BANK_LPLL, 0x48U, (u16)synth);
	tx_wr16(BANK_LPLL, 0x49U, (u16)(synth >> 16));
}

static void tx_program_dphy_lanes(const struct mipitx_param_abi *cfg)
{
	size_t i;

	tx_rmw16(BANK_DPHY, 0x03U, BIT(7), BIT(7));
	for (i = 0; i < ARRAY_SIZE(dphy_lane_regs); i++) {
		u16 pol_bit = cfg->polarity[i] & 1U;
		u16 slot_bits = (u16)((cfg->lane_map[i] & 7U) << 12);

		tx_rmw16(BANK_DPHY, dphy_lane_regs[i], 0x7001U, slot_bits | pol_bit);
	}
}

/* The packet layout in register order, then the transmitter on: sync packets, the lane count with the enable bit. */
static void tx_program_mac_output(const struct mipitx_param_abi *cfg, const struct csi_fmt_desc *fmt)
{
	u32 line_bytes = cfg->width * fmt->bpp_num / fmt->bpp_den;
	u32 frame_bytes = cfg->width * cfg->height * fmt->bpp_num / fmt->bpp_den;
	u8 reg;

	tx_rmw16(BANK_CSI_MAC, 0x0AU, 0x0007U, fmt->mac_mode);
	tx_wr16(BANK_CSI_MAC, 0x18U, (u16)(fmt->csi_dt | (line_bytes & 0xFFU) << 8));
	tx_rmw16(BANK_CSI_MAC, 0x19U, 0x00FFU, (u16)((line_bytes >> 8) & 0xFFU));
	tx_rmw16(BANK_CSI_MAC, 0x28U, 0x1FFFU, (u16)((cfg->height - 1U) & 0x1FFFU));
	tx_wr16(BANK_CSI_MAC, 0x2AU, tx_ctrl.hsync_blank);
	tx_wr16(BANK_CSI_MAC, 0x2BU, tx_ctrl.l2s_blank);
	for (reg = 0x50U; reg <= 0x54U; reg += 4U) {	/* the frame size and its copy */
		tx_wr16(BANK_CSI_MAC, reg, (u16)frame_bytes);
		tx_wr16(BANK_CSI_MAC, reg + 1U, (u16)((frame_bytes >> 16) & 0xFFU));
	}

	tx_wr16(BANK_CSI_MAC, 0x0CU, 0x0001U);
	tx_rmw16(BANK_CSI_MAC, 0x14U, BIT(1), BIT(1));
	tx_rmw16(BANK_CSI_MAC, 0x10U, 0x0701U, (u16)(((cfg->lanes & 7U) << 8) | BIT(0)));
}

static void tx_program_dphy_timing(const struct mipitx_timing_abi *timing)
{
	size_t i;

	/* 1535.00 bits 7:6 cleared and 100 ms given, then the D-PHY power-downs (1535.01) released and its digital
	 * clock (1535.03 bit 0) on. */
	tx_rmw16(BANK_DPHY, 0x00U, 0x00C0U, 0x0000U);
	msleep(100);
	tx_wr16(BANK_DPHY, 0x01U, 0x0000U);
	tx_rmw16(BANK_DPHY, 0x03U, BIT(0), BIT(0));
	tx_rmw16(BANK_DPHY, 0x34U, BIT(8), BIT(8));
	tx_rmw16(BANK_DPHY, 0x35U, 0x000FU, 0x0000U);

	for (i = 0; i < ARRAY_SIZE(dphy_timing_map); i++) {
		const struct dphy_timing_desc *d = &dphy_timing_map[i];
		u16 val = (u16)timing->values[i] << d->shift;

		tx_rmw16(BANK_DPHY, d->reg, d->mask, val);
	}
}

/* ---- Sysfs attribute parsing & formatting (/sys/class/mstar/mmipitx/) ---- */

/* One leading '-' negates the value modulo 2^32, as the platform's strtol wrapper does. */
static u32 parse_u32_radix(const char *s, unsigned int radix)
{
	u32 acc = 0U;
	bool negative;

	if (!s)
		return 0U;
	negative = (s[0] == '-');
	if (negative)
		s++;
	if (radix == 16U && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;

	while (*s) {
		unsigned int digit;
		char c = *s++;

		if (c >= '0' && c <= '9')
			digit = (unsigned int)(c - '0');
		else if (radix == 16U && c >= 'a' && c <= 'f')
			digit = (unsigned int)(c - 'a' + 10);
		else if (radix == 16U && c >= 'A' && c <= 'F')
			digit = (unsigned int)(c - 'A' + 10);
		else
			break;

		acc = acc * radix + digit;
	}
	return negative ? 0U - acc : acc;
}

/* The first two space-separated fields of a sysfs line, read in place: a number ends at its first non-digit. */
static void split_two_fields(const char *buf, const char **first_out, const char **second_out)
{
	const char *p = buf;

	while (*p == ' ')
		p++;
	*first_out = p;
	p = strchr(p, ' ');
	if (p)
		while (*p == ' ')
			p++;
	*second_out = p;
}

struct dbg_flag_entry {
	const char *label;
	u32 mask;
};

static const struct dbg_flag_entry dbg_flag_rows[] = {
	{ "  NONE", 0x00000000U },
	{ "   DRV", 0x00000001U },
	{ "   HAL", 0x00000002U },
	{ "MODULE", 0x00000004U },
	{ "  MHAL", 0x00000008U },
	{ "   IRQ", 0x00000010U },
};

static ssize_t tx_dbg_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	int pos;
	size_t i;

	pos = scnprintf(buf, PAGE_SIZE,
			"======================== MIPITX Debug Message Level ========================\n"
			"DbgLvl: 0x%08x\n",
			tx_ctrl.dbg_level);
	for (i = 0; i < ARRAY_SIZE(dbg_flag_rows); i++) {
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "%s:   0x%08x\n",
				 dbg_flag_rows[i].label,
				 dbg_flag_rows[i].mask);
	}
	return pos;
}

static ssize_t tx_dbg_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	const char *tok0, *tok1;
	u32 val;

	split_two_fields(buf, &tok0, &tok1);
	val = parse_u32_radix(tok0, 16U);
	MhalMipiTxCsiSetDebugLevel(&val);
	return count;
}

static ssize_t tx_thd_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "BC: %d, Thd: 0x%x\n",
			 tx_ctrl.bc_sel, tx_ctrl.buf_thd);
}

static ssize_t tx_thd_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	const char *tok0, *tok1;

	split_two_fields(buf, &tok0, &tok1);
	tx_ctrl.bc_sel = (u16)parse_u32_radix(tok0, 10U);
	tx_ctrl.buf_thd = (u8)parse_u32_radix(tok1, 16U);
	return count;
}

static ssize_t tx_interval_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "Interval_1: 0x%x, Interval_2: 0x%x\n",
			 tx_ctrl.hsync_blank, tx_ctrl.l2s_blank);
}

static ssize_t tx_interval_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	const char *tok0, *tok1;

	split_two_fields(buf, &tok0, &tok1);
	tx_ctrl.hsync_blank = (u16)parse_u32_radix(tok0, 16U);
	tx_ctrl.l2s_blank = (u16)parse_u32_radix(tok1, 16U);
	return count;
}

static struct device_attribute tx_attr_dbgmg =
	__ATTR(dbgmg, 0644, tx_dbg_show, tx_dbg_store);
static struct device_attribute tx_attr_thd =
	__ATTR(thd, 0644, tx_thd_show, tx_thd_store);
static struct device_attribute tx_attr_interval =
	__ATTR(interval, 0644, tx_interval_show, tx_interval_store);

static struct device_attribute *const tx_sysfs_attrs[] = {
	&tx_attr_dbgmg,
	&tx_attr_thd,
	&tx_attr_interval,
};

/* A device without its number is not made; one that cannot be made gives its number back. */
static void tx_register_sysfs_dev(void)
{
	size_t i;

	if (alloc_chrdev_region(&tx_ctrl.devt, 0, 1, "mmipitx") < 0)
		return;

	tx_ctrl.cls = msys_get_sysfs_class();
	tx_ctrl.dev = device_create(tx_ctrl.cls, NULL, tx_ctrl.devt, NULL,
				    "mmipitx");
	if (IS_ERR_OR_NULL(tx_ctrl.dev)) {
		tx_ctrl.dev = NULL;
		unregister_chrdev_region(tx_ctrl.devt, 1);
		tx_ctrl.devt = 0;
		return;
	}

	for (i = 0; i < ARRAY_SIZE(tx_sysfs_attrs); i++)
		device_create_file(tx_ctrl.dev, tx_sysfs_attrs[i]);
}

static void tx_read_dt_irq(void)
{
	struct resource irq_res;

	memset(&irq_res, 0, sizeof(irq_res));
	if (tx_ctrl.dt_node && of_irq_to_resource(tx_ctrl.dt_node, 0, &irq_res) > 0)
		tx_ctrl.irq_num = (u32)irq_res.start;
}

/* ---- Exported MIPITX interface (12 symbols) ---- */

/* The device and the DT node once, whether the device could be made or not; the IRQ read again at every call. */
void _DrvMipiTxCsiModuleInit(void)
{
	if (!tx_ctrl.started) {
		tx_ctrl.started = true;
		tx_register_sysfs_dev();
		tx_ctrl.dt_node = of_find_compatible_node(NULL, NULL, "sstar,mipitx");
	}
	tx_read_dt_irq();
}
EXPORT_SYMBOL(_DrvMipiTxCsiModuleInit);

/* the frame's unload step: the sysfs files, the device and its number go; the DT node stays */
void mipitx_module_exit(void)
{
	size_t i;

	if (tx_ctrl.dev) {
		for (i = 0; i < ARRAY_SIZE(tx_sysfs_attrs); i++)
			device_remove_file(tx_ctrl.dev, tx_sysfs_attrs[i]);
		device_destroy(tx_ctrl.cls, tx_ctrl.devt);
		unregister_chrdev_region(tx_ctrl.devt, 1);
		tx_ctrl.dev = NULL;
		tx_ctrl.devt = 0;
	}
	tx_ctrl.started = false;
}

u8 MhalMipiTxCsiCreateInstance(void **ctx_out)
{
	BUILD_BUG_ON(sizeof(struct mipitx_param_abi) != 0x34);
	BUILD_BUG_ON(sizeof(struct mipitx_timing_abi) != 9);
	BUILD_BUG_ON(sizeof(struct mipitx_frame_abi) != 0x10);

	if (!ctx_out)
		return 0U;

	if (tx_ctrl.inst_open) {
		*ctx_out = NULL;
		return 0U;
	}

	memset(&tx_ctrl.inst, 0, sizeof(tx_ctrl.inst));
	tx_ctrl.inst_open = true;

	tx_hw_init();
	tx_clk_enable();

	*ctx_out = &tx_ctrl.inst;
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiCreateInstance);

u8 MhalMipiTxCsiDestroyInstance(void *ctx)
{
	if (!valid_instance(ctx))
		return 0U;

	tx_clk_disable();
	memset(&tx_ctrl.inst, 0, sizeof(tx_ctrl.inst));
	tx_ctrl.inst_open = false;
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiDestroyInstance);

u8 MhalMipiTxCsiSetParamConfig(void *ctx, const struct mipitx_param_abi *cfg)
{
	const struct csi_fmt_desc *fmt;
	struct mipitx_param_abi *dst;
	size_t i;

	if (!valid_instance(ctx) || !cfg)
		return 0U;
	fmt = find_csi_fmt(cfg->data_type);
	if (!fmt)
		return 0U;	/* a format the transmitter has no packet type for: nothing programmed */

	dst = &tx_ctrl.inst.param;
	dst->width = cfg->width;
	dst->height = cfg->height;
	dst->data_type = cfg->data_type;
	dst->lanes = clamp_lane_count(cfg->lanes);
	dst->dclk_delay = cfg->dclk_delay;
	dst->dclk = cfg->dclk;
	for (i = 0; i < 5U; i++) {
		dst->lane_map[i] = clamp_lane_slot(cfg->lane_map[i]);
		dst->polarity[i] = cfg->polarity[i];
	}

	tx_program_lpll(dst->dclk);
	tx_program_dphy_lanes(dst);
	tx_program_mac_output(dst, fmt);
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiSetParamConfig);

u8 MhalMipiTxCsiGetParamConfig(void *ctx, struct mipitx_param_abi *cfg)
{
	const struct mipitx_param_abi *src;
	size_t i;

	if (!valid_instance(ctx) || !cfg)
		return 0U;

	src = &tx_ctrl.inst.param;
	cfg->width = src->width;
	cfg->height = src->height;
	cfg->data_type = src->data_type;
	cfg->lanes = src->lanes;
	cfg->dclk_delay = src->dclk_delay;
	cfg->dclk = src->dclk;
	for (i = 0; i < 5U; i++) {
		cfg->lane_map[i] = src->lane_map[i];
		cfg->polarity[i] = src->polarity[i];
	}

	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiGetParamConfig);

u8 MhalMipiTxCsiSetMipiTimingConfig(void *ctx,
				    const struct mipitx_timing_abi *timing)
{
	if (!valid_instance(ctx) || !timing)
		return 0U;

	tx_ctrl.inst.timing = *timing;
	tx_program_dphy_timing(&tx_ctrl.inst.timing);
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiSetMipiTimingConfig);

u8 MhalMipiTxCsiGetMipiTimingConfig(void *ctx,
				    struct mipitx_timing_abi *timing)
{
	if (!valid_instance(ctx) || !timing)
		return 0U;

	*timing = tx_ctrl.inst.timing;
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiGetMipiTimingConfig);

u8 MhalMipiTxCsiProcess(void *ctx, const struct mipitx_frame_abi *frame)
{
	const struct csi_fmt_desc *fmt;
	u32 total_bytes = 0U;

	if (!valid_instance(ctx) || !frame)
		return 0U;

	fmt = find_csi_fmt(frame->data_type);
	if (fmt)
		total_bytes = (frame->pixel_count * fmt->bpp_num) / fmt->bpp_den;

	tx_wr16(BANK_CSI_MAC, 0x30U, (u16)(frame->miu_addr & 0xFFFFU));
	tx_wr16(BANK_CSI_MAC, 0x31U, (u16)((frame->miu_addr >> 16) & 0xFFFFU));
	tx_wr16(BANK_CSI_MAC, 0x32U, (u16)(total_bytes & 0xFFFFU));
	tx_wr16(BANK_CSI_MAC, 0x33U, (u16)((total_bytes >> 16) & 0xFFU));
	tx_rmw16(BANK_CSI_MAC, 0x14U, BIT(8),
		 (frame->trigger & 1U) ? BIT(8) : 0U);
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiProcess);

u8 MHalMipiTxCsiGetIrqNum(u32 *irq_out)
{
	if (!irq_out)
		return 0U;
	*irq_out = tx_ctrl.irq_num;
	return 1U;
}
EXPORT_SYMBOL(MHalMipiTxCsiGetIrqNum);

/* A pending TX_DONE cleared by a pulse of its clear bit. */
static void tx_ack_done(void)
{
	tx_rmw16(BANK_CSI_MAC, 0x72U, TX_IRQ_DONE_BIT, TX_IRQ_DONE_BIT);
	tx_rmw16(BANK_CSI_MAC, 0x72U, TX_IRQ_DONE_BIT, 0U);
}

/* On: TX_DONE's clear released, then the source let through. Off: masked, then acknowledged. */
u8 MHalMipiTxCsiEnableIrq(u8 enable)
{
	if (enable) {
		tx_rmw16(BANK_CSI_MAC, 0x72U, TX_IRQ_DONE_BIT, 0U);
		tx_rmw16(BANK_CSI_MAC, 0x70U, TX_IRQ_DONE_BIT, 0U);
	} else {
		tx_rmw16(BANK_CSI_MAC, 0x70U, TX_IRQ_DONE_BIT, TX_IRQ_DONE_BIT);
		tx_ack_done();
	}
	return 1U;
}
EXPORT_SYMBOL(MHalMipiTxCsiEnableIrq);

/* Only a pending TX_DONE that 1536.70 does not mask is reported and acknowledged; the other sources stay as they are. */
u8 MHalMipiTxCsiCheckIrq(void)
{
	u16 pending = tx_rd16(BANK_CSI_MAC, 0x73U) & ~tx_rd16(BANK_CSI_MAC, 0x70U);

	if (!(pending & TX_IRQ_DONE_BIT))
		return 0U;
	tx_ack_done();
	return 1U;
}
EXPORT_SYMBOL(MHalMipiTxCsiCheckIrq);

u8 MhalMipiTxCsiSetDebugLevel(const u32 *level)
{
	if (!level)
		return 0U;

	tx_ctrl.dbg_level = *level;
	return 1U;
}
EXPORT_SYMBOL(MhalMipiTxCsiSetDebugLevel);
