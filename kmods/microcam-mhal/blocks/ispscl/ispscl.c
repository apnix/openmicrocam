/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * ISPSCL hardware block for SigmaStar SSC8836 / Mercury6:
 *   - 8 YUV-to-Bayer converters (units 0..7, bank 1309)
 *   - 8 IspScl down-scalers with BT.601 CSC (units 8..15, banks 134C..134F)
 *   - Realtime ISP-to-SCL YUV pipe controls (banks 1302, 1303)
 *   - VIF-WDMA and FIFO interrupt controller (bank 1342)
 */
#include <linux/bitops.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/errno.h>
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
#include <linux/sysfs.h>
#include <microcam_linux.h>
#include <mhal/core.h>

#include <mhal/isp_if.h>
#include <mhal/isrcb.h>

#define ISPSCL_RIU_SIZE		0x00400000UL

#define BANK_ISP_TOP		0x1302U
#define BANK_ISP_YUV		0x1303U
#define BANK_YUV2B		0x1309U
#define BANK_ISPSCL_IRQ		0x1342U
#define BANK_ISPSCL_BASE	0x134cU

#define YUV2B_UNIT_COUNT	8U
#define ISPSCL_UNIT_COUNT	8U
#define TOTAL_UNIT_COUNT	(YUV2B_UNIT_COUNT + ISPSCL_UNIT_COUNT)
#define IRQ_GROUP_COUNT		6U

struct ispscl {
	void __iomem *riu;
	struct ispscl_yuv2b_cfg unit_cfg[TOTAL_UNIT_COUNT];
	u32 wdma_done_cnt[16];
	u32 wdma_start_cnt[16];
	u32 fifo_full_cnt[4];
};

struct ispscl_dev_state {
	struct device *sysfs_dev;
	dev_t sysfs_devt;
	unsigned int irq;
	bool irq_bound;
	bool opened;
};

static struct ispscl ispscl_core;
static struct ispscl_dev_state ispscl_dev;

/* Bayer order hardware encoding for enum 0..3. */
static const u8 bayer_hw_code[4] = { 0, 1, 3, 2 };

/* BT.601 limited-range YCbCr-to-RGB matrix in s3.11 two's complement. */
static const u16 bt601_matrix[9] = {
	0x0cc4, 0x0950, 0x3ffc,
	0x397e, 0x0950, 0x3cde,
	0x3ffe, 0x0950, 0x1024,
};

/* Default interrupt masks for bank 1342 groups 1..6 (1 = masked). */
static const u16 irq_group_mask[IRQ_GROUP_COUNT] = {
	0x0000, 0xffff, 0xffff, 0xffff, 0xfff0, 0xffff,
};

static inline struct ispscl *resolve_ctx(struct ispscl *scl)
{
	return scl ? scl : &ispscl_core;
}

static void __iomem *riu_ensure_mapped(void)
{
	if (!ispscl_core.riu)
		ispscl_core.riu = ioremap(MHAL_RIU_PHYS_BASE, ISPSCL_RIU_SIZE);
	return ispscl_core.riu;
}

static inline void __iomem *reg_ptr(const struct ispscl *s, u16 bank, u16 reg)
{
	return s->riu + ((u32)bank << 9) + ((u32)reg << 2);
}

static inline u16 reg_rd(const struct ispscl *s, u16 bank, u16 reg)
{
	return readw(reg_ptr(s, bank, reg));
}

static inline void reg_wr(const struct ispscl *s, u16 bank, u16 reg, u16 val)
{
	writew(val, reg_ptr(s, bank, reg));
}

/* Replace the bits under mask with bits (already in place). */
static inline void reg_update(const struct ispscl *s, u16 bank, u16 reg,
			      u16 mask, u16 bits)
{
	reg_wr(s, bank, reg, (reg_rd(s, bank, reg) & ~mask) | (bits & mask));
}

/* Put a field value into the contiguous field mask covers. */
static inline void reg_rmw(const struct ispscl *s, u16 bank, u16 reg,
			   u16 field_val, u16 mask)
{
	reg_update(s, bank, reg, mask, (u16)(field_val << __ffs(mask)));
}

static inline void yuv2b_rmw(const struct ispscl *s, u32 unit, u16 reg,
			     u16 field_val, u16 mask)
{
	reg_rmw(s, BANK_YUV2B, (u16)(unit * 0x10U + reg), field_val, mask);
}

