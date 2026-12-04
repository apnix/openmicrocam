// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Debug procfs interface (/proc/divp/{dbglvl,info,forceDipr,ddaOutSize,clkRateEn})
 * for the DIVP block on the YIZHAN 4K microscope camera (SigmaStar SSC8836).
 *
 * Specification: docs/firmware/components/mhal-core.md §8.7.
 */
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#include <mhal/core.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>
#include "divp_internal.h"

#define DIP_PROC_RULE \
	"--------------------------------------------------------------------------------\n"

static struct proc_dir_entry *dip_proc_root;

static const char *const dip_fmt_names[DIP_FMT_COUNT] = {
	[DIP_FMT_NONE]      = "UNKNOWN",
	[DIP_FMT_YUYV]      = "YUYV",
	[DIP_FMT_YVYU]      = "YVYU",
	[DIP_FMT_UYVY]      = "UYVY",
	[DIP_FMT_VYUY]      = "VYUY",
	[DIP_FMT_RGB565]    = "RGB565",
	[DIP_FMT_ARGB8888]  = "ARGB8888",
	[DIP_FMT_ABGR8888]  = "ABGR8888",
	[DIP_FMT_NV12]      = "YUV420SP",
	[DIP_FMT_NV21]      = "YVU420SP",
	[DIP_FMT_TILED420]  = "TILE",
};

static const char *dip_fmt_str(u32 fmt)
{
	return dip_fmt_names[fmt < DIP_FMT_COUNT ? fmt : DIP_FMT_NONE];
}

/* ---- seq_file show helpers ---- */

static int dip_show_dbglvl(struct seq_file *m, void *v)
{
	seq_printf(m, "0: disbale, 1: message 1, 2: register, 7: all\n"
		      "dbglvl = 0x%04x\n", dip_dbg_mask);
	return 0;
}

static int dip_show_force_dipr(struct seq_file *m, void *v)
{
	seq_printf(m, "0: normal, 1: Force Dipr\n"
		      "forceDipr = 0x%04x\n", dip_force_dipr);
	return 0;
}

static int dip_show_dda_out(struct seq_file *m, void *v)
{
	seq_printf(m, "Set DDA output size (default=0)\n"
		      "echo [width] [height]\n"
		      "Current: %d x %d\n",
		   dip_dda_override_w, dip_dda_override_h);
	return 0;
}

static int dip_show_clk_rate_en(struct seq_file *m, void *v)
{
	seq_printf(m, "0: disable, 1: enable\n"
		      "gbClkRateEn = 0x%04x\n", dip_clk_rate_en);
	return 0;
}

static void dip_info_device(struct seq_file *m)
{
	/* UpdateHvsp: the filter tables are loaded at Init only, so it stays 0 */
	seq_puts(m, DIP_PROC_RULE
		    "       FinalChnId Init UpdateHvsp ClearIsrCnt \n");
	seq_printf(m, "       %-10u %-4u %-10u %-11u \n",
		   dip_eng.last_chan, dip_eng.inited, 0U, dip_eng.isr_clears);
}

static void dip_info_channels(struct seq_file *m)
{
	u32 i;

	seq_puts(m, DIP_PROC_RULE
		    "       ChnId Cmdq IrqEn RotEn RotType InputSrc Mirror Flip FrameCnt \n");
	for (i = 0; i < DIP_CHAN_LIMIT; i++) {
		const struct dip_job *s = &dip_chans[i].job;

		if (!dip_chans[i].open)
			continue;
		seq_printf(m, "       %-5u %-4s %-5u %-5u %-7u %-8u %-6u %-4u %-8u \n",
			   i, s->cmdq ? "Y" : "N", s->irq, s->rot90,
			   s->set.rotate, s->set.source, s->set.mirror, s->set.flip,
			   dip_chans[i].frames);
	}
}

static void dip_info_buffers(struct seq_file *m)
{
	u32 i;

	seq_puts(m, DIP_PROC_RULE
		    "       ChnId Width Height Stride Format     YAddr    UAddr    VAddr    \n");
	for (i = 0; i < DIP_CHAN_LIMIT; i++) {
		const struct dip_job *s = &dip_chans[i].job;

		if (!dip_chans[i].open)
			continue;
		seq_printf(m, "Input  %-5u %-5u %-6u %-6u %-10s %08x %08x %08x\n"
			      "Output %-5u %-5u %-6u %-6u %-10s %08x %08x %08x\n",
			   i, s->src.width, s->src.height, s->src.pitch,
			   dip_fmt_str(s->src.fmt),
			   s->src.addr[0], s->src.addr[1], s->src.addr[2],
			   i, s->dst.width, s->dst.height, s->dst.pitch,
			   dip_fmt_str(s->dst.fmt),
			   s->dst.addr[0], s->dst.addr[1], s->dst.addr[2]);
	}
}

