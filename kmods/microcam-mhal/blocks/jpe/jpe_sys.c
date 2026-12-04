// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Platform probe/remove, OTP2 throughput-cap check, clock management,
 * /dev/jpe stub chrdev, clock and rate-control sysfs attributes, and
 * /proc/jpe/{dev_info,ctx_info,dump_dbg} for the Mercury6 JPE block.
 */
#include <linux/ktime.h>
#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <microcam_linux.h>

#include "jpe_priv.h"

/* ---- Platform driver instance & /dev/jpe state ---- */

struct jpe_plat_state {
	dev_t devt;
	struct cdev cdev;
	struct class *cls;
	struct device *cls_dev;
	struct device *pdev_parent;
	struct jpe_dev *dev;
};

static struct jpe_plat_state *jpe_plat;
static unsigned long jpe_sysfs_clock_hz = JPE_DEFAULT_CLK_HZ;

/* ---- Monotonic timestamp helper ---- */

u64 jpe_mono_ns(void)
{
	return ktime_get_raw_ns();
}

/* ---- OTP2 throughput capability (bank 0x101F) ---- */

u8 jpe_read_otp_cap(void)
{
	u16 s = readw(mhal_riu_direct(JPE_OTP2_BANK, 0x2EU)) & 3U;

	if (s == 3U) {
		u16 t = readw(mhal_riu_direct(JPE_OTP2_BANK, 0x2FU)) & 3U;

		if (t == 1U || t == 2U)
			return (u8)((readw(mhal_riu_direct(JPE_OTP2_BANK, 0x2CU)) >> 2) & 1U);
		return 0U;
	}
	if (s != 0U)
		return (u8)((readw(mhal_riu_direct(JPE_OTP2_BANK, 0x26U)) >> 2) & 1U);
	return 0U;
}

/* ---- Clocks (CKG_jpe + up to 5 auxiliary DT clocks) ---- */

static unsigned long jpe_pick_parent_rate(struct clk *clk, unsigned long req_hz)
{
	struct clk_hw *hw;
	unsigned long best_ge = 0, highest = 0;
	int i;

	if (!clk)
		return req_hz;

	hw = __clk_get_hw(clk);
	if (!hw)
		return req_hz;

	for (i = 0; i < (int)JPE_MAX_CLK_COUNT; i++) {
		struct clk_hw *par = clk_hw_get_parent_by_index(hw, i);
		unsigned long r;

		if (!par)
			break;
		r = clk_hw_get_rate(par);
		if (r == 0UL)
			continue;
		if (r > highest)
			highest = r;
		if (r >= req_hz && (best_ge == 0UL || r < best_ge))
			best_ge = r;
	}

	if (best_ge != 0UL)
		return best_ge;
	return highest ? highest : req_hz;
}

void jpe_clk_init_dev(struct jpe_dev *dev)
{
	struct device_node *np = dev->dt_node;
	struct clk *ckg;
	unsigned long chosen;
	int i;

	if (!np)
		np = of_find_compatible_node(NULL, NULL, "sstar,cedric-jpe");
	dev->dt_node = np;
	dev->clk_rate = 0UL;
	dev->clk_on = false;

	/* Without CKG_jpe the block takes none of its clocks. */
	ckg = np ? of_clk_get_by_name(np, "CKG_jpe") : ERR_PTR(-ENODEV);
	if (IS_ERR(ckg))
		return;
	dev->clks[0] = ckg;

	for (i = 1; i < (int)JPE_MAX_CLK_COUNT; i++) {
		struct clk *c = of_clk_get(np, i);

		if (IS_ERR(c))
			break;
		dev->clks[i] = c;
	}

	/* A refused rate leaves the clock at the one it had, and that is the rate it is switched on at. */
	chosen = jpe_pick_parent_rate(ckg, jpe_sysfs_clock_hz);
	if (clk_set_rate(ckg, chosen) != 0) {
		dev->clk_rate = clk_get_rate(ckg);
		return;
	}
	dev->clk_rate = chosen;
	jpe_sysfs_clock_hz = chosen;
}