/* Scaler units 8..15 sit two to a bank, the odd one at register 0x40. */
static inline u16 scl_bank(u32 unit)
{
	return (u16)(BANK_ISPSCL_BASE + ((unit - YUV2B_UNIT_COUNT) >> 1));
}

static inline u16 scl_reg(u32 unit, u16 reg)
{
	return (u16)((((unit - YUV2B_UNIT_COUNT) & 1U) ? 0x40U : 0U) + reg);
}

static inline void scl_unit_rmw(const struct ispscl *s, u32 unit, u16 reg,
				u16 field_val, u16 mask)
{
	reg_rmw(s, scl_bank(unit), scl_reg(unit, reg), field_val, mask);
}

static inline void scl_unit_wr(const struct ispscl *s, u32 unit, u16 reg, u16 val)
{
	reg_wr(s, scl_bank(unit), scl_reg(unit, reg), val);
}

/* ---- YUV-to-Bayer units 0..7 ---- */

/*
 * Switch a unit: hold its clock gate open, pulse its reset low then high,
 * then set or clear its run bit.
 */
static void yuv2b_switch(const struct ispscl *s, u32 unit, bool on)
{
	u16 bit = (u16)BIT(unit);

	reg_rmw(s, BANK_ISPSCL_IRQ, 0x40, 1, bit);
	reg_rmw(s, BANK_ISPSCL_IRQ, 0x45, 0, bit);
	reg_rmw(s, BANK_ISPSCL_IRQ, 0x45, 1, bit);
	yuv2b_rmw(s, unit, 0x00, on, 0x0001);
}

static void yuv2b_settle(const struct ispscl *s, u32 unit,
			 const struct ispscl_yuv2b_cfg *cfg, bool on)
{
	if (on) {
		/* The line is counted in 4-pixel steps over an even width. */
		u32 even_w = cfg->input_w & ~1U;

		yuv2b_switch(s, unit, true);
		yuv2b_rmw(s, unit, 0x02, cfg->swap_yc, 0x0001);
		yuv2b_rmw(s, unit, 0x02, cfg->swap_uv, 0x0002);
		if (cfg->bayer < ARRAY_SIZE(bayer_hw_code)) {
			yuv2b_rmw(s, unit, 0x02, bayer_hw_code[cfg->bayer], 0x000c);
			yuv2b_rmw(s, unit, 0x03, 1, 0x0001);
		}
		yuv2b_rmw(s, unit, 0x01, (u16)(DIV_ROUND_UP(even_w, 4U) - 1U), 0x0fff);
	}
	yuv2b_switch(s, unit, on);
}

/* ---- IspScl units 8..15 ---- */

/* Clock gate on, reset low, released only for a unit that runs; bypass bit last. */
static void scl_switch(const struct ispscl *s, u32 unit, bool on)
{
	u16 bit = (u16)BIT(unit - YUV2B_UNIT_COUNT);

	reg_rmw(s, BANK_ISPSCL_IRQ, 0x41, 1, bit);
	reg_rmw(s, BANK_ISPSCL_IRQ, 0x46, 0, bit);
	if (on)
		reg_rmw(s, BANK_ISPSCL_IRQ, 0x46, 1, bit);
	scl_unit_rmw(s, unit, 0x01, !on, 0x8000);
}

/* YCbCr-to-RGB stage of a scaler unit: BT.601 limited range. */
static void scl_load_csc(const struct ispscl *s, u32 unit)
{
	unsigned int i;

	scl_unit_rmw(s, unit, 0x20, 1, 0x0001);
	scl_unit_rmw(s, unit, 0x20, 0, 0x0100);
	scl_unit_rmw(s, unit, 0x20, 1, 0x8000);
	scl_unit_rmw(s, unit, 0x21, 0x80, 0x00ff);
	scl_unit_rmw(s, unit, 0x22, 0x10, 0xff00);
	scl_unit_rmw(s, unit, 0x23, 0x80, 0x00ff);
	scl_unit_rmw(s, unit, 0x23, 0x80, 0xff00);
	for (i = 0; i < ARRAY_SIZE(bt601_matrix); i++)
		scl_unit_rmw(s, unit, (u16)(0x24U + i), bt601_matrix[i], 0x3fff);
}

/* One axis of the scaler: bit 15 on with a 4.12 step, or off (1:1). */
static void scl_set_step(const struct ispscl *s, u32 unit, u16 reg, u32 in, u32 out)
{
	if (!in || in == out)
		scl_unit_rmw(s, unit, reg, 0, 0x8000);
	else
		reg_update(s, scl_bank(unit), scl_reg(unit, reg), 0x9fff,
			   (u16)(0x8000U | DIV_ROUND_UP(out << 12, in)));
}

