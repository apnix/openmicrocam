// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_log: the camera's log, kept in a piece of DRAM outside Linux that a reset does not clear, so the last lines
 * before a crash, a panic or a watchdog reset are read after the next boot. Every kernel message comes in as a console
 * (synchronously, in the context that prints it, the oops text too); microcamd writes its own lines to /dev/microcam_log.
 * Both go into one ring of records that runs on across boots; a boot record opens each boot and says how the previous
 * one ended (a reboot, a panic, or a reset nobody announced).
 *
 * While loaded it stands between the kernel and the other consoles (the serial port): the kernel's console level is
 * opened to all messages so the ring gets them all, and a message goes on to the serial port only below the level
 * `uart` (3 by default: emergency, alert, critical), and the whole text of an oops. The serial port is written at
 * 115200 baud by the caller of printk, about 10 ms a line.
 *
 * Parameters: base, size — the region (physical, 4 KiB aligned, outside System RAM); uart — the serial port's level,
 * writable live. `previous` (read only) — how the previous boot ended.
 * Built into a kernel (our trial kernel, kernel/build.sh), it starts at microcam_log=BASE,SIZE on the command line,
 * while the kernel is still setting itself up, before its interrupts and its timer: the ring gets the kernel's buffer
 * from its first line, so a boot that stops before user space leaves its lines to the next one. There it sees the
 * ring a page at a time through a fixmap page of its own (kernel/microcam-log.patch), as no other mapping exists yet.
 * /dev/microcam_log: write — one line of microcamd's; read — the ring as text, one line a record, the oldest first; the
 * file position is the number of the next record to read (lseek SEEK_END: the next record to be written).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/console.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <linux/sched_clock.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/clock.h>
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
#include <linux/panic_notifier.h>
#endif
#ifndef MODULE
#include <linux/memblock.h>
#include <asm/fixmap.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 10, 0)
/* the camera's 4.9 kernel exports no __memzero, which our 4.9 tree's string.h makes the inline copy_from_user call */
void __memzero(void *p, __kernel_size_t n)
{
	(memset)(p, 0, n);
}
#endif

#define HEAD_MAGIC	0x6d636c67	/* "mclg" */
#define HEAD_VERSION	1
#define REC_MAGIC	0xa55a
#define BLOCK		4096		/* a record never crosses a block's end; block 0 holds the head */
#define TEXT_MAX	1024
#define REGION_MAX	(64 << 20)
#define LINE_MAX	(TEXT_MAX + 64)

enum src { SRC_KERNEL, SRC_DAEMON, SRC_BOOT };
enum end { END_RUNNING = 0x52554e21, END_REBOOT = 0x5245424f, END_PANIC = 0x50414e43, END_UNLOAD = 0x554e4c44 };

struct head {
	u32 magic, version, size;
	u32 boot;	/* this boot's number */
	u32 end;	/* how this boot ended: END_RUNNING while it runs */
	u32 pos;	/* where the next record goes */
	u32 seq;	/* the next record's number */
};

struct rec {
	u16 magic, len;	/* len: text bytes */
	u8 level, src;
	u16 boot;
	u32 seq, pad;
	u64 wall_ns;	/* the realtime clock */
	u64 mono_ns;	/* the kernel's message clock (sched_clock) */
	/* the text, then padding to 8 */
};

static unsigned long base, size;
static int uart = 3;
static char previous[16] = "?";
module_param(base, ulong, 0444);
module_param(size, ulong, 0444);
module_param(uart, int, 0644);
module_param_string(previous, previous, sizeof(previous), 0444);

static u32 nblocks;		/* data blocks, after the head's */
static u32 *bseq;		/* the first record's number in each data block; ~0 when none */
static u32 pos, seq, boot;	/* our copies: the head in the region is only written */
static s64 wall_off;		/* realtime − sched_clock, refreshed where sleeping is allowed */
static DEFINE_SPINLOCK(ring_lock);
static struct console *passed[4];	/* the consoles we stand in front of */
static int npassed;
static bool forwarding;

static u32 blk(u32 off) { return off / BLOCK - 1; }

/* ---- the region: an access never crosses a block; each is made under ring_lock, or while nothing else runs ---- */

#ifdef MODULE
static void __iomem *mem;

