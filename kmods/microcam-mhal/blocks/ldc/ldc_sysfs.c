// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Character device (/dev/ldc), sysfs attributes (/sys/class/mstar/ldc/), and
 * file-size helper for the Mercury6 LDC block.
 */
#include <linux/err.h>
#include <linux/export.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <microcam_linux.h>

#include "ldc_priv.h"

#define LDC_SRAM_ADDR_COUNT	336U
#define LDC_SRAM_DUMP_PATH	"/mnt/sram_dump"

/* ---- Sysfs input parser (first space-delimited decimal token) ---- */

/*
 * The text is split at spaces and its last field loses its last character (the newline echo adds);
 * the first field is then read in base 10 as the platform's strtol wrapper reads it: one leading
 * '-' negates, digits follow, anything else ends the number.
 */
static long ldc_parse_dec_token(const char *buf, size_t count)
{
	unsigned long acc = 0UL;
	size_t len, end, i = 0U;
	bool neg;

	if (!buf || count == 0U)
		return 0L;

	len = strnlen(buf, count);
	for (end = 0U; end < len && buf[end] != ' '; end++)
		;
	if (end == len && len > 0U)
		end--;

	neg = (end > 0U && buf[0] == '-');
	if (neg)
		i = 1U;
	for (; i < end && buf[i] >= '0' && buf[i] <= '9'; i++)
		acc = acc * 10UL + (unsigned long)(buf[i] - '0');
	return neg ? -(long)acc : (long)acc;
}

static struct ldc_inst *ldc_selected_inst(void)
{
	struct ldc_dev *dev = ldc_ctx.active_dev;
	u32 idx = ldc_ctx.kmod.selected_inst;

	if (!dev || idx >= LDC_MAX_INST)
		return NULL;
	return dev->slots[idx];
}

/* ---- Sysfs attributes (/sys/class/mstar/ldc/) ---- */

static ssize_t ldc_sysfs_clk_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE,
			 "Current LDC clock [%d] Hz, Enable [%d]\n",
			 (int)ldc_ctx.clk.cur_rate,
			 (int)ldc_ctx.clk.enabled);
}

static ssize_t ldc_sysfs_clk_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	long rate = ldc_parse_dec_token(buf, count);

	if (rate == 0L) {
		ldc_clk_gate_off(true);
	} else {
		mhal_param_ldc_clk_rate = (int)rate;
		ldc_clk_apply_rate((u32)rate, true);
	}
	return count;
}

static ssize_t ldc_sysfs_work_div_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "LDC work clock div [%d]\n",
			 mhal_param_ldc_work_clk_div);
}

static ssize_t ldc_sysfs_work_div_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	int div = (int)ldc_parse_dec_token(buf, count);

	mhal_param_ldc_work_clk_div = div;
	ldc_hw_set_work_div(div);
	return count;
}

static ssize_t ldc_sysfs_idle_div_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "LDC idle clock div [%d]\n",
			 mhal_param_ldc_idle_clk_div);
}

static ssize_t ldc_sysfs_idle_div_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	int div = (int)ldc_parse_dec_token(buf, count);

	mhal_param_ldc_idle_clk_div = div;
	ldc_hw_set_idle_div(div);
	return count;
}

static ssize_t ldc_sysfs_tbl_info_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct ldc_inst *inst = ldc_selected_inst();

	if (!inst)
		return 0;

	return scnprintf(buf, PAGE_SIZE,
			 "Inst Table Info\n"
			 "==============\n"
			 "InFmt  (0:NV12, 1:I420)                       [%d]\n"
			 "FbMode (0:2048, 1:1024, 2:512, 3:256, 4:128)  [%d]\n"
			 "MaskEn     [%d]\n"
			 "OutFmt (0:NV12, 1:I420, 2:422Pack, 3:422Semi, 4:422Planar, 5:ARGB8888, 6:BGRA8888) [%d]\n"
			 "HMirrorEn  [%d]\n"
			 "VFlipEn    [%d]\n",
			 (int)inst->in_fmt,
			 (int)inst->fb_mode,
			 (int)inst->mask_en,
			 (int)inst->out_fmt,
			 (int)inst->h_mirror,
			 (int)inst->v_flip);
}

static ssize_t ldc_sysfs_inst_sel_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	ldc_ctx.kmod.selected_inst = (u32)ldc_parse_dec_token(buf, count);
	return count;
}

