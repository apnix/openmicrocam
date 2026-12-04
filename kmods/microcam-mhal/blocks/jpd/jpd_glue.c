// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * JPD's place in mhal.ko: the start and stop the module's load and unload call, the "jpd" device with its
 * jpdclk file, the engine's device-tree node and clock, the caller's memory services, /proc/jpd.
 * Specification: docs/firmware/components/mhal-jpd.md §2.
 */
#include <linux/clk.h>
#include <linux/cdev.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <microcam_linux.h>

#include <mhal/core.h>
#include "jpd.h"

#define JPD_WANT_HZ	432000000UL

struct mhal_jpd_mma jpd_mma;
u8 jpd_dbg_level = 3;

static struct class *jpd_class;
static struct device *jpd_device;
static struct device_node *jpd_node;			/* found by the module init; the rate setting needs it */
static struct cdev jpd_cdev;
static bool jpd_class_own, jpd_cdev_added;	/* what the module exit takes down besides the device */
static const struct file_operations jpd_no_fops;	/* /dev/jpd does nothing */
static unsigned long jpd_clk_asked = JPD_WANT_HZ;	/* the engine rate last asked for through jpdclk */
static u32 jpd_inits;				/* calls of DrvJPDModuleInit */

static const unsigned long jpd_rates[] = { 432000000, 384000000, 320000000, 288000000, 172800000, 240000000 };

/* ---- device tree ---- */

int jpd_dev_find_bank(u32 id, u16 *bank, struct device_node **np)
{
	char compat[24];
	struct resource res;

	if (id)
		snprintf(compat, sizeof(compat), "sstar,njpd%u", id);
	else
		strscpy(compat, "sstar,njpd", sizeof(compat));
	*np = of_find_compatible_node(NULL, NULL, compat);
	if (!*np || of_address_to_resource(*np, 0, &res)) {
		pr_err("jpd: no %s node in the device tree\n", compat);
		return -ENODEV;
	}
	*bank = (res.start - MHAL_RIU_PHYS_BASE) >> 9;
	return 0;
}

/* ---- clock ---- */

/*
 * From the first two parents: climb to the asked rate, and once above it come down to the lowest rate that still
 * reaches it.
 */
static unsigned long pick_rate(struct clk *clk, unsigned long want)
{
	struct clk_hw *hw = __clk_get_hw(clk);
	unsigned long best = 0;
	int i;

	for (i = 0; i < 2; i++) {
		struct clk_hw *parent = clk_hw_get_parent_by_index(hw, i);
		unsigned long r;

		if (!parent)
			break;
		r = clk_hw_get_rate(parent);
		if (best < want && best < r)
			best = r;
		else if (want < best && want <= r && r <= best)
			best = r;
	}
	return best;
}

/* every clock of the engine's node to one rate (nothing before the module init found the node) */
void jpd_set_rate(unsigned long hz)
{
	int i, n;

	if (!jpd_node)
		return;
	n = of_clk_get_parent_count(jpd_node);
	for (i = 0; i < n; i++) {
		struct clk *c = of_clk_get(jpd_node, i);

		if (IS_ERR(c))
			continue;
		clk_set_rate(c, hz);
		clk_put(c);
	}
}

/* the engine clock running at the rate picked for 432 MHz; a rate it cannot take leaves it at the one it has */
void jpd_clock_start(struct jpd_dev *dev)
{
	struct clk *engine = of_clk_get_by_name(dev->np, "CKG_jpd");

	if (IS_ERR(engine)) {
		pr_err("jpd: no engine clock\n");
		return;
	}
	dev->clk[0] = engine;
	dev->clk[1] = of_clk_get(dev->np, 1);
	if (IS_ERR(dev->clk[1]))
		dev->clk[1] = NULL;
	clk_set_rate(engine, pick_rate(engine, JPD_WANT_HZ));
	clk_prepare(engine);
	if (clk_enable(engine)) {
		pr_err("jpd: the engine clock does not start\n");
		clk_unprepare(engine);
		return;
	}
	dev->clk_on = true;
}