/* A clock that prepares but will not enable is unprepared again. */
static void jpe_clk_start(struct clk *c)
{
	if (clk_prepare(c) == 0 && clk_enable(c) != 0)
		clk_unprepare(c);
}

void jpe_clk_set_power(struct jpe_dev *dev, bool on)
{
	int i;

	if (!dev || !dev->clks[0] || dev->clk_on == on)
		return;

	if (on) {
		for (i = 1; i < (int)JPE_MAX_CLK_COUNT && dev->clks[i]; i++)
			jpe_clk_start(dev->clks[i]);
		clk_set_rate(dev->clks[0], dev->clk_rate);
		jpe_clk_start(dev->clks[0]);
		dev->clk_on = true;
	} else {
		for (i = 0; i < (int)JPE_MAX_CLK_COUNT && dev->clks[i]; i++) {
			struct clk_hw *hw = __clk_get_hw(dev->clks[i]);
			struct clk_hw *p0 = hw ? clk_hw_get_parent_by_index(hw, 0) : NULL;

			if (p0 && p0->clk)
				clk_set_parent(dev->clks[i], p0->clk);
			clk_disable(dev->clks[i]);
			clk_unprepare(dev->clks[i]);
		}
		dev->clk_on = false;
	}
}

void jpe_clk_deinit_dev(struct jpe_dev *dev)
{
	int i;

	jpe_clk_set_power(dev, false);
	for (i = 0; i < (int)JPE_MAX_CLK_COUNT; i++) {
		if (dev->clks[i]) {
			clk_put(dev->clks[i]);
			dev->clks[i] = NULL;
		}
	}
}

/* ---- /dev/jpe stub character device ---- */

static int jpe_chrdev_open(struct inode *inode, struct file *filp)
{
	pr_info("mhal-jpe: /dev/jpe UT interface disabled\n");
	return -EFAULT;
}

static long jpe_chrdev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	pr_info("mhal-jpe: /dev/jpe UT interface disabled\n");
	return -EFAULT;
}

static int jpe_chrdev_release(struct inode *inode, struct file *filp)
{
	pr_info("mhal-jpe: /dev/jpe UT interface disabled\n");
	return -EFAULT;
}

static const struct file_operations jpe_chrdev_fops = {
	.owner = THIS_MODULE,
	.open = jpe_chrdev_open,
	.unlocked_ioctl = jpe_chrdev_ioctl,
	.release = jpe_chrdev_release,
};

/* ---- Sysfs attributes (clock rate and CBR rate-control tuning) ---- */

static ssize_t jpe_clock_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct jpe_dev *dev = jpe_active_dev;
	struct clk_hw *hw;
	unsigned long active;
	char *p = buf;
	int i;

	if (!dev || !dev->clks[0])
		return 0;

	hw = __clk_get_hw(dev->clks[0]);
	if (!hw)
		return 0;

	mutex_lock(&dev->hw_lock);
	/* No rate of its own yet: the one the next device would ask for. */
	active = dev->clk_rate ? dev->clk_rate : jpe_sysfs_clock_hz;
	for (i = 0; ; i++) {
		struct clk_hw *par = clk_hw_get_parent_by_index(hw, i);
		unsigned long r;

		if (!par)
			break;
		r = clk_hw_get_rate(par);
		if (r <= 1UL)
			continue;
		p += scnprintf(p, PAGE_SIZE - (p - buf), " %lu%s\n", r,
			       r == active ? " <--" : "");
	}
	mutex_unlock(&dev->hw_lock);
	return p - buf;
}