static void scl_set_geometry(const struct ispscl *s, u32 unit,
			     const struct ispscl_yuv2b_cfg *cfg)
{
	/* The frame and crop registers load while 0x10[2:1] is low; 0x10[0] latches them. */
	scl_unit_rmw(s, unit, 0x10, 0, 0x0006);
	scl_unit_wr(s, unit, 0x11, (u16)cfg->input_w);
	scl_unit_wr(s, unit, 0x12, (u16)cfg->input_h);
	scl_unit_wr(s, unit, 0x13, (u16)cfg->crop_x);
	scl_unit_wr(s, unit, 0x14, (u16)cfg->crop_w);
	scl_unit_wr(s, unit, 0x15, (u16)cfg->crop_y);
	scl_unit_wr(s, unit, 0x16, (u16)cfg->crop_h);
	scl_unit_wr(s, unit, 0x17, (u16)cfg->input_w);
	scl_unit_wr(s, unit, 0x18, (u16)cfg->input_h);
	scl_unit_rmw(s, unit, 0x10, 1, 0x0001);

	scl_unit_wr(s, unit, 0x32, (u16)cfg->crop_w);
	scl_unit_wr(s, unit, 0x33, (u16)cfg->crop_h);
	scl_unit_wr(s, unit, 0x34, (u16)cfg->output_w);
	scl_unit_wr(s, unit, 0x35, (u16)cfg->output_h);
	scl_set_step(s, unit, 0x30, cfg->crop_w, cfg->output_w);
	scl_set_step(s, unit, 0x31, cfg->crop_h, cfg->output_h);
}

static void scl_settle(const struct ispscl *s, u32 unit,
		       const struct ispscl_yuv2b_cfg *cfg, bool on)
{
	if (on) {
		scl_switch(s, unit, true);
		scl_unit_rmw(s, unit, 0x01, cfg->swap_yc, 0x0004);
		if (cfg->bayer < ARRAY_SIZE(bayer_hw_code)) {
			scl_unit_rmw(s, unit, 0x02, bayer_hw_code[cfg->bayer], 0x0003);
			scl_unit_rmw(s, unit, 0x01, 2, 0x0003);
		}
		scl_set_geometry(s, unit, cfg);
	}
	scl_switch(s, unit, on);
}

/* ---- Hardware bring-up and IRQ handling ---- */

static void ispscl_enable_irqs(const struct ispscl *s)
{
	unsigned int g;

	for (g = 0; g < IRQ_GROUP_COUNT; g++)
		reg_wr(s, BANK_ISPSCL_IRQ, (u16)(g * 4U), irq_group_mask[g]);
	for (g = 0; g < IRQ_GROUP_COUNT; g++)
		reg_wr(s, BANK_ISPSCL_IRQ, (u16)(g * 4U + 2U), (u16)~irq_group_mask[g]);
}

/* Every unit off, line-halving off, CSC loaded, interrupts unmasked. */
static void ispscl_hw_reset_all(const struct ispscl *s)
{
	unsigned int u;

	reg_wr(s, BANK_ISP_YUV, 0x41, 0);
	for (u = 0; u < YUV2B_UNIT_COUNT; u++)
		yuv2b_switch(s, u, false);
	for (u = YUV2B_UNIT_COUNT; u < TOTAL_UNIT_COUNT; u++) {
		scl_load_csc(s, u);
		scl_switch(s, u, false);
	}
	reg_rmw(s, BANK_ISP_YUV, 0x42, 0x10, 0x00ff);
	reg_wr(s, BANK_ISP_TOP, 0x76, 0x5757);
	reg_wr(s, BANK_ISP_TOP, 0x77, 0x7a7a);
	ispscl_enable_irqs(s);
}

/* Pending, unmasked bits of interrupt group g (registers g*4 + 0..3: mask, force, clear, status). */
static u16 irq_group_status(const struct ispscl *s, unsigned int g)
{
	return reg_rd(s, BANK_ISPSCL_IRQ, (u16)(g * 4U + 3U)) &
	       ~reg_rd(s, BANK_ISPSCL_IRQ, (u16)(g * 4U));
}

