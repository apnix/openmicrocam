// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "core" of the codec group: /proc/mhe — dev_info, ctx_info (venc's), fw_info, fw_dbg, dump_dbg — while a device
 * of either side is up, the dump requests it hands to the venc / vdec instances, and the buffer dumps to files.
 * Spec: mhal-vcodec.md §2.8.
 */
#include <linux/uaccess.h>
#include <linux/fcntl.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <microcam_linux.h>
#include "core_priv.h"


static struct proc_dir_entry *mhe_dir;
static DEFINE_MUTEX(proc_mutex);

/* ---- the firmware's 0x1000 block: what dev_info reads of it ---------------------------------------------------- */
#define BLK_CLOCK	0x00		/* the firmware's clock */
#define BLK_MSG		0x04		/* its last critical message, text */
#define BLK_MSG_LEN	0x80
#define BLK_LOGS	0x84		/* how many logs it dumped */

/* 150 dashes: the decoder's table takes them all, the encoder's the last 89 */
#define RULE	"------------------------------------------------------------------------------------------------------------------------------------------------------"

/* the devices up, in the order they came up: the DevId both views give them; their count */
static int devices_up(enum codec_side order[CODEC_SIDES])
{
	int i, n = 0;

	for (i = 0; i < CODEC_SIDES; i++)
		if (cc.side[i].users)
			order[n++] = i;
	if (n == 2 && cc.side[order[1]].opened < cc.side[order[0]].opened)
		swap(order[0], order[1]);
	return n;
}

static int dev_show(struct seq_file *s, void *v)
{
	const u8 *blk = cc.mem.blk.va;
	char msg[BLK_MSG_LEN + 1];
	enum codec_side order[CODEC_SIDES];
	int i, n = devices_up(order);

	/* DevNum counts the devices from 1, the rows' DevId from 0 */
	for (i = 0; i < n; i++) {
		const struct codec_side_dev *d = &cc.side[order[i]];

		if (d->side == CODEC_DEC) {
			seq_printf(s, "VDEC DevNum:%d mem_cnt:%d mi_reset:%d  fw_reset:%d\n", i + 1,
				   codec_mem_count, d->resets[0], d->resets[1]);
			seq_printf(s, "  Codec DevId CtxId   W    H  BS-Mode  Inplace|MaxV  Tile-Mode  Support-B  Scale-W"
				   "  Scale-H  Crop-X  Crop-Y  Crop-W  Crop-H  Skip-Mode Cnt(Dec|Err|Warn)\n");
			seq_printf(s, "  %s\n", RULE);
			vdec_proc_dev_show(s, i);
		} else {
			seq_printf(s, "VENC DevNum:%d mem_cnt:%d reset:%d  fw_reset:%d\n", i + 1,
				   codec_mem_count, d->resets[0], d->resets[1]);
			seq_printf(s, "  Codec DevId CtxId   W    H  MAX_W MAX_H RING      FrmCnt  RC   FPS   GOP  RC-Params\n");
			seq_printf(s, "  %s\n", RULE + 61);
			venc_proc_dev_show(s, i);
		}
	}
	strscpy(msg, blk + BLK_MSG, sizeof(msg));	/* the firmware's text need not end in the block */
	seq_printf(s, "fw critical_msg:%s\n", msg);
	seq_printf(s, "fw info        :  vpu_clk [%u]\n", *(const u32 *)(blk + BLK_CLOCK));
	seq_printf(s, "fw info        :  dump_log_cnt [%u]\n", *(const u32 *)(blk + BLK_LOGS));
	return 0;
}

/* the VCPU's registers through the host window: 0x14 selects, 0x1c reads */
static u32 vcpu_reg(u32 n)
{
	w5_wr(0x14, 0x200 | n);
	return w5_rd(0x1c);
}