static ssize_t jpe_clock_store(struct device *d, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct jpe_dev *dev = jpe_active_dev;
	unsigned long chosen;
	long req;

	if (!dev || !dev->clks[0] || kstrtol(buf, 10, &req) != 0)
		return count;

	/* Anything below 1 Hz asks for the slowest parent. */
	mutex_lock(&dev->hw_lock);
	chosen = jpe_pick_parent_rate(dev->clks[0], (unsigned long)max(req, 1L));
	if (clk_set_rate(dev->clks[0], chosen) == 0) {
		dev->clk_rate = chosen;
		jpe_sysfs_clock_hz = chosen;
	}
	mutex_unlock(&dev->hw_lock);
	return count;
}

static ssize_t jpe_sysfs_rc_show(struct device *d, struct device_attribute *attr,
				 char *buf)
{
	struct jpe_dev *dev = jpe_active_dev;
	char *p = buf;
	bool header_printed = false;
	u32 i;

	if (!dev)
		return 0;
	p += scnprintf(p, PAGE_SIZE - (p - buf), "jpe cbr settings:\n");

	mutex_lock(&dev->chan_lock);
	for (i = 0; i < JPE_MAX_CHANS; i++) {
		struct jpe_chan *ch = dev->chans[i];

		if (!ch)
			continue;
		if (ch->rc_mode != JPE_RC_MODE_CBR) {
			p += scnprintf(p, PAGE_SIZE - (p - buf),
				       "chan %u: fixed-qf\n", i);
			continue;
		}
		if (!header_printed) {
			p += scnprintf(p, PAGE_SIZE - (p - buf),
				       "chan_bps_iqf_min_max:\n");
			header_printed = true;
		}
		p += scnprintf(p, PAGE_SIZE - (p - buf),
			       "%u_%u_%u_%u_%u\n",
			       i, ch->rc.cfg.bitrate, ch->rc.cfg.init_qf,
			       ch->rc.cfg.min_qf, ch->rc.cfg.max_qf);
	}
	mutex_unlock(&dev->chan_lock);
	return p - buf;
}

static ssize_t jpe_sysfs_rc_store(struct device *d, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct jpe_dev *dev = jpe_active_dev;
	struct jpe_chan *ch;
	char tmp[96];
	int ctx_id = -1, init_qf = 0, min_qf = 0, max_qf = 0;
	unsigned int br = 0;

	if (!dev)
		return count;

	strscpy(tmp, buf, min(count + 1, sizeof(tmp)));
	if (sscanf(tmp, "%d_%u_%d_%d_%d", &ctx_id, &br, &init_qf, &min_qf, &max_qf) < 1)
		return count;

	if (ctx_id < 0 || ctx_id >= (int)JPE_MAX_CHANS)
		return count;

	mutex_lock(&dev->chan_lock);
	ch = dev->chans[ctx_id];
	if (ch && ch->rc_mode == JPE_RC_MODE_CBR) {
		ch->bitrate = br;
		if (init_qf >= 1 && init_qf <= 99)
			ch->init_qf = (u8)init_qf;
		if (min_qf >= 1 && min_qf <= 99)
			ch->min_qf = (u8)min_qf;
		if (max_qf >= 1 && max_qf <= 99)
			ch->max_qf = (u8)max_qf;
		ch->rc_dirty = true;
	}
	mutex_unlock(&dev->chan_lock);
	return count;
}

static struct device_attribute jpe_attr_clk = {
	.attr = { .name = "jpe_clock", .mode = 0600 },
	.show = jpe_clock_show,
	.store = jpe_clock_store,
};

static struct device_attribute jpe_attr_rc = {
	.attr = { .name = "jpe_rc", .mode = 0600 },
	.show = jpe_sysfs_rc_show,
	.store = jpe_sysfs_rc_store,
};

/* ---- /proc/jpe/{dev_info, ctx_info, dump_dbg} ---- */

static struct proc_dir_entry *jpe_proc_dir;
static DEFINE_MUTEX(jpe_proc_lock);
static long jpe_proc_sel_dev = -1;
static long jpe_proc_sel_ctx = -1;