static void irq_group_ack(const struct ispscl *s, unsigned int g, u16 bits)
{
	reg_update(s, BANK_ISPSCL_IRQ, (u16)(g * 4U + 2U), bits, bits);
	reg_update(s, BANK_ISPSCL_IRQ, (u16)(g * 4U + 1U), bits, 0);
}

static void count_bits(u32 *counters, u16 bits)
{
	for (; bits; bits &= bits - 1U)
		counters[__ffs(bits)]++;
}

/*
 * Groups 1, 5 and 6 hold the lines counted here: WDMA done, the four FIFO-full
 * lines, WDMA start. Groups 2..4 stay masked and are not touched.
 * Returns the done lines.
 */
static u16 ispscl_poll_irq(struct ispscl *s)
{
	u16 done = irq_group_status(s, 0);
	u16 full = irq_group_status(s, 4) & 0x000fU;
	u16 started = irq_group_status(s, 5);

	count_bits(s->wdma_done_cnt, done);
	count_bits(s->fifo_full_cnt, full);
	count_bits(s->wdma_start_cnt, started);
	irq_group_ack(s, 0, done);
	irq_group_ack(s, 4, full);
	irq_group_ack(s, 5, started);
	return done;
}

static irqreturn_t ispscl_hard_irq(int irq, void *cookie)
{
	u16 done;
	unsigned int bit;

	if (!ispscl_dev.opened)
		return IRQ_NONE;

	/* WDMA 0..3 report as ISRCB events 0..3, WDMA 4..15 as 0x28.. */
	for (done = ispscl_poll_irq(&ispscl_core); done; done &= done - 1U) {
		bit = __ffs(done);
		ISRCB_Proc(bit < 4 ? bit : (0x28U + bit - 4U));
	}
	return IRQ_HANDLED;
}

/* ---- Exported API ---- */

int DrvIspScl_Yuv2B_Settle(struct ispscl *scl, u32 unit,
			   const struct ispscl_yuv2b_cfg *cfg, int enable)
{
	struct ispscl *s = resolve_ctx(scl);

	if (!cfg || !s->riu || unit >= TOTAL_UNIT_COUNT)
		return -1;
	if (unit < YUV2B_UNIT_COUNT)
		yuv2b_settle(s, unit, cfg, enable != 0);
	else
		scl_settle(s, unit, cfg, enable != 0);
	return 0;
}
EXPORT_SYMBOL(DrvIspScl_Yuv2B_Settle);

int DrvIspScl_Yuv2B_Config(struct ispscl *scl, u32 unit,
			   const struct ispscl_yuv2b_cfg *cfg)
{
	struct ispscl *s = resolve_ctx(scl);

	if (!cfg || !s->riu || unit >= TOTAL_UNIT_COUNT)
		return -1;
	s->unit_cfg[unit] = *cfg;
	return 0;
}
EXPORT_SYMBOL(DrvIspScl_Yuv2B_Config);

int DrvIspScl_Yuv2B_Enable(struct ispscl *scl, u32 unit, u32 enable)
{
	struct ispscl *s = resolve_ctx(scl);

	if (!s->riu || unit >= TOTAL_UNIT_COUNT)
		return -1;
	if (!s->unit_cfg[unit].input_w || !s->unit_cfg[unit].input_h)
		return -1;
	return DrvIspScl_Yuv2B_Settle(s, unit, &s->unit_cfg[unit], enable != 0);
}
EXPORT_SYMBOL(DrvIspScl_Yuv2B_Enable);

int DrvIspScl_Yuv2B_H_DN(struct ispscl *scl, u32 pipe, int halve, u32 swap_yc)
{
	struct ispscl *s = resolve_ctx(scl);
	u16 halve_bit, swap_bit;

	if (!s->riu || pipe >= YUV2B_UNIT_COUNT)
		return -1;
	/* 1303.41: [7:0] halve the line of pipe n, [15:8] swap Y and C of pipe n. */
	halve_bit = (u16)BIT(pipe);
	swap_bit = (u16)BIT(pipe + 8U);
	reg_update(s, BANK_ISP_YUV, 0x41, halve_bit | swap_bit,
		   (halve ? halve_bit : 0) | (swap_yc ? swap_bit : 0));
	return 0;
}
EXPORT_SYMBOL(DrvIspScl_Yuv2B_H_DN);

int DrvIspScl_Yuv2B_H_DN_Status(struct ispscl *scl, u32 pipe)
{
	struct ispscl *s = resolve_ctx(scl);

	if (!s->riu || pipe >= YUV2B_UNIT_COUNT)
		return -1;
	return (reg_rd(s, BANK_ISP_YUV, 0x41) >> pipe) & 1U;
}
EXPORT_SYMBOL(DrvIspScl_Yuv2B_H_DN_Status);