static ssize_t ldc_sysfs_stat_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct ldc_inst *inst = ldc_selected_inst();

	if (!inst)
		return 0;

	return scnprintf(buf, PAGE_SIZE,
			 "Inst Statistic\n"
			 "==================\n"
			 "Index         [%d]\n"
			 "State         [%d]\n"
			 "CmdLen        [%d]\n"
			 "CurViewBlkCnt [%d]\n"
			 "TotalBlkCnt   [%d]\n"
			 "PreMiFrmInCnt [%d]\n"
			 "FrmInCnt      [%d]\n"
			 "FrmDoneCnt    [%d]\n"
			 "BlkDoneCnt    [%d]\n"
			 "BlkErrCnt     [%d]\n"
			 "IsrDoneCnt    [%d]\n"
			 "IsrErrCnt     [%d]\n"
			 "BlkFence      [%d]\n",
			 (int)inst->id,
			 0,	/* the instance is never seen busy here */
			 (int)inst->cmdq_len,
			 (int)inst->cur_view_blks,
			 (int)inst->total_blks,
			 (int)inst->prev_mi_fence,
			 (int)inst->frm_in_cnt,
			 (int)inst->frm_done_cnt,
			 (int)inst->blk_done_cnt,
			 (int)inst->blk_err_cnt,
			 (int)inst->isr_done_cnt,
			 (int)inst->isr_err_cnt,
			 (int)inst->blk_fence);
}

static ssize_t ldc_sysfs_retrig_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	int pos = 0;
	u32 i;

	pos += scnprintf(buf + pos, PAGE_SIZE - pos,
			 "Re-Trigger Statistic\n"
			 "====================\n");
	for (i = 0; i < LDC_RETRIG_SLOTS; i++) {
		if (ldc_ctx.retrig_cnt[i] == 0U)
			continue;
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "Blk [%d] Cnt [%d]\n",
				 (int)i, (int)ldc_ctx.retrig_cnt[i]);
	}
	return pos;
}

static ssize_t ldc_sysfs_noop_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	return count;
}

static void ldc_write_line(struct file *fp, loff_t *pos, const char *s)
{
	kernel_write(fp, s, strlen(s), pos);
}

static ssize_t ldc_sysfs_sram_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct file *fp;
	loff_t pos = 0;
	u16 bf0 = 0U, bf1 = 0U;
	u16 addr;
	int sel;
	char line[64];

	fp = filp_open(LDC_SRAM_DUMP_PATH, O_WRONLY | O_CREAT, 0644);
	if (IS_ERR(fp))
		return PTR_ERR(fp);
	ldc_hw_read_block_fences(&bf0, &bf1);

	snprintf(line, sizeof(line), "Dump Block Idx [%d][%d]\r\n", bf0, bf1);
	ldc_write_line(fp, &pos, line);
	ldc_write_line(fp, &pos, "=========================\r\n");
	ldc_write_line(fp, &pos, "Selec\tIndex\tData0\tData1\r\n");

	for (addr = 0U; addr < LDC_SRAM_ADDR_COUNT; addr++) {
		for (sel = 3; sel >= 0; sel--) {
			u32 word = ldc_hw_read_sram((u8)sel, addr);

			snprintf(line, sizeof(line),
				 "[%04d]\t[%04d]\t[%04x]\t[%04x]\r\n",
				 sel, (int)addr, (unsigned int)(word & 0xFFFFU),
				 (unsigned int)(word >> 16));
			ldc_write_line(fp, &pos, line);
		}
	}

	filp_close(fp, NULL);
	return 0;
}

static ssize_t ldc_sysfs_dbg_bus_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	u16 vals[4] = { 0 };

	ldc_hw_probe_dbg_bus(vals);
	return scnprintf(buf, PAGE_SIZE,
			 "Dump Debug Bus\n"
			 "Data [%x][%x][%x][%x]\n",
			 (unsigned int)vals[0], (unsigned int)vals[1],
			 (unsigned int)vals[2], (unsigned int)vals[3]);
}

static struct device_attribute ldc_attr_clk =
	__ATTR(clk, 0644, ldc_sysfs_clk_show, ldc_sysfs_clk_store);
static struct device_attribute ldc_attr_work_div =
	__ATTR(work_clk_div, 0644, ldc_sysfs_work_div_show,
	       ldc_sysfs_work_div_store);
static struct device_attribute ldc_attr_idle_div =
	__ATTR(idle_clk_div, 0644, ldc_sysfs_idle_div_show,
	       ldc_sysfs_idle_div_store);
static struct device_attribute ldc_attr_tbl_info =
	__ATTR(inst_table_info, 0644, ldc_sysfs_tbl_info_show,
	       ldc_sysfs_inst_sel_store);
static struct device_attribute ldc_attr_stat =
	__ATTR(inst_statistic, 0644, ldc_sysfs_stat_show,
	       ldc_sysfs_inst_sel_store);
