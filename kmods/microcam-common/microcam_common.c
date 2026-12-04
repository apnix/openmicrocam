// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_common: our device frame of the MI kernel modules, in place of the vendor mi_common.ko of the YIZHAN 4K
 * camera (SigmaStar SSC8836 / Mercury6). The vendor's module: docs/firmware/components/mi_sys-2-interfaces.md §1
 * («spec»).
 *
 * Interface: the vendor one. An MI module hands MI_DEVICE_Register a static object of its own (spec §1.2) and gets a
 * node /dev/mi_<name> of the dynamic major "mi"; an ioctl on it arrives in the MI wrapper (a 16-byte {length, pointer}
 * record), is copied in and out here and runs the module's handler by its number; open and close run the module's
 * connected / disconnected callbacks with the caller's process. The /proc/mi_modules directory and the four file
 * operations every module makes its debug files with are exported as the vendor's are. Any MI module of the vendor's or
 * ours, and mi_sys either way, works on it unchanged.
 *
 * It behaves as the vendor's module does but for these, which no caller can see but by their effect:
 *  - a debug_file / debug_func write longer than its 256-byte store is cut to it (the vendor's copies the whole write
 *    past the store's end);
 *  - the wake lock: the vendor's takes it on every open through a shell, and its release on every close starts
 *    /bin/echo in place of a shell, so it never releases; ours takes it the same way on an open and starts nothing on
 *    a close: the lock and the files under /sys/power are as the vendor's leave them, without a process a close.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/bitops.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/kmod.h>
#include <linux/string.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

#define MINORS		64	/* devices handed a minor, from the top down */
#define WAKE_CMD	128
#define EXIT_WAIT	200	/* jiffies an open waits for a dead process's mi_sys to be cleaned up */
#define WRAP_LEN	16
#define BIG_PAYLOAD	4096	/* a longer one is only reported */

/* the module's own object (spec §1.2): its layout is the MI modules' */
struct mi_obj {
	struct list_head node;
	u32 rsv;
	const char *name;		/* /dev/mi_<name> */
	u32 minor;
	struct device *dev;
	int (**calls)(void *ctx, void *payload);	/* by _IOC_NR */
	int ncalls;
	void (*connected)(void *client);
	void (*disconnected)(void *client);
	int (*resume)(void);
	int (*suspend)(void);
	struct mutex *lock;
};

/* what open hands the callbacks and keeps as the file's private data */
struct mi_client {
	struct mi_obj *obj;
	pid_t tgid, pid;
};

/* what a handler is called with: it may leave its module lock in `held`, unlocked after the copy-out */
struct mi_ctx {
	const char *name;
	u32 from;			/* 1: an ioctl; 0: a kernel caller (mi_sys's own API) */
	struct mutex *held;
	struct mi_client *client;
};

struct mi_wrap {
	u32 len, rsv;
	u64 ptr;
};

/* the exported interface, the vendor's (spec §1.2–§1.4) */
int MI_DEVICE_Register(struct mi_obj *o);
void MI_DEVICE_Unregister(struct mi_obj *o);
struct proc_dir_entry *MI_DEVICE_GetProcModuleDir(void);
void MI_DEVICE_NotifyMiSysExit(void);
extern const struct proc_ops mi_device_number_ops, mi_device_debug_file_ops, mi_device_debug_func_ops,
	mi_device_version_ops;

DECLARE_WAIT_QUEUE_HEAD(g_miTaskInExitingEvent);
EXPORT_SYMBOL(g_miTaskInExitingEvent);

static DEFINE_MUTEX(objs_lock);
static LIST_HEAD(objs);
static DECLARE_BITMAP(used, MINORS);
static struct class *mi_class;
static int major;
static struct proc_dir_entry *top, *own_dir, *own_version;
static bool exiting;		/* a dying process has closed an MI device; set until its mi_sys is closed */

static const char version[] = "OpenMicroCam microcam_common";

static struct mi_obj *obj_of(dev_t devt)
{
	struct mi_obj *o, *found = NULL;

	mutex_lock(&objs_lock);
	list_for_each_entry(o, &objs, node)
		if (o->minor == MINOR(devt)) {
			found = o;
			break;
		}
	mutex_unlock(&objs_lock);
	return found;
}

static void wake_lock(const char *name)
{
	static char *envp[] = { "HOME=/", "TERM=linux", "PATH=/sbin:/bin:/usr/sbin:/usr/bin", NULL };
	char cmd[WAKE_CMD];
	char *argv[] = { "/bin/sh", "-c", cmd, NULL };

	snprintf(cmd, sizeof(cmd), "echo mi_%s > /sys/power/wake_lock", name);
	call_usermodehelper(argv[0], argv, envp, UMH_WAIT_PROC);
}

static int mi_open(struct inode *inode, struct file *f)
{
	struct mi_client *c;
	struct mi_obj *o;

	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	o = obj_of(inode->i_rdev);
	if (!o)
		return -ENODEV;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->obj = o;
	c->tgid = current->tgid;
	c->pid = current->pid;
	f->private_data = c;
	if (exiting)
		wait_event_timeout(g_miTaskInExitingEvent, !exiting, EXIT_WAIT);
	mutex_lock(o->lock);
	if (o->connected) {
		o->connected(c);
		wake_lock(o->name);
	}
	mutex_unlock(o->lock);
	return 0;
}

static int mi_release(struct inode *inode, struct file *f)
{
	struct mi_client *c = f->private_data;
	struct mi_obj *o;
	bool dying = current->flags & PF_EXITING;

	f->private_data = NULL;
	if (!c)
		return 0;
	o = c->obj;
	mutex_lock(o->lock);
	if (dying)
		exiting = true;
	if (o->disconnected)
		o->disconnected(c);
	/* the dying process's mi_sys is now cleaned up: an open waiting for it goes on */
	if (dying && !strncmp(o->name, "sys", 3) && exiting) {
		exiting = false;
		wake_up(&g_miTaskInExitingEvent);
	}
	kfree(c);
	mutex_unlock(o->lock);
	return 0;
}

static long mi_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct mi_client *c = f->private_data;
	struct mi_ctx ctx = { .name = "common", .from = 1, .client = c };
	struct mi_wrap w;
	void *buf;
	long r;
	u32 nr = _IOC_NR(cmd);

	if (_IOC_TYPE(cmd) != 'i' || nr >= c->obj->ncalls)
		return -EIO;
	if (!arg) {
		r = c->obj->calls[nr](&ctx, NULL);
		goto out;
	}
	if (copy_from_user(&w, (void __user *)arg, WRAP_LEN))
		memset(&w, 0, sizeof(w));
	if (w.len > _IOC_SIZE(cmd)) {
		pr_err("microcam_common: ioctl 0x%08x length %u exceeds %u\n", cmd, w.len, _IOC_SIZE(cmd));
		return -EINVAL;
	}
	if (w.len > BIG_PAYLOAD)
		pr_warn("microcam_common: ioctl 0x%08x large payload (%u bytes)\n", cmd, w.len);
	if (_IOC_DIR(cmd) & _IOC_WRITE) {
		if (!w.len) {
			pr_err("microcam_common: ioctl 0x%08x empty write payload\n", cmd);
			return -EINVAL;
		}
		buf = memdup_user((void __user *)(uintptr_t)w.ptr, w.len);
		if (IS_ERR(buf))
			return -ENOMEM;
	} else if (_IOC_DIR(cmd) & _IOC_READ) {
		buf = kmalloc(w.len, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	} else {
		pr_err("microcam_common: ioctl 0x%08x unexpected payload for direction none\n", cmd);
		return -EINVAL;
	}
	r = c->obj->calls[nr](&ctx, buf);
	/* the payload goes back whatever the answer: the libraries take it only on 0 */
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, buf, w.len))
		pr_debug("microcam_common: ioctl 0x%08x answer not copied out\n", cmd);
	kfree(buf);