int DrvIspScl_Yuv2B_SetRunningMode(struct ispscl *scl, u32 pipe, u32 frame_mode)
{
	struct ispscl *s = resolve_ctx(scl);

	if (!s->riu || pipe >= YUV2B_UNIT_COUNT)
		return -1;
	yuv2b_rmw(s, pipe, 0x02, (frame_mode == 1U) ? 0 : 6, 0x07f0);
	return 0;
}
EXPORT_SYMBOL(DrvIspScl_Yuv2B_SetRunningMode);

int DrvIspScl_YuvPipe_Settle(struct ispscl *scl, u32 width, u32 height, int enable)
{
	struct ispscl *s = resolve_ctx(scl);

	if (!s->riu)
		return -1;
	if (enable) {
		u32 clamped = min_t(u32, height, 0x1fffU);

		reg_rmw(s, BANK_ISP_TOP, 0x05, 1, 0x0004);
		reg_rmw(s, BANK_ISP_YUV, 0x24, (u16)(width - 1U), 0x1fff);
		reg_rmw(s, BANK_ISP_YUV, 0x25, (u16)(height - 1U), 0x1fff);
		reg_rmw(s, BANK_ISP_TOP, 0x1e, (u16)(clamped - 1U), 0x1fff);
		reg_rmw(s, BANK_ISP_TOP, 0x1f, (u16)(clamped - 1U), 0x1fff);
		reg_rmw(s, BANK_ISP_TOP, 0x03, 1, 0x0002);
		reg_rmw(s, BANK_ISP_TOP, 0x16, 0, 0x0010);
	} else {
		reg_rmw(s, BANK_ISP_TOP, 0x16, 1, 0x0010);
		reg_rmw(s, BANK_ISP_TOP, 0x03, 0, 0x0002);
		reg_rmw(s, BANK_ISP_TOP, 0x05, 0, 0x0004);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIspScl_YuvPipe_Settle);

void DrvIspScl_Isr(struct ispscl *scl)
{
	struct ispscl *s = resolve_ctx(scl);

	if (s->riu)
		ispscl_poll_irq(s);
}
EXPORT_SYMBOL(DrvIspScl_Isr);

/* ---- Character device, sysfs and platform driver ---- */

static ssize_t ispscl_fop_read(struct file *filp, char __user *buf,
			       size_t count, loff_t *pos)
{
	return 0;
}

/* Writes are taken and dropped: the node has no commands. */
static ssize_t ispscl_fop_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	return count;
}

static long ispscl_fop_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg)
{
	return (_IOC_TYPE(cmd) == 'L') ? 0 : -ENOTTY;
}

static const struct file_operations ispscl_dev_fops = {
	.owner = THIS_MODULE,
	.read = ispscl_fop_read,
	.write = ispscl_fop_write,
	.unlocked_ioctl = ispscl_fop_ioctl,
};

static ssize_t ispscl_ints_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	int pos = 0;
	unsigned int i;

	for (i = 0; i < 16; i++)
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "WDMA%u_DONE\t\t\t: %u\n",
				 i, ispscl_core.wdma_done_cnt[i]);
	for (i = 0; i < 16; i++)
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "WDMA%u_ST\t\t\t: %u\n",
				 i, ispscl_core.wdma_start_cnt[i]);
	for (i = 0; i < 4; i++)
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "FIFO%u_FULL\t\t\t: %u\n",
				 i, ispscl_core.fifo_full_cnt[i]);
	pos += scnprintf(buf + pos, PAGE_SIZE - pos, "\n");
	return pos;
}

static ssize_t ispscl_func_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "IspScl Func\n");
}

static ssize_t ispscl_func_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	return count;
}

static DEVICE_ATTR(ispscl_func, 0600, ispscl_func_show, ispscl_func_store);
static DEVICE_ATTR(ispscl_ints, 0444, ispscl_ints_show, NULL);

static struct miscdevice ispscl_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ispscl",
	.fops = &ispscl_dev_fops,
};