static void dip_info_crop(struct seq_file *m)
{
	u32 i;

	seq_puts(m, DIP_PROC_RULE
		    "       ChnId CropEn CropX CropY CropW CropH \n");
	for (i = 0; i < DIP_CHAN_LIMIT; i++) {
		const struct dip_job *s = &dip_chans[i].job;

		if (!dip_chans[i].open)
			continue;
		seq_printf(m, "       %-5u %-6u %-5u %-5u %-5u %-5u \n",
			   i, s->crop_on, s->crop.x, s->crop.y,
			   s->crop.w, s->crop.h);
	}
}

static void dip_info_scaler(struct seq_file *m, const char *name, u32 chan,
			    const struct dip_scaler *sc)
{
	/* the sizes in 5-wide columns with nothing between: a 5-digit size runs into the next */
	seq_printf(m, "%s   %-5u %-2u %08llx %-2u %08llx %-5d%-5d%-5d%-5d\n",
		   name, chan, sc->h_on, sc->h_step, sc->v_on, sc->v_step,
		   sc->in_w, sc->in_h, sc->out_w, sc->out_h);
}

static void dip_info_scaling(struct seq_file *m)
{
	u32 i;

	seq_puts(m, DIP_PROC_RULE
		    "       ChnId bH HRatio   bV VRatio   InW  InH  OutW OutH \n");
	for (i = 0; i < DIP_CHAN_LIMIT; i++) {
		const struct dip_job *s = &dip_chans[i].job;

		if (!dip_chans[i].open)
			continue;
		dip_info_scaler(m, "DDA ", i, &s->dda);
		dip_info_scaler(m, "HVSP", i, &s->hvsp);
	}
}

static void dip_info_filter(struct seq_file *m)
{
	u32 i;

	seq_puts(m, DIP_PROC_RULE
		    "       ChnId RatioThd LbMode YHoMd CHoMd YVeMd CVeMd \n");
	for (i = 0; i < DIP_CHAN_LIMIT; i++) {
		const struct dip_job *s = &dip_chans[i].job;

		if (!dip_chans[i].open)
			continue;
		seq_printf(m, "       %-5u %08x %-6u %-5u %-5u %-5u %-5u \n",
			   i, s->filt.luma_limit, s->filt.wide,
			   s->filt.h_luma, s->filt.h_chroma,
			   s->filt.v_luma, s->filt.v_chroma);
	}
	seq_puts(m, DIP_PROC_RULE);
}

static int dip_show_info(struct seq_file *m, void *v)
{
	dip_info_device(m);
	dip_info_channels(m);
	dip_info_buffers(m);
	dip_info_crop(m);
	dip_info_scaling(m);
	dip_info_filter(m);
	return 0;
}

/* ---- proc write handlers ---- */

/* Room for any command a writer means: two 32-bit numbers in hex with spaces. */
#define DIP_PROC_INPUT	32

static ssize_t dip_parse_single_long(const char __user *ubuf, size_t count,
				     long *val_out)
{
	char kbuf[DIP_PROC_INPUT];

	if (!count)
		return 0;
	/* A command is taken whole or refused, never cut. */
	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	if (sscanf(kbuf, "%li", val_out) != 1) {
		pr_err("mhal-divp: bad numeric input '%s'\n", kbuf);
		return -EINVAL;
	}
	return (ssize_t)count;
}

static ssize_t dip_write_dbglvl(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	long val = 0;
	ssize_t n = dip_parse_single_long(ubuf, count, &val);

	if (n > 0)
		dip_dbg_mask = (u32)val;
	return n;
}

static ssize_t dip_write_force_dipr(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	long val = 0;
	ssize_t n = dip_parse_single_long(ubuf, count, &val);

	if (n > 0) {
		dip_force_dipr = (u8)val;
		if (dip_force_dipr)
			dip_hw_force_dipr();
	}
	return n;
}

