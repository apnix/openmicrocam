// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Debug procfs interface (/proc/mrgn/{dbglv,gop,osd,cover}) for the RGN
 * mhal block on the YIZHAN 4K microscope camera (SigmaStar SSC8836).
 *
 * Specification: docs/firmware/components/rgn-gop.md §4.10.
 */
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <mhal/core.h>
#include <mhal/params.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>
#include "rgn_priv.h"

/* csc <gop> <type> <10 coefficients> */
#define RGN_CSC_ARGS 13

#define PROC_BANNER "=====================RGN Info=====================\n"

static struct proc_dir_entry *rgn_proc_root;
static bool rgn_proc_ready;
static u8 rgn_dbg_mask;		/* /proc/mrgn/dbglv */

static const char *const osd_labels[RGN_OSD_COUNT] = {
	"Port0", "Port1", "Port2", "Port3",
	"DIP",   "LDC",   "Port4", "Port5",
	"CUR0",  "UI0",   "CUR1",  "UI1",
};

static const char *const cover_labels[RGN_COVER_COUNT] = {
	"Port0", "Port1", "Port2", "Port3",
	"Port4", "Port5", "DIVP",
};

static const char *const fmt_labels[RGN_FMT_COUNT] = {
	[RGN_FMT_ARGB1555] = "ARGB1555",
	[RGN_FMT_ARGB4444] = "ARGB4444",
	[RGN_FMT_I2]       = "I2",
	[RGN_FMT_I4]       = "I4",
	[RGN_FMT_I8]       = "I8",
	[RGN_FMT_RGB565]   = "RGB565",
	[RGN_FMT_ARGB8888] = "ARGB8888",
	[RGN_FMT_UV8Y8]    = "UV8Y8",
};

static const char *gop_owner_label(u32 hw_gop)
{
	u32 i;

	for (i = 0; i < RGN_OSD_COUNT; i++) {
		if (rgn_route_get_hw_gop(i) == hw_gop)
			return osd_labels[i];
	}
	return "UNKNOWN";
}

static const char *pixfmt_label(u8 fmt)
{
	if (fmt < RGN_FMT_COUNT)
		return fmt_labels[fmt];
	return "UNKNOWN";
}

/* ---- seq_file show callbacks ---- */

static int proc_dbglv_show(struct seq_file *m, void *v)
{
	seq_puts(m, PROC_BANNER);
	seq_printf(m, "dbglv=%hhx\n", rgn_dbg_mask);
	seq_puts(m, PROC_BANNER);
	return 0;
}

static int proc_osd_show(struct seq_file *m, void *v)
{
	u32 i;

	seq_puts(m, PROC_BANNER);
	seq_printf(m, "%-7s%-4s%-7s%-8s\n", "OSDId", "En", "bUsed", "BindId");
	for (i = 0; i < RGN_OSD_COUNT; i++) {
		u32 hw = rgn_route_get_hw_gop(i);
		char id_buf[2];
		const char *bind_str;
		int used = (mhal_param_rgn_gop_osd_flag & BIT(i)) ? 1 : 0;

		if (hw < RGN_GOP_HW_COUNT) {
			id_buf[0] = (char)('0' + hw);
			id_buf[1] = '\0';
			bind_str = id_buf;
		} else {
			bind_str = "UNBIND";
		}

		seq_printf(m, "%-7s%-4d%-7d%-8s\n", osd_labels[i],
			   (int)rgn_osd_get_enabled(i), used, bind_str);
	}
	seq_puts(m, PROC_BANNER);
	return 0;
}

static void render_cover_layers(struct seq_file *m,
				const struct rgn_cover_state *st)
{
	u32 layer;

	for (layer = 0; layer < RGN_COVER_LAYERS; layer++) {
		const struct rgn_cover_layer *lv = &st->layers[layer];

		if (!lv->enabled)
			continue;
		seq_printf(m, "%-8d%-6d%-6d%-6d%-6d0x%-4x0x%-4x0x%-4x\n",
			   layer, lv->win.x, lv->win.y,
			   lv->win.w, lv->win.h,
			   lv->c0, lv->c1, lv->c2);
	}
}

