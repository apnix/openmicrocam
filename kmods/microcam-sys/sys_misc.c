// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: what stands beside the engine — /dev/mi_poll and its poll objects (ifaces §4), the HW timer (§8), the
 * MI log (§9) with its view, and the tables config_tool writes at load (§2.6, §10.2).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/poll.h>
#include <linux/file.h>
#include <linux/uaccess.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_address.h>
#include <linux/kmod.h>
#include <linux/kthread.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <asm/pgtable.h>
#include <linux/seq_file.h>
#include "sys.h"

/* ======================================================================================================== */
/* /dev/mi_poll and poll objects (ifaces §4)                                                                 */
/* ======================================================================================================== */


struct poll_obj {			/* the id user space holds is its address */
	void *owner;
	wait_queue_head_t wq;
	u32 rsv[2];
	poll_state_fn state;		/* bit 0 readable, bit 1 writable */
	poll_release_fn release;
	atomic_t ref;
};

static dev_t poll_devt;
static struct cdev poll_cdev;

static int pollf_open(struct inode *i, struct file *f)
{
	f->private_data = NULL;
	return 0;
}

static long pollf_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	f->private_data = (void *)arg;
	return 0;
}

static unsigned int pollf_poll(struct file *f, poll_table *wait)
{
	struct poll_obj *o = f->private_data;
	unsigned int m = 0;
	int s;

	if (!o)
		return POLLERR;
	poll_wait(f, &o->wq, wait);
	s = o->state ? o->state(o) : 0;
	if (s & 1)
		m |= POLLIN | POLLRDNORM;
	if (s & 2)
		m |= POLLOUT | POLLWRNORM;
	return m;
}

static const struct file_operations poll_fops = {
	.owner = THIS_MODULE, .open = pollf_open, .unlocked_ioctl = pollf_ioctl, .poll = pollf_poll,
};

int poll_dev_init(void)
{
	int r = alloc_chrdev_region(&poll_devt, 0, 1, "mi_poll");

	if (r)
		return r;
	cdev_init(&poll_cdev, &poll_fops);
	r = cdev_add(&poll_cdev, poll_devt, 1);
	if (r)
		unregister_chrdev_region(poll_devt, 1);
	return r;
}

void poll_dev_exit(void)
{
	cdev_del(&poll_cdev);
	unregister_chrdev_region(poll_devt, 1);
}

/* create the object in *slot, or take a reference on the one there */
int MI_COMMON_CreatePoll(struct poll_obj **slot, poll_state_fn state, poll_release_fn release)
{
	struct poll_obj *o = *slot;

	if (o) {
		atomic_inc(&o->ref);
		return 0;
	}
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return E_NOMEM;
	init_waitqueue_head(&o->wq);
	o->state = state;
	o->release = release;
	atomic_set(&o->ref, 1);
	*slot = o;
	return 0;
}
EXPORT_SYMBOL(MI_COMMON_CreatePoll);

int MI_COMMON_PollRelease(struct poll_obj **slot)
{
	struct poll_obj *o = *slot;

	if (!o)
		return 0;
	if (atomic_dec_return(&o->ref))
		return 0;
	*slot = NULL;
	if (o->release)
		o->release(o);
	kfree(o);
	return 0;
}
EXPORT_SYMBOL(MI_COMMON_PollRelease);

int MI_COMMON_WakeUpClient(struct poll_obj *o)
{
	if (o)
		wake_up_interruptible(&o->wq);
	return 0;
}
EXPORT_SYMBOL(MI_COMMON_WakeUpClient);

void poll_wake(void *obj)
{
	MI_COMMON_WakeUpClient(obj);
}

/* an output port is readable while its user FIFO holds something */
static int port_state(void *obj)
{
	struct poll_obj *o = obj;
	struct sys_out *p = o->owner;

	return p && p->fifo_cnt ? 1 : 0;
}

static void port_poll_gone(void *obj)
{
	struct poll_obj *o = obj;
	struct sys_out *p = o->owner;

	if (p)
		p->fd = -1;
}

int poll_get(struct sys_out *o, u32 *id)
{
	struct poll_obj **slot = (struct poll_obj **)&o->poll;
	int r = MI_COMMON_CreatePoll(slot, port_state, port_poll_gone);

	if (r)
		return r;
	(*slot)->owner = o;
	*id = (u32)(uintptr_t)*slot;
	return 0;
}

/* the poll object a /dev/mi_poll fd stands for, its reference dropped (ioctl 0x18) */
int poll_close(int fd)
{
	struct file *f = fget(fd);
	struct poll_obj *o;

	if (!f)
		return E_PARAM;
	o = f->private_data;
	fput(f);
	if (!o)
		return E_PARAM;
	if (atomic_read(&o->ref) == 1 && o->owner)
		((struct sys_out *)o->owner)->poll = NULL;
	if (atomic_dec_and_test(&o->ref)) {
		if (o->release)
			o->release(o);
		kfree(o);
	}
	return 0;
}

