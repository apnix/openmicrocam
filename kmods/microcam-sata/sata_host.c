// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sata — the AHCI SATA host of the YIZHAN 4K microscope camera (SigmaStar SSC8836 /
 * Mercury6), in place of its stock mdrv-sata-host.ko: the platform driver "ahci_sstar" for DT
 * "sstar,sata" over the kernel's libahci, the bus addresses libahci's DMA areas need on this SoC,
 * and the control files of /sys/class/mstar/sstar_sata.
 * Specification: docs/firmware/components/kernel-drivers.md §5.2.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/ahci_platform.h>
#include <scsi/scsi_host.h>

#include "sata.h"

#define DRV_NAME	"ahci_sstar"

MICROCAM_MEMZERO

/* The DT's signal settings; 0xff = not given. Kept over probes as the stock driver keeps them. */
static u32 dt_vpp[2] = { 0xff };
static u32 dt_deemph[3] = { 0xff };

/* --- /sys/class/mstar/sstar_sata --- */

/*
 * Each control file's help goes to the kernel log on every read and on input it cannot parse,
 * line by line at KERN_ERR, and a value out of range is named there: the stock driver's texts.
 */
static const char *const test_gen_help[] = {
	"usage:",
	"echo [test_gen] > test_gen",
	"test gen= 0 --> pattern gen output 1.5Gbps",
	"test gen= 1 --> pattern gen output 3.0Gbps",
	"test gen= 2 --> pattern gen output 6.0Gbps",
};

static const char *const cts_pattern_help[] = {
	"usage:",
	"echo [pattern] > cts_pattern",
	"pattern= 0 --> HFTP",
	"pattern= 1 --> MFTP",
	"pattern= 2 --> LFTP",
	"pattern= 3 --> LBP",
	"pattern= 4 --> SSOP",
};

static const char *const de_emphasis_help[] = {
	"usage:",
	"echo [enable] [db] [level]  > de_emphasis",
	"enable = 0 or 1",
	"enable = 0 , db= [0,1,2] --> db value no active, refer to gen parameter, Gen1/Gen2/Gen3 work with their seperate level",
	"enable = 1 , db= 0 --> Gen3 run -1.5db",
	"enable = 1 , db= 1 --> Gen3 run -2.5db",
	"enable = 1 , db= 2 --> Gen3 run -3.5db",
	"level= 0 --> 0.4",
	"level= 1 --> 0.5",
	"level= 2 --> 0.6",
	"level= 3 --> 0.7",
	"level= 4 --> 0.8",
	"level= 5 --> 0.9 , with Gen3/Gen2 can apply, Gen1   can not apply",
	"level= 6 --> 1.0 , with Gen3 can apply       , Gen1/2 can not apply",
	"level= 7 --> 1.1 , with Gen3 can apply       , Gen1/2 can not apply",
};

#define log_help(lines)		log_lines(lines, ARRAY_SIZE(lines))

static void log_lines(const char *const *line, unsigned int n)
{
	while (n--)
		pr_err("%s\n", *line++);
}

/* Input that does not parse: the stock driver names its store function, then the help. */
#define log_unparsed(store, lines)	do {				\
	pr_err("[" store "] invalid argument\n");			\
	log_help(lines);						\
} while (0)

static const char *const rate_name[] = { "1.5Gbps", "3.0Gbps", "6.0Gbps" };

static ssize_t test_gen_show(struct device *d, struct device_attribute *a, char *buf)
{
	log_help(test_gen_help);
	return scnprintf(buf, PAGE_SIZE, "test_gen now is %s \n", rate_name[min(sata_sig.gen, 2u)]);
}

static ssize_t test_gen_store(struct device *d, struct device_attribute *a, const char *buf,
			      size_t len)
{
	int g;

	if (sscanf(buf, "%d", &g) != 1)
		log_unparsed("test_gen_store", test_gen_help);
	else if (g < 0 || g > 2)
		pr_err("test_gen_store , not correct test_gen %d\n", g);
	else {
		sata_sig.gen = g;
		sata_set_gen(g);
	}
	return len;
}

static ssize_t cts_pattern_show(struct device *d, struct device_attribute *a, char *buf)
{
	static const char *const name[] = { "HFTP", "MFTP", "LFTP", "LBP", "SSOP" };

	log_help(cts_pattern_help);
	if (!sata_sig.pattern_set)
		return scnprintf(buf, PAGE_SIZE, "no set new pattern, using default setting\n");
	return scnprintf(buf, PAGE_SIZE, "now paatern is %s\ngen now is %s \n",
			 name[min(sata_sig.pattern, 4u)], rate_name[sata_sig.gen]);
}

static ssize_t cts_pattern_store(struct device *d, struct device_attribute *a, const char *buf,
				 size_t len)
{
	int p;

	if (sscanf(buf, "%d", &p) != 1)
		log_unparsed("cts_pattern_store", cts_pattern_help);
	else if (p < 0 || p > 4)
		pr_err("cts_pattern_store , not correct pattern %d\n", p);
	else {
		sata_sig.pattern = p;
		sata_sig.pattern_set = true;
		sata_set_pattern();
	}
	return len;
}