/* /dev/ispscl, then the class device ispscl0 with its two files and a link from the platform device. */
static int ispscl_plat_probe(struct platform_device *pdev)
{
	struct device *dev;
	int rc;

	ispscl_misc.parent = &pdev->dev;
	rc = misc_register(&ispscl_misc);
	if (rc)
		return rc;
	rc = alloc_chrdev_region(&ispscl_dev.sysfs_devt, 0, 1, "ispscl0");
	if (rc)
		goto out_misc;
	dev = device_create(msys_get_sysfs_class(), NULL, ispscl_dev.sysfs_devt,
			    NULL, "ispscl0");
	if (IS_ERR_OR_NULL(dev)) {
		rc = dev ? PTR_ERR(dev) : -ENOMEM;
		goto out_region;
	}
	rc = device_create_file(dev, &dev_attr_ispscl_func);
	if (rc)
		goto out_dev;
	rc = device_create_file(dev, &dev_attr_ispscl_ints);
	if (rc)
		goto out_func;
	rc = sysfs_create_link(&pdev->dev.kobj, &dev->kobj, "ispscl0");
	if (rc)
		goto out_ints;
	ispscl_dev.sysfs_dev = dev;
	ispscl_dev.irq = irq_of_parse_and_map(pdev->dev.of_node, 0);
	return 0;

out_ints:
	device_remove_file(dev, &dev_attr_ispscl_ints);
out_func:
	device_remove_file(dev, &dev_attr_ispscl_func);
out_dev:
	device_destroy(msys_get_sysfs_class(), ispscl_dev.sysfs_devt);
out_region:
	unregister_chrdev_region(ispscl_dev.sysfs_devt, 1);
out_misc:
	misc_deregister(&ispscl_misc);
	return rc;
}

static platform_remove_t ispscl_plat_remove(struct platform_device *pdev)
{
	sysfs_remove_link(&pdev->dev.kobj, "ispscl0");
	device_remove_file(ispscl_dev.sysfs_dev, &dev_attr_ispscl_ints);
	device_remove_file(ispscl_dev.sysfs_dev, &dev_attr_ispscl_func);
	device_destroy(msys_get_sysfs_class(), ispscl_dev.sysfs_devt);
	unregister_chrdev_region(ispscl_dev.sysfs_devt, 1);
	misc_deregister(&ispscl_misc);
	ispscl_dev.sysfs_dev = NULL;
	return PLATFORM_REMOVED;
}

static int ispscl_plat_suspend(struct platform_device *pdev, pm_message_t state)
{
	return 0;
}

/* The block loses its registers in suspend: load them again. */
static int ispscl_plat_resume(struct platform_device *pdev)
{
	if (ispscl_core.riu)
		ispscl_hw_reset_all(&ispscl_core);
	return 0;
}

static const struct of_device_id ispscl_of_match[] = {
	{ .compatible = "sstar,ispscl" },
	{ }
};

static struct platform_driver ispscl_plat_driver = {
	.probe = ispscl_plat_probe,
	.remove = ispscl_plat_remove,
	.suspend = ispscl_plat_suspend,
	.resume = ispscl_plat_resume,
	.driver = {
		.name = "sstar-ispscl",
		.of_match_table = ispscl_of_match,
	},
};

/* Kept non-static so standalone harness tests can attach the IRQ after probe. */
void IspScl_RegisterIsr(unsigned int irq)
{
	int rc;

	rc = request_threaded_irq(irq, ispscl_hard_irq, NULL, 0,
				  "IspScl Interrupt", NULL);
	if (rc == 0) {
		ispscl_dev.irq = irq;
		ispscl_dev.irq_bound = true;
		irq_set_affinity_hint(irq, cpu_online_mask);
	}
}

int IspScl_Driver_Init(void)
{
	int rc;

	rc = platform_driver_register(&ispscl_plat_driver);
	if (rc)
		return rc;

	if (!ispscl_dev.opened) {
		memset(&ispscl_core, 0, sizeof(ispscl_core));
		if (!riu_ensure_mapped())
			return -ENOMEM;
		ispscl_hw_reset_all(&ispscl_core);
		ispscl_dev.opened = true;
	}
	if (ispscl_dev.irq && !ispscl_dev.irq_bound)
		IspScl_RegisterIsr(ispscl_dev.irq);
	return 0;
}

void IspScl_Driver_Exit(void)
{
	if (ispscl_dev.irq_bound) {
		free_irq(ispscl_dev.irq, NULL);
		ispscl_dev.irq_bound = false;
	}
	platform_driver_unregister(&ispscl_plat_driver);
	if (ispscl_core.riu) {
		iounmap(ispscl_core.riu);
		ispscl_core.riu = NULL;
	}
	ispscl_dev.opened = false;
}
