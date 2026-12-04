// SPDX-License-Identifier: GPL-2.0
/*
 * The clock generator of SigmaStar Mercury6 (SSC8836). The PLLs run at rates the IPL sets up before Linux; this driver
 * gives those outputs as fixed rates, their fixed divisions, and the clocks the generator builds from them. Each of
 * those is a field in a 16-bit register of bank 0x1038 (the main one), 0x000E (the PM one) or 0x1133 (the Ethernet
 * one): a source select, a stop bit, and on a few clocks a switch that holds the output on the 12 MHz crystal while
 * the source changes. The codec's PLL (bank 0x1036) is read for its rate only.
 * Facts: the OpenMicroCam specification, kernel-platform §5.1.
 */
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <dt-bindings/clock/mercury6-clkgen.h>

/* the register windows, in the order of the node's reg */
enum { MAIN, PM, EMAC, CODEC_PLL, BANKS };

#define CRYSTAL_RATE	12000000
/* What a select position wired to nothing gives: a clock with a rate of 1 Hz, so that a walk over a clock's sources
 * finds a clock at every position, and a rate divided by a source's rate is never divided by 0. */
#define VOID		"void"
/* the widest source select has 4 bits */
#define MAX_SOURCES	16

/* why a clock is never stopped, or not stopped before a driver takes it; 0: a driver that uses it starts and stops it */
enum keep {
	KEEP_MEMORY = 1,	/* the DRAM's controller */
	KEEP_CRYSTAL,		/* the crystal into the main bank: the camera stops when it stops (tried on 7.3) */
	KEEP_REGISTERS,		/* the register bus: every register of the SoC is reached through it */
	KEEP_FLASH,		/* the NOR flash's read window, which nothing claims */
	/* left running at boot; from then on the drivers that take the clock start and stop it */
	LEAVE_LOGO,		/* the boot logo U-Boot leaves on HDMI, until the display's drivers take the path */
	LEAVE_STOCK,		/* the stock kernel starts it at boot and nothing of ours takes it; whether it is needed is
				 * not known */
};

struct sel {
	unsigned int id;
	const char *name;
	u8 bank, reg;
	s8 src_shift;		/* -1: one source */
	u8 src_width;
	s8 stop_bit;		/* -1: not stoppable; set: the clock is stopped */
	s8 run_bit;		/* -1: none; clear: the output runs from the crystal */
	u8 keep;		/* enum keep */
	/* by select position; an empty position, and each position past the list, is wired to nothing */
	const char *const *src;
	u8 nsrc;
};

struct fixed {
	unsigned int id;
	const char *name;
	unsigned long rate;
};

struct div {
	unsigned int id;
	const char *name, *parent;
	unsigned int div;
};