/* One channel's row: its rate control with the QF of its latest frame. */
static void jpe_print_dev_row(struct seq_file *m, const struct jpe_dev *dev,
			      u32 idx, const struct jpe_chan *ch)
{
	u32 fps = ch->fps_den ? (ch->fps_num / ch->fps_den) : ch->fps_num;
	void *cmdq = ch->cmdq_enabled ? ch->cmdq : NULL;
	char rate[48];

	if (ch->rc_mode == JPE_RC_MODE_CBR)
		scnprintf(rate, sizeof(rate), "cbr %u br=%u qf=%u..%u", fps,
			  ch->bitrate, ch->min_qf, ch->max_qf);
	else
		scnprintf(rate, sizeof(rate), "fixqp %u qf=%u", fps, ch->cur_qf);

	seq_printf(m, "%u %u %u %u %u %s cmdq=%p\n", dev->id, idx, ch->width,
		   ch->height, ch->frame_cnt, rate, cmdq);
}

static int jpe_dev_info_show(struct seq_file *m, void *v)
{
	struct jpe_dev *dev = jpe_active_dev;
	u32 i;

	if (!dev)
		return 0;

	seq_printf(m, "jpe bank=0x%x allocs=%d\n"
		   "dev chan width height frames mode fps details\n",
		   JPE_BANK_ID, codec_mem_count);

	mutex_lock(&dev->chan_lock);
	for (i = 0; i < JPE_MAX_CHANS; i++) {
		if (dev->chans[i])
			jpe_print_dev_row(m, dev, i, dev->chans[i]);
	}
	mutex_unlock(&dev->chan_lock);
	return 0;
}

/* The device's queues, once per read, before its first channel. */
static void jpe_print_dev_queues(struct seq_file *m, struct jpe_dev *dev)
{
	struct jpe_depth depth = { 0 };

	jpe_hw_count_jobs(dev, NULL, &depth);
	seq_printf(m, "jpe dev %u queued(running/done): dev=%u/%u\n",
		   dev->id, depth.dev_encoding, depth.dev_done);
}