/* ======================================================================================================== */
/* the HW timer (ifaces §8): a 1-ms tick of a spare SoC timer, up to 16 callbacks                             */
/* ======================================================================================================== */

#define TIMER_SLOTS	16

struct tslot {
	void *h;
	void (*cb)(void *);
	void *arg;
	u8 used, on;
	u32 count, period;
};

static struct {
	bool irq_on;
	void __iomem *regs;
	int irq;
	bool running;
	struct tslot s[TIMER_SLOTS];
} *tm;
static DEFINE_SPINLOCK(timer_lock);
static DEFINE_MUTEX(timer_mutex);

static irqreturn_t timer_irq(int irq, void *dev)
{
	unsigned long f;
	u32 i;

	spin_lock_irqsave(&timer_lock, f);
	for (i = 0; tm && i < TIMER_SLOTS; i++) {
		struct tslot *s = &tm->s[i];

		if (!s->used || !s->on || !s->period)
			continue;
		if (++s->count >= s->period) {
			s->count = 0;
			s->cb(s->arg);
		}
	}
	spin_unlock_irqrestore(&timer_lock, f);
	return IRQ_HANDLED;
}

static int hwtimer_open(void)
{
	struct device_node *n = of_find_compatible_node(NULL, NULL, "sstar,timer");
	struct resource res;

	if (!n)
		return 0x1f;
	if (of_address_to_resource(n, 0, &res))
		return 0x1f;
	tm->regs = ioremap(res.start, resource_size(&res));
	tm->irq = irq_of_parse_and_map(n, 0);
	if (!tm->regs || !tm->irq)
		return 0x1f;
	if (request_threaded_irq(tm->irq, timer_irq, NULL, IRQF_SHARED, "sys-hwtimer-handler", tm))
		return 0x1f;
	tm->irq_on = true;
	return 0;
}

int hwtimer_register(void *h, void (*cb)(void *), void *arg, u32 period, u32 *slot)
{
	unsigned long f;
	u32 i;
	int r;

	mutex_lock(&timer_mutex);
	if (!tm) {
		tm = kzalloc(sizeof(*tm), GFP_KERNEL);
		if (!tm) {
			mutex_unlock(&timer_mutex);
			return 0xc;
		}
		r = hwtimer_open();
		if (r) {
			if (tm->regs)
				iounmap(tm->regs);
			kfree(tm);
			tm = NULL;
			mutex_unlock(&timer_mutex);
			return r;
		}
	}
	for (i = 0; i < TIMER_SLOTS; i++)
		if (tm->s[i].used && tm->s[i].h == h && tm->s[i].cb == cb && tm->s[i].arg == arg) {
			mutex_unlock(&timer_mutex);
			return 0x12;
		}
	spin_lock_irqsave(&timer_lock, f);
	for (i = 0; i < TIMER_SLOTS && tm->s[i].used; i++)
		;
	if (i < TIMER_SLOTS)
		tm->s[i] = (struct tslot){ h, cb, arg, 1, 0, 0, period };
	spin_unlock_irqrestore(&timer_lock, f);
	mutex_unlock(&timer_mutex);
	if (i == TIMER_SLOTS)
		return 0x1f;
	*slot = i;
	return 0;
}

int hwtimer_enable(void *h, u32 slot)
{
	unsigned long f;

	if (!tm || slot >= TIMER_SLOTS)
		return E_PARAM;
	spin_lock_irqsave(&timer_lock, f);
	BUG_ON(!tm->s[slot].used || tm->s[slot].h != h);
	tm->s[slot].on = 1;
	if (!tm->running) {
		writew(0, tm->regs + 0x0c);
		writew(12000, tm->regs + 0x08);
		writew(readw(tm->regs + 0x18), tm->regs + 0x18);
		writew(readw(tm->regs) | 0x101, tm->regs);
		tm->running = true;
	}
	spin_unlock_irqrestore(&timer_lock, f);
	return 0;
}

int hwtimer_disable(void *h, u32 slot)
{
	unsigned long f;
	u32 i;
	bool any = false;

	if (!tm || slot >= TIMER_SLOTS)
		return E_PARAM;
	spin_lock_irqsave(&timer_lock, f);
	BUG_ON(!tm->s[slot].used || tm->s[slot].h != h);
	tm->s[slot].on = 0;
	for (i = 0; i < TIMER_SLOTS; i++)
		any |= tm->s[i].on;
	if (!any && tm->running) {
		writew(readw(tm->regs) | 2, tm->regs);
		tm->running = false;
	}
	spin_unlock_irqrestore(&timer_lock, f);
	return 0;
}