static void __iomem *at(u32 off)
{
	return mem + off;
}
#else
/* the fixmap page moved to off's block (a block is a page): each CPU's own mapping is set again before each access */
static void __iomem *at(u32 off)
{
	__set_fixmap(FIX_MICROCAM_LOG, base + off / BLOCK * BLOCK, FIXMAP_PAGE_IO);
	return (void __iomem *)(fix_to_virt(FIX_MICROCAM_LOG) + off % BLOCK);
}
#endif
#define HD(field) at(offsetof(struct head, field))

/* in an oops our lock may be held by the code that died: a while, then false */
static bool lock_ring(unsigned long *flags)
{
	int i;

	if (!oops_in_progress) {
		spin_lock_irqsave(&ring_lock, *flags);
		return true;
	}
	for (i = 0; i < 1000; i++) {
		if (spin_trylock_irqsave(&ring_lock, *flags))
			return true;
		udelay(1);
	}
	return false;
}

/* ---- the ring ---- */

static void put_rec(int src, int level, u64 mono, const char *text, unsigned int len)
{
	struct rec r;
	unsigned long flags;
	u32 need;

	if (len > TEXT_MAX)
		len = TEXT_MAX;
	need = ALIGN(sizeof(r) + len, 8);
	if (!lock_ring(&flags))
		return;
	if (pos % BLOCK + need > BLOCK) {	/* the rest of this block stays unused */
		if (pos % BLOCK + 2 <= BLOCK)
			writew(0, at(pos));
		pos = ALIGN(pos + 1, BLOCK);
		if (pos >= size)
			pos = BLOCK;
	}
	if (pos % BLOCK == 0)
		bseq[blk(pos)] = seq;
	r = (struct rec){ .magic = REC_MAGIC, .len = len, .level = level, .src = src, .boot = boot, .seq = seq,
			  .wall_ns = mono + wall_off, .mono_ns = mono };
	memcpy_toio(at(pos + sizeof(r)), text, len);
	r.magic = 0;
	memcpy_toio(at(pos), &r, sizeof(r));
	wmb();
	writew(REC_MAGIC, at(pos));	/* the record counts from here */
	pos += need;
	seq++;
	if (pos % BLOCK + sizeof(r) > BLOCK)
		pos = ALIGN(pos, BLOCK);
	if (pos >= size)
		pos = BLOCK;
	if (pos % BLOCK + 2 <= BLOCK)
		writew(0, at(pos));	/* the old lap's record here no longer counts */
	writel(pos, HD(pos));
	writel(seq, HD(seq));
	wmb();
	spin_unlock_irqrestore(&ring_lock, flags);
}

/* the record at off into r and its text into text (TEXT_MAX + 1): false when there is none */
static bool get_rec(u32 off, struct rec *r, char *text)
{
	if (off % BLOCK + sizeof(*r) > BLOCK)
		return false;
	memcpy_fromio(r, at(off), sizeof(*r));
	if (r->magic != REC_MAGIC || r->len > TEXT_MAX || off % BLOCK + sizeof(*r) + r->len > BLOCK)
		return false;
	if (text) {
		memcpy_fromio(text, at(off + sizeof(*r)), r->len);
		text[r->len] = 0;
	}
	return true;
}

/* the ring as found at load: its blocks' first records; false when it is not one */
static bool scan(void)
{
	u32 b, off, hb = blk(pos), last = 0;
	bool first = true;
	struct rec r;

	for (b = 0; b < nblocks; b++)
		bseq[b] = ~0u;
	/* from the block after the head's, the oldest, round to the head */
	for (b = (hb + 1) % nblocks;; b = (b + 1) % nblocks) {
		for (off = (b + 1) * BLOCK; off < (b + 2) * BLOCK; off += ALIGN(sizeof(r) + r.len, 8)) {
			if (b == hb && off >= pos)
				break;
			if (!get_rec(off, &r, NULL))
				break;
			if (!first && r.seq != last + 1)
				return false;
			if (bseq[b] == ~0u)
				bseq[b] = r.seq;
			first = false;
			last = r.seq;
		}
		if (b == hb)
			break;
	}
	return first || last + 1 == seq;
}