static int fw_show(struct seq_file *s, void *v)
{
	static const char *const named[] = { "CR0: ", "\tCR1: ", "ML:  ", "\tMH:  " };
	static const char *const tail[] = { "LR:  ", "PC:  ", "SR:  ", "SSP: " };
	static const struct { u32 off; const char *name; } state[] = {
		{ 0x4c, "irq rason" }, { 0x1e8, "done inst" }, { 0x1e4, "empty inst" }, { 0x1f0, "vlc inst" },
		{ 0x1fc, "slice inst" },
	};
	int i;

	/* VCPU registers 0 … 15 plain, 16 … 19 named, 21 … 24 the return, program, status and stack */
	seq_printf(s, "\n----VCPU STATUS-----\n");
	for (i = 0; i < 16; i++)
		seq_printf(s, "0x%08x %s", vcpu_reg(i), i % 4 == 3 ? "\n" : "");
	for (i = 0; i < 4; i++)
		seq_printf(s, "%s0x%08x%s", named[i], vcpu_reg(16 + i), i & 1 ? "\n" : "");
	for (i = 0; i < 4; i++)
		seq_printf(s, "%s0x%08x\n", tail[i], vcpu_reg(21 + i));
	for (i = 0; i < ARRAY_SIZE(state); i++)
		seq_printf(s, "%s: 0x%08x\n", state[i].name, w5_rd(state[i].off));
	for (i = 0; i < 10; i++) {
		u32 pc = w5_rd(0x4);

		seq_printf(s, "PC=0x%x LR=0x%x\n", pc, w5_rd(0x8));
	}
	return 0;
}

static int fwdbg_show(struct seq_file *s, void *v)
{
	seq_printf(s, "usage help:\n");
	seq_printf(s, "echo 1 > /proc/mhe/dbg_file: flush fw cache.\n");
	seq_printf(s, "echo 2 > /proc/mhe/dbg_file: dump fw status to ramlog buffer.\n");
	seq_printf(s, "echo 3 [path] > /proc/mhe/dbg_file: dump fw buffer to path(/vendor or /mnt).\n");
	return 0;
}

/* the kinds dump_dbg takes: the decoder's first, each side's input before its output */
static const char *const dump_tags[] = { "vdecin", "vdecout", "vencin", "vencout" };

static int dump_show(struct seq_file *s, void *v)
{
	int i;

	seq_printf(s, "mhal vcodec   dump debug usage\n");
	for (i = 0; i < ARRAY_SIZE(dump_tags); i++)
		seq_printf(s, "echo %s%s[dev_id] [channel_id] [dump_count] [path] > /proc/mhe/dump_dbg.\n", dump_tags[i],
			   "         " + strlen(dump_tags[i]));	/* the kinds in a column 9 wide */
	return 0;
}

/* the instance ctx_info shows, as "<DevId> <CtxId>" chose it; either below 0: every instance */
static long view_dev = -1, view_ctx = -1;

static int ctx_show(struct seq_file *s, void *v)
{
	enum codec_side order[CODEC_SIDES];
	long dev = READ_ONCE(view_dev), ctx = READ_ONCE(view_ctx);
	bool all = dev < 0 || ctx < 0;
	int i, n = devices_up(order), shown = 0;

	if (all)
		seq_puts(s, "Please Specify DevId and CtxId by Following Command:\n"
			 "echo [DevId] [CtxId] > /proc/mhe/ctx_info DevId and CtxId Pls cat /proc/mhe/dev_info\n"
			 "\nShow All Ctx Info\n");
	for (i = 0; i < n; i++)
		if (all || dev == i)
			shown += order[i] == CODEC_DEC ? vdec_proc_ctx_show(s, i, all ? -1 : ctx)
						       : venc_proc_ctx_show(s, i, all ? -1 : ctx);
	if (!all && !shown)
		seq_printf(s, "Dev%ld-Ctx%ld is Invalid Instance\n", dev, ctx);
	return 0;
}

/* ---- the writes: the text copied in, the length of what came returned ------------------------------------------- */
#define LINE_MAX_	0x80

/* a text longer than the line is refused whole */
static ssize_t take_line(char *line, const char __user *ubuf, size_t n)
{
	if (n > LINE_MAX_ - 1)
		return -EINVAL;
	if (copy_from_user(line, ubuf, n))
		return -EFAULT;
	line[n] = 0;
	return n;
}