static ssize_t dip_write_clk_rate_en(struct file *file, const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	long val = 0;
	ssize_t n = dip_parse_single_long(ubuf, count, &val);

	if (n > 0)
		dip_clk_rate_en = (u8)val;
	return n;
}

static ssize_t dip_write_dda_out(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	char kbuf[DIP_PROC_INPUT];
	long w = 0, h = 0;

	if (!count)
		return 0;
	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	if (sscanf(kbuf, "%li %li", &w, &h) != 2) {
		pr_err("mhal-divp: bad ddaOutSize input '%s'\n", kbuf);
		return -EINVAL;
	}
	dip_dda_override_w = (u32)w;
	dip_dda_override_h = (u32)h;
	return (ssize_t)count;
}

/* ---- open wrappers & file_operations tables ---- */

static int dip_open_dbglvl(struct inode *inode, struct file *file)
{
	return single_open(file, dip_show_dbglvl, NULL);
}

static int dip_open_info(struct inode *inode, struct file *file)
{
	return single_open(file, dip_show_info, NULL);
}

static int dip_open_force_dipr(struct inode *inode, struct file *file)
{
	return single_open(file, dip_show_force_dipr, NULL);
}

static int dip_open_dda_out(struct inode *inode, struct file *file)
{
	return single_open(file, dip_show_dda_out, NULL);
}

static int dip_open_clk_rate_en(struct inode *inode, struct file *file)
{
	return single_open(file, dip_show_clk_rate_en, NULL);
}

static const struct proc_ops dip_fops_dbglvl =
	PROC_OPS(dip_open_dbglvl, seq_read, dip_write_dbglvl, seq_lseek, single_release);

static const struct proc_ops dip_fops_info = PROC_OPS(dip_open_info, seq_read, NULL, seq_lseek, single_release);

static const struct proc_ops dip_fops_force_dipr =
	PROC_OPS(dip_open_force_dipr, seq_read, dip_write_force_dipr, seq_lseek, single_release);

static const struct proc_ops dip_fops_dda_out =
	PROC_OPS(dip_open_dda_out, seq_read, dip_write_dda_out, seq_lseek, single_release);

static const struct proc_ops dip_fops_clk_rate_en =
	PROC_OPS(dip_open_clk_rate_en, seq_read, dip_write_clk_rate_en, seq_lseek, single_release);

struct dip_proc_entry_spec {
	const char *name;
	umode_t mode;
	const struct proc_ops *fops;
};

static const struct dip_proc_entry_spec dip_proc_entries[] = {
	{ "clkRateEn",  0644, &dip_fops_clk_rate_en },
	{ "ddaOutSize", 0644, &dip_fops_dda_out },
	{ "dbglvl",     0644, &dip_fops_dbglvl },
	{ "forceDipr",  0644, &dip_fops_force_dipr },
	{ "info",       0444, &dip_fops_info },
};

static void dip_proc_remove_files(size_t n)
{
	while (n--)
		remove_proc_entry(dip_proc_entries[n].name, dip_proc_root);
}

void DRV_DIVP_PROC_Init(void)
{
	size_t i;

	if (dip_proc_root)
		return;

	pr_info("mhal-divp: proc init\n");
	dip_proc_root = proc_mkdir("divp", NULL);
	if (!dip_proc_root)
		return;

	/* All files or none; after a failure the directory stays and the next Init makes another. */
	for (i = 0; i < ARRAY_SIZE(dip_proc_entries); i++) {
		if (!proc_create_data(dip_proc_entries[i].name,
				      dip_proc_entries[i].mode, dip_proc_root,
				      dip_proc_entries[i].fops, NULL)) {
			pr_err("mhal-divp: /proc/divp/%s not created\n",
			       dip_proc_entries[i].name);
			dip_proc_remove_files(i);
			dip_proc_root = NULL;
			return;
		}
	}
}
EXPORT_SYMBOL(DRV_DIVP_PROC_Init);

void DRV_DIVP_PROC_DeInit(void)
{
	if (!dip_proc_root)
		return;

	pr_info("mhal-divp: proc deinit\n");
	dip_proc_remove_files(ARRAY_SIZE(dip_proc_entries));
	remove_proc_entry("divp", NULL);
	dip_proc_root = NULL;
}
EXPORT_SYMBOL(DRV_DIVP_PROC_DeInit);