static void open_ring(void)
{
	u32 end = END_RUNNING;
	const char *was;
	char line[64];
	int n;

	nblocks = size / BLOCK - 1;
	pos = readl(HD(pos));
	seq = readl(HD(seq));
	if (readl(HD(magic)) == HEAD_MAGIC && readl(HD(version)) == HEAD_VERSION && readl(HD(size)) == size &&
	    pos >= BLOCK && pos < size && pos % 8 == 0 && scan()) {
		boot = readl(HD(boot)) + 1;
		end = readl(HD(end));
	} else {
		writel(0, HD(magic));
		pos = BLOCK;
		seq = 0;
		boot = 1;
		end = 0;
		/* whatever the region held before, a record of an older ring too, counts as nothing */
		for (n = 0; n < nblocks; n++) {
			bseq[n] = ~0u;
			writew(0, at((n + 1) * BLOCK));
		}
		writel(HEAD_VERSION, HD(version));
		writel(size, HD(size));
		writel(pos, HD(pos));
		writel(seq, HD(seq));
		wmb();
		writel(HEAD_MAGIC, HD(magic));
	}
	was = end == END_REBOOT ? "reboot" : end == END_PANIC ? "panic" : end == END_UNLOAD ? "unload" :
	      end == END_RUNNING ? "reset" : "none";
	strscpy(previous, was, sizeof(previous));
	writel(boot, HD(boot));
	writel(END_RUNNING, HD(end));
	n = scnprintf(line, sizeof(line), "boot %u; the previous boot ended: %s", boot, was);
	put_rec(SRC_BOOT, 6, sched_clock(), line, n);
}

static void set_end(u32 end)
{
	unsigned long flags;

	if (!lock_ring(&flags))
		return;
	writel(end, HD(end));
	wmb();
	spin_unlock_irqrestore(&ring_lock, flags);
}

/* ---- the console ---- */

static int unhex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* an extended console record: "level,seq,usecs,flags;text\n" with bytes below ' ' as \xNN, then " KEY=value" lines */
static void con_write(struct console *con, const char *s, unsigned int n)
{
	static char text[TEXT_MAX + 2];	/* under the console lock */
	unsigned int i = 0, t = 0, f = 0;
	unsigned long long v[3] = { 0, 0, 0 };
	int level, k;

	for (; i < n && s[i] != ';'; i++) {
		if (s[i] == ',')
			f++;
		else if (f < 3 && s[i] >= '0' && s[i] <= '9')
			v[f] = v[f] * 10 + s[i] - '0';
	}
	for (i++; i < n && s[i] != '\n' && t < TEXT_MAX; i++) {
		if (s[i] == '\\' && i + 3 < n && s[i + 1] == 'x' && unhex(s[i + 2]) >= 0 && unhex(s[i + 3]) >= 0) {
			text[t++] = unhex(s[i + 2]) * 16 + unhex(s[i + 3]);
			i += 3;
		} else {
			text[t++] = s[i];
		}
	}
	level = v[0] & 7;
	put_rec(SRC_KERNEL, level, v[2] * 1000, text, t);
	if (!forwarding || (level >= READ_ONCE(uart) && !oops_in_progress))
		return;
	text[t++] = '\n';
	for (k = 0; k < npassed; k++)
		passed[k]->write(passed[k], text, t);
}

static struct console con = {
	.name = "mclog",
	.write = con_write,
	.flags = CON_ENABLED | CON_EXTENDED | CON_PRINTBUFFER,
	.index = -1,
};

/* stand in front of the other consoles: they get our forwarded lines only */
static void take_consoles(void)
{
	struct console *c;

	console_lock();
	for_each_console(c)
		if (c != &con && (c->flags & CON_ENABLED) && c->write && npassed < ARRAY_SIZE(passed)) {
			c->flags &= ~CON_ENABLED;
			passed[npassed++] = c;
		}
	forwarding = true;
	console_unlock();
}

#ifdef MODULE
static void give_consoles(void)
{
	int k;

	console_lock();
	forwarding = false;
	for (k = 0; k < npassed; k++)
		passed[k]->flags |= CON_ENABLED;
	npassed = 0;
	console_unlock();
}
#endif

/* ---- the device ---- */

static void refresh_wall(void)
{
	wall_off = ktime_get_real_ns() - sched_clock();
}

