// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — the device: the MIU's registers, its two interrupts (a protection hit, an MMU fault) and the
 * calls the stock kernel exported.
 *
 * The DT node (compatible "sstar,miu") gives two register windows, the MIU banks 0x1010–0x1013 and the MIU PLL
 * bank, and two interrupts, the protection hit's and the MMU's. The files live where the stock kernel had them:
 * /sys/devices/system/miu/{miu0,miu_arb0}.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/of.h>
#include "miu.h"
#include "miu_linux.h"

static void __iomem *banks;		/* 0x1010–0x1013 */
static void __iomem *pll;		/* 0x1031 */

static void __iomem *reg_at(u32 reg)
{
	unsigned int bank = reg >> 8, idx = reg & 0xFF;

	if (bank == BANK_MIUPLL)
		return pll + idx * 4;
	return banks + (bank - BANK_ATOP) * 0x200 + idx * 4;
}

u16 miu_rd(u32 reg)
{
	return readw(reg_at(reg));
}

void miu_wr(u32 reg, u16 v)
{
	writew(v, reg_at(reg));
}

u8 miu_rd8(u32 reg, int hi)
{
	return readb(reg_at(reg) + hi);
}

void miu_wr8(u32 reg, int hi, u8 v)
{
	writeb(v, reg_at(reg) + hi);
}

/* The bits of mask take their values from val, the others stay. */
void miu_bits8(u32 reg, int hi, u8 mask, u8 val)
{
	miu_wr8(reg, hi, (miu_rd8(reg, hi) & ~mask) | val);
}

void miu_bits(u32 reg, u16 mask, u16 val)
{
	miu_wr(reg, (miu_rd(reg) & ~mask) | val);
}

/* A protection hit is a device writing memory it must not: as the stock kernel, stop here. */
static irqreturn_t protect_hit(int irq, void *unused)
{
	struct miu_hit hit = { 0 };

	miu_hit_report(&hit);
	BUG_ON(hit.hit);
	return IRQ_HANDLED;
}

static irqreturn_t mmu_fault(int irq, void *unused)
{
	miu_mmu_fault();
	return IRQ_HANDLED;
}

/* The stock export does nothing and returns 0. */
int MDrv_MIU_Slits(int on)
{
	return 0;
}

static struct bus_type miu_subsys = { .name = "miu", .dev_name = "miu" };

static void miu_node_release(struct device *dev)
{
}

static struct device bw_node = { .init_name = "miu0", .bus = &miu_subsys, .release = miu_node_release };
static struct device arb_node = { .init_name = "miu_arb0", .bus = &miu_subsys, .release = miu_node_release };

static const struct {
	struct device *node;
	struct device_attribute *const *files;
} miu_nodes[] = { { &arb_node, miu_arb_files }, { &bw_node, miu_bw_files } };

/* /sys/devices/system/miu and its two devices with their files. */
int miu_sysfs_add(void)
{
	int ret = subsys_system_register(&miu_subsys, NULL);
	unsigned int i;
	struct device_attribute *const *f;

	if (ret) {
		pr_err("miu: no subsystem (%d)\n", ret);
		return ret;
	}
	for (i = 0; i < ARRAY_SIZE(miu_nodes); i++) {
		struct device *node = miu_nodes[i].node;

		ret = device_register(node);
		if (ret) {
			put_device(node);
			pr_err("miu: no device %s (%d)\n", node->init_name, ret);
			return ret;
		}
		for (f = miu_nodes[i].files; *f; f++) {
			ret = device_create_file(node, *f);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int miu_suspend(struct device *dev)
{
	miu_bw_suspend();
	return 0;
}

static int miu_resume(struct device *dev)
{
	miu_bw_resume();
	miu_arb_load_policy();
	return 0;
}

static const struct dev_pm_ops miu_pm = { .suspend = miu_suspend, .resume = miu_resume };

static int miu_probe(struct platform_device *pdev)
{
	int irq, ret;

	banks = miu_map(pdev, 0);
	if (IS_ERR(banks))
		return PTR_ERR(banks);
	pll = miu_map(pdev, 1);
	if (IS_ERR(pll))
		return PTR_ERR(pll);
	MDrv_MIU_Init();
	miu_arb_load_policy();
	ret = miu_sysfs_add();
	if (ret)
		return ret;

	/*
	 * The PWR interrupt shares the protection's line and is masked at each protection change, not before the
	 * first: on 7.3, where nothing has changed the protection by now, it fired without a pause from this request on
	 */
	miu_bits(PROTECT_CTRL, PWR_IRQ_MASK, PWR_IRQ_MASK);
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = devm_request_irq(&pdev->dev, irq, protect_hit, IRQF_SHARED, "MIU_Protect", &miu_units);
	if (ret)
		return ret;
	irq = platform_get_irq(pdev, 1);
	if (irq < 0)
		return irq;
	return devm_request_irq(&pdev->dev, irq, mmu_fault, 0, "MMU", &miu_units[UNIT_WINDOW]);
}

static MIU_REMOVE_RET miu_remove(struct platform_device *pdev)
{
	unsigned int i = ARRAY_SIZE(miu_nodes);

	while (i--)
		device_unregister(miu_nodes[i].node);
	bus_unregister(&miu_subsys);
	return MIU_REMOVE_OK;
}

static const struct of_device_id miu_of_match[] = {
	{ .compatible = "sstar,miu" },
	{ }
};
MODULE_DEVICE_TABLE(of, miu_of_match);

static struct platform_driver miu_driver = {
	.probe = miu_probe,
	.remove = miu_remove,
	.driver = {
		.name = "microcam-miu",
		.of_match_table = miu_of_match,
		.pm = &miu_pm,
	},
};
module_platform_driver(miu_driver);

EXPORT_SYMBOL(u8_MiuWhiteListNum);
EXPORT_SYMBOL(u8_MmuWhiteListNum);
EXPORT_SYMBOL(MDrv_MIU_Init);
EXPORT_SYMBOL(MDrv_MIU_GetDefaultClientID_KernelProtect);
EXPORT_SYMBOL(MDrv_MIU_GetClientID_KernelProtect);
EXPORT_SYMBOL(MDrv_MMU_GetClientID_KernelProtect);
EXPORT_SYMBOL(MDrv_MIU_GetMmuBaseAddr);
EXPORT_SYMBOL(MDrv_MIU_Get_IDEnables_Value);
EXPORT_SYMBOL(MDrv_MIU_Protect);
EXPORT_SYMBOL(MDrv_MIU_Protect_Add_Ext_Feature);
EXPORT_SYMBOL(MDrv_MIU_SetAccessFromVpaOnly);
EXPORT_SYMBOL(MDrv_MIU_ClientIdToName);
EXPORT_SYMBOL(clientId_KernelProtectToName);
EXPORT_SYMBOL(MDrv_MIU_Info);
EXPORT_SYMBOL(MDrv_MMU_SetPageSize);
EXPORT_SYMBOL(MDrv_MMU_SetRegion);
EXPORT_SYMBOL(MDrv_MMU_Map);
EXPORT_SYMBOL(MDrv_MMU_MapQuery);
EXPORT_SYMBOL(MDrv_MMU_UnMap);
EXPORT_SYMBOL(MDrv_MMU_Enable);
EXPORT_SYMBOL(MDrv_MMU_Reset);
EXPORT_SYMBOL(MDrv_MMU_CallbackFunc);

MODULE_DESCRIPTION("Mercury6 MIU: protection, client names, the device window's MMU, the arbiter");
MODULE_LICENSE("Dual MIT/GPL");
