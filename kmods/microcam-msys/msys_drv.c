// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_msys — the device: /dev/msys (major 233), the class "mstar" other drivers hang their devices on, the class
 * device mstar/msys with its files, and the chip's registers msys reads.
 *
 * The DT node (compatible "sstar,msys") gives the RIU window, shared with every other driver of the SoC (so it is
 * mapped, not claimed), and the two BDMA channels the DMA calls use ("fill", "copy"). DMEM buffers are allocated on
 * this platform device; the node sits outside the bus whose dma-ranges shift addresses, so a buffer's DMA address is
 * its physical address, the one the callers expect.
 */
#include <linux/module.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <asm/cacheflush.h>
#include "msys.h"
#include "msys_linux.h"

#define MSYS_MAJOR	233
#define MSYS_MINOR	128

#define REG_CHIP_ID	0x001E00	/* bits 7:0 */
#define REG_CHIP_VER	0x001E01	/* bits 15:8 */
#define REG_RESET_SW	0x000601	/* bit 0: the last reset was a software one */
#define REG_WDT_RESET	0x003002	/* bit 0: the last reset was the watchdog's */
#define REG_UUID	0x101F7C	/* three registers, the low half first */

static void __iomem *riu;
struct device *msys_dev;
struct device *msys_pdev;
static struct class *mstar_class;

u16 msys_rd(u32 reg)
{
	return readw(riu + (reg >> 8) * 0x200 + (reg & 0xFF) * 4);
}

void msys_wr(u32 reg, u16 v)
{
	writew(v, riu + (reg >> 8) * 0x200 + (reg & 0xFF) * 4);
}

static void msys_set(u32 reg, u16 bits)
{
	msys_wr(reg, msys_rd(reg) | bits);
}

u8 msys_chip_id(void)
{
	return msys_rd(REG_CHIP_ID) & 0xFF;
}

u16 msys_get_chipVersion(void)
{
	return msys_rd(REG_CHIP_VER) >> 8;
}
EXPORT_SYMBOL(msys_get_chipVersion);

int msys_read_uuid(u64 *id)
{
	*id = (u64)msys_rd(REG_UUID + 2) << 32 | (u32)msys_rd(REG_UUID + 1) << 16 | msys_rd(REG_UUID);
	return 0;
}
EXPORT_SYMBOL(msys_read_uuid);

/* 1 watchdog, 2 software, 3 power-on */
u16 msys_get_rebootType(void)
{
	if (msys_rd(REG_WDT_RESET) & 1)
		return 1;
	return msys_rd(REG_RESET_SW) & 1 ? 2 : 3;
}
EXPORT_SYMBOL(msys_get_rebootType);

void msys_set_rebootType(int type)
{
	if (type != 2)
		return;
	msys_set(REG_RESET_SW, 1);
	msys_set(REG_WDT_RESET, 1);
}
EXPORT_SYMBOL(msys_set_rebootType);

/*
 * The die temperature in °C from the PM sensor: set the PM blocks up, start a reading, compare it with the value
 * the factory burnt into the efuse (none burnt: 400). 1.36 °C a step, 34 °C at the calibration point.
 */
#define PM_SLEEP(i)	(0x000E00 | (i))
#define PM_SAR(i)	(0x001400 | (i))
#define TS_CTRL		PM_SAR(0x00)	/* the conversion's setting; bit 14 then starts it */
#define TS_DATA		PM_SAR(0x46)
#define TS_TRIM_LO	0x101F50	/* the efuse calibration: bits 15:12 its low four bits */
#define TS_TRIM_HI	0x101F51	/* bits 5:0 its high six */