void jpd_clock_stop(struct jpd_dev *dev)
{
	int i;

	for (i = 0; i < 2 && dev->clk_on; i++) {
		struct clk_hw *first;

		if (!dev->clk[i])
			continue;
		first = clk_hw_get_parent_by_index(__clk_get_hw(dev->clk[i]), 0);
		if (first)
			clk_set_parent(dev->clk[i], first->clk);
		clk_disable(dev->clk[i]);
		clk_unprepare(dev->clk[i]);
	}
	dev->clk_on = false;
	for (i = 0; i < 2; i++)
		if (dev->clk[i])
			clk_put(dev->clk[i]);
}

/* ---- the caller's memory ---- */

int jpd_buf_get(u32 dev, struct jpd_buf *b, const char *name)
{
	if (jpd_mma.alloc(dev, NULL, name ? name : "jpd_dma", b->size, &b->phys)) {
		pr_err("jpd: no memory for %s\n", name);
		b->phys = JPD_NO_PHYS;
		return -1;
	}
	b->va = jpd_mma.map(b->phys, b->size, 0);
	if (!b->va) {
		pr_err("jpd: %s cannot be mapped\n", name);
		jpd_mma.free(dev, b->phys);
		b->phys = JPD_NO_PHYS;
		return -1;
	}
	return 0;
}

void jpd_buf_put(u32 dev, struct jpd_buf *b)
{
	if (b->va)
		jpd_mma.unmap(b->va);
	b->va = NULL;
	if (b->phys == JPD_NO_PHYS)
		pr_err("jpd: freeing a buffer that has no memory\n");
	jpd_mma.free(dev, b->phys);
	b->phys = JPD_NO_PHYS;
}

/* ---- /proc/jpd ---- */

static struct proc_dir_entry *jpd_proc_dir;
static u32 jpd_proc_users;
static DEFINE_MUTEX(jpd_proc_lock);
static struct jpd_dev *jpd_proc_devs[JPD_DEVS];
/* the instance each of ctx_info and histdec_param shows, chosen by writing "<device> <instance>" to it */
struct jpd_pick {
	long dev, ctx;
};
static struct jpd_pick jpd_info_pick, jpd_hist_pick;

enum { PICK_NOTHING, PICK_USAGE, PICK_MISSING, PICK_FOUND };

static int pick_lookup(const struct jpd_pick *pk, struct jpd_ctx **ctx)
{
	struct jpd_dev *dev;

	*ctx = NULL;
	if (pk->dev < 0 || pk->ctx < 0)
		return PICK_USAGE;
	if (pk->ctx >= JPD_CTX_SLOTS)
		return PICK_NOTHING;
	dev = pk->dev < JPD_DEVS ? jpd_proc_devs[pk->dev] : NULL;
	*ctx = dev ? dev->ctx[pk->ctx] : NULL;
	return *ctx ? PICK_FOUND : PICK_MISSING;
}

static void pick_usage(struct seq_file *m, const char *file)
{
	seq_printf(m, "jpd: write \"<device> <instance>\" to /proc/jpd/%s to pick one\n", file);
}

static void pick_missing(struct seq_file *m, const struct jpd_pick *pk)
{
	seq_printf(m, "device %ld has no instance %ld\n", pk->dev, pk->ctx);
}

static int dev_info_show(struct seq_file *m, void *v)
{
	u32 i;

	for (i = 0; i < JPD_DEVS; i++)
		if (jpd_proc_devs[i])
			seq_printf(m, "device %u: bank %#x, interrupt %d, %u instances\n", i, jpd_proc_devs[i]->bank,
				   jpd_proc_devs[i]->irq, jpd_proc_devs[i]->nctx);
	return 0;
}

static int ctx_info_show(struct seq_file *m, void *v)
{
	struct jpd_ctx *ctx;

	switch (pick_lookup(&jpd_info_pick, &ctx)) {
	case PICK_USAGE:
		pick_usage(m, "ctx_info");
		break;
	case PICK_FOUND:
		seq_printf(m, "device %ld instance %ld: maximum %u x %u, progressive maximum %u x %u, picture %u x %u, output mode %u, "
			   "decoding %u, error %d\n", jpd_info_pick.dev, jpd_info_pick.ctx, ctx->max_w, ctx->max_h,
			   ctx->pmax_w, ctx->pmax_h, ctx->pic.width, ctx->pic.height, ctx->mode, ctx->started, ctx->err);
		break;
	case PICK_MISSING:
		pick_missing(m, &jpd_info_pick);
		break;
	}
	return 0;
}