int hwtimer_unregister(void *h, u32 slot)
{
	unsigned long f;
	u32 i;
	bool any = false;

	if (!tm || slot >= TIMER_SLOTS)
		return E_PARAM;
	mutex_lock(&timer_mutex);
	spin_lock_irqsave(&timer_lock, f);
	BUG_ON(!tm->s[slot].used || tm->s[slot].h != h);
	memset(&tm->s[slot], 0, sizeof(tm->s[slot]));
	for (i = 0; i < TIMER_SLOTS; i++)
		any |= tm->s[i].used;
	spin_unlock_irqrestore(&timer_lock, f);
	if (!any) {
		free_irq(tm->irq, tm);
		iounmap(tm->regs);
		kfree(tm);
		tm = NULL;
	}
	mutex_unlock(&timer_mutex);
	return 0;
}

int mi_sys_RegisterHwTimer(void *h, void (*cb)(void *), void *arg, u32 period, u32 *slot)
{
	return hwtimer_register(h, cb, arg, period, slot);
}
EXPORT_SYMBOL(mi_sys_RegisterHwTimer);

int mi_sys_UnRegisterHwTimer(void *h, u32 slot)
{
	return hwtimer_unregister(h, slot);
}
EXPORT_SYMBOL(mi_sys_UnRegisterHwTimer);

int mi_sys_EnableTimer(void *h, u32 slot)
{
	return hwtimer_enable(h, slot);
}
EXPORT_SYMBOL(mi_sys_EnableTimer);

int mi_sys_DisableTimer(void *h, u32 slot)
{
	return hwtimer_disable(h, slot);
}
EXPORT_SYMBOL(mi_sys_DisableTimer);

int mi_sys_ModTimer(void *h, u32 slot, u32 period)
{
	unsigned long f;

	if (!tm || slot >= TIMER_SLOTS)
		return E_PARAM;
	spin_lock_irqsave(&timer_lock, f);
	tm->s[slot].period = period;
	spin_unlock_irqrestore(&timer_lock, f);
	return 0;
}
EXPORT_SYMBOL(mi_sys_ModTimer);

/* ======================================================================================================== */
/* the MI log (ifaces §9)                                                                                    */
/* ======================================================================================================== */

static int log_kib = 1024;
module_param_named(logBufSize, log_kib, int, 0444);
MODULE_PARM_DESC(logBufSize, "set KBytes size of mma buf:\"sys-logBuffer\"");

#define LOG_LINE	256
#define LOG_MAX		(1 << 20)
#define DISK_CHUNK	(96 * 1024)

static struct {
	bool up;
	int mode;			/* 0 printk, 1 the ring buffer and the log file */
	char path[128];
	char store[128];
	u64 pa;
	char *buf;
	u32 size, w, r;
	u64 total;
	spinlock_t lock;
	wait_queue_head_t wq;
	struct task_struct *disk;
	u32 levels[MODULES];
} mlog = { .store = "/mnt" };

int MI_COMMON_Print(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vprintk(fmt, ap);
	va_end(ap);
	return n;
}
EXPORT_SYMBOL(MI_COMMON_Print);

static int common_level(const char *prefix, const char *fmt, va_list ap)
{
	char line[LOG_LINE];

	vsnprintf(line, sizeof(line), fmt, ap);
	return printk("%s%s", prefix, line);
}

int MI_COMMON_Info(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = common_level(KERN_INFO, fmt, ap);
	va_end(ap);
	return n;
}
EXPORT_SYMBOL(MI_COMMON_Info);

int MI_COMMON_Warning(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = common_level(KERN_WARNING, fmt, ap);
	va_end(ap);
	return n;
}
EXPORT_SYMBOL(MI_COMMON_Warning);

int MI_COMMON_Error(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = common_level(KERN_ERR, fmt, ap);
	va_end(ap);
	return n;
}
EXPORT_SYMBOL(MI_COMMON_Error);

static void ring_write(const char *s, u32 n)
{
	unsigned long f;
	u32 i;

	spin_lock_irqsave(&mlog.lock, f);
	for (i = 0; i < n; i++) {
		mlog.buf[mlog.w] = s[i];
		mlog.w = (mlog.w + 1) % mlog.size;
		if (mlog.w == mlog.r)
			mlog.r = (mlog.r + 1) % mlog.size;
	}
	mlog.total += n;
	spin_unlock_irqrestore(&mlog.lock, f);
	wake_up(&mlog.wq);
}

int MI_SYS_LOG_IMPL_PrintLog(const char *fmt, ...)
{
	char line[LOG_LINE];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n >= LOG_LINE)
		strcpy(line + LOG_LINE - 5, "...\n");
	if (!mlog.up || !mlog.mode || !mlog.buf)
		return printk("%s", line);
	ring_write(line, strlen(line));
	return n;
}
EXPORT_SYMBOL(MI_SYS_LOG_IMPL_PrintLog);

static bool log_has_text(void)
{
	return mlog.w != mlog.r;
}