int msys_temperature(void)
{
	int trim, now;

	/* two bits set in PM_SLEEP; in PM_SAR bit 0 of 0x10 cleared, and bit 6 of 0x19, which puts the sensor's
	 * channel on the 2.0 V reference */
	msys_set(PM_SLEEP(0x2F), BIT(2));
	msys_set(PM_SLEEP(0x64), BIT(10));
	msys_wr(PM_SAR(0x10), msys_rd(PM_SAR(0x10)) & ~BIT(0));
	msys_wr(PM_SAR(0x19), msys_rd(PM_SAR(0x19)) & ~BIT(6));
	msys_wr(TS_CTRL, 0x0A20);
	msys_set(TS_CTRL, BIT(14));
	trim = (msys_rd(TS_TRIM_HI) & 0x3F) << 4 | msys_rd(TS_TRIM_LO) >> 12;
	now = msys_rd(TS_DATA);
	return ((trim ? trim : 400) - now) * 1360 / 1000 + 34;
}

/* every cache line written back and dropped, then the write buffers and the MIU pipe drained */
void msys_flush_all(void)
{
	flush_cache_all();
	mb();
}

struct class *msys_get_sysfs_class(void)
{
	if (!mstar_class) {
		mstar_class = class_create("mstar");
		if (IS_ERR(mstar_class)) {
			pr_err("msys: the class mstar cannot be made\n");
			mstar_class = NULL;
		}
	}
	return mstar_class;
}
EXPORT_SYMBOL(msys_get_sysfs_class);

/* ---- the class device's files: their names, modes and texts are the stock kernel's ---- */

static ssize_t dmem_show(struct device *d, struct device_attribute *a, char *buf)
{
	return msys_dmem_list(buf);
}

/* the MIU self-test's area: its start in 8 KiB units (bits 15:0 in 0x71, 17:16 in bits 3:2 of 0x6F), its length in
 * 16-byte units (bits 15:0 in 0x72, 27:16 in 0x73); the low byte of 0x69 is cleared with it */
#define MIU_BIST(i)	(0x101200 | (i))

/* "<name> <size>": a buffer for a test from the shell; "MIU_TEST" also aims the MIU self-test at it. A text that
 * starts empty is refused. */
static ssize_t dmem_alloc_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	struct msys_dmem_rec r = { 0 };
	char name[64] = "";		/* the %63s below */
	unsigned int size = 0;

	if (!*buf || isspace(*buf))
		return -EINVAL;
	sscanf(buf, "%63s %d", name, &size);
	if (!size)
		return -EINVAL;
	strscpy(r.name, name, MSYS_NAME_LEN);
	r.length = size;
	msys_request_dmem(&r);
	if (strcmp(r.name, "MIU_TEST"))
		return n;
	msys_wr(MIU_BIST(0x69), msys_rd(MIU_BIST(0x69)) & 0xFF00);
	msys_wr(MIU_BIST(0x6F), msys_rd(MIU_BIST(0x6F)) & ~0x000C);
	msys_wr(MIU_BIST(0x71), r.phys >> 13);
	msys_wr(MIU_BIST(0x72), r.length >> 4);
	msys_wr(MIU_BIST(0x73), r.length >> 20);
	msys_miu_client_switch(0);
	return n;
}

static ssize_t dmem_release_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	struct msys_dmem_rec r = { 0 };

	if (!*buf || isspace(*buf))
		return -EINVAL;
	strscpy(r.name, buf, MSYS_NAME_LEN);
	msys_release_dmem(&r);
	return n;
}

/* "<on> <percent>": the MIU self-test's load */
static ssize_t bw_set_bist_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	int on = 0;
	unsigned int percent = 0;
	int got = sscanf(buf, "%d %d", &on, &percent);

	if (got != 2 || percent >= 99) {
		pr_err("msys: bw_set_bist: give <on> <percent below 99> (%d values, percent %u)\n", got, percent);
		return n;
	}
	miu_set_bist(on, percent);
	return n;
}

static ssize_t TEMP_R_show(struct device *d, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "Temperature %d\n", msys_temperature());
}

static ssize_t REBOOT_TYPE_show(struct device *d, struct device_attribute *a, char *buf)
{
	static const char *const kind[] = { "watchdog", "watchdog", "software", "hardware" };

	return scnprintf(buf, PAGE_SIZE, "Reboot_Type: %s reset\n", kind[msys_get_rebootType() & 3]);
}

