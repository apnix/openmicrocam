// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The CSI receivers as a platform device ("sstar,csi"): the DT read at probe,
 * /dev/csi (a debug ioctl per receiver call), the csi0 sysfs files and the one
 * interrupt line of the four MACs.
 *
 * Specification: docs/firmware/components/mhal-csi-snr.md §4.1, §4.10;
 * mhal-core.md §3.2 (step 2) and §4.2.
 */
#include <mhal/core.h>

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>

#include "csi.h"

#define CSI_BANKS	15
#define CSI_IRQS	4
#define BANK_SIZE	0x200

/*
 * The DT `banks` list by position: a receiver's analog, digital and MAC banks
 * (pads 2, 3, 0, 1), then the clock generator and the two 2-lane pin muxes.
 */
enum { B_ANA, B_DIG, B_MAC };
static const u8 rx_bank0[CSI_PADS] = { 6, 9, 0, 3 };
#define B_CLKGEN	12
#define B_MUX0		13

struct csi_ioc {
	u32 pad;
	u32 a, b, c;
};

#define CSI_IOC_FIRST	_IOW('C', 1, struct csi_ioc)
#define CSI_IOC_LAST	_IOW('C', 6, struct csi_ioc)

struct csi_priv {
	struct miscdevice misc;
	struct device *csi0;
	unsigned int irq[CSI_IRQS];	/* the lines taken; 0 where none is */
	void __iomem *bank[CSI_BANKS];
};

/* ---- /dev/csi ---- */

/* Reads and writes move nothing and succeed (an empty slot would answer -EINVAL); open and release need no slot. */
static ssize_t csidev_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	return 0;
}

static ssize_t csidev_write(struct file *f, const char __user *buf, size_t len, loff_t *pos)
{
	return 0;
}

static long csidev_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct csi_ioc q;

	if (_IOC_TYPE(cmd) != 'C')
		return -ENOTTY;
	if (cmd < CSI_IOC_FIRST || cmd > CSI_IOC_LAST) {
		pr_err("csi: ioctl %#x unknown\n", cmd);
		return 0;
	}
	if (copy_from_user(&q, (const void __user *)arg, sizeof(q)))
		return -EFAULT;

	switch (_IOC_NR(cmd)) {
	case 1:
		return Drv_CSISetClk(q.pad, q.a);
	case 2:
		return Drv_CSISetLane(q.pad, q.a, q.b);
	case 3:
		return csirx_set_hsync_mode(q.pad, q.b, q.a);
	case 4:
		return Drv_CSISetLongPacket(q.pad, q.a, q.b, q.c);
	case 5:
		return Drv_CSISetClkDataSkip(q.pad, q.a, q.b);
	default:
		return Drv_CSISetHDRMode(q.pad, q.b, q.a);
	}
}

static const struct file_operations csidev_fops = {
	.owner = THIS_MODULE,
	.read = csidev_read,
	.write = csidev_write,
	.unlocked_ioctl = csidev_ioctl,
};

/* ---- sysfs: /sys/devices/virtual/mstar/csi0 ---- */

static ssize_t errors_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int n = 0;
	u32 pad;

	for (pad = 0; pad < CSI_PADS; pad++) {
		n += snprintf(buf + n, PAGE_SIZE - n, "== MIPI Sensor-%d ==\n", pad);
		n += csirx_print_errors(pad, buf + n, PAGE_SIZE - n);
		n += snprintf(buf + n, PAGE_SIZE - n, "\n\n");
	}
	return n;
}

static ssize_t mask_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int n = 0;
	u32 pad;

	for (pad = 0; pad < CSI_PADS; pad++)
		n += snprintf(buf + n, PAGE_SIZE - n, "sensor %d csi dbg mask = 0x%x\n", pad, csirx_err_mask(pad));
	return n + snprintf(buf + n, PAGE_SIZE - n, "\n");
}

/* "<pad> <hex mask>": which MAC error interrupts a receiver may raise. */
static ssize_t mask_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	u32 pad = 0, mask = 0xffff;

	sscanf(buf, "%d %x", &pad, &mask);
	pr_info("csi: receiver %d error mask %#x\n", pad, mask);
	if (pad < CSI_PADS)
		csirx_set_err_mask(pad, mask);
	return len;
}

static struct device_attribute attr_mask = __ATTR(csi_dbg_mask, 0644, mask_show, mask_store);
static struct device_attribute attr_errors = __ATTR(csi_ints, 0444, errors_show, NULL);

/* ---- the platform device ---- */

static irqreturn_t csidev_irq(int irq, void *data)
{
	csirx_service_errors();
	return IRQ_HANDLED;
}

static void read_board(struct device_node *np)
{
	char prop[32];
	u32 pad, n;

	if (of_property_read_u32_index(np, "sr0_mipi_mode", 0, &csi_sr0_mode))
		csi_sr0_mode = 0;
	for (pad = 0; pad < CSI_PADS; pad++) {
		struct csi_rx *rx = &csi_rxs[pad];

		/* a pad the DT says nothing of keeps what it had */
		snprintf(prop, sizeof(prop), "csi_sr%d_lane_num", pad);
		if (of_property_read_u32(np, prop, &n))
			continue;
		rx->lanes = n;
		snprintf(prop, sizeof(prop), "csi_sr%d_lane_select", pad);
		of_property_read_u32_array(np, prop, rx->chan, rx->lanes + 1);
		snprintf(prop, sizeof(prop), "csi_sr%d_lane_pn_swap", pad);
		of_property_read_u32_array(np, prop, rx->pol, rx->lanes + 1);
	}
}