static void render_cover_slot(struct seq_file *m, u32 slot)
{
	const struct rgn_cover_state *st = rgn_cover_get_state(slot);

	seq_printf(m, "----------------------COVER_%s----------------------\n",
		   cover_labels[slot]);
	seq_printf(m, "%-8s%-6s%-6s%-6s%-6s%-6s%-6s%-6s\n",
		   "BwinId", "X", "Y", "W", "H", "R", "G", "B");
	if (st)
		render_cover_layers(m, st);
}

static int proc_cover_show(struct seq_file *m, void *v)
{
	u32 slot;

	seq_puts(m, PROC_BANNER);
	for (slot = 0; slot < RGN_COVER_COUNT; slot++)
		render_cover_slot(m, slot);
	seq_puts(m, PROC_BANNER);
	return 0;
}

static void render_gop_gwins(struct seq_file *m, const struct rgn_gop_state *st)
{
	u32 g;

	seq_printf(m, "\n%-8s%-9s%-6s%-12s%-6s%-6s%-6s%-6s%-6s%-6s%-6s%-6s%-6s\n",
		   "GwinId", "Fmt", "MemH", "MemAddr", "XOft",
		   "X", "Y", "W", "H",
		   "AType", "CVal", "AVal0", "AVal1");
	for (g = 0; g < RGN_GOP_MAX_GWINS; g++) {
		const struct rgn_gwin_state *gw = &st->gwins[g];

		if (!gw->enabled)
			continue;
		seq_printf(m, "%-8d%-9s%-6d0x%-10x%-6d%-6d%-6d%-6d%-6d%-6d0x%-4x0x%-4x0x%-4x\n",
			   g, pixfmt_label(gw->pixfmt),
			   gw->pitch, gw->base_addr, gw->xoff,
			   gw->win.x, gw->win.y, gw->win.w, gw->win.h,
			   gw->alpha_mode,
			   gw->const_alpha, gw->const_alpha,
			   gw->argb1555_a1);
	}
}

static void render_gop_slot(struct seq_file *m, u32 hw)
{
	const struct rgn_gop_state *st = rgn_gop_get_state(hw);

	seq_printf(m, "----------------------GOP_%d----------------------\n", hw);
	seq_puts(m, "BindID  CKeyEn  R     G     B     SrcX  SrcY  SrcW  SrcH  DstX  DstY  DstW  DstH  \n");
	if (!st)
		return;

	seq_printf(m, "%-8s%-8d0x%-4x0x%-4x0x%-4x%-6d%-6d%-6d%-6d%-6d%-6d%-6d%-6d\n",
		   gop_owner_label(hw), st->ck_en,
		   st->ck_r, st->ck_g, st->ck_b,
		   st->src_win.x, st->src_win.y,
		   st->src_win.w, st->src_win.h,
		   st->dst_win.x, st->dst_win.y,
		   st->dst_win.w, st->dst_win.h);
	render_gop_gwins(m, st);
}

static int proc_gop_show(struct seq_file *m, void *v)
{
	u32 hw;

	seq_puts(m, PROC_BANNER);
	for (hw = 0; hw < RGN_GOP_HW_COUNT; hw++)
		render_gop_slot(m, hw);
	seq_puts(m, PROC_BANNER);
	return 0;
}

/* ---- Write handlers ---- */

/*
 * The mask is read as hex from the head of the text, as the platform's strtol wrapper reads it:
 * an optional '-' (negating modulo 2^8), an optional "0x", then hex digits up to the first other
 * character; no digits give 0.
 */
static u8 dbg_mask_from_text(const char *s)
{
	bool negative = (s[0] == '-');
	u8 acc = 0;

	if (negative)
		s++;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;
	for (;; s++) {
		char c = *s;
		u8 digit;

		if (c >= '0' && c <= '9')
			digit = (u8)(c - '0');
		else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f')
			digit = (u8)((c | 0x20) - 'a' + 10);
		else
			break;
		acc = (u8)((acc << 4) | digit);
	}
	return negative ? (u8)(0U - acc) : acc;
}