static ssize_t fw_write(struct file *f, const char __user *ubuf, size_t n, loff_t *pos)
{
	char line[LINE_MAX_];
	ssize_t got = take_line(line, ubuf, n);

	return got < 0 ? got : strnlen(line, got);
}

static ssize_t ctx_write(struct file *f, const char __user *ubuf, size_t n, loff_t *pos)
{
	char line[LINE_MAX_];
	ssize_t got = take_line(line, ubuf, n);

	long dev, ctx;

	if (got < 0)
		return got;
	if (sscanf(line, "%li %li", &dev, &ctx) == 2) {
		WRITE_ONCE(view_dev, dev);
		WRITE_ONCE(view_ctx, ctx);
	}
	return strnlen(line, got);
}

/* "1" flush, "2" the firmware's queue report into its ramlog, "3 <dir>" the code and ramlog regions to files */
static void fw_dump(const char *dir);

static ssize_t fwdbg_write(struct file *f, const char __user *ubuf, size_t n, loff_t *pos)
{
	char line[LINE_MAX_], dir[LINE_MAX_];	/* each field fits: no wider than the line */
	int what = 0, fields;
	ssize_t got = take_line(line, ubuf, n);

	if (got < 0)
		return got;
	fields = sscanf(line, "%d %s", &what, dir);
	if (what == 1)
		w5_fw_query(0x63);
	else if (what == 2)
		w5_fw_query(0x60);
	else if (what == 3 && fields == 2)
		fw_dump(dir);
	return strnlen(line, got);
}

/* ---- dump_dbg: a request for an instance of the first device -------------------------------------------------- */
#define DUMP_CHANNELS	64

/*
 * "<kind> <dev> <chn> <count> <path>": the count and path go to instance chn of the device the kind names, when that
 * device is the first up (DevId 0, the only one taken); a later request of the same kind replaces it
 */
static ssize_t dump_write(struct file *f, const char __user *ubuf, size_t n, loff_t *pos)
{
	char line[LINE_MAX_], tag[LINE_MAX_];
	struct codec_dump req = { 0 };
	enum codec_side order[CODEC_SIDES], side;
	int dev, chn, t;
	bool found;
	ssize_t got = take_line(line, ubuf, n);

	if (got < 0)
		return got;
	if (sscanf(line, "%s %d %d %d %s", tag, &dev, &chn, &req.left, req.dir) != 5) {
		pr_err("codec: dump_dbg: five fields expected, see cat /proc/mhe/dump_dbg\n");
		return strnlen(line, got);
	}
	if (dev || (u32)chn >= DUMP_CHANNELS) {
		pr_err("codec: dump_dbg: device %d channel %d out of range\n", dev, chn);
		return n;
	}
	for (t = 0; t < ARRAY_SIZE(dump_tags) && strcmp(tag, dump_tags[t]); t++)
		;
	if (t == ARRAY_SIZE(dump_tags)) {
		pr_err("codec: dump_dbg: unknown kind, see cat /proc/mhe/dump_dbg\n");
		return strnlen(line, got);
	}
	side = t < 2 ? CODEC_DEC : CODEC_ENC;
	found = devices_up(order) && order[0] == side &&
		(side == CODEC_DEC ? vdec_dump_set : venc_dump_set)(chn, t & 1, &req);
	if (!found)
		pr_err("codec: dump_dbg: no channel %d on device %d\n", chn, dev);
	return strnlen(line, got);
}

void codec_dump_set(struct codec_dump *d, const struct codec_dump *req)
{
	mutex_lock(&proc_mutex);
	*d = *req;
	mutex_unlock(&proc_mutex);
}

int codec_dump_take(struct codec_dump *d, char *dir, u32 len)
{
	int count;

	mutex_lock(&proc_mutex);
	count = d->left;
	if (count) {
		d->left--;
		strscpy(dir, d->dir, len);
	}
	mutex_unlock(&proc_mutex);
	return count;
}

