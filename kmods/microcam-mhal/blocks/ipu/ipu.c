// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * IPU / DLA hardware abstraction block for the YIZHAN 4K microscope camera
 * (SigmaStar SSC8836 / Mercury6).
 *
 * Drives DLA power domain control (RIU bank 101E), IPU PLL synthesizer
 * programming (RIU bank 1035), RISC-V address windows and launch sequence
 * (CPU physical 0x1800_0000), bus-drain shutdown, and DLA IRQ clearing.
 *
 * Specification: docs/firmware/components/ipu-host.md §2.
 */
#include <linux/bitops.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mutex.h>

#include <mhal/clocks.h>
#include <mhal/core.h>
#include "ipu.h"

#define IPU_HAL_VERSION		"T_0.4_210224"
#define IPU_PREF_BOOT_MHZ	900U
#define IPU_DRAIN_US		10000U	/* the longest wait for one bus port to drain */

/* RIU bank indices used by the IPU block. */
#define RIU_CHIPTOP		0x101EU
#define RIU_IPU_PLL		0x1035U
#define RIU_CLKGEN		0x1038U
#define RIU_IPU_TOP		0x1530U

/* IPU register offsets relative to CPU physical 0x1800_0000. */
#define IPU_BUS_CFG_A		0x000188U
#define IPU_BUS_CFG_B		0x00018CU
#define IPU_CCIF_OFF		0x410000U
#define IPU_CCIF_TX_OFF		0x410018U
#define IPU_CCIF_WORD_OFF	0x410068U
#define IPU_CORE_EN_OFF		0x420008U
#define IPU_IRQ_TOP_STS		0x420040U
#define IPU_BOOT_VEC_OFF	0x420044U
#define IPU_CORE_RUN_OFF	0x42004CU
#define IPU_DBG_BR_OFF		0x420050U
#define IPU_DBG_PC_OFF		0x420054U
#define IPU_HEAP_LO_OFF		0x4200C4U
#define IPU_HEAP_HI_OFF		0x4200C8U
#define IPU_XBAR_CFG_A		0x46005CU
#define IPU_XBAR_CFG_B		0x460060U
#define IPU_PORT0_DRAIN		0x611020U
#define IPU_PORT1_DRAIN		0x611120U
#define IPU_WIN_BASE		0x614100U
#define IPU_WIN_STRIDE		0x10U

/* Ascending frequency table; synth24 encodes 432 * 2^23 / mhz. */
struct ipu_synth_point {
	u32 mhz;
	u32 synth24;
};

static const struct ipu_synth_point ipu_synth_table[] = {
	{  300, 0xB851EBU },
	{  400, 0x8A3D71U },
	{  500, 0x6E978DU },
	{  600, 0x5C28F6U },
	{  700, 0x4EFE8AU },
	{  800, 0x451EB8U },
	{  900, 0x3D70A4U },
	{ 1000, 0x374BC7U },
	{ 1100, 0x3244E3U },
	{ 1200, 0x2E147BU },
};

/*
 * The DLA's interrupt sources behind each bit of the top-level status: a status register and the register that
 * clears it, up to four per bit; bit 5 and the bits above 10 have none.
 */
#define IPU_IRQ_TOP_BITS	11
#define IPU_IRQ_MAX_SOURCES	4

struct ipu_irq_source {
	u32 status;
	u32 clear;
};

static const struct ipu_irq_source ipu_irq_sources[IPU_IRQ_TOP_BITS][IPU_IRQ_MAX_SOURCES] = {
	[0]  = { { 0x410014U, 0x410010U } },
	[1]  = { { 0x420060U, 0x420058U } },
	[2]  = { { 0x42006CU, 0x420064U }, { 0x420078U, 0x420070U } },
	[3]  = { { 0x420084U, 0x42007CU }, { 0x420090U, 0x420088U }, { 0x42009CU, 0x420094U }, { 0x4200A8U, 0x4200A0U } },
	[4]  = { { 0x4200B4U, 0x4200ACU } },
	[6]  = { { 0x00006CU, 0x000074U } },
	[7]  = { { 0x000078U, 0x000080U } },
	[8]  = { { 0x0000D8U, 0x0000E0U } },
	[9]  = { { 0x0000E4U, 0x0000ECU }, { 0x4200C0U, 0x4200B8U } },
	[10] = { { 0x0000F0U, 0x0000F8U }, { 0x400018U, 0x400020U } },
};