/* At most 15 bytes are taken; the length of the text read is returned. */
static ssize_t proc_dbglv_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	char kbuf[16];
	size_t n;

	if (!ubuf || count == 0)
		return 0;

	n = min_t(size_t, count, sizeof(kbuf) - 1U);
	if (copy_from_user(kbuf, ubuf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	rgn_dbg_mask = dbg_mask_from_text(kbuf);
	return (ssize_t)strnlen(kbuf, n);
}

static void handle_csc_cmd(char **argv, int argc)
{
	struct rgn_csc_cfg cfg;
	u16 coefs[10];
	long gop_val = 0;
	int i;

	if (argc != RGN_CSC_ARGS) {
		pr_warn("mhal-rgn: expected 'csc <gop> <type> <10 hex coefs>'\n");
		return;
	}

	if (kstrtol(argv[1], 10, &gop_val))
		return;

	if (strcmp(argv[2], "r2y") == 0)
		cfg.mode = 1;
	else if (strcmp(argv[2], "y2r") == 0)
		cfg.mode = 2;
	else
		cfg.mode = 0;

	for (i = 0; i < 10; i++) {
		long c = 0;

		if (kstrtol(argv[3 + i], 16, &c))
			c = 0;
		coefs[i] = (u16)c;
	}
	cfg.coef_cnt = 10;
	cfg.coef = coefs;

	MHAL_RGN_GopSetCscConfig((u32)gop_val, &cfg);
}

/*
 * A command is its words between single spaces, an empty word counted; the last character of the
 * last word (the newline of an echo) is cut off. The length written is always the answer.
 */
static ssize_t proc_gop_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	char *text, *cur, *word, *argv[RGN_CSC_ARGS];
	size_t len;
	int argc = 0;

	text = kmalloc(count + 1U, GFP_KERNEL);
	if (!text)
		return 0;
	if (copy_from_user(text, ubuf, count))
		goto out;
	text[count] = '\0';

	cur = text;
	while ((word = strsep(&cur, " ")) != NULL) {
		if (argc < RGN_CSC_ARGS)
			argv[argc] = word;
		argc++;
	}
	if (argc <= RGN_CSC_ARGS) {
		len = strlen(argv[argc - 1]);
		if (len)
			argv[argc - 1][len - 1] = '\0';
	}

	if (strcmp(argv[0], "csc") == 0)
		handle_csc_cmd(argv, argc);
out:
	kfree(text);
	return (ssize_t)count;
}

/* ---- The files ---- */

static int proc_cover_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_cover_show, NULL);
}

static int proc_dbglv_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_dbglv_show, NULL);
}

static int proc_gop_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_gop_show, NULL);
}

static int proc_osd_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_osd_show, NULL);
}

#define RGN_PROC_FOPS(_open, _write)	PROC_OPS_NO_OWNER(_open, seq_read, _write, seq_lseek, single_release)

static const struct proc_ops proc_fops[] = {
	RGN_PROC_FOPS(proc_cover_open, NULL),
	RGN_PROC_FOPS(proc_dbglv_open, proc_dbglv_write),
	RGN_PROC_FOPS(proc_gop_open, proc_gop_write),
	RGN_PROC_FOPS(proc_osd_open, NULL),
};

/* The files of /proc/mrgn, in the order of proc_fops; those with a write handler are the owner's to write. */
static const char *const proc_names[] = { "cover", "dbglv", "gop", "osd" };

/* ---- Exported lifecycle hooks ---- */

void RgnSysfsInit(void)
{
	size_t i;

	if (rgn_proc_ready)
		return;

	rgn_dbg_mask = 0;
	rgn_proc_root = proc_mkdir("mrgn", NULL);
	if (!rgn_proc_root)
		return;
	rgn_proc_ready = true;

	/* A file that cannot be made takes back the ones made before it; the directory stays. */
	for (i = 0; i < ARRAY_SIZE(proc_names); i++) {
		if (!proc_create_data(proc_names[i], mc_proc_writable(&proc_fops[i]) ? 0644 : 0444,
				      rgn_proc_root, &proc_fops[i], NULL)) {
			while (i--)
				remove_proc_entry(proc_names[i], rgn_proc_root);
			return;
		}
	}
}
EXPORT_SYMBOL(RgnSysfsInit);

void RgnSysfsDeInit(void)
{
	size_t i;

	if (!rgn_proc_ready)
		return;

	rgn_dbg_mask = 0;
	for (i = 0; i < ARRAY_SIZE(proc_names); i++)
		remove_proc_entry(proc_names[i], rgn_proc_root);
	remove_proc_entry("mrgn", NULL);
	rgn_proc_root = NULL;
	rgn_proc_ready = false;
}
EXPORT_SYMBOL(RgnSysfsDeInit);