static void jpe_print_one_ctx(struct seq_file *m, struct jpe_dev *dev,
			      u32 idx, struct jpe_chan *ch)
{
	u32 fps = ch->fps_den ? (ch->fps_num / ch->fps_den) : ch->fps_num;
	struct jpe_depth depth = { 0 };

	jpe_hw_count_jobs(dev, ch, &depth);
	seq_printf(m,
		   "jpe dev %u chan %u: mode=%u size=%ux%u (%s) fps=%u frames=%u\n"
		   "  state=%u qf=%u range=%u..%u last_bits=%u\n"
		   "  queued(running/done): chan=%u/%u\n"
		   "  irq: total=%u ok=%u ring_ovf=%u buf_full=%u | jobs: fire=%u done=%u barrier=%u cancel=%u\n"
		   "  kbps(1/3/5/10/60s): %u %u %u %u %u\n"
		   "  fps(1/3/5/10/60s): %u.%02u %u.%02u %u.%02u %u.%02u %u.%02u\n"
		   "  ms(1s): total=%u.%02u fire=%u.%02u isr=%u.%02u post=%u.%02u done=%u.%02u gap=%u.%02u\n"
		   "  ms(3s): total=%u.%02u fire=%u.%02u isr=%u.%02u post=%u.%02u done=%u.%02u gap=%u.%02u\n",
		   dev->id, idx, ch->last_input_mode, ch->width, ch->height,
		   jpe_fmt_is_422(ch->pix_fmt) ? "422" : "420",
		   fps, ch->frame_cnt,
		   dev->isr_state, ch->cur_qf,
		   ch->min_qf, ch->max_qf, ch->last_out_bits,
		   depth.chan_encoding, depth.chan_done,
		   dev->cnt_isr, dev->cnt_isr_done,
		   dev->cnt_isr_ring_full, dev->cnt_isr_buf_full,
		   ch->cnt_fire, ch->cnt_done, ch->cnt_barrier, ch->cnt_cancel,
		   ch->stat[0].last_kbps, ch->stat[1].last_kbps,
		   ch->stat[2].last_kbps, ch->stat[3].last_kbps,
		   ch->stat[4].last_kbps,
		   ch->stat[0].last_fps_x100 / 100U, ch->stat[0].last_fps_x100 % 100U,
		   ch->stat[1].last_fps_x100 / 100U, ch->stat[1].last_fps_x100 % 100U,
		   ch->stat[2].last_fps_x100 / 100U, ch->stat[2].last_fps_x100 % 100U,
		   ch->stat[3].last_fps_x100 / 100U, ch->stat[3].last_fps_x100 % 100U,
		   ch->stat[4].last_fps_x100 / 100U, ch->stat[4].last_fps_x100 % 100U,
		   ch->stat[0].last_total_us10 / 100U, ch->stat[0].last_total_us10 % 100U,
		   ch->stat[0].last_fire_us10 / 100U, ch->stat[0].last_fire_us10 % 100U,
		   ch->stat[0].last_isr_us10 / 100U, ch->stat[0].last_isr_us10 % 100U,
		   ch->stat[0].last_isr_done_us10 / 100U, ch->stat[0].last_isr_done_us10 % 100U,
		   ch->stat[0].last_done_us10 / 100U, ch->stat[0].last_done_us10 % 100U,
		   ch->stat[0].last_gap_us10 / 100U, ch->stat[0].last_gap_us10 % 100U,
		   ch->stat[1].last_total_us10 / 100U, ch->stat[1].last_total_us10 % 100U,
		   ch->stat[1].last_fire_us10 / 100U, ch->stat[1].last_fire_us10 % 100U,
		   ch->stat[1].last_isr_us10 / 100U, ch->stat[1].last_isr_us10 % 100U,
		   ch->stat[1].last_isr_done_us10 / 100U, ch->stat[1].last_isr_done_us10 % 100U,
		   ch->stat[1].last_done_us10 / 100U, ch->stat[1].last_done_us10 % 100U,
		   ch->stat[1].last_gap_us10 / 100U, ch->stat[1].last_gap_us10 % 100U);
}

static int jpe_ctx_info_show(struct seq_file *m, void *v)
{
	struct jpe_dev *dev = jpe_active_dev;
	bool all, shown = false;
	u32 i;

	if (!dev)
		return 0;

	mutex_lock(&jpe_proc_lock);
	all = jpe_proc_sel_dev < 0 || jpe_proc_sel_ctx < 0;
	if (all)
		seq_puts(m, "filter: echo <dev> <chan> > /proc/jpe/ctx_info (all channels):\n");

	mutex_lock(&dev->chan_lock);
	for (i = 0; i < JPE_MAX_CHANS; i++) {
		if (!dev->chans[i])
			continue;
		if (!all && (jpe_proc_sel_dev != (long)dev->id || jpe_proc_sel_ctx != (long)i))
			continue;
		if (!shown)
			jpe_print_dev_queues(m, dev);
		shown = true;
		jpe_print_one_ctx(m, dev, i, dev->chans[i]);
	}
	mutex_unlock(&dev->chan_lock);

	if (!all && !shown)
		seq_printf(m, "jpe dev %ld chan %ld: no such channel\n",
			   jpe_proc_sel_dev, jpe_proc_sel_ctx);
	mutex_unlock(&jpe_proc_lock);
	return 0;
}