int codec_dump_left(struct codec_dump *d)
{
	return READ_ONCE(d->left);
}

/* ---- the entries ------------------------------------------------------------------------------------------------- */
#define ENTRY_FOPS(nm, show, wr)								\
static int nm##_open(struct inode *i, struct file *f) { return single_open(f, show, NULL); }	\
static const struct proc_ops nm##_fops = PROC_OPS(nm##_open, seq_read, wr, seq_lseek, single_release)
ENTRY_FOPS(dev, dev_show, NULL);
ENTRY_FOPS(ctx, ctx_show, ctx_write);
ENTRY_FOPS(fw, fw_show, fw_write);
ENTRY_FOPS(fwdbg, fwdbg_show, fwdbg_write);
ENTRY_FOPS(dump, dump_show, dump_write);

static const struct { const char *name; const struct proc_ops *fops; } entries[] = {
	{ "dev_info", &dev_fops }, { "ctx_info", &ctx_fops }, { "fw_info", &fw_fops }, { "fw_dbg", &fwdbg_fops },
	{ "dump_dbg", &dump_fops },
};

/* the first device of either side */
void codec_proc_up(void)
{
	int i;

	mutex_lock(&proc_mutex);
	if (!mhe_dir) {
		mhe_dir = proc_mkdir("mhe", NULL);
		for (i = 0; mhe_dir && i < ARRAY_SIZE(entries); i++)
			proc_create_data(entries[i].name, 0444, mhe_dir, entries[i].fops, NULL);
	}
	mutex_unlock(&proc_mutex);
}

/* the last device of both sides */
void codec_proc_down(void)
{
	int i;

	mutex_lock(&proc_mutex);
	if (mhe_dir) {
		for (i = 0; i < ARRAY_SIZE(entries); i++)
			remove_proc_entry(entries[i].name, mhe_dir);
		remove_proc_entry("mhe", NULL);
		mhe_dir = NULL;
	}
	mutex_unlock(&proc_mutex);
}

/* ---- buffer dumps ------------------------------------------------------------------------------------------------ */
#define DUMP_FLAGS	(O_RDWR | O_CREAT | O_APPEND | O_SYNC)

/*
 * size bytes appended to the file at path: from the kernel address va, or, when va is 0, from phys mapped for the
 * pages that hold phys … phys + span. 0 written, else a negative errno; no caller acts on a failure.
 */
int VcodecDumpBuffer(const char *path, u32 size, u64 phys, u32 va, u32 span)
{
	u32 lead = phys & ~PAGE_MASK, maplen = PAGE_ALIGN(lead + span);
	void *map = NULL;
	struct file *fd;

	if (!path)
		return -EINVAL;
	scoped_with_init_fs()
		fd = filp_open(path, DUMP_FLAGS, 0644);
	if (IS_ERR(fd))
		return -ENOENT;
	if (!va)
		map = mc_mem_map((phys - lead) + BIT_ULL(32), maplen, 0);
	if (va || map)
		kernel_write(fd, map ? (const u8 *)map + lead : (const u8 *)(uintptr_t)va, size, &fd->f_pos);
	if (map)
		mc_mem_unmap(map);
	filp_close(fd, NULL);
	return va || map ? 0 : -ENOMEM;
}

/* fw_dbg 3: the firmware's code region and its ramlog, each to its file in dir, then the instances' buffers */
static void fw_dump(const char *dir)
{
	const struct { const char *file; const struct w5_region *reg; } out[] = {
		{ "fw_code_buffer.data", &cc.mem.code }, { "fw_ramlog_buffer.data", &cc.mem.ramlog },
	};
	char path[2 * LINE_MAX_];
	int i;

	for (i = 0; i < ARRAY_SIZE(out); i++) {
		snprintf(path, sizeof(path), "%s/%s", dir, out[i].file);
		VcodecDumpBuffer(path, out[i].reg->size, out[i].reg->vpu, (u32)(uintptr_t)out[i].reg->va,
				 out[i].reg->size);
	}
	venc_fw_dump(dir);
	vdec_fw_dump(dir);
}