static void unmap_banks(struct csi_priv *p)
{
	int i, f;

	for (i = 0; i < CSI_BANKS; i++)
		if (p->bank[i])
			iounmap(p->bank[i]);
	for (i = 0; i < CSI_PADS; i++)
		for (f = 0; f < 3; f++)
			mhal_clk_put(&csi_rxs[i].clk[f]);
}

/* each receiver's LP-TX, MAC and ns clocks by their names in the clock generator */
static const char *const clk_names[CSI_PADS][3] = {
	{ "csi_mac_lptx_top_i_m00", "csi_mac_top_i_m00", "ns_top_i_m00" },
	{ "csi_mac_lptx_top_i_m10", "csi_mac_top_i_m10", "ns_top_i_m10" },
	{ "csi_mac_lptx_top_i_m01", "csi_mac_top_i_m01", "ns_top_i_m01" },
	{ "csi_mac_lptx_top_i_m11", "csi_mac_top_i_m11", "ns_top_i_m11" },
};

/*
 * Each bank of the DT list, by its place in the list. Every receiver call writes its banks, so all must be
 * there; the receivers get them only when they are.
 */
static int map_banks(struct csi_priv *p, struct device_node *np)
{
	u32 riu, bank, i, f;

	if (of_property_read_u32_index(np, "io_phy_addr", 0, &riu)) {
		pr_err("csi: no io_phy_addr\n");
		return -EINVAL;
	}
	for (i = 0; i < CSI_BANKS; i++) {
		if (of_property_read_u32_index(np, "banks", i, &bank)) {
			pr_err("csi: bank %u not in the DT\n", i);
			return -EINVAL;
		}
		p->bank[i] = ioremap(riu + bank * BANK_SIZE, BANK_SIZE);
		if (!p->bank[i])
			return -ENOMEM;
	}

	for (i = 0; i < CSI_PADS; i++) {
		struct csi_rx *rx = &csi_rxs[i];
		const u8 first = rx_bank0[i];

		rx->wide = i < 2;
		rx->ana = p->bank[first + B_ANA];
		rx->dig = p->bank[first + B_DIG];
		rx->mac = p->bank[first + B_MAC];
		rx->mux = rx->wide ? NULL : p->bank[B_MUX0 + i - 2];
		if (!mhal_clks_by_block())
			for (f = 0; f < 3; f++)
				mhal_clk_get(&rx->clk[f], np, clk_names[i][f]);
	}
	csi_clkgen = p->bank[B_CLKGEN];
	return 0;
}

/* Up to four lines, to the first the DT does not have; a line refused is not kept. */
static void take_irqs(struct csi_priv *p, struct device_node *np)
{
	unsigned int i, irq;

	for (i = 0; i < CSI_IRQS; i++) {
		irq = irq_of_parse_and_map(np, i);
		if (!irq)
			return;
		if (request_irq(irq, csidev_irq, 0, "CSI interrupt", p))
			pr_err("csi: irq %u not taken\n", irq);
		else
			p->irq[i] = irq;
	}
}

static void free_irqs(struct csi_priv *p)
{
	int i;

	for (i = 0; i < CSI_IRQS; i++)
		if (p->irq[i])
			free_irq(p->irq[i], p);
}

/* sysfs csi0 (no /dev node: dev_t 0) and /dev/csi; neither failing stops the probe. */
static void add_nodes(struct csi_priv *p, struct platform_device *pdev)
{
	struct device *d = device_create(msys_get_sysfs_class(), NULL, 0, NULL, "csi0");

	if (IS_ERR_OR_NULL(d)) {
		pr_err("csi: no csi0\n");
	} else {
		p->csi0 = d;
		device_create_file(d, &attr_mask);
		device_create_file(d, &attr_errors);
	}

	p->misc.minor = MISC_DYNAMIC_MINOR;
	p->misc.name = "csi";
	p->misc.fops = &csidev_fops;
	p->misc.parent = &pdev->dev;
	if (misc_register(&p->misc))
		pr_err("csi: no /dev/csi\n");
}

/* csi0 has no dev_t of its own to be found by: it goes by the pointer probe kept. */
static void drop_nodes(struct csi_priv *p)
{
	misc_deregister(&p->misc);
	if (!p->csi0)
		return;
	device_remove_file(p->csi0, &attr_mask);
	device_remove_file(p->csi0, &attr_errors);
	device_unregister(p->csi0);
}

static int csidev_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct csi_priv *p = kzalloc(sizeof(*p), GFP_KERNEL);
	int ret;

	if (!p)
		return -ENOENT;
	ret = map_banks(p, np);
	if (ret) {
		unmap_banks(p);
		kfree(p);
		return ret;
	}
	platform_set_drvdata(pdev, p);
	read_board(np);
	take_irqs(p, np);
	add_nodes(p, pdev);
	return 0;
}

static platform_remove_t csidev_remove(struct platform_device *pdev)
{
	struct csi_priv *p = platform_get_drvdata(pdev);

	drop_nodes(p);
	free_irqs(p);
	unmap_banks(p);
	kfree(p);
	return PLATFORM_REMOVED;
}

static const struct of_device_id csidev_of[] = {
	{ .compatible = "sstar,csi" },
	{ }
};

static struct platform_driver csidev_driver = {
	.probe = csidev_probe,
	.remove = csidev_remove,
	.driver = {
		.name = "sstar,csi",
		.of_match_table = csidev_of,
	},
};

int __init mstar_csi_init(void)
{
	return platform_driver_register(&csidev_driver);
}

void __exit mstar_csi_exit(void)
{
	platform_driver_unregister(&csidev_driver);
}