/* mode 1: the ring's text appended to <path>/mi.log; it sleeps while there is none */
static int log_disk(void *arg)
{
	char *chunk = vmalloc(DISK_CHUNK);

	while (!kthread_should_stop()) {
		unsigned long f;
		u32 n = 0;
		char file[160];
		struct file *out;

		wait_event_interruptible(mlog.wq, (mlog.mode && log_has_text()) || kthread_should_stop());
		if (kthread_should_stop() || !chunk)
			break;
		spin_lock_irqsave(&mlog.lock, f);
		while (mlog.r != mlog.w && n < DISK_CHUNK) {
			chunk[n++] = mlog.buf[mlog.r];
			mlog.r = (mlog.r + 1) % mlog.size;
		}
		spin_unlock_irqrestore(&mlog.lock, f);
		snprintf(file, sizeof(file), "%s/mi.log", mlog.path);
		scoped_with_init_fs()
			out = filp_open(file, O_WRONLY | O_CREAT | O_APPEND | O_LARGEFILE, 0644);
		if (!IS_ERR(out)) {
			kernel_write(out, chunk, n, &out->f_pos);
			filp_close(out, NULL);
		}
	}
	vfree(chunk);
	return 0;
}

static const char *const level_names[] = { "NONE", "ERR", "WRN", "KMSG", "API", "INFO", "DEBUG", "TRACE", "ALL" };

/* a module's level: the debug_level parameter of mi_<name>, 2 when there is none */
static u32 module_level(u32 m)
{
	char path[96], c = 0;
	struct file *f;
	loff_t pos = 0;

	snprintf(path, sizeof(path), "/sys/module/mi_%s/parameters/debug_level", mod_names[m]);
	f = filp_open(path, O_RDONLY | O_LARGEFILE, 0644);
	if (IS_ERR(f))
		return 2;
	if (kernel_read(f, &c, 1, &pos) != 1 || c < '0' || c > '9')
		c = '2';
	filp_close(f, NULL);
	return c - '0';
}

static int log_info_show(struct seq_file *s, void *v)
{
	u32 i;

	if (!mlog.up) {
		seq_puts(s, "    Log module not init\n");
		return 0;
	}
	seq_puts(s, "---------------- Log Path ------------------------\n");
	seq_printf(s, "log path:  %s\n", mlog.path);
	seq_puts(s, "---------------- Store Path ----------------------\n");
	seq_printf(s, "store path:  %s\n", mlog.store);
	seq_puts(s, "---------------- Module Log Level ----------------\n");
	seq_puts(s, "Log module\t  Level\n");
	seq_puts(s, "--------------------------\n");
	for (i = 0; i < MODULES; i++) {
		char name[24];

		mlog.levels[i] = module_level(i);
		snprintf(name, sizeof(name), "mi_%s", mod_names[i]);
		seq_printf(s, "%-16s  %d(%s)\n", name, mlog.levels[i],
			   mlog.levels[i] < ARRAY_SIZE(level_names) ? level_names[mlog.levels[i]] : "");
	}
	seq_puts(s, "\nhelp example:\n");
	seq_puts(s, "echo mi_sys=2 > /proc/mi_modules/mi_log_info \n");
	seq_puts(s, "echo mi_vdisp=1 > /proc/mi_modules/mi_log_info \n");
	seq_puts(s, "echo log=/mnt > /proc/mi_modules/mi_log_info \n");
	seq_puts(s, "echo storepath=/mnt > /proc/mi_modules/mi_log_info \n");
	return 0;
}

static int log_info_open(struct inode *i, struct file *f)
{
	return single_open(f, log_info_show, NULL);
}

/* a module's level into the debug_level parameter of mi_<name> (one digit) */
static void set_module_level(u32 m, u32 level)
{
	char path[96], v = '0' + level;
	loff_t pos = 0;
	struct file *f;

	mlog.levels[m] = level;
	snprintf(path, sizeof(path), "/sys/module/mi_%s/parameters/debug_level", mod_names[m]);
	f = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC | O_LARGEFILE, 0644);
	if (IS_ERR(f))
		return;
	kernel_write(f, &v, 1, &pos);
	filp_close(f, NULL);
}

static void log_help(void)
{
	pr_info("To modify the level, use command line in shell: \n");
	pr_info("    echo module_name = level_number > /proc/msp/log\n");
	pr_info("    level_number: 0-fatal, 1-error, 2-warning, 3-info\n");
	pr_info("    example: 'echo HI_DEMUX=3 > /proc/msp/log'\n");
	pr_info("    will change log levle of module \"HI_DEMUX\" to 3, then, \n");
	pr_info("all message with level higher than \"info\" will be printed.\n");
	pr_info("Use 'echo \"all = x\" > /proc/msp/log' to change all modules.\n");
	pr_info("\n\nTo modify the log path, use command line in shell: \n");
	pr_info("Use 'echo \"log = x\" > /proc/msp/log' to set log path.\n");
	pr_info("Use 'echo \"log = /dev/null\" > /proc/msp/log' to close log udisk output.\n");
	pr_info("    example: 'echo log=/home > /proc/msp/log'\n");
	pr_info("\n\nTo modify the debug file store path, use command line in shell: \n");
	pr_info("Use 'echo \"storepath = x\" > /proc/msp/log' to set debug file path.\n");
	pr_info("    example: 'echo storepath=/tmp > /proc/msp/log'\n");
}