out:
	if (ctx.held)
		mutex_unlock(ctx.held);
	return r;
}

static const struct file_operations mi_fops = {
	.owner = THIS_MODULE,
	.open = mi_open,
	.release = mi_release,
	.unlocked_ioctl = mi_ioctl,
};

int MI_DEVICE_Register(struct mi_obj *o)
{
	struct device *d;
	int bit, r = 0;

	mutex_lock(&objs_lock);
	bit = find_first_zero_bit(used, MINORS);
	if (bit >= MINORS) {
		r = -EBUSY;
		goto out;
	}
	o->minor = MINORS - 1 - bit;
	set_bit(bit, used);
	d = device_create(mi_class, NULL, MKDEV(major, o->minor), o, "mi_%s", o->name);
	o->dev = d;
	if (IS_ERR(d)) {
		clear_bit(bit, used);
		r = PTR_ERR(d);
		goto out;
	}
	list_add(&o->node, &objs);
out:
	mutex_unlock(&objs_lock);
	return r;
}
EXPORT_SYMBOL(MI_DEVICE_Register);

void MI_DEVICE_Unregister(struct mi_obj *o)
{
	if (WARN_ON(list_empty(&o->node)))
		return;
	mutex_lock(&objs_lock);
	list_del(&o->node);
	device_destroy(mi_class, MKDEV(major, o->minor));
	if (o->minor < MINORS)
		clear_bit(MINORS - 1 - o->minor, used);
	mutex_unlock(&objs_lock);
}
EXPORT_SYMBOL(MI_DEVICE_Unregister);

struct proc_dir_entry *MI_DEVICE_GetProcModuleDir(void)
{
	return top;
}
EXPORT_SYMBOL(MI_DEVICE_GetProcModuleDir);