static ssize_t de_emphasis_show(struct device *d, struct device_attribute *a, char *buf)
{
	static const char *const db_name[] = { "-1.5db", "-2.5db", "-3.5db" };
	u32 lv = sata_sig.level + 4;
	int n;

	log_help(de_emphasis_help);
	if (!sata_sig.level_set)
		return scnprintf(buf, PAGE_SIZE, "no set new de_emphasis , using default setting\n");
	n = scnprintf(buf, PAGE_SIZE, "Gen3 de_emphasis now is %s \n",
		      sata_sig.deemph == 1 ? "enable" : "disable");
	if (sata_sig.deemph == 1)
		n += scnprintf(buf + n, PAGE_SIZE - n, "current run on Gen3 %s mode\n",
			       db_name[min(sata_sig.db, 2u)]);
	else
		n += scnprintf(buf + n, PAGE_SIZE - n, "current run on Gen%u Vppdiff mode\n",
			       sata_sig.gen + 1);
	return n + scnprintf(buf + n, PAGE_SIZE - n, "now level is %u.%u\n", lv / 10, lv % 10);
}

static ssize_t de_emphasis_store(struct device *d, struct device_attribute *a, const char *buf,
				 size_t len)
{
	int on, db, level;

	if (sscanf(buf, "%d %d %d", &on, &db, &level) != 3)
		log_unparsed("sata_de_emphasis_store", de_emphasis_help);
	else if (on < 0 || on > 1)
		pr_err("sata_de_emphasis_store , not correct enable = %d\n", on);
	else if (db < 0 || db > 2)
		pr_err("sata_de_emphasis_store , not correct db = %d\n", db);
	else if (level < 0 || level > 7)
		pr_err("sata_de_emphasis_store , not correct level = %d\n", level);
	else {
		sata_sig.deemph = on;
		sata_sig.db = db;
		sata_sig.level = level;
		sata_set_level();
		sata_sig.level_set = true;
	}
	return len;
}

static ssize_t sata_dump_show(struct device *d, struct device_attribute *a, char *buf)
{
	int n = scnprintf(buf, PAGE_SIZE, "link : 0, G1, G2,G3 \n"), i;

	for (i = 0; i < 4; i++)
		n += scnprintf(buf + n, PAGE_SIZE - n, "link[%d] = %d ,", i, sata_votes[i]);
	return n + scnprintf(buf + n, PAGE_SIZE - n, "\n");
}

static ssize_t sata_dump_store(struct device *d, struct device_attribute *a, const char *buf,
			       size_t len)
{
	return len;
}

static DEVICE_ATTR_RW(test_gen);
static DEVICE_ATTR_RW(cts_pattern);
static DEVICE_ATTR_RW(de_emphasis);
static DEVICE_ATTR_RW(sata_dump);

static struct device_attribute *const ctl_files[] = {
	&dev_attr_test_gen, &dev_attr_cts_pattern, &dev_attr_de_emphasis, &dev_attr_sata_dump,
};

static struct ata_port_operations sata_ops = {
	.inherits	= &ahci_platform_ops,
	SATA_MIU_OPS
};

static const struct ata_port_info sata_port_info = {
	.flags		= ATA_FLAG_SATA | ATA_FLAG_PIO_DMA | ATA_FLAG_ACPI_SATA | ATA_FLAG_AN |
			  ATA_FLAG_NCQ,
	.pio_mask	= ATA_PIO4,
	.udma_mask	= ATA_UDMA6,
	.port_ops	= &sata_ops,
};

static struct scsi_host_template sata_sht = {
	ATA_NCQ_SHT(DRV_NAME),
	.can_queue	= 31,
	.sg_tablesize	= 128,
	.dma_boundary	= 0xffff,
	SATA_SHT_FILES,
};

/* --- the platform device --- */

static const struct of_device_id sata_of_match[] = {
	{ .compatible = "sstar,sata" },
	{ }
};
MODULE_DEVICE_TABLE(of, sata_of_match);

static void read_dt(struct sata_dev *sd, struct device_node *np)
{
	u32 mode = 2, ssc = 0;

	of_property_read_u32(np, "phy_mode", &mode);
	of_property_read_u32(np, "phy_setting", &sd->phy_setting);
	of_property_read_u32(np, "ssc_mode", &ssc);
	of_property_read_u32_array(np, "gen1_gen2_Vpp", dt_vpp, 2);
	of_property_read_u32_array(np, "gen3_de_emphasis", dt_deemph, 3);
	sd->phy_mode = mode;
	sd->ssc = ssc != 0;
	pr_info("microcam_sata: phy_mode %u, phy_setting 0x%x, ssc_mode %u\n",
		mode, sd->phy_setting, ssc);
	/* The signal settings the DT gives go to the boot log as the stock driver words them. */
	if (dt_vpp[0] != 0xff || dt_vpp[1] != 0xff)
		printk(KERN_DEFAULT "[SATA] gen1_gen2_Vpp = 0x%X, 0x%X\n", dt_vpp[0], dt_vpp[1]);
	if (dt_deemph[0] != 0xff)
		printk(KERN_DEFAULT "[SATA] gen3_de_emphasis = 0x%X, 0x%X, 0x%X\n",
		       dt_deemph[0], dt_deemph[1], dt_deemph[2]);
}