struct ipu_state {
	void __iomem *riu;
	void __iomem *mmio;
	const struct mhal_ipu_opp *opps;
	u32 opp_len;
	u32 active_mhz;
	u32 fw_miu_lo;
	struct mhal_ipu_init_cfg launch_cfg;
	struct mutex pll_lock;
};

static struct ipu_state ipu_dev = {
	.pll_lock = __MUTEX_INITIALIZER(ipu_dev.pll_lock),
};

/* the core's and the FIFO's clocks where the generator is the clock framework's: taken at the first power-up or
 * shutdown, kept */
static struct mhal_clk ipu_clk, ipuff_clk;

static void take_clocks(void)
{
	struct device_node *np;

	if (mhal_clk_taken(&ipu_clk))
		return;
	np = of_find_compatible_node(NULL, NULL, "sstar,ipu");
	mhal_clk_get(&ipu_clk, np, "ipu");
	mhal_clk_get(&ipuff_clk, np, "ipuff");
	of_node_put(np);
}

/* ---- Internal helpers ---- */

static const struct ipu_synth_point *find_synth_by_mhz(u32 mhz)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(ipu_synth_table); i++) {
		if (ipu_synth_table[i].mhz == mhz)
			return &ipu_synth_table[i];
	}
	return NULL;
}

static bool opp_list_has(u32 mhz)
{
	u32 i;

	for (i = 0; i < ipu_dev.opp_len; i++) {
		if (ipu_dev.opps[i].freq_mhz == mhz)
			return true;
	}
	return false;
}

static u32 pick_boot_mhz(void)
{
	u32 best = 0;
	u32 i;

	for (i = 0; i < ipu_dev.opp_len; i++) {
		u32 f = ipu_dev.opps[i].freq_mhz;

		if (f == IPU_PREF_BOOT_MHZ)
			return f;
		if (f > best)
			best = f;
	}
	return best;
}

static void write_pll_synth(const struct ipu_synth_point *pt)
{
	void __iomem *reg60 = mhal_riu_ptr(ipu_dev.riu, RIU_IPU_PLL, 0x60);
	void __iomem *reg61 = mhal_riu_ptr(ipu_dev.riu, RIU_IPU_PLL, 0x61);

	mutex_lock(&ipu_dev.pll_lock);
	if (ipu_dev.active_mhz != pt->mhz) {
		ipu_dev.active_mhz = pt->mhz;

		/* Hardware latches the 24-bit synthesizer when 1035.60 low byte is written. */
		writeb((pt->synth24 >> 16) & 0xFFU, reg61);
		writeb((pt->synth24 >> 8) & 0xFFU, reg60 + 1);
		writeb(pt->synth24 & 0xFFU, reg60);
	}
	mutex_unlock(&ipu_dev.pll_lock);
}

/*
 * A wedged IPU never drains its port: the wait ends after IPU_DRAIN_US and the shutdown goes on, so the core is
 * stopped before the caller frees memory it may still be using.
 */
static void drain_bus_port(u32 reg_off)
{
	void __iomem *port = ipu_dev.mmio + reg_off;
	u32 us;

	writel(2U, port);
	for (us = 0; us < IPU_DRAIN_US; us++) {
		if (readl(port) & 1U)
			return;
		udelay(1);
	}
	pr_warn("mhal-ipu: bus port %#x not drained in %u us, the core is stopped anyway\n", reg_off, IPU_DRAIN_US);
}

static void ipu_power_and_clock_up(void)
{
	void __iomem *ctrl17 = mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x17);

	writew(0x0100U, mhal_riu_ptr(ipu_dev.riu, RIU_CHIPTOP, 0x1F));
	msleep(1);

	writew(0x0001U, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_PLL, 0x62));
	writew(0x0080U, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_PLL, 0x11));
	if (mhal_clks_by_block()) {
		writew(0x0000U, mhal_riu_ptr(ipu_dev.riu, RIU_CLKGEN, 0x50));
	} else {
		take_clocks();
		mhal_clk_set(&ipu_clk, 0, true);
		mhal_clk_set(&ipuff_clk, 0, true);
	}

	writeb(readb(ctrl17) & 0xF0U, ctrl17);
	writew(0x1000U, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x13));
	writew(0xFFFFU, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x21));
	writeb(0x10U, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x28));
	writeb(0x00U, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x00));
}