static ssize_t dev_write(struct file *f, const char __user *u, size_t n, loff_t *ppos)
{
	char *text;
	size_t len = min_t(size_t, n, TEXT_MAX);

	text = kmalloc(len, GFP_KERNEL);
	if (!text)
		return -ENOMEM;
	if (copy_from_user(text, u, len)) {
		kfree(text);
		return -EFAULT;
	}
	while (len && text[len - 1] == '\n')
		len--;
	refresh_wall();
	put_rec(SRC_DAEMON, 6, sched_clock(), text, len);
	kfree(text);
	return n;
}

static const char *const level_name[8] = { "ERROR", "ERROR", "ERROR", "ERROR", "WARN", "INFO", "INFO", "DEBUG" };

static int format(char *out, const struct rec *r, const char *text)
{
	u64 ms = div_u64(r->wall_ns, 1000000), mono_ms = div_u64(r->mono_ns, 1000000);
	u32 day = do_div(ms, 86400000), mono_frac = do_div(mono_ms, 1000);
	int n;

	if (r->src == SRC_DAEMON)
		return scnprintf(out, LINE_MAX, "%s\n", text);
	n = scnprintf(out, LINE_MAX, "%02u:%02u:%02u.%03u %-5s ", day / 3600000, day / 60000 % 60, day / 1000 % 60,
		      day % 1000, level_name[r->level & 7]);
	if (r->src == SRC_BOOT)
		return n + scnprintf(out + n, LINE_MAX - n, "boot %s\n", text);
	return n + scnprintf(out + n, LINE_MAX - n, "kernel [%5llu.%03u] %s\n", mono_ms, mono_frac, text);
}

/* where the first record numbered s or later is (the oldest when s is gone); 0 when there is none */
static u32 find(u32 s)
{
	u32 b, hb = blk(pos), at = 0, off;
	struct rec r;

	for (b = (hb + 1) % nblocks;; b = (b + 1) % nblocks) {
		if (bseq[b] != ~0u) {
			if (!at && (s32)(bseq[b] - s) > 0)
				return (b + 1) * BLOCK;
			if ((s32)(bseq[b] - s) <= 0)
				at = (b + 1) * BLOCK;
		}
		if (b == hb)
			break;
	}
	for (off = at; at && !(blk(off) == hb && off >= pos);) {
		if (!get_rec(off, &r, NULL)) {	/* the block's end: on to the next one */
			off = ALIGN(off + 1, BLOCK);
			if (off >= size)
				off = BLOCK;
			if (blk(off) == (hb + 1) % nblocks)
				break;
			continue;
		}
		if ((s32)(r.seq - s) >= 0)
			return off;
		off += ALIGN(sizeof(r) + r.len, 8);
	}
	return 0;
}

static ssize_t dev_read(struct file *f, char __user *u, size_t n, loff_t *ppos)
{
	char *text = kmalloc(TEXT_MAX + 1 + LINE_MAX, GFP_KERNEL), *line = text + TEXT_MAX + 1;
	size_t done = 0;
	u32 s = *ppos, off;
	unsigned long flags;
	struct rec r;
	int len;
	bool got;

	if (!text)
		return -ENOMEM;
	refresh_wall();
	while (done < n) {
		spin_lock_irqsave(&ring_lock, flags);
		if ((s32)(s - seq) >= 0) {
			spin_unlock_irqrestore(&ring_lock, flags);
			break;
		}
		/* where the last read ended, while that record is still s */
		off = (uintptr_t)f->private_data;
		if (!(off && !(blk(off) == blk(pos) && off >= pos) && get_rec(off, &r, NULL) && r.seq == s))
			off = find(s);
		got = off && get_rec(off, &r, text);
		if (got) {
			u32 next = off + ALIGN(sizeof(r) + r.len, 8);

			f->private_data = (void *)(uintptr_t)(next % BLOCK + sizeof(r) > BLOCK || next >= size ? 0 : next);
		}
		spin_unlock_irqrestore(&ring_lock, flags);
		if (!got)
			break;
		len = format(line, &r, text);
		if (done + len > n && done)
			break;
		len = min_t(size_t, len, n - done);
		if (copy_to_user(u + done, line, len)) {
			kfree(text);
			return -EFAULT;
		}
		done += len;
		s = r.seq + 1;
	}
	kfree(text);
	*ppos = s;
	return done;
}

/* misc_open leaves the device in private_data: here it is where the last read ended */
static int dev_open(struct inode *i, struct file *f)
{
	f->private_data = NULL;
	return 0;
}