/* log=<dir> | storepath=<dir> | mi_<module>=<level> | all=<level> | help; spaces are ignored */
static ssize_t log_info_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char raw[128] = "", buf[128] = "", *val;
	size_t len = min_t(size_t, n, 0x7f), i, j;
	long level;
	u32 m;

	if (copy_from_user(raw, u, len))
		return -EFAULT;
	if (!mlog.up)
		return len;
	for (i = j = 0; i < len && raw[i]; i++)
		if (raw[i] != ' ' && raw[i] != '\n')
			buf[j++] = raw[i];
	if (!strncasecmp("help", raw, 4))
		log_help();
	val = strchr(buf, '=');
	if (!val || !val[1])
		return len;
	*val++ = 0;
	if (!strncasecmp("log", buf, 4)) {
		strscpy(mlog.path, val, sizeof(mlog.path));
		mlog.mode = strcmp(val, "/dev/null") ? 1 : 0;
		wake_up(&mlog.wq);
		return len;
	}
	if (!strncasecmp("storepath", buf, 10)) {
		strscpy(mlog.store, val, sizeof(mlog.store));
		return len;
	}
	if (kstrtol(val, 10, &level) || level < 0 || level > 9)
		return len;
	if (!strncasecmp("all", buf, 4)) {
		for (m = 0; m < MODULES; m++)
			set_module_level(m, level);
		return len;
	}
	for (m = 0; m < MODULES; m++) {
		char name[24];

		snprintf(name, sizeof(name), "mi_%s", mod_names[m]);
		if (!strncasecmp(name, buf, 0x1c)) {
			set_module_level(m, level);
			break;
		}
	}
	return len;
}

const struct proc_ops log_info_ops = PROC_OPS(log_info_open, seq_read, log_info_write, seq_lseek, single_release);

int log_init(void)
{
	u32 i;

	spin_lock_init(&mlog.lock);
	init_waitqueue_head(&mlog.wq);
	for (i = 0; i < MODULES; i++)
		mlog.levels[i] = 2;
	if (log_kib > 0) {
		mlog.size = min_t(u32, ALIGN(log_kib * 1024, 0x1000), LOG_MAX);
		if (!mma_alloc(NULL, "sys-logBuffer", mlog.size, &mlog.pa, 0, 0)) {
			mlog.buf = mem_vmap(mlog.pa, mlog.size, false);
			if (mlog.buf)
				mlog.disk = kthread_run(log_disk, NULL, "mi_log");
		}
	}
	mlog.up = true;
	return 0;
}

void log_exit(void)
{
	mlog.up = false;
	if (mlog.disk && !IS_ERR(mlog.disk))
		kthread_stop(mlog.disk);
	if (mlog.buf)
		mem_vunmap(mlog.buf);
	if (mlog.pa)
		mma_free(mlog.pa);
}

/* ======================================================================================================== */
/* the tables config_tool writes at load (ifaces §2.6, §10.2; config_tool.md)                                */
/* ======================================================================================================== */

/* the copy in /config (miservice), the same bytes as the stock's /misc one: 7.3 has no MISC file system to mount */
static char *ini_path = "/config/config.ini";
module_param_named(config_ini_path, ini_path, charp, 0444);
static char *pq_path = "/misc/PQConfig.ini";
module_param_named(config_pq_path, pq_path, charp, 0444);

#define MMAP_ITEMS	24
#define PANELS		100
#define PANEL_REC	0x170

/* an mmap.ini item: its name, and the record MI_SYSCFG_GetMmapInfo hands its callers (config_tool.md §2.4) */
struct mmap_rec {
	u8 gid, layer, miu, cma;
	u32 addr, size, align, type;
};
struct mmap_item {
	char *name;
	struct mmap_rec r;
};

static struct {
	u32 total, miu0, miu1, boundary, items, align4k, miu1_on;
} meminfo;
static struct mmap_item items[MMAP_ITEMS];

struct sys_config {
	u8 dlc;
	u8 rsv[3];
	u32 count;
	u8 panel[PANELS][PANEL_REC];
};
static struct sys_config cfg;

static u8 pq_head[0x24];
static const char *const pq_names[] = { "motion_table", "motion_hdmi_dtv_table", "motion_comp_pc_table",
					"misc_param_table", "misc_luma_table", "noise_table", "misc_table", "pq_table" };
static void *pq_tables[8];
static u32 pq_sizes[8];