static void ipu_program_window(u32 win_idx, u32 start_addr, u32 span, u32 target_miu)
{
	void __iomem *win = ipu_dev.mmio + IPU_WIN_BASE + win_idx * IPU_WIN_STRIDE;

	writel(start_addr, win + 0x04U);
	writel(start_addr + span - 1U, win + 0x08U);
	writel(target_miu, win + 0x0CU);
	writel(1U, win + 0x00U);
}

static void ipu_launch_core(u32 reset_vec, u32 heap_lo, u32 heap_hi)
{
	writeb(0xFFU, ipu_dev.mmio + IPU_CORE_EN_OFF);
	writel(0xFFFFFFFFU, ipu_dev.mmio + IPU_BUS_CFG_A);
	writel(0x00155400U, ipu_dev.mmio + IPU_BUS_CFG_B);
	writel(0x00055555U, ipu_dev.mmio + IPU_XBAR_CFG_A);
	writew(0x0002U, ipu_dev.mmio + IPU_XBAR_CFG_B);

	writel(reset_vec, ipu_dev.mmio + IPU_BOOT_VEC_OFF);
	writel(heap_lo, ipu_dev.mmio + IPU_HEAP_LO_OFF);
	writel(heap_hi, ipu_dev.mmio + IPU_HEAP_HI_OFF);
	writel(1U, ipu_dev.mmio + IPU_CORE_RUN_OFF);
}

/* clear what is pending in each source behind one top-level bit */
static void ack_irq_group(u32 bit)
{
	const struct ipu_irq_source *src;

	if (bit >= IPU_IRQ_TOP_BITS)
		return;
	for (src = ipu_irq_sources[bit]; src < ipu_irq_sources[bit] + IPU_IRQ_MAX_SOURCES && src->status; src++) {
		u32 pending = readl(ipu_dev.mmio + src->status);

		if (pending)
			writel(readl(ipu_dev.mmio + src->clear) | pending, ipu_dev.mmio + src->clear);
	}
}

/* power the IPU, open its two windows onto the firmware in DRAM and start the RISC-V core */
static void ipu_launch(const struct mhal_ipu_init_cfg *cfg)
{
	u32 code_base = (u32)cfg->code_base;
	u32 data_base = (u32)cfg->data_base;
	u32 target = (u32)cfg->fw_miu_addr;

	ipu_power_and_clock_up();
	ipu_program_window(0, code_base, cfg->code_size, target);
	ipu_program_window(1, data_base + cfg->code_size, cfg->data_size, target);
	ipu_launch_core(code_base,
			(u32)cfg->heap_start + data_base,
			(u32)cfg->heap_end + data_base);
}

/* ---- Exported driver interface (23 symbols) ---- */

void MDRV_IPU_MappingIO(void)
{
	ipu_dev.riu = ioremap(MHAL_RIU_PHYS_BASE, MHAL_RIU_MAP_SIZE);
	ipu_dev.mmio = ioremap(MHAL_IPU_PHYS_BASE, MHAL_IPU_MAP_SIZE);
}
EXPORT_SYMBOL(MDRV_IPU_MappingIO);

void *MDRV_IPU_Get_CCIF_Base(void)
{
	return (void __force *)(ipu_dev.mmio + IPU_CCIF_OFF);
}
EXPORT_SYMBOL(MDRV_IPU_Get_CCIF_Base);

void *MDRV_IPU_Get_CCIF_Ctrl(void)
{
	return (void __force *)(ipu_dev.mmio + IPU_CCIF_OFF);
}
EXPORT_SYMBOL(MDRV_IPU_Get_CCIF_Ctrl);

void *MDRV_IPU_Get_CCIF_TxPkg(void)
{
	return (void __force *)(ipu_dev.mmio + IPU_CCIF_TX_OFF);
}
EXPORT_SYMBOL(MDRV_IPU_Get_CCIF_TxPkg);

void *MDRV_IPU_Get_CCIF_TxWord(void)
{
	return (void __force *)(ipu_dev.mmio + IPU_CCIF_WORD_OFF);
}
EXPORT_SYMBOL(MDRV_IPU_Get_CCIF_TxWord);

u32 MDRV_IPU_Get_FirmwareDataStart(void)
{
	return MHAL_IPU_FW_DATA_START;
}
EXPORT_SYMBOL(MDRV_IPU_Get_FirmwareDataStart);