static loff_t dev_llseek(struct file *f, loff_t off, int whence)
{
	loff_t at = whence == SEEK_SET ? off : whence == SEEK_CUR ? f->f_pos + off : whence == SEEK_END ? seq + off : -1;

	if (at < 0)
		return -EINVAL;
	f->f_pos = at;
	return at;
}

static const struct file_operations dev_fops = {
	.owner = THIS_MODULE,
	.open = dev_open,
	.read = dev_read,
	.write = dev_write,
	.llseek = dev_llseek,
};

static struct miscdevice dev = { .minor = MISC_DYNAMIC_MINOR, .name = "microcam_log", .fops = &dev_fops };

/* ---- how a boot ends ---- */

static int on_reboot(struct notifier_block *nb, unsigned long what, void *data)
{
	set_end(END_REBOOT);
	return NOTIFY_DONE;
}

static int on_panic(struct notifier_block *nb, unsigned long what, void *data)
{
	set_end(END_PANIC);
	return NOTIFY_DONE;
}

static struct notifier_block reboot_nb = { .notifier_call = on_reboot };
static struct notifier_block panic_nb = { .notifier_call = on_panic };

static bool region_ok(void)
{
	return size && size % BLOCK == 0 && base % BLOCK == 0 && size >= 4 * BLOCK && size <= REGION_MAX;
}

/* what the kernel gives only once it runs: the device and the ends of a boot */
static int __init attach(void)
{
	int err = misc_register(&dev);

	if (err)
		return err;
	register_reboot_notifier(&reboot_nb);
	atomic_notifier_chain_register(&panic_notifier_list, &panic_nb);
	return 0;
}

#ifdef MODULE
static int __init microcam_log_init(void)
{
	int err;

	/* never a page Linux uses */
	if (!region_ok() || region_intersects(base, size, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_DISJOINT)
		return -EINVAL;
	if (!request_mem_region(base, size, "microcam-log"))
		return -EBUSY;
	err = -ENOMEM;
	bseq = vmalloc((size / BLOCK) * sizeof(*bseq));
	mem = ioremap_wc(base, size);
	if (!bseq || !mem)
		goto fail;
	refresh_wall();
	open_ring();
	err = attach();
	if (err)
		goto fail;
	register_console(&con);	/* the kernel's buffer so far comes to us alone first */
	take_consoles();
	return 0;
fail:
	if (mem)
		iounmap(mem);
	vfree(bseq);
	release_mem_region(base, size);
	return err;
}

static void __exit microcam_log_exit(void)
{
	give_consoles();
	unregister_console(&con);
	atomic_notifier_chain_unregister(&panic_notifier_list, &panic_nb);
	unregister_reboot_notifier(&reboot_nb);
	misc_deregister(&dev);
	set_end(END_UNLOAD);
	iounmap(mem);
	vfree(bseq);
	release_mem_region(base, size);
}

module_init(microcam_log_init);
module_exit(microcam_log_exit);
#else
/* microcam_log=BASE,SIZE, from the kernel's setup: memblock knows the memory by then, the resource tree not yet;
 * the realtime clock does not run yet either, so the lines until the device starts carry the boot's time */
static int __init microcam_log_early(char *arg)
{
	static u32 blocks[REGION_MAX / BLOCK];
	char *p = arg;

	if (!arg)
		return -EINVAL;
	base = memparse(p, &p);
	size = *p == ',' ? memparse(p + 1, &p) : 0;
	if (!region_ok() || memblock_overlaps_region(&memblock.memory, base, size)) {
		size = 0;
		return -EINVAL;
	}
	bseq = blocks;
	open_ring();
	register_console(&con);	/* the kernel's buffer so far, from its first line */
	return 0;
}
early_param("microcam_log", microcam_log_early);

/* a late initcall: the serial console, which the log stands in front of, has registered by then */
static int __init microcam_log_init(void)
{
	int err;

	if (!size)
		return 0;
	if (!request_mem_region(base, size, "microcam-log"))
		return -EBUSY;
	refresh_wall();
	err = attach();
	if (err)
		return err;
	take_consoles();
	return 0;
}
late_initcall(microcam_log_init);
#endif
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("OpenMicroCam: the camera's log in RAM a reset keeps");