/* mi_sys tells it is going away; nothing is kept for it here */
void MI_DEVICE_NotifyMiSysExit(void)
{
}
EXPORT_SYMBOL(MI_DEVICE_NotifyMiSysExit);

/* ---- the four debug-file kinds every MI module makes (spec §1.4, §1.6) ---- */

#define FILTER_LEN	256

static int u32_show(struct seq_file *s, void *v)
{
	seq_printf(s, "%d\n", *(u32 *)s->private);
	return 0;
}

static int text_show(struct seq_file *s, void *v)
{
	seq_printf(s, "%s\n", (char *)s->private);
	return 0;
}

static int u32_open(struct inode *i, struct file *f)
{
	return single_open(f, u32_show, pde_data(i));
}

static int text_open(struct inode *i, struct file *f)
{
	return single_open(f, text_show, pde_data(i));
}

static ssize_t u32_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	unsigned int v;

	if (kstrtouint_from_user(u, n, 0, &v))
		return -EINVAL;
	*(u32 *)pde_data(file_inode(f)) = v;
	return n;
}

/* the filter string: the write's last byte (its newline) becomes the end */
static ssize_t filter_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char *store = pde_data(file_inode(f));
	size_t take = min_t(size_t, n, FILTER_LEN);

	if (!take)
		return 0;
	if (copy_from_user(store, u, take)) {
		memset(store, 0, take);
		return -EFAULT;
	}
	store[take - 1] = 0;
	return n;
}

static ssize_t ver_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	return n;
}

const struct proc_ops mi_device_number_ops = PROC_OPS(u32_open, seq_read, u32_write, seq_lseek, single_release);
EXPORT_SYMBOL(mi_device_number_ops);

const struct proc_ops mi_device_debug_file_ops = PROC_OPS(text_open, seq_read, filter_write, seq_lseek, single_release);
EXPORT_SYMBOL(mi_device_debug_file_ops);

const struct proc_ops mi_device_debug_func_ops = PROC_OPS(text_open, seq_read, filter_write, seq_lseek, single_release);
EXPORT_SYMBOL(mi_device_debug_func_ops);

const struct proc_ops mi_device_version_ops = PROC_OPS(text_open, seq_read, ver_write, seq_lseek, single_release);
EXPORT_SYMBOL(mi_device_version_ops);

/* ---- power management: the class's hooks find the module by its device's name (spec §1.5) ---- */

static struct mi_obj *obj_named(struct device *d)
{
	const char *dn = dev_name(d);
	char want[32];
	struct mi_obj *o, *found = NULL;

	mutex_lock(&objs_lock);
	list_for_each_entry(o, &objs, node) {
		snprintf(want, sizeof(want), "mi_%s", o->name);
		if (!strncmp(want, dn, strlen(dn))) {
			found = o;
			break;
		}
	}
	mutex_unlock(&objs_lock);
	return found;
}

static int mi_suspend(struct device *d)
{
	struct mi_obj *o = obj_named(d);

	if (o && o->suspend) {
		mutex_lock(o->lock);
		o->suspend();
		mutex_unlock(o->lock);
	}
	return 0;
}

static int mi_resume(struct device *d)
{
	struct mi_obj *o = obj_named(d);

	if (o && o->resume) {
		mutex_lock(o->lock);
		o->resume();
		mutex_unlock(o->lock);
	}
	return 0;
}

/* every sleep and every wake, as the class's own hooks of the vendor's were called */
static const struct dev_pm_ops mi_pm = {
	.suspend = mi_suspend, .freeze = mi_suspend, .poweroff = mi_suspend,
	.resume = mi_resume, .thaw = mi_resume, .restore = mi_resume,
};

static int __init common_init(void)
{
	int r;

	mi_class = class_create("mi");
	if (IS_ERR(mi_class)) {
		pr_err("microcam_common: class_create failed\n");
		return PTR_ERR(mi_class);
	}
	mi_class->pm = &mi_pm;
	major = register_chrdev(0, "mi", &mi_fops);
	if (major <= 0) {
		r = -EIO;
		goto no_dev;
	}
	top = proc_mkdir("mi_modules", NULL);
	own_dir = top ? proc_mkdir("mi_common", top) : NULL;
	if (!own_dir) {
		r = -EIO;
		goto no_proc;
	}
	own_version = proc_create_data("module_version_file", 0640, own_dir, &mi_device_version_ops, (void *)version);
	return 0;
no_proc:
	if (top)
		proc_remove(top);
	unregister_chrdev(major, "mi");
no_dev:
	class_destroy(mi_class);
	return r;
}

static void __exit common_exit(void)
{
	proc_remove(own_version);
	proc_remove(own_dir);
	proc_remove(top);
	unregister_chrdev(major, "mi");
	class_destroy(mi_class);
}

module_init(common_init);
module_exit(common_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("OpenMicroCam: the MI modules' device frame, in place of mi_common.ko");