int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_rec **out)
{
	u32 i;

	if (!name)
		return 0;
	for (i = 0; i < meminfo.items && i < MMAP_ITEMS; i++)
		if (items[i].name && !strcmp(items[i].name, name)) {
			*out = &items[i].r;
			return 1;
		}
	return 0;
}
EXPORT_SYMBOL(MI_SYSCFG_GetMmapInfo);

int MI_SYSCFG_GetMemoryInfo(void **out)
{
	if (!meminfo.items)
		return 0;
	*out = &meminfo;
	return 1;
}
EXPORT_SYMBOL(MI_SYSCFG_GetMemoryInfo);

void *MI_SYSCFG_GetPanelInfo(u32 intf, u32 timing)
{
	u32 i;

	for (i = 0; i < cfg.count && i < PANELS; i++) {
		u8 *r = cfg.panel[i];

		if (*(u32 *)(r + 0x84) == intf && (timing == 0x38 || *(u32 *)(r + 0x88) == timing))
			return r;
	}
	return NULL;
}
EXPORT_SYMBOL(MI_SYSCFG_GetPanelInfo);

void *MI_SYSCFG_GetPqTbl(u32 *size)
{
	*size = pq_sizes[7];
	return pq_sizes[7] ? pq_tables[7] : NULL;
}
EXPORT_SYMBOL(MI_SYSCFG_GetPqTbl);

u8 MI_SYSCFG_GetDLCTableCount(void)
{
	return cfg.dlc;
}
EXPORT_SYMBOL(MI_SYSCFG_GetDLCTableCount);

/* memory_info: seven numbers */
static int meminfo_show(struct seq_file *s, void *v)
{
	if (!meminfo.items)
		return -126;
	seq_printf(s, "u32TotalSize=%u u32Miu0Size=%u u32Miu1Size=%u u32MiuBoundary=%u u32MmapItemsNum=%u bIs4kAlign=%u "
		   "bMiu1Enable=%u\n", meminfo.total, meminfo.miu0, meminfo.miu1, meminfo.boundary, meminfo.items,
		   meminfo.align4k, meminfo.miu1_on);
	return 0;
}

static int meminfo_open(struct inode *i, struct file *f)
{
	return single_open(f, meminfo_show, NULL);
}

static ssize_t meminfo_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char buf[160];
	u32 v[7];

	if (n >= sizeof(buf) || copy_from_user(buf, u, n))
		return -EINVAL;
	buf[n] = 0;
	if (sscanf(buf, "%i %i %i %i %i %i %i", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 7)
		return -EINVAL;
	meminfo.total = v[0], meminfo.miu0 = v[1], meminfo.miu1 = v[2], meminfo.boundary = v[3];
	meminfo.items = v[4], meminfo.align4k = v[5], meminfo.miu1_on = v[6];
	return n;
}

static const struct proc_ops meminfo_ops = PROC_OPS(meminfo_open, seq_read, meminfo_write, seq_lseek, single_release);

/* mmap_info: the record at the file position */
static ssize_t mmap_read(struct file *f, char __user *u, size_t n, loff_t *pos)
{
	char line[200];
	struct mmap_item *it;
	int len;

	if (*pos >= meminfo.items || *pos >= MMAP_ITEMS)
		return 0;
	it = &items[*pos];
	len = snprintf(line, sizeof(line),
		       "%s:GID=%d,Addr=0x%x,Size=0x%x,Layer=%d,Align=0x%x,MemoryType=0x%x,MiuNo=%d,CMAID=%d\n",
		       it->name ? it->name : "", it->r.gid, it->r.addr, it->r.size, it->r.layer, it->r.align, it->r.type,
		       it->r.miu, it->r.cma);
	len = min_t(int, len, n);
	if (copy_to_user(u, line, len))
		return -EFAULT;
	return len;
}

static ssize_t mmap_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char buf[200], name[64];
	u32 gid, addr, size, layer, align, type, miu, cma;
	struct mmap_item *it;

	if (*pos >= meminfo.items || *pos >= MMAP_ITEMS) {
		log_err("mmap_info item %lld beyond %u\n", *pos, meminfo.items);
		return -EINVAL;
	}
	if (n >= sizeof(buf) || copy_from_user(buf, u, n))
		return -EINVAL;
	buf[n] = 0;
	if (sscanf(buf, "%63s %u %u %u %u %u %u %u %u", name, &gid, &addr, &size, &layer, &align, &type, &miu,
		   &cma) != 9)
		return -EINVAL;
	it = &items[*pos];
	kfree(it->name);
	it->name = kstrdup(name, GFP_KERNEL);
	it->r.gid = gid, it->r.addr = addr, it->r.size = size, it->r.layer = layer;
	it->r.align = align, it->r.type = type, it->r.miu = miu, it->r.cma = cma;
	return n;
}

static loff_t raw_seek(struct file *f, loff_t off, int whence)
{
	return fixed_size_llseek(f, off, whence, 0x7fffffff);
}