/* The selection takes at most 11 bytes of a write; the rest is answered as not taken. */
static ssize_t jpe_ctx_info_write(struct file *f, const char __user *ubuf,
				  size_t count, loff_t *pos)
{
	char buf[12];
	size_t n = min(count, sizeof(buf) - 1);
	long d, c;

	if (!access_ok(ubuf, n) || __copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';
	if (sscanf(buf, "%li %li", &d, &c) == 2) {
		mutex_lock(&jpe_proc_lock);
		jpe_proc_sel_dev = d;
		jpe_proc_sel_ctx = c;
		mutex_unlock(&jpe_proc_lock);
	}
	return strnlen(buf, n);
}

static int jpe_dump_dbg_show(struct seq_file *m, void *v)
{
	seq_puts(m, "format: echo <jpein|jpeout> <dev> <chan> <frames> <dir> > /proc/jpe/dump_dbg\n");
	return 0;
}

static ssize_t jpe_dump_dbg_write(struct file *f, const char __user *ubuf,
				  size_t count, loff_t *pos)
{
	struct jpe_dev *dev = jpe_active_dev;
	char buf[160], kind[16], path[128];
	int dev_id = -1, chn_id = -1, frames = 0;

	if (!dev)
		return count;
	if (count >= sizeof(buf))
		return -EINVAL;
	if (!access_ok(ubuf, count) ||
	    __copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%15s %d %d %d %127s",
		   kind, &dev_id, &chn_id, &frames, path) < 5)
		return count;

	if (dev_id != (int)dev->id || chn_id < 0 ||
	    chn_id >= (int)JPE_MAX_CHANS)
		return count;

	mutex_lock(&dev->chan_lock);
	if (dev->chans[chn_id]) {
		struct jpe_dump_req *req = NULL;

		if (strcmp(kind, "jpein") == 0)
			req = &dev->chans[chn_id]->dump_in;
		else if (strcmp(kind, "jpeout") == 0)
			req = &dev->chans[chn_id]->dump_out;

		if (req) {
			req->count = frames;
			strscpy(req->dir, path, sizeof(req->dir));
		}
	}
	mutex_unlock(&dev->chan_lock);
	return count;
}

static int jpe_dev_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, jpe_dev_info_show, NULL);
}

static int jpe_ctx_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, jpe_ctx_info_show, NULL);
}

static int jpe_dump_dbg_open(struct inode *inode, struct file *file)
{
	return single_open(file, jpe_dump_dbg_show, NULL);
}

static const struct proc_ops jpe_dev_info_fops = PROC_OPS(jpe_dev_info_open, seq_read, NULL, seq_lseek, single_release);

static const struct proc_ops jpe_ctx_info_fops =
	PROC_OPS(jpe_ctx_info_open, seq_read, jpe_ctx_info_write, seq_lseek, single_release);

static const struct proc_ops jpe_dump_dbg_fops =
	PROC_OPS(jpe_dump_dbg_open, seq_read, jpe_dump_dbg_write, seq_lseek, single_release);

struct jpe_proc_entry_spec {
	const char *name;
	umode_t mode;
	const struct proc_ops *fops;
};

/* The owner may write the two files that take commands. */
static const struct jpe_proc_entry_spec jpe_proc_table[] = {
	{ "dev_info", 0444, &jpe_dev_info_fops },
	{ "ctx_info", 0644, &jpe_ctx_info_fops },
	{ "dump_dbg", 0644, &jpe_dump_dbg_fops },
};

/* With the device's first open (jpe_global_lock held). */
void jpe_proc_attach(void)
{
	size_t i;

	mutex_lock(&jpe_proc_lock);
	jpe_proc_sel_dev = -1;
	jpe_proc_sel_ctx = -1;
	jpe_proc_dir = proc_mkdir("jpe", NULL);
	if (jpe_proc_dir) {
		for (i = 0; i < ARRAY_SIZE(jpe_proc_table); i++)
			proc_create_data(jpe_proc_table[i].name, jpe_proc_table[i].mode,
					 jpe_proc_dir, jpe_proc_table[i].fops, NULL);
	}
	mutex_unlock(&jpe_proc_lock);
}