static int decode_show(struct seq_file *m, void *v)
{
	struct jpd_ctx *ctx;
	struct jpd_pic *p;

	switch (pick_lookup(&jpd_hist_pick, &ctx)) {
	case PICK_USAGE:
		pick_usage(m, "histdec_param");
		return 0;
	case PICK_MISSING:
		pick_missing(m, &jpd_hist_pick);
		return 0;
	case PICK_NOTHING:
		return 0;
	}
	p = &ctx->pic;
	seq_printf(m, "device %ld instance %ld\n", jpd_hist_pick.dev, jpd_hist_pick.ctx);
	seq_printf(m, "output 0x%llx, error %d, debug level %u, mjpeg 0, picture kind 0, YUV422, output mode %u\n",
		   ctx->frame.out_phys[0], ctx->err, ctx->dbg, ctx->mode);
	seq_printf(m, "layout %u, output %u x %u, coded %u x %u, scaled %u x %u (line %u), scale-down %u (code %u)\n",
		   p->layout, p->out_w, p->out_h, p->width, p->height, p->view_w, p->view_h, p->view_line,
		   p->ratio, p->scale);
	seq_puts(m, "frames 0\n");
	return 0;
}

/* "<a> <b>": a choice for one of the two views, or for dev_info only an echo */
static ssize_t pick_write(const char __user *ubuf, size_t n, struct jpd_pick *pk)
{
	char buf[32];
	long a, b;

	if (n >= sizeof(buf))
		return -EINVAL;
	if (!access_ok(ubuf, n) || __copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = 0;
	if (sscanf(buf, "%ld %ld", &a, &b) != 2)
		return n;
	if (!pk) {
		pr_info("jpd: dev_info got %ld %ld\n", a, b);
		return n;
	}
	pk->dev = a;
	pk->ctx = b;
	return n;
}

static ssize_t dev_info_write(struct file *f, const char __user *b, size_t n, loff_t *pos)
{
	return pick_write(b, n, NULL);
}

static ssize_t ctx_info_write(struct file *f, const char __user *b, size_t n, loff_t *pos)
{
	return pick_write(b, n, &jpd_info_pick);
}

static ssize_t decode_write(struct file *f, const char __user *b, size_t n, loff_t *pos)
{
	return pick_write(b, n, &jpd_hist_pick);
}

static int dev_info_open(struct inode *i, struct file *f)
{
	return single_open(f, dev_info_show, NULL);
}

static int ctx_info_open(struct inode *i, struct file *f)
{
	return single_open(f, ctx_info_show, NULL);
}

static int decode_open(struct inode *i, struct file *f)
{
	return single_open(f, decode_show, NULL);
}

static const struct proc_ops dev_info_fops =
	PROC_OPS(dev_info_open, seq_read, dev_info_write, seq_lseek, single_release);
static const struct proc_ops ctx_info_fops =
	PROC_OPS(ctx_info_open, seq_read, ctx_info_write, seq_lseek, single_release);
static const struct proc_ops decode_fops = PROC_OPS(decode_open, seq_read, decode_write, seq_lseek, single_release);

void jpd_proc_add(struct jpd_dev *dev)
{
	mutex_lock(&jpd_proc_lock);
	if (dev->id < JPD_DEVS)
		jpd_proc_devs[dev->id] = dev;
	if (!jpd_proc_users++) {
		jpd_proc_dir = proc_mkdir("jpd", NULL);
		proc_create_data("dev_info", 0644, jpd_proc_dir, &dev_info_fops, NULL);
		proc_create_data("ctx_info", 0644, jpd_proc_dir, &ctx_info_fops, NULL);
		proc_create_data("histdec_param", 0644, jpd_proc_dir, &decode_fops, NULL);
	}
	mutex_unlock(&jpd_proc_lock);
}

void jpd_proc_remove(struct jpd_dev *dev)
{
	mutex_lock(&jpd_proc_lock);
	if (dev->id < JPD_DEVS && jpd_proc_devs[dev->id] == dev)
		jpd_proc_devs[dev->id] = NULL;
	if (jpd_proc_users && !--jpd_proc_users) {
		remove_proc_entry("dev_info", jpd_proc_dir);
		remove_proc_entry("ctx_info", jpd_proc_dir);
		remove_proc_entry("histdec_param", jpd_proc_dir);
		remove_proc_entry("jpd", NULL);
		jpd_proc_dir = NULL;
	}
	mutex_unlock(&jpd_proc_lock);
}

/* ---- the jpd device and its jpdclk file ---- */

/* the rates offered; the rate last asked for goes to the log */
static ssize_t jpdclk_show(struct device *d, struct device_attribute *attr, char *buf)
{
	char *p = buf;
	u32 i;

	p += sprintf(p, "jpdclk rates (Hz):\n");
	for (i = 0; i < ARRAY_SIZE(jpd_rates); i++)
		p += sprintf(p, "%lu\n", jpd_rates[i]);
	pr_info("jpd: the engine clock was asked for %lu Hz\n", jpd_clk_asked);
	return p - buf;
}

static void jpdclk_usage(void)
{
	u32 i;

	pr_info("jpd: write \"0 clk=<rate>\" to jpdclk, a rate of:");
	for (i = 0; i < ARRAY_SIZE(jpd_rates); i++)
		pr_cont(" %lu", jpd_rates[i]);
	pr_cont("\n");
}

/* "0 clk=<rate in Hz>", words parted by single spaces: the engine clock set to the rate (a rate of 0 is no rate) */
static ssize_t jpdclk_store(struct device *d, struct device_attribute *attr, const char *buf, size_t n)
{
	char line[64], *rest = line, *id, *name, *value;
	long rate;

	strscpy(line, buf, min(n + 1, sizeof(line)));
	id = strsep(&rest, " ");
	value = strsep(&rest, " ");
	name = value ? strsep(&value, "=") : NULL;
	if (!name || strncmp(name, "clk", 3) || !value || simple_strtol(id, NULL, 10)) {
		jpdclk_usage();
		return n;
	}
	rate = simple_strtol(value, NULL, 10);
	if (rate) {
		jpd_clk_asked = rate;
		jpd_set_rate(rate);
		pr_info("jpd: clock set to %ld Hz\n", rate);
	}
	return n;
}

static DEVICE_ATTR(jpdclk, 0644, jpdclk_show, jpdclk_store);

/* the first call finds the class, every later one adds the character device (with no operations); the "jpd"
 * device and the engine's node are taken once */
int DrvJPDModuleInit(void)
{
	if (jpd_inits++) {
		cdev_init(&jpd_cdev, &jpd_no_fops);
		jpd_cdev_added = !cdev_add(&jpd_cdev, MKDEV(250, 251), 1);
		if (!jpd_cdev_added)
			pr_err("jpd: no character device\n");
	} else {
		jpd_class = msys_get_sysfs_class();
		jpd_class_own = !jpd_class;
		if (jpd_class_own)
			jpd_class = class_create("jpd_class");
	}
	if (!jpd_device) {
		jpd_device = device_create(jpd_class, NULL, MKDEV(250, 251), NULL, "jpd");
		device_create_file(jpd_device, &dev_attr_jpdclk);
	}
	if (!jpd_node)
		jpd_node = of_find_compatible_node(NULL, NULL, "sstar,njpd");
	if (!jpd_node)
		pr_err("jpd: no sstar,njpd node in the device tree\n");
	return jpd_node != NULL;
}

/* the module exit takes down what the inits put up: the device and its file, the character device, our own class */
void DrvJPDModuleExit(void)
{
	pr_info("jpd: module exit\n");
	if (jpd_device) {
		device_remove_file(jpd_device, &dev_attr_jpdclk);
		device_destroy(jpd_class, MKDEV(250, 251));
		jpd_device = NULL;
	}
	if (jpd_cdev_added) {
		cdev_del(&jpd_cdev);
		jpd_cdev_added = false;
	}
	if (jpd_class_own)
		class_destroy(jpd_class);
	jpd_class = NULL;
	jpd_class_own = false;
	jpd_inits = 0;
}