static struct device_attribute ldc_attr_retrig =
	__ATTR(retrig_statistic, 0644, ldc_sysfs_retrig_show,
	       ldc_sysfs_noop_store);
static struct device_attribute ldc_attr_sram =
	__ATTR(dump_sram, 0644, ldc_sysfs_sram_show, ldc_sysfs_noop_store);
static struct device_attribute ldc_attr_dbg_bus =
	__ATTR(dump_dbg_bus, 0644, ldc_sysfs_dbg_bus_show,
	       ldc_sysfs_noop_store);

/* By name. */
static struct device_attribute *const ldc_attr_list[] = {
	&ldc_attr_clk,
	&ldc_attr_dbg_bus,
	&ldc_attr_sram,
	&ldc_attr_idle_div,
	&ldc_attr_stat,
	&ldc_attr_tbl_info,
	&ldc_attr_retrig,
	&ldc_attr_work_div,
};

static const struct file_operations ldc_chr_fops = {};

/* ---- Exported kernel-module lifecycle hooks & file-size helper ---- */

/*
 * The first user registers /dev/ldc and its attributes; a later user is only counted.  A registration
 * that fails takes back what stood before it, leaves no user counted and is the answer.
 */
int DRV_LDC_Init_KernelModule(void)
{
	struct ldc_kmod_state *km = &ldc_ctx.kmod;
	struct device *dev;
	size_t i;
	int rc;

	if (atomic_inc_return(&km->refs) > 1)
		return 0;

	rc = alloc_chrdev_region(&km->devt, 0, 1, "ldc");
	if (rc < 0) {
		pr_err("mhal-ldc: chrdev region allocation failed\n");
		goto err_ref;
	}

	cdev_init(&km->cdev, &ldc_chr_fops);
	rc = cdev_add(&km->cdev, km->devt, 1);
	if (rc < 0) {
		pr_err("mhal-ldc: cdev registration failed\n");
		goto err_region;
	}

	km->cls = msys_get_sysfs_class();
	dev = device_create(km->cls, NULL, km->devt, NULL, "ldc");
	if (IS_ERR(dev)) {
		pr_err("mhal-ldc: sysfs device creation failed\n");
		rc = PTR_ERR(dev);
		goto err_cdev;
	}
	km->dev = dev;

	for (i = 0; i < ARRAY_SIZE(ldc_attr_list); i++) {
		rc = device_create_file(km->dev, ldc_attr_list[i]);
		if (rc < 0) {
			pr_err("mhal-ldc: sysfs attribute creation failed\n");
			goto err_files;
		}
	}

	return 0;

err_files:
	while (i--)
		device_remove_file(km->dev, ldc_attr_list[i]);
	device_destroy(km->cls, km->devt);
	km->dev = NULL;
err_cdev:
	km->cls = NULL;
	cdev_del(&km->cdev);
err_region:
	unregister_chrdev_region(km->devt, 1);
err_ref:
	atomic_set(&km->refs, 0);
	return rc;
}
EXPORT_SYMBOL(DRV_LDC_Init_KernelModule);

/*
 * The last user takes everything down and forgets the clock asked for at load; a call with no user
 * left does nothing.
 */
int DRV_LDC_DeInit_KernelModule(void)
{
	struct ldc_kmod_state *km = &ldc_ctx.kmod;
	size_t i;

	if (atomic_read(&km->refs) == 0)
		return 0;
	if (!atomic_dec_and_test(&km->refs))
		return 0;

	for (i = 0; i < ARRAY_SIZE(ldc_attr_list); i++)
		device_remove_file(km->dev, ldc_attr_list[i]);
	device_destroy(km->cls, km->devt);
	cdev_del(&km->cdev);
	unregister_chrdev_region(km->devt, 1);
	km->cls = NULL;
	km->dev = NULL;
	mhal_param_ldc_clk_rate = 0;
	mhal_param_ldc_clk_idx = -1;
	return 0;
}
EXPORT_SYMBOL(DRV_LDC_DeInit_KernelModule);

/* The bytes from the file's position to its end; 0 for no file or a size an int does not hold. */
int DRV_LDC_GetFileSize(struct file *fp)
{
	loff_t cur;
	loff_t end;

	if (IS_ERR_OR_NULL(fp))
		return 0;
	cur = vfs_llseek(fp, 0, SEEK_CUR);
	if (cur < (loff_t)INT_MIN || cur > (loff_t)INT_MAX)
		return 0;

	end = vfs_llseek(fp, 0, SEEK_END);
	vfs_llseek(fp, cur, SEEK_SET);
	if (end < (loff_t)INT_MIN || end > (loff_t)INT_MAX)
		return 0;

	return (int)(end - cur);
}
EXPORT_SYMBOL(DRV_LDC_GetFileSize);