static ssize_t CHIP_ID_show(struct device *d, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "Chip_ID: 0x%X\n", msys_chip_id());
}

static ssize_t CHIP_VERSION_show(struct device *d, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "Chip_Version: %d\n", msys_get_chipVersion());
}

/* reading prints the boot time stamps into the log and gives no text; writing adds a stamp named "timestamp" whose
 * number is the text's leading digits (0 for none); a text that starts empty is refused */
static ssize_t booting_time_show(struct device *d, struct device_attribute *a, char *buf)
{
	recode_show();
	return 0;
}

static ssize_t booting_time_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	if (!*buf || isspace(*buf))
		return -EINVAL;
	recode_timestamp(simple_strtoul(buf, NULL, 10), "timestamp");
	return n;
}

static DEVICE_ATTR_RO(dmem);
static DEVICE_ATTR_WO(dmem_alloc);
static DEVICE_ATTR_WO(dmem_release);
static DEVICE_ATTR_WO(bw_set_bist);
static DEVICE_ATTR_RO(CHIP_ID);
static DEVICE_ATTR_RO(CHIP_VERSION);
static DEVICE_ATTR_RO(TEMP_R);
static DEVICE_ATTR_RO(REBOOT_TYPE);
static DEVICE_ATTR_RW(booting_time);

static struct attribute *msys_attrs[] = {
	&dev_attr_dmem.attr, &dev_attr_dmem_alloc.attr, &dev_attr_dmem_release.attr, &dev_attr_bw_set_bist.attr,
	&dev_attr_CHIP_ID.attr, &dev_attr_CHIP_VERSION.attr, &dev_attr_TEMP_R.attr, &dev_attr_REBOOT_TYPE.attr,
	&dev_attr_booting_time.attr, NULL
};
ATTRIBUTE_GROUPS(msys);

/* opening and closing /dev/msys keeps no state: no open or release of its own */
static const struct file_operations msys_dev_ops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = msys_ioctl,
};

static int msys_probe(struct platform_device *pdev)
{
	int ret;

	riu = of_iomap(pdev->dev.of_node, 0);
	if (!riu)
		return -ENOMEM;
	msys_pdev = &pdev->dev;
	msys_dmem_init();
	ret = msys_dma_init(&pdev->dev);
	if (ret)
		goto unmap;
	ret = register_chrdev(MSYS_MAJOR, "msys", &msys_dev_ops);
	if (ret)
		goto dma;
	if (!msys_get_sysfs_class()) {
		ret = -ENOMEM;
		goto chr;
	}
	msys_dev = device_create_with_groups(mstar_class, NULL, MKDEV(MSYS_MAJOR, MSYS_MINOR), NULL, msys_groups,
					     "msys");
	if (IS_ERR(msys_dev)) {
		ret = PTR_ERR(msys_dev);
		goto chr;
	}
	return 0;
chr:
	unregister_chrdev(MSYS_MAJOR, "msys");
dma:
	msys_dma_exit();
unmap:
	iounmap(riu);
	return ret;
}

static platform_remove_t msys_remove(struct platform_device *pdev)
{
	device_destroy(mstar_class, MKDEV(MSYS_MAJOR, MSYS_MINOR));
	unregister_chrdev(MSYS_MAJOR, "msys");
	msys_dma_exit();
	iounmap(riu);
	return PLATFORM_REMOVED;
}

static const struct of_device_id msys_of_match[] = {
	{ .compatible = "sstar,msys" },
	{ }
};
MODULE_DEVICE_TABLE(of, msys_of_match);

static struct platform_driver msys_driver = {
	.probe = msys_probe,
	.remove = msys_remove,
	.driver = { .name = "microcam-msys", .of_match_table = msys_of_match },
};
module_platform_driver(msys_driver);

MODULE_DESCRIPTION("Mercury6 msys: /dev/msys, DMEM, the mstar class, the DMA calls");
MODULE_LICENSE("Dual MIT/GPL");