static const struct proc_ops mmap_ops = PROC_OPS(NULL, mmap_read, mmap_write, raw_seek, NULL);

/* config_info: the binary block at the position; each panel's three user arrays copied in */
static ssize_t config_read(struct file *f, char __user *u, size_t n, loff_t *pos)
{
	size_t off = *pos;

	if (off >= sizeof(cfg))
		return 0;
	n = min(n, sizeof(cfg) - off);
	if (copy_to_user(u, (u8 *)&cfg + off, n))
		return -EFAULT;
	return n;
}

static void *copy_array(u32 uptr, u32 len)
{
	void *k;

	if (!uptr || !len || len > 0x10000)
		return NULL;
	k = kmalloc(len, GFP_KERNEL);
	if (k && copy_from_user(k, (void __user *)(uintptr_t)uptr, len)) {
		kfree(k);
		k = NULL;
	}
	return k;
}

static ssize_t config_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	size_t off = *pos;
	u32 i;

	if (off >= sizeof(cfg))
		return -EINVAL;
	n = min(n, sizeof(cfg) - off);
	if (copy_from_user((u8 *)&cfg + off, u, n))
		return -EFAULT;
	for (i = 0; i < cfg.count && i < PANELS; i++) {
		u8 *r = cfg.panel[i];

		*(void **)(r + 0xf4) = copy_array(*(u32 *)(r + 0xf4), *(u32 *)(r + 0xf8) * 4);
		*(void **)(r + 0xfc) = copy_array(*(u32 *)(r + 0xfc), *(u32 *)(r + 0x100) * 4);
		*(void **)(r + 0x140) = copy_array(*(u32 *)(r + 0x140), *(u32 *)(r + 0x144));
	}
	return n;
}

static const struct proc_ops config_ops = PROC_OPS(NULL, config_read, config_write, raw_seek, NULL);

static ssize_t pq_read(struct file *f, char __user *u, size_t n, loff_t *pos)
{
	if (n < sizeof(pq_head))
		return -EINVAL;
	if (copy_to_user(u, pq_head, sizeof(pq_head)))
		return -EFAULT;
	return sizeof(pq_head);
}

static ssize_t pq_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	if (n < sizeof(pq_head) || copy_from_user(pq_head, u, sizeof(pq_head)))
		return -EINVAL;
	return n;
}

static const struct proc_ops pq_ops = PROC_OPS(NULL, pq_read, pq_write, raw_seek, NULL);

static u32 table_size(int t)
{
	if (t == 7)
		return *(u32 *)(pq_head + 0x20);
	return pq_head[0x11 + 2 * t] * pq_head[0x12 + 2 * t];
}

static ssize_t table_read(struct file *f, char __user *u, size_t n, loff_t *pos)
{
	int t = (int)(uintptr_t)pde_data(file_inode(f));

	if (!pq_tables[t] || n != pq_sizes[t])
		return -EINVAL;
	if (copy_to_user(u, pq_tables[t], n))
		return -EFAULT;
	return n;
}

static ssize_t table_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	int t = (int)(uintptr_t)pde_data(file_inode(f));
	void *k;

	if (n != table_size(t))
		return -EINVAL;
	k = memdup_user(u, n);
	if (IS_ERR(k))
		return PTR_ERR(k);
	kfree(pq_tables[t]);
	pq_tables[t] = k;
	pq_sizes[t] = n;
	return n;
}

static const struct proc_ops table_ops = PROC_OPS(NULL, table_read, table_write, raw_seek, NULL);

static struct proc_dir_entry *common_dir;

static int run_tool(const char *const argv0[], int argc)
{
	static char *envp[] = { "HOME=/", "TERM=linux", "PATH=/sbin:/usr/sbin:/bin:/usr/bin",
				"LD_LIBRARY_PATH=/lib:/config/lib", NULL };
	char tool[96], *argv[4] = { };
	const char *dir = strcmp(default_config_path, "ABABABABABABABABABAB") ? default_config_path : "/config";
	int i;

	snprintf(tool, sizeof(tool), "%s/config_tool", dir);
	for (i = 0; i < argc && i < 3; i++)
		argv[i] = (char *)argv0[i];
	return call_usermodehelper(tool, argv, envp, UMH_WAIT_PROC);
}

int config_load(void)
{
	static const char *const mmap_args[] = { "/config/load_mmap", "/config/mmap.ini" };
	const char *cfg_args[] = { "/config/load_config", ini_path, pq_path };
	int t;

	common_dir = proc_mkdir("common", sys_proc_root());
	if (!common_dir)
		return E_FAILED;
	proc_create_data("memory_info", 0644, common_dir, &meminfo_ops, NULL);
	proc_create_data("mmap_info", 0644, common_dir, &mmap_ops, NULL);
	run_tool(mmap_args, 2);
	proc_create_data("config_info", 0644, common_dir, &config_ops, NULL);
	proc_create_data("pq_info", 0644, common_dir, &pq_ops, NULL);
	for (t = 0; t < 8; t++)
		proc_create_data(pq_names[t], 0644, common_dir, &table_ops, (void *)(uintptr_t)t);
	run_tool(cfg_args, 3);
	return 0;
}