static void drop_ctl(struct sata_dev *sd, unsigned int files)
{
	unsigned int i;

	for (i = 0; i < files; i++)
		device_remove_file(sd->ctl, ctl_files[i]);
	device_destroy(msys_get_sysfs_class(), MKDEV(MAJOR(sd->ctl_region), 0));
	unregister_chrdev_region(sd->ctl_region, 1);
}

static int make_ctl(struct sata_dev *sd)
{
	int i, rc;

	rc = alloc_chrdev_region(&sd->ctl_region, 0, 1, "sstar_sata");
	if (rc)
		return rc;
	sd->ctl = device_create(msys_get_sysfs_class(), NULL,
				MKDEV(MAJOR(sd->ctl_region), 0), NULL, "sstar_sata");
	if (IS_ERR(sd->ctl)) {
		unregister_chrdev_region(sd->ctl_region, 1);
		return PTR_ERR(sd->ctl);
	}
	for (i = 0; i < ARRAY_SIZE(ctl_files); i++) {
		rc = device_create_file(sd->ctl, ctl_files[i]);
		if (rc) {
			drop_ctl(sd, i);
			return rc;
		}
	}
	return 0;
}

static int sata_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sata_dev *sd;
	int rc;

	BUILD_BUG_ON(offsetof(struct sata_dev, hd_link) != 0x24);
	BUILD_BUG_ON(offsetof(struct sata_dev, ssc) != 0x30);

	/* What the device has: its register banks, its DT settings, libahci's resources. */
	sd = devm_kzalloc(dev, sizeof(*sd), GFP_KERNEL);
	if (!sd)
		return -ENOMEM;
	sd->dev = dev;
	sd->first_oob = 1;
	sd->port = devm_ioremap_resource(dev,
		platform_get_resource_byname(pdev, IORESOURCE_MEM, "ahci_port0"));
	if (IS_ERR(sd->port))
		return PTR_ERR(sd->port);
	sd->hba = sd->port - 0x100;
	sd->misc = devm_ioremap_resource(dev,
		platform_get_resource_byname(pdev, IORESOURCE_MEM, "ahci_misc"));
	if (IS_ERR(sd->misc))
		return PTR_ERR(sd->misc);
	read_dt(sd, dev->of_node);
	sd->hp = sata_get_resources(pdev);
	if (IS_ERR(sd->hp))
		return PTR_ERR(sd->hp);
	sd->hp->plat_data = sd;
	sd->hp->flags |= AHCI_HFLAG_YES_FBS;

	/* The PHY and the controller up, the link speed voted, the signal from its defaults and the DT. */
	rc = devm_add_action_or_reset(dev, sata_stop, sd);
	if (rc)
		return rc;
	rc = sata_start(sd);
	if (rc)
		return rc;
	sd->hd_link = sata_vote_speed(sd);
	memset(&sata_sig, 0, sizeof(sata_sig));
	sata_apply_dt_signal(dt_vpp, dt_deemph);

	/* libata's host on it, then the control files. */
	rc = ahci_platform_init_host(pdev, sd->hp, &sata_port_info, &sata_sht);
	if (rc) {
		ahci_platform_disable_resources(sd->hp);
		return rc;
	}
	rc = make_ctl(sd);
	if (rc) {
		ata_platform_remove_one(pdev);
		return rc;
	}
	pr_info("microcam_sata: AHCI host up\n");
	return 0;
}

static struct sata_dev *sata_of(struct device *dev)
{
	struct ata_host *host = dev_get_drvdata(dev);

	return ((struct ahci_host_priv *)host->private_data)->plat_data;
}

static SATA_REMOVE_RET sata_remove(struct platform_device *pdev)
{
	drop_ctl(sata_of(&pdev->dev), ARRAY_SIZE(ctl_files));
	sata_remove_one(pdev);
}

static int sata_suspend(struct device *dev)
{
	struct sata_dev *sd = sata_of(dev);
	int rc = ahci_platform_suspend_host(dev);

	if (rc)
		return rc;
	ahci_platform_disable_resources(sd->hp);
	sata_stop(sd);
	return 0;
}

static int sata_resume(struct device *dev)
{
	struct sata_dev *sd = sata_of(dev);
	int rc = sata_start(sd);

	if (rc)
		return rc;
	rc = ahci_platform_resume_host(dev);
	if (rc) {
		ahci_platform_disable_resources(sd->hp);
		sata_stop(sd);
	}
	return rc;
}

static SIMPLE_DEV_PM_OPS(sata_pm, sata_suspend, sata_resume);

static struct platform_driver sata_driver = {
	.probe	= sata_probe,
	.remove	= sata_remove,
	.driver	= {
		.name		= DRV_NAME,
		.of_match_table	= sata_of_match,
		.pm		= &sata_pm,
	},
};
module_platform_driver(sata_driver);

MODULE_DESCRIPTION("AHCI SATA host of the SigmaStar SSC8836 (Mercury6)");
MODULE_LICENSE("GPL");