#define SEL(id, n, b, r, ss, sw, stop, run, s, k) \
	{ MERCURY6_CLK_##id, n, b, r, ss, sw, stop, run, k, s, ARRAY_SIZE(s) }

static const char *const crystal_src[] = { "xtali_12m" };
static const char *const mcu_src[] = { "mpll_216m", "mpll_432m", "upll_320m", "mpll_345m", "upll_384m", "mpll_288m", "mpll_172m", "mpll_216m_div2" };
static const char *const riubrdg_src[] = { "mcu" };
static const char *const bist_src[] = { "mpll_172m", "mpll_123m", "mpll_216m_div2", "mpll_86m", "mpll_288m_div4", "mpll_216m_div4", "mpll_288m_div2", "xtali_12m" };
static const char *const bist_gp_src[] = { "mpll_288m", "mpll_216m", "mpll_172m", "mpll_216m_div2", "mpll_86m", "mpll_216m_div4", "mpll_216m_div8", "xtali_12m" };
static const char *const pwr_ctl_src[] = { "xtali_12m_div16", "xtali_12m_div8", "xtali_12m" };
static const char *const miu_src[] = { [2] = "miupll_clk", "mpll_216m" };
static const char *const miu_rec_src[] = { "xtali_12m_div8", "xtali_12m_div16", "xtali_12m_div64", "xtali_12m_div128" };
static const char *const ddr_syn_src[] = { "mpll_432m", "mpll_216m", "xtali_12m" };
static const char *const uart_src[] = { "mpll_172m", "mpll_288m_div2", "xtali_12m" };
static const char *const spi_arb_src[] = { "mpll_216m", "mpll_216m_div2", "mpll_86m", "miu_in" };
static const char *const spi_master_src[] = { "mpll_216m_div2", "mpll_216m_div4", "xtali_12m", "mpll_288m_div2" };
static const char *const mspi_src[] = { "mspi0", "mspi1" };
static const char *const fuart_src[] = { "mpll_172m", "mpll_288m_div2", "xtali_12m", "fuart0_synth_out" };
static const char *const fuart0_synth_in_src[] = { "mpll_432m", "mpll_216m" };
static const char *const miic_src[] = { "mpll_288m_div4", "mpll_216m_div4", "xtali_12m" };
static const char *const pwm_src[] = { "xtali_12m", "xtali_12m_div2", "xtali_12m_div4", "xtali_12m_div8", "xtali_24m", "mpll_86m" };
static const char *const emac_ahb_src[] = { "mpll_288m_div2", "mpll_123m", "mpll_86m", "emac_testrx125_in_lan" };
static const char *const sd_src[] = { "utmi_192m_div4", "mpll_86m_div2", "utmi_160m_div4", "mpll_288m_div8", "utmi_160m_div5", "utmi_160m_div8", "xtali_12m", "xtali_12m_div40", "spi_synth_pll", "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "mpll_216m", "sd_1x_p", "sd_2x_p" };
static const char *const sd_syn_src[] = { "mpll_216m", "mpll_432m", "xtali_12m" };
static const char *const sdio_src[] = { "utmi_192m_div4", "mpll_86m_div2", "utmi_160m_div4", "mpll_288m_div8", "utmi_160m_div5", "utmi_160m_div8", "xtali_12m", "xtali_12m_div40", "spi_synth_pll", "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "mpll_216m", "mpll_216m_div2", "mpll_86m" };
static const char *const mop_src[] = { "upll_384m", "mpll_432m", "utmi_480m", "upll_320m", "mpll_288m", "utmi_240m", "mpll_216m", "utmi_192m" };
static const char *const mpll_432m_src[] = { "mpll_432m" };
static const char *const mpll_216m_src[] = { "mpll_216m" };
static const char *const disp_pixel_src[] = { "mpll_288m", "upll_320m", "utmi_192m", "utmi_240m", "mpll_216m", "mpll_172m", "mpll_123m", "mpll_288m_div2", "mpll_216m_div2", "lpll_clk", "disppll_clk" };
static const char *const njpd_src[] = { "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "mpll_172m", "utmi_240m", "mpll_345m" };
static const char *const ipu_src[] = { "xtali_12m", "utmi_480m", "mpll_432m", "upll_384m", "upll_320m", "utmi_240m", "mpll_216m", "mpll_123m" };
static const char *const ipuff_src[] = { "mpll_432m", "upll_384m", "upll_320m", "utmi_240m" };
static const char *const ge_src[] = { "miu_in", "mpll_216m", "mpll_172m", "mpll_288m_div2", "upll_320m", "upll_384m", "mpll_432m", "utmi_240m" };
static const char *const scaler_src[] = { "utmi_480m", "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "utmi_240m", "mpll_172m", "mpll_123m" };
static const char *const ldcfeye_src[] = { "utmi_480m", "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "mpll_216m", "mpll_86m" };
static const char *const csi_src[] = { "mpll_216m", "utmi_240m", "mpll_172m", "mpll_288m_div2", "mpll_86m", "utmi_160m_div4" };
static const char *const mipi_tx_csi_src[] = { "lpll_clk", "utmi_160m", "mpll_288m_div2", "mpll_216m_div2", "mpll_216m", "utmi_240m", "mpll_288m", "upll_320m" };
static const char *const mipi_tx_dsi_src[] = { "lpll_clk", "utmi_160m", "mpll_288m_div2", "mpll_216m_div2", "mpll_216m", "utmi_240m" };
static const char *const bdma_src[] = { "miu_in" };
static const char *const aesdma_src[] = { "mpll_86m", "mpll_172m" };
static const char *const isp_src[] = { "utmi_480m", "mpll_432m", "upll_384m", "upll_320m", "utmi_240m", "mpll_216m", "mpll_172m", "mpll_288m_div4" };
static const char *const sensor_mclk_src[] = { "mpll_216m_div8", "mpll_288m_div4", "mpll_123m_div2", "mpll_216m_div4", "utmi_192m_div4", "mpll_86m_div2", "mpll_288m_div8", "xtali_24m", "mpll_86m_div4", "xtali_12m", "mpll_86m_div16", "lpll_clk", "lpll_clk_div2", "lpll_clk_div4", "lpll_clk_div8", "armpll_37p125m" };
static const char *const odclk_src[] = { "mpll_86m", "mpll_86m_div2", "mpll_86m_div4", "lpll_clk" };
static const char *const vhe_src[] = { "ven_pll", "utmi_480m", "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "utmi_192m", "mpll_123m" };
static const char *const mfe_src[] = { "mpll_216m", "upll_384m", "upll_320m", "ven_pll" };
static const char *const ven_axi_src[] = { "upll_384m", "upll_320m", "mpll_216m", "ven_pll" };
static const char *const jpe_src[] = { "utmi_480m", "mpll_432m", "upll_384m", "upll_320m", "mpll_288m", "mpll_216m" };
static const char *const ive_src[] = { "mpll_216m", "mpll_172m", "mpll_123m", "mpll_86m", "mpll_288m", "upll_320m", "upll_384m", "utmi_240m" };
static const char *const bach_src[] = { "upll_384m" };
static const char *const phy_108_src[] = { "mpll_216m_div2" };
static const char *const sata_pm_src[] = { "mpll_216m_div2", "xtali_12m", "xtali_24m", "mpll_123m" };
static const char *const sata_axi_src[] = { "mpll_216m_div2", "mpll_216m", "mpll_288m", "mpll_216m_div4" };
static const char *const ssusb_axi_src[] = { "mpll_216m_div2", "mpll_216m", "mpll_288m", "upll_384m" };
static const char *const mcu_pm_p1_src[] = { "xtali_12m", "mpll_86m", "mpll_216m", "mpll_216m_div2" };
static const char *const mcu_pm_src[] = { "xtali_24m", "mcu_pm_p1" };
static const char *const spi_pm_src[] = { "xtali_24m", "spi_synth_pll", "mpll_86m", "mpll_216m_div2", "mpll_86m_div2", "mpll_216m_div4" };
static const char *const ir_src[] = { "xtali_24m", "xtali_12m", "xtali_12m_div2", "xtali_12m_div4", "xtali_12m_div8" };
static const char *const emac_src[] = { "eth_buf", "rmii_buf" };
static const char *const emac_ref_src[] = { "rmii_buf" };

static const struct fixed fixeds[] = {
	{ MERCURY6_CLK_XTALI_12M, "xtali_12m", 12000000 },
	{ MERCURY6_CLK_XTALI_24M, "xtali_24m", 24000000 },
	{ MERCURY6_CLK_MPLL_432M, "mpll_432m", 432000000 },
	{ MERCURY6_CLK_MPLL_345M, "mpll_345m", 345000000 },
	{ MERCURY6_CLK_MPLL_288M, "mpll_288m", 288000000 },
	{ MERCURY6_CLK_MPLL_216M, "mpll_216m", 216000000 },
	{ MERCURY6_CLK_MPLL_172M, "mpll_172m", 172800000 },
	{ MERCURY6_CLK_MPLL_144M, "mpll_144m", 144000000 },
	{ MERCURY6_CLK_MPLL_123M, "mpll_123m", 123400000 },
	{ MERCURY6_CLK_MPLL_86M, "mpll_86m", 86400000 },
	{ MERCURY6_CLK_UTMI_480M, "utmi_480m", 480000000 },
	{ MERCURY6_CLK_UTMI_240M, "utmi_240m", 240000000 },
	{ MERCURY6_CLK_UTMI_192M, "utmi_192m", 192000000 },
	{ MERCURY6_CLK_UTMI_160M, "utmi_160m", 160000000 },
	{ MERCURY6_CLK_UTMI, "utmi", 60000000 },
	{ MERCURY6_CLK_UPLL, "upll", 384000000 },
	{ MERCURY6_CLK_UPLL_384M, "upll_384m", 384000000 },
	{ MERCURY6_CLK_UPLL_320M, "upll_320m", 320000000 },
	{ MERCURY6_CLK_MIUPLL_CLK, "miupll_clk", 400000000 },
	{ MERCURY6_CLK_MIU_IN, "miu_in", 400000000 },
	{ MERCURY6_CLK_DDRPLL_CLK, "ddrpll_clk", 2133000000 },
	{ MERCURY6_CLK_LPLL_CLK, "lpll_clk", 288000000 },
	{ MERCURY6_CLK_DISPPLL_CLK, "disppll_clk", 288000000 },
	{ MERCURY6_CLK_ARMPLL_37P125M, "armpll_37p125m", 37500000 },
	{ MERCURY6_CLK_SPI_SYNTH_PLL, "spi_synth_pll", 104000000 },
	{ MERCURY6_CLK_FUART0_SYNTH_OUT, "fuart0_synth_out", 432000000 },
	{ MERCURY6_CLK_SD_1X_P, "sd_1x_p", 110000000 },
	{ MERCURY6_CLK_SD_2X_P, "sd_2x_p", 220000000 },
	{ MERCURY6_CLK_ETH_BUF, "eth_buf", 125000000 },
	{ MERCURY6_CLK_RMII_BUF, "rmii_buf", 125000000 },
	{ MERCURY6_CLK_EMAC_TESTRX125_IN_LAN, "emac_testrx125_in_lan", 125000000 },
};

static const struct div divs[] = {
	{ MERCURY6_CLK_XTALI_12M_DIV2, "xtali_12m_div2", "xtali_12m", 2 },
	{ MERCURY6_CLK_XTALI_12M_DIV4, "xtali_12m_div4", "xtali_12m", 4 },
	{ MERCURY6_CLK_XTALI_12M_DIV8, "xtali_12m_div8", "xtali_12m", 8 },
	{ MERCURY6_CLK_XTALI_12M_DIV12, "xtali_12m_div12", "xtali_12m", 12 },
	{ MERCURY6_CLK_XTALI_12M_DIV16, "xtali_12m_div16", "xtali_12m", 16 },
	{ MERCURY6_CLK_XTALI_12M_DIV40, "xtali_12m_div40", "xtali_12m", 40 },
	{ MERCURY6_CLK_XTALI_12M_DIV64, "xtali_12m_div64", "xtali_12m", 64 },
	{ MERCURY6_CLK_XTALI_12M_DIV128, "xtali_12m_div128", "xtali_12m", 128 },
	{ MERCURY6_CLK_MPLL_288M_DIV2, "mpll_288m_div2", "mpll_288m", 2 },
	{ MERCURY6_CLK_MPLL_288M_DIV4, "mpll_288m_div4", "mpll_288m", 4 },
	{ MERCURY6_CLK_MPLL_288M_DIV8, "mpll_288m_div8", "mpll_288m", 8 },
	{ MERCURY6_CLK_MPLL_216M_DIV2, "mpll_216m_div2", "mpll_216m", 2 },
	{ MERCURY6_CLK_MPLL_216M_DIV4, "mpll_216m_div4", "mpll_216m", 4 },
	{ MERCURY6_CLK_MPLL_216M_DIV8, "mpll_216m_div8", "mpll_216m", 8 },
	{ MERCURY6_CLK_MPLL_144M_DIV2, "mpll_144m_div2", "mpll_144m", 2 },
	{ MERCURY6_CLK_MPLL_144M_DIV4, "mpll_144m_div4", "mpll_144m", 4 },
	{ MERCURY6_CLK_MPLL_123M_DIV2, "mpll_123m_div2", "mpll_123m", 2 },
	{ MERCURY6_CLK_MPLL_86M_DIV2, "mpll_86m_div2", "mpll_86m", 2 },
	{ MERCURY6_CLK_MPLL_86M_DIV4, "mpll_86m_div4", "mpll_86m", 4 },
	{ MERCURY6_CLK_MPLL_86M_DIV16, "mpll_86m_div16", "mpll_86m", 16 },
	{ MERCURY6_CLK_UTMI_192M_DIV4, "utmi_192m_div4", "utmi_192m", 4 },
	{ MERCURY6_CLK_UTMI_160M_DIV4, "utmi_160m_div4", "utmi_160m", 4 },
	{ MERCURY6_CLK_UTMI_160M_DIV5, "utmi_160m_div5", "utmi_160m", 5 },
	{ MERCURY6_CLK_UTMI_160M_DIV8, "utmi_160m_div8", "utmi_160m", 8 },
	{ MERCURY6_CLK_LPLL_CLK_DIV2, "lpll_clk_div2", "lpll_clk", 2 },
	{ MERCURY6_CLK_LPLL_CLK_DIV4, "lpll_clk_div4", "lpll_clk", 4 },
	{ MERCURY6_CLK_LPLL_CLK_DIV8, "lpll_clk_div8", "lpll_clk", 8 },
	{ MERCURY6_CLK_DISPPLL_CLK_DIV2, "disppll_clk_div2", "disppll_clk", 2 },
	{ MERCURY6_CLK_DISPPLL_CLK_DIV4, "disppll_clk_div4", "disppll_clk", 4 },
	{ MERCURY6_CLK_DISPPLL_CLK_DIV8, "disppll_clk_div8", "disppll_clk", 8 },
};

static const struct sel sels[] = {
	SEL(XTALI, "xtali", MAIN, 0x00, 2, 2, 0, -1, crystal_src, KEEP_CRYSTAL),
	SEL(XTALI_SC_GP, "xtali_sc_gp", MAIN, 0x00, 6, 2, 4, -1, crystal_src, 0),
	SEL(LIVE, "live", MAIN, 0x00, 10, 2, 8, -1, crystal_src, LEAVE_STOCK),
	SEL(MCU, "mcu", MAIN, 0x01, 2, 3, 0, 5, mcu_src, KEEP_REGISTERS),
	SEL(RIUBRDG, "riubrdg", MAIN, 0x01, 10, 2, 8, -1, riubrdg_src, KEEP_REGISTERS),
	SEL(BIST, "bist", MAIN, 0x02, 2, 3, 0, -1, bist_src, LEAVE_STOCK),
	SEL(BIST_ISP_GP, "bist_isp_gp", MAIN, 0x02, 7, 3, 5, -1, bist_gp_src, LEAVE_STOCK),
	SEL(BIST_SC_GP, "bist_sc_gp", MAIN, 0x03, 2, 3, 0, -1, bist_gp_src, 0),
	SEL(BIST_VHE_GP, "bist_vhe_gp", MAIN, 0x03, 10, 3, 8, -1, bist_gp_src, 0),
	SEL(PWR_CTL, "pwr_ctl", MAIN, 0x04, 2, 2, 0, -1, pwr_ctl_src, LEAVE_STOCK),
	SEL(BIST_IPU_GP, "bist_ipu_gp", MAIN, 0x05, 2, 3, 0, -1, bist_gp_src, 0),
	SEL(BIST_USB30_GP, "bist_usb30_gp", MAIN, 0x05, 10, 3, 8, -1, bist_src, 0),
	SEL(BIST_DISP_GP, "bist_disp_gp", MAIN, 0x06, 2, 3, 0, -1, bist_gp_src, LEAVE_STOCK),
	SEL(BIST_MCU, "bist_mcu", MAIN, 0x09, 2, 3, 0, -1, bist_gp_src, LEAVE_STOCK),
	SEL(MIU, "miu", MAIN, 0x17, 2, 2, 0, 4, miu_src, KEEP_MEMORY),
	SEL(MIU_REC, "miu_rec", MAIN, 0x18, 2, 2, 0, -1, miu_rec_src, KEEP_MEMORY),
	SEL(DDR_SYN, "ddr_syn", MAIN, 0x19, 2, 2, 0, -1, ddr_syn_src, KEEP_MEMORY),
	SEL(UART0, "uart0", MAIN, 0x31, 2, 2, 0, -1, uart_src, 0),
	SEL(UART1, "uart1", MAIN, 0x31, 6, 2, 4, -1, uart_src, 0),
	SEL(UART2, "uart2", MAIN, 0x31, 10, 2, 8, -1, uart_src, 0),
	SEL(UART3, "uart3", MAIN, 0x31, 14, 2, 12, -1, uart_src, 0),
	SEL(SPI_ARB, "spi_arb", MAIN, 0x32, 2, 2, 0, 4, spi_arb_src, KEEP_FLASH),
	SEL(MSPI2, "mspi2", MAIN, 0x32, 10, 2, 8, -1, spi_master_src, 0),
	SEL(MSPI3, "mspi3", MAIN, 0x32, 14, 2, 12, -1, spi_master_src, 0),
	SEL(MSPI0, "mspi0", MAIN, 0x33, 2, 2, 0, -1, spi_master_src, 0),
	SEL(MSPI1, "mspi1", MAIN, 0x33, 10, 2, 8, -1, spi_master_src, 0),
	SEL(MSPI, "mspi", MAIN, 0x33, 14, 1, 12, -1, mspi_src, 0),
	SEL(FUART, "fuart", MAIN, 0x34, 2, 2, 0, -1, fuart_src, 0),
	SEL(FUART0_SYNTH_IN, "fuart0_synth_in", MAIN, 0x34, 6, 2, 4, -1, fuart0_synth_in_src, 0),
	SEL(MIIC0, "miic0", MAIN, 0x37, 2, 2, 0, -1, miic_src, 0),
	SEL(MIIC1, "miic1", MAIN, 0x37, 10, 2, 8, -1, miic_src, 0),
	SEL(MIIC2, "miic2", MAIN, 0x37, 14, 2, 12, -1, miic_src, 0),
	SEL(PWM, "pwm", MAIN, 0x38, 10, 3, 8, -1, pwm_src, 0),
	SEL(MIIC3, "miic3", MAIN, 0x39, 2, 2, 0, -1, miic_src, 0),
	SEL(MIIC4, "miic4", MAIN, 0x39, 10, 2, 8, -1, miic_src, 0),
	SEL(MIIC5, "miic5", MAIN, 0x39, 14, 2, 12, -1, miic_src, 0),
	SEL(EMAC_AHB, "emac_ahb", MAIN, 0x42, 2, 2, 0, -1, emac_ahb_src, 0),
	SEL(SD, "sd", MAIN, 0x43, 2, 4, 0, -1, sd_src, 0),
	SEL(SD_SYN, "sd_syn", MAIN, 0x44, 14, 2, 12, -1, sd_syn_src, 0),
	SEL(SDIO, "sdio", MAIN, 0x45, 2, 4, 0, -1, sdio_src, 0),
	SEL(MOP0, "mop0", MAIN, 0x47, 2, 3, 0, -1, mop_src, LEAVE_LOGO),
	SEL(MOP1, "mop1", MAIN, 0x47, 10, 3, 8, -1, mop_src, LEAVE_LOGO),
	SEL(DISP_432, "disp_432", MAIN, 0x48, 10, 2, 8, -1, mpll_432m_src, LEAVE_LOGO),
	SEL(DISP_216, "disp_216", MAIN, 0x48, 14, 2, 12, -1, mpll_216m_src, LEAVE_LOGO),
	SEL(DISP_PIXEL_0, "disp_pixel_0", MAIN, 0x49, 2, 4, 0, -1, disp_pixel_src, LEAVE_LOGO),
	SEL(DISP_PIXEL_1, "disp_pixel_1", MAIN, 0x49, 10, 4, 8, -1, disp_pixel_src, LEAVE_LOGO),
	SEL(NJPD, "njpd", MAIN, 0x4a, 2, 3, 0, -1, njpd_src, 0),
	SEL(IPU, "ipu", MAIN, 0x50, 2, 3, 0, -1, ipu_src, 0),
	SEL(IPUFF, "ipuff", MAIN, 0x50, 10, 2, 8, -1, ipuff_src, 0),
	SEL(GE, "ge", MAIN, 0x51, 2, 3, 0, -1, ge_src, 0),
	SEL(DIP, "dip", MAIN, 0x52, 2, 3, 0, -1, scaler_src, 0),
	SEL(LDCFEYE, "ldcfeye", MAIN, 0x53, 2, 3, 0, -1, ldcfeye_src, 0),
	SEL(CSI_MAC_LPTX_TOP_I_M00, "csi_mac_lptx_top_i_m00", MAIN, 0x58, 2, 3, 0, -1, csi_src, 0),
	SEL(CSI_MAC_TOP_I_M00, "csi_mac_top_i_m00", MAIN, 0x58, 10, 3, 8, -1, csi_src, 0),
	SEL(NS_TOP_I_M00, "ns_top_i_m00", MAIN, 0x59, 2, 3, 0, -1, csi_src, 0),
	SEL(CSI_MAC_LPTX_TOP_I_M01, "csi_mac_lptx_top_i_m01", MAIN, 0x59, 10, 3, 8, -1, csi_src, 0),
	SEL(CSI_MAC_TOP_I_M01, "csi_mac_top_i_m01", MAIN, 0x5a, 2, 3, 0, -1, csi_src, 0),
	SEL(NS_TOP_I_M01, "ns_top_i_m01", MAIN, 0x5a, 10, 3, 8, -1, csi_src, 0),
	SEL(CSI_MAC_LPTX_TOP_I_M10, "csi_mac_lptx_top_i_m10", MAIN, 0x5b, 2, 3, 0, -1, csi_src, 0),
	SEL(CSI_MAC_TOP_I_M10, "csi_mac_top_i_m10", MAIN, 0x5b, 10, 3, 8, -1, csi_src, 0),
	SEL(NS_TOP_I_M10, "ns_top_i_m10", MAIN, 0x5c, 2, 3, 0, -1, csi_src, 0),
	SEL(MIPI_TX_CSI, "mipi_tx_csi", MAIN, 0x5c, 10, 3, 8, -1, mipi_tx_csi_src, 0),
	SEL(CSI_MAC_LPTX_TOP_I_M11, "csi_mac_lptx_top_i_m11", MAIN, 0x5d, 2, 3, 0, -1, csi_src, 0),
	SEL(CSI_MAC_TOP_I_M11, "csi_mac_top_i_m11", MAIN, 0x5d, 10, 3, 8, -1, csi_src, 0),
	SEL(NS_TOP_I_M11, "ns_top_i_m11", MAIN, 0x5e, 2, 3, 0, -1, csi_src, 0),
	SEL(MIPI_TX_DSI, "mipi_tx_dsi", MAIN, 0x5e, 10, 3, 8, -1, mipi_tx_dsi_src, 0),
	SEL(BDMA, "bdma", MAIN, 0x60, 2, 2, 0, -1, bdma_src, 0),
	SEL(AESDMA, "aesdma", MAIN, 0x61, 2, 2, 0, 4, aesdma_src, 0),
	SEL(ISP, "isp", MAIN, 0x61, 10, 3, 8, -1, isp_src, 0),
	SEL(SR00_MCLK, "sr00_mclk", MAIN, 0x62, 10, 4, 8, -1, sensor_mclk_src, 0),
	SEL(FCLK1, "fclk1", MAIN, 0x64, 2, 3, 0, -1, scaler_src, LEAVE_LOGO),
	SEL(FCLK2, "fclk2", MAIN, 0x64, 10, 3, 8, -1, scaler_src, LEAVE_LOGO),
	SEL(SR01_MCLK, "sr01_mclk", MAIN, 0x65, 2, 4, 0, -1, sensor_mclk_src, 0),
	SEL(SR1_MCLK, "sr1_mclk", MAIN, 0x65, 10, 4, 8, -1, sensor_mclk_src, 0),
	SEL(ODCLK, "odclk", MAIN, 0x66, 2, 2, 0, -1, odclk_src, LEAVE_LOGO),
	SEL(SR2_MCLK, "sr2_mclk", MAIN, 0x66, 10, 4, 8, -1, sensor_mclk_src, 0),
	SEL(VHE, "vhe", MAIN, 0x68, 2, 3, 7, -1, vhe_src, 0),
	SEL(MFE, "mfe", MAIN, 0x69, 2, 2, 0, -1, mfe_src, 0),
	SEL(VEN_AXI, "ven_axi", MAIN, 0x69, 10, 3, 8, -1, ven_axi_src, 0),
	SEL(JPE, "jpe", MAIN, 0x6a, 2, 3, 0, -1, jpe_src, 0),
	SEL(IVE, "ive", MAIN, 0x6a, 10, 3, 8, -1, ive_src, LEAVE_STOCK),
	SEL(BACH, "bach", MAIN, 0x6d, -1, 0, 7, -1, bach_src, 0),
	SEL(SATA_PHY_108, "sata_phy_108", MAIN, 0x6e, 2, 2, 0, -1, phy_108_src, 0),
	SEL(SATA_PHY_432, "sata_phy_432", MAIN, 0x6e, 6, 2, 4, -1, mpll_432m_src, 0),
	SEL(SATA_PM, "sata_pm", MAIN, 0x6e, 10, 2, 8, -1, sata_pm_src, 0),
	SEL(SATA_AXI, "sata_axi", MAIN, 0x6e, 14, 2, 12, -1, sata_axi_src, 0),
	SEL(SSUSB_PHY_108, "ssusb_phy_108", MAIN, 0x6f, 2, 2, 0, -1, phy_108_src, 0),
	SEL(SSUSB_PHY_432, "ssusb_phy_432", MAIN, 0x6f, 6, 2, 4, -1, mpll_432m_src, 0),
	SEL(SSUSB_AXI, "ssusb_axi", MAIN, 0x6f, 14, 2, 12, -1, ssusb_axi_src, 0),
	SEL(MCU_PM_P1, "mcu_pm_p1", PM, 0x20, 2, 2, 0, -1, mcu_pm_p1_src, KEEP_REGISTERS),
	SEL(MCU_PM, "mcu_pm", PM, 0x20, 7, 1, -1, -1, mcu_pm_src, 0),
	SEL(SPI_PM, "spi_pm", PM, 0x20, 10, 3, 8, 13, spi_pm_src, KEEP_FLASH),
	SEL(IR, "ir", PM, 0x21, 7, 3, 5, -1, ir_src, 0),
	SEL(SAR, "sar", PM, 0x22, 7, 2, 5, -1, crystal_src, LEAVE_STOCK),
	SEL(PM_SLEEP, "pm_sleep", PM, 0x22, 10, 2, -1, -1, crystal_src, 0),
	SEL(LIVE_PM, "live_pm", PM, 0x34, 0, 2, -1, -1, crystal_src, 0),
	SEL(EMAC_RX, "emac_rx", EMAC, 0x22, 2, 1, 0, -1, emac_src, 0),
	SEL(EMAC_RX_REF, "emac_rx_ref", EMAC, 0x22, 10, 1, 8, -1, emac_ref_src, 0),
	SEL(EMAC_TX, "emac_tx", EMAC, 0x23, 2, 1, 0, -1, emac_src, 0),
	SEL(EMAC_TX_REF, "emac_tx_ref", EMAC, 0x23, 10, 1, 8, -1, emac_ref_src, 0),
	SEL(EMAC1_RX, "emac1_rx", EMAC, 0x2a, 2, 1, 0, -1, emac_src, 0),
	SEL(EMAC1_RX_REF, "emac1_rx_ref", EMAC, 0x2a, 10, 1, 8, -1, emac_ref_src, 0),
	SEL(EMAC1_TX, "emac1_tx", EMAC, 0x2b, 2, 1, 0, -1, emac_src, 0),
	SEL(EMAC1_TX_REF, "emac1_tx_ref", EMAC, 0x2b, 10, 1, 8, -1, emac_ref_src, 0),
};

struct m6_clk {
	struct clk_hw hw;
	void __iomem *reg;
	const struct sel *sel;
};

#define to_m6(_hw) container_of(_hw, struct m6_clk, hw)

static DEFINE_SPINLOCK(clkgen_lock);

static void field_set(struct m6_clk *c, u16 mask, u16 val)
{
	unsigned long flags;

	spin_lock_irqsave(&clkgen_lock, flags);
	writew((readw(c->reg) & ~mask) | val, c->reg);
	spin_unlock_irqrestore(&clkgen_lock, flags);
}

static int m6_enable(struct clk_hw *hw)
{
	struct m6_clk *c = to_m6(hw);

	if (c->sel->stop_bit >= 0)
		field_set(c, BIT(c->sel->stop_bit), 0);
	return 0;
}

static void m6_disable(struct clk_hw *hw)
{
	struct m6_clk *c = to_m6(hw);

	if (c->sel->stop_bit >= 0)
		field_set(c, BIT(c->sel->stop_bit), BIT(c->sel->stop_bit));
}

static int m6_is_enabled(struct clk_hw *hw)
{
	struct m6_clk *c = to_m6(hw);

	return c->sel->stop_bit < 0 || !(readw(c->reg) & BIT(c->sel->stop_bit));
}

static u8 m6_get_parent(struct clk_hw *hw)
{
	struct m6_clk *c = to_m6(hw);

	if (c->sel->src_shift < 0)
		return 0;
	return (readw(c->reg) >> c->sel->src_shift) & GENMASK(c->sel->src_width - 1, 0);
}

/* the switch to the crystal is opened around the change of source, so the output never sees a partial cycle */
static int m6_set_parent(struct clk_hw *hw, u8 index)
{
	struct m6_clk *c = to_m6(hw);
	const struct sel *s = c->sel;
	unsigned long flags;
	u16 v;

	if (s->src_shift < 0 || index >> s->src_width)
		return -EINVAL;
	spin_lock_irqsave(&clkgen_lock, flags);
	v = readw(c->reg);
	if (s->run_bit >= 0) {
		v &= ~BIT(s->run_bit);
		writew(v, c->reg);
	}
	v = (v & ~(GENMASK(s->src_width - 1, 0) << s->src_shift)) | index << s->src_shift;
	writew(v, c->reg);
	if (s->run_bit >= 0)
		writew(v | BIT(s->run_bit), c->reg);
	spin_unlock_irqrestore(&clkgen_lock, flags);
	return 0;
}

static unsigned long m6_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct m6_clk *c = to_m6(hw);

	if (c->sel->run_bit >= 0 && !(readw(c->reg) & BIT(c->sel->run_bit)))
		return CRYSTAL_RATE;
	return parent_rate;
}

/* A rate asks for the fastest source not above it; a position wired to nothing is never chosen by a rate, and a rate
 * below every wired source is refused. */
static int m6_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	const struct sel *s = to_m6(hw)->sel;
	struct clk_hw *best = NULL;
	unsigned long best_rate = 0;
	unsigned int i;

	for (i = 0; i < s->nsrc; i++) {
		struct clk_hw *src = s->src[i] ? clk_hw_get_parent_by_index(hw, i) : NULL;
		unsigned long rate = src ? clk_hw_get_rate(src) : 0;

		if (src && rate <= req->rate && rate > best_rate) {
			best = src;
			best_rate = rate;
		}
	}
	if (!best)
		return -EINVAL;
	req->best_parent_hw = best;
	req->best_parent_rate = best_rate;
	req->rate = best_rate;
	return 0;
}

static const struct clk_ops m6_ops = {
	.enable = m6_enable,
	.disable = m6_disable,
	.is_enabled = m6_is_enabled,
	.get_parent = m6_get_parent,
	.set_parent = m6_set_parent,
	.determine_rate = m6_determine_rate,
	.recalc_rate = m6_recalc_rate,
};

/* The codec's PLL: the crystal's 24 MHz times the loop divider of 1036.03[7:0], halved; 1036.01 bit 8 powers it down.
 * It is set by whoever runs the codec; here its rate is only read. */
#define CODEC_PLL_POWER_DOWN	BIT(8)

struct codec_pll {
	struct clk_hw hw;
	void __iomem *regs;
};

#define to_codec_pll(_hw) container_of(_hw, struct codec_pll, hw)

static int codec_pll_running(struct clk_hw *hw)
{
	return !(readw(to_codec_pll(hw)->regs + 4 * 0x01) & CODEC_PLL_POWER_DOWN);
}

static unsigned long codec_pll_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	return parent_rate * (readw(to_codec_pll(hw)->regs + 4 * 0x03) & 0xff) / 2;
}

static const struct clk_ops codec_pll_ops = {
	.is_enabled = codec_pll_running,
	.recalc_rate = codec_pll_rate,
};

static struct clk_hw *register_codec_pll(void __iomem *regs)
{
	static const char *const parent = "xtali_24m";
	struct clk_init_data init = { .name = "ven_pll", .ops = &codec_pll_ops, .parent_names = &parent, .num_parents = 1 };
	struct codec_pll *p = kzalloc(sizeof(*p), GFP_KERNEL);
	int ret;

	if (!p)
		return ERR_PTR(-ENOMEM);
	p->regs = regs;
	p->hw.init = &init;
	ret = clk_hw_register(NULL, &p->hw);
	return ret ? ERR_PTR(ret) : &p->hw;
}

static struct clk_hw *register_sel(const struct sel *s, void __iomem *bank)
{
	const char *src[MAX_SOURCES];
	unsigned int n = s->src_shift < 0 ? 1 : 1 << s->src_width, i;
	struct clk_init_data init = {
		.name = s->name,
		.ops = &m6_ops,
		.parent_names = src,
		.num_parents = n,
		.flags = !s->keep ? 0 : s->keep < LEAVE_LOGO ? CLK_IS_CRITICAL : CLK_IGNORE_UNUSED,
	};
	struct m6_clk *c;
	int ret;

	if (n > MAX_SOURCES)
		return ERR_PTR(-EINVAL);
	for (i = 0; i < n; i++)
		src[i] = i < s->nsrc && s->src[i] ? s->src[i] : VOID;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);
	c->reg = bank + 4 * s->reg;
	c->sel = s;
	c->hw.init = &init;
	ret = clk_hw_register(NULL, &c->hw);
	return ret ? ERR_PTR(ret) : &c->hw;
}

static void __init mercury6_clkgen_init(struct device_node *np)
{
	struct clk_hw_onecell_data *cells;
	void __iomem *bank[BANKS];
	unsigned int i;
	int ret;

	BUILD_BUG_ON(ARRAY_SIZE(fixeds) + ARRAY_SIZE(divs) + 1 + ARRAY_SIZE(sels) != MERCURY6_CLK_COUNT);
	for (i = 0; i < BANKS; i++) {
		bank[i] = of_iomap(np, i);
		if (!bank[i]) {
			pr_err("%pOF: register window %u missing\n", np, i);
			return;
		}
	}
	cells = kzalloc(struct_size(cells, hws, MERCURY6_CLK_COUNT), GFP_KERNEL);
	if (!cells)
		return;
	cells->num = MERCURY6_CLK_COUNT;

	clk_hw_register_fixed_rate(NULL, VOID, NULL, 0, 1);
	for (i = 0; i < ARRAY_SIZE(fixeds); i++)
		cells->hws[fixeds[i].id] = clk_hw_register_fixed_rate(NULL, fixeds[i].name, NULL, 0, fixeds[i].rate);
	for (i = 0; i < ARRAY_SIZE(divs); i++)
		cells->hws[divs[i].id] = clk_hw_register_fixed_factor(NULL, divs[i].name, divs[i].parent, 0, 1,
								     divs[i].div);
	cells->hws[MERCURY6_CLK_VEN_PLL] = register_codec_pll(bank[CODEC_PLL]);
	for (i = 0; i < ARRAY_SIZE(sels); i++)
		cells->hws[sels[i].id] = register_sel(&sels[i], bank[sels[i].bank]);
	ret = of_clk_add_hw_provider(np, of_clk_hw_onecell_get, cells);
	if (ret)
		pr_err("%pOF: no clock provider: %d\n", np, ret);
}
CLK_OF_DECLARE(mercury6_clkgen, "sstar,mercury6-clkgen", mercury6_clkgen_init);