/* With the device's last close (jpe_global_lock held). */
void jpe_proc_detach(void)
{
	int i;

	mutex_lock(&jpe_proc_lock);
	if (jpe_proc_dir) {
		for (i = (int)ARRAY_SIZE(jpe_proc_table) - 1; i >= 0; i--)
			remove_proc_entry(jpe_proc_table[i].name, jpe_proc_dir);
		remove_proc_entry("jpe", NULL);
		jpe_proc_dir = NULL;
	}
	mutex_unlock(&jpe_proc_lock);
}

/* ---- Platform probe / remove, from the codec group's platform driver ---- */

/*
 * Everything or nothing: a step that fails undoes the ones before it.  The
 * sysfs link and the two attributes on it are extras the probe goes on without.
 */
int jpe_probe(struct platform_device *pdev)
{
	struct jpe_plat_state *ps;
	struct resource *res;
	struct device *up;
	void *dev_h = NULL;
	struct jpe_dev *dev;
	int ret;

	if (!pdev || !pdev->dev.of_node ||
	    !of_device_is_available(pdev->dev.of_node))
		return -ENODEV;

	ps = kzalloc(sizeof(*ps), GFP_KERNEL);
	if (!ps)
		return -ENOMEM;

	if (MHAL_JPE_CreateDevice(0U, &dev_h) != JPE_OK || !dev_h) {
		ret = -EINVAL;
		goto free_ps;
	}
	dev = dev_h;
	dev->dt_node = pdev->dev.of_node;
	dev->otp_cap = jpe_read_otp_cap();

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		ret = -ENODEV;
		goto destroy_dev;
	}
	jpe_hw_set_bank(dev, (void __iomem *)((u32)res->start - JPE_RIU_PA_TO_VA_DELTA));
	dev->irq = irq_of_parse_and_map(pdev->dev.of_node, 0);

	ret = alloc_chrdev_region(&ps->devt, 0, 16, "jpe");
	if (ret)
		goto destroy_dev;
	cdev_init(&ps->cdev, &jpe_chrdev_fops);
	ps->cdev.owner = THIS_MODULE;
	ret = cdev_add(&ps->cdev, ps->devt, 1);
	if (ret)
		goto free_region;

	ps->cls = msys_get_sysfs_class();
	ps->cls_dev = ps->cls ? device_create(ps->cls, NULL, ps->devt, NULL, "jpe") : NULL;
	if (IS_ERR_OR_NULL(ps->cls_dev)) {
		ret = -ENODEV;
		goto del_cdev;
	}

	up = pdev->dev.parent;
	if (up && sysfs_create_link(&up->kobj, &ps->cls_dev->kobj, "jpe") != 0) {
		pr_warn("mhal-jpe: no jpe link in sysfs, so no jpe_clock and jpe_rc\n");
	} else {
		ps->pdev_parent = up;
		device_create_file(ps->cls_dev, &jpe_attr_clk);
		device_create_file(ps->cls_dev, &jpe_attr_rc);
	}

	ps->dev = dev;
	jpe_plat = ps;
	return 0;

del_cdev:
	cdev_del(&ps->cdev);
free_region:
	unregister_chrdev_region(ps->devt, 16);
destroy_dev:
	MHAL_JPE_DestroyDevice(dev);
free_ps:
	kfree(ps);
	return ret;
}

int jpe_remove(struct platform_device *pdev)
{
	struct jpe_plat_state *ps = jpe_plat;

	if (!ps)
		return 0;

	device_remove_file(ps->cls_dev, &jpe_attr_clk);
	device_remove_file(ps->cls_dev, &jpe_attr_rc);
	if (ps->pdev_parent)
		sysfs_remove_link(&ps->pdev_parent->kobj, "jpe");
	device_destroy(ps->cls, ps->devt);
	cdev_del(&ps->cdev);
	unregister_chrdev_region(ps->devt, 16);
	MHAL_JPE_DestroyDevice(ps->dev);

	jpe_plat = NULL;
	kfree(ps);
	return 0;
}