u32 MDRV_IPU_Get_FirmwareDataEnd(void)
{
	return MHAL_IPU_FW_DATA_END;
}
EXPORT_SYMBOL(MDRV_IPU_Get_FirmwareDataEnd);

u32 MDRV_IPU_Get_MappingOffset(void)
{
	return ipu_dev.fw_miu_lo;
}
EXPORT_SYMBOL(MDRV_IPU_Get_MappingOffset);

void MDRV_IPU_Get_Firmware_Info(u32 info_out[3])
{
	info_out[0] = MHAL_IPU_FW_CODE_SIZE;
	info_out[1] = MHAL_IPU_FW_DATA_SIZE;
	info_out[2] = MHAL_IPU_FW_HEAP_SIZE;
}
EXPORT_SYMBOL(MDRV_IPU_Get_Firmware_Info);

void MDRV_IPU_Get_Full_Fw_Info(struct mhal_ipu_init_cfg *cfg_out,
			       void __iomem **pc_reg_out,
			       void __iomem **branch_reg_out)
{
	*cfg_out = ipu_dev.launch_cfg;
	*pc_reg_out = ipu_dev.mmio + IPU_DBG_PC_OFF;
	*branch_reg_out = ipu_dev.mmio + IPU_DBG_BR_OFF;
}
EXPORT_SYMBOL(MDRV_IPU_Get_Full_Fw_Info);

int MDRV_IPU_Init(struct mhal_ipu_init_cfg *cfg)
{
	cfg->code_base = MHAL_IPU_FW_CODE_BASE;
	cfg->data_base = MHAL_IPU_FW_CODE_BASE;
	cfg->code_size = MHAL_IPU_FW_CODE_SIZE;
	cfg->data_size = MHAL_IPU_FW_DATA_SIZE;

	ipu_dev.fw_miu_lo = (u32)cfg->fw_miu_addr;
	ipu_dev.launch_cfg = *cfg;

	ipu_launch(cfg);
	return 0;
}
EXPORT_SYMBOL(MDRV_IPU_Init);

/* answers 0: mi_ipu's DestroyFirmware passes the answer on as its own result */
int MDRV_IPU_Shutdown_RISCV_IPU(void)
{
	drain_bus_port(IPU_PORT0_DRAIN);
	drain_bus_port(IPU_PORT1_DRAIN);

	writel(0U, ipu_dev.mmio + IPU_CORE_EN_OFF);
	writeb(0xFFU, mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x00));
	if (mhal_clks_by_block()) {
		writeb(0x01U, mhal_riu_ptr(ipu_dev.riu, RIU_CLKGEN, 0x50));
	} else {
		/* a core clock found running is stopped also when no power-up of ours started it */
		take_clocks();
		mhal_clk_set(&ipu_clk, 0, false);
	}
	return 0;
}
EXPORT_SYMBOL(MDRV_IPU_Shutdown_RISCV_IPU);

void MDRV_IPU_Set_OPP_TB(const struct mhal_ipu_opp *table, u32 count)
{
	ipu_dev.opps = table;
	ipu_dev.opp_len = count;
}
EXPORT_SYMBOL(MDRV_IPU_Set_OPP_TB);

int MDRV_IPU_ClkInit(void)
{
	const struct ipu_synth_point *pt;
	u32 target;

	if (!ipu_dev.opps) {
		mutex_init(&ipu_dev.pll_lock);
		pr_warn("mhal-ipu: OPP table missing, clock scaling disabled\n");
		return -1;
	}

	target = pick_boot_mhz();
	pt = find_synth_by_mhz(target);
	mutex_init(&ipu_dev.pll_lock);
	if (!pt) {
		pr_warn("mhal-ipu: boot target %u MHz has no PLL entry\n", target);
		return -1;
	}

	write_pll_synth(pt);
	return 0;
}
EXPORT_SYMBOL(MDRV_IPU_ClkInit);

void MDRV_IPU_ClkDeinit(void)
{
	mutex_destroy(&ipu_dev.pll_lock);
}
EXPORT_SYMBOL(MDRV_IPU_ClkDeinit);