void config_unload(void)
{
	int t;

	if (common_dir)
		proc_remove(common_dir);
	for (t = 0; t < 8; t++)
		kfree(pq_tables[t]);
	for (t = 0; t < MMAP_ITEMS; t++)
		kfree(items[t].name);
}

/* MI_COMMON_SetupDebugFile and its raw kind: a module's own file under /proc/mi_modules/common */
typedef int (*common_set_fn)(void *print, void *ctx, char **argv, int argc);
typedef int (*common_show_fn)(struct seq_file *s, void *ctx);

struct common_file {
	char name[32];
	struct proc_dir_entry *pde;
	void *set, *show;
	bool raw;
};

#define COMMON_FILES	36
static struct common_file cfiles[COMMON_FILES];
static DEFINE_MUTEX(cfiles_lock);

static int cfile_show(struct seq_file *s, void *v)
{
	struct common_file *c = s->private;

	return c->show ? ((common_show_fn)c->show)(s, c) : 0;
}

static int cfile_open(struct inode *i, struct file *f)
{
	return single_open(f, cfile_show, pde_data(i));
}

static ssize_t cfile_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	struct common_file *c = pde_data(file_inode(f));
	char buf[256], *argv[32], *p = buf, *t;
	int argc = 0;

	if (n >= sizeof(buf) || copy_from_user(buf, u, n))
		return -EINVAL;
	buf[n] = 0;
	while (argc < 32 && (t = strsep(&p, " \t\n")))
		if (*t)
			argv[argc++] = t;
	if (c->set)
		((common_set_fn)c->set)(NULL, c, argv, argc);
	return n;
}

static const struct proc_ops cfile_ops = PROC_OPS(cfile_open, seq_read, cfile_write, seq_lseek, single_release);

typedef ssize_t (*raw_fn)(char __user *u, size_t n, loff_t *pos);

static ssize_t rawf_read(struct file *f, char __user *u, size_t n, loff_t *pos)
{
	struct common_file *c = pde_data(file_inode(f));

	return c->show ? ((raw_fn)c->show)(u, n, pos) : 0;
}

static ssize_t rawf_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	struct common_file *c = pde_data(file_inode(f));

	return c->set ? ((raw_fn)c->set)((char __user *)u, n, pos) : n;
}

static const struct proc_ops rawf_ops = PROC_OPS(NULL, rawf_read, rawf_write, raw_seek, NULL);

static int common_file_add(const char *name, void *set, void *show, bool raw)
{
	int i, free = -1;

	if (strlen(name) >= 32)
		return E_FAILED;
	mutex_lock(&cfiles_lock);
	for (i = 0; i < COMMON_FILES; i++)
		if (!cfiles[i].pde && free < 0)
			free = i;
	if (free < 0) {
		mutex_unlock(&cfiles_lock);
		return E_FAILED;
	}
	strscpy(cfiles[free].name, name, 32);
	cfiles[free].set = set;
	cfiles[free].show = show;
	cfiles[free].raw = raw;
	cfiles[free].pde = proc_create_data(name, 0644, common_dir, raw ? &rawf_ops : &cfile_ops, &cfiles[free]);
	mutex_unlock(&cfiles_lock);
	return cfiles[free].pde ? 0 : E_FAILED;
}

static int common_file_remove(const char *name, bool raw)
{
	int i;

	mutex_lock(&cfiles_lock);
	for (i = 0; i < COMMON_FILES; i++)
		if (cfiles[i].pde && cfiles[i].raw == raw && !strcmp(cfiles[i].name, name)) {
			proc_remove(cfiles[i].pde);
			memset(&cfiles[i], 0, sizeof(cfiles[i]));
			break;
		}
	mutex_unlock(&cfiles_lock);
	return i < COMMON_FILES ? 0 : E_FAILED;
}

int MI_COMMON_SetupDebugFile(const char *name, void *set, void *show)
{
	return common_file_add(name, set, show, false);
}
EXPORT_SYMBOL(MI_COMMON_SetupDebugFile);

int MI_COMMON_UnloadDebugFile(const char *name)
{
	return common_file_remove(name, false);
}
EXPORT_SYMBOL(MI_COMMON_UnloadDebugFile);

int MI_COMMON_SetupDebugRawFile(const char *name, void *set, void *show)
{
	return common_file_add(name, set, show, true);
}
EXPORT_SYMBOL(MI_COMMON_SetupDebugRawFile);

int MI_COMMON_UnloadDebugRawFile(const char *name)
{
	return common_file_remove(name, true);
}
EXPORT_SYMBOL(MI_COMMON_UnloadDebugRawFile);