int MDRV_IPU_Get_Clk_Rate(void)
{
	void __iomem *reg60 = mhal_riu_ptr(ipu_dev.riu, RIU_IPU_PLL, 0x60);
	u32 synth;
	size_t i;

	synth = ((u32)readb(mhal_riu_ptr(ipu_dev.riu, RIU_IPU_PLL, 0x61)) << 16) |
		((u32)readb(reg60 + 1) << 8) | readb(reg60);

	for (i = 0; i < ARRAY_SIZE(ipu_synth_table); i++) {
		if (ipu_synth_table[i].synth24 == synth) {
			ipu_dev.active_mhz = ipu_synth_table[i].mhz;
			return (int)ipu_dev.active_mhz;
		}
	}
	return -1;
}
EXPORT_SYMBOL(MDRV_IPU_Get_Clk_Rate);

int MDRV_IPU_Scaling_Freq(u32 freq_mhz)
{
	const struct ipu_synth_point *pt;

	if (!ipu_dev.opps) {
		pr_warn("mhal-ipu: OPP table missing, cannot scale\n");
		return -1;
	}
	if (!opp_list_has(freq_mhz)) {
		pr_warn("mhal-ipu: %u MHz absent from OPP list\n", freq_mhz);
		return -1;
	}

	pt = find_synth_by_mhz(freq_mhz);
	if (!pt) {
		pr_warn("mhal-ipu: %u MHz has no PLL entry\n", freq_mhz);
		return -1;
	}

	write_pll_synth(pt);
	return 0;
}
EXPORT_SYMBOL(MDRV_IPU_Scaling_Freq);

int MDRV_IPU_Show_Freq(char *buf)
{
	int pos = 0;
	u32 i;

	pos += scnprintf(buf + pos, PAGE_SIZE - pos,
			 "current ipu clock frequency: %uMHz\n",
			 ipu_dev.active_mhz);
	if (!ipu_dev.opps)
		return pos;

	pos += scnprintf(buf + pos, PAGE_SIZE - pos, "available frequency:\n");
	for (i = 0; i < ipu_dev.opp_len; i++)
		pos += scnprintf(buf + pos, PAGE_SIZE - pos, "%uMHz\n",
				 ipu_dev.opps[i].freq_mhz);
	return pos;
}
EXPORT_SYMBOL(MDRV_IPU_Show_Freq);

char *MDRV_IPU_Get_Hal_Ver(char *buf, u32 len)
{
	if (!buf || len == 0)
		return buf;
	memset(buf, 0, len);
	strscpy(buf, IPU_HAL_VERSION, len);
	return buf;
}
EXPORT_SYMBOL(MDRV_IPU_Get_Hal_Ver);

/* 1 while the DLA's power-down bit is clear */
int MDRV_IPU_GET_DLAPowerSts(void)
{
	return readw(mhal_riu_ptr(ipu_dev.riu, RIU_CHIPTOP, 0x6C)) == 0;
}
EXPORT_SYMBOL(MDRV_IPU_GET_DLAPowerSts);

void MDRV_IPU_DLA_PowerOn(void)
{
	writew(0U, mhal_riu_ptr(ipu_dev.riu, RIU_CHIPTOP, 0x6C));
}
EXPORT_SYMBOL(MDRV_IPU_DLA_PowerOn);

void MDRV_IPU_DLA_PowerOff(void)
{
	writew(1U, mhal_riu_ptr(ipu_dev.riu, RIU_CHIPTOP, 0x6C));
}
EXPORT_SYMBOL(MDRV_IPU_DLA_PowerOff);

/*
 * Clear every raised group, lowest bit first. The top-level status is read again after each group, so a group raised
 * meanwhile above the one just cleared is cleared in the same call.
 */
int MDRV_IPU_clr_irq(void)
{
	void __iomem *irq_cfg = mhal_riu_ptr(ipu_dev.riu, RIU_IPU_TOP, 0x13);
	u32 raised, bit;

	if (readw(irq_cfg) != 0x1000U)
		writew(0x1000U, irq_cfg);

	for (raised = readl(ipu_dev.mmio + IPU_IRQ_TOP_STS); raised;
	     raised = bit == 31 ? 0 : readl(ipu_dev.mmio + IPU_IRQ_TOP_STS) & ~GENMASK(bit, 0)) {
		bit = __ffs(raised);
		pr_info("mhal-ipu: clearing irq group %u\n", bit);
		ack_irq_group(bit);
	}
	return 0;
}
EXPORT_SYMBOL(MDRV_IPU_clr_irq);
