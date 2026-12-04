// SPDX-License-Identifier: GPL-2.0
/*
 * Mercury6's boot time stamps: the kernel's own boot steps and the media drivers mark points with a line number and a
 * name; recode_show prints them into the log after the stamps the IPL and U-Boot leave in the SoC's SRAM. A stamp's
 * time is the architected counter in microseconds, the clock the boot loaders stamp with, so the three lists read as
 * one time line.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <asm/arch_timer.h>
#include <soc/mstar/mercury6-boottime.h>

#define STAMPS		100
#define LOADER_STAMPS	0xa000f000	/* in the SRAM: the IPL's list, U-Boot's 0x400 above it */

/* a list as the boot loaders lay it out in the SRAM, so one type reads theirs and keeps ours */
struct stamp {
	u32 us;
	u32 line;
	char name[32];
};

struct stamps {
	u32 n;
	struct stamp s[STAMPS];
};

static struct stamps linux_stamps;
static DEFINE_RAW_SPINLOCK(lock);

u32 boottime_now(void)
{
	return div_u64(__arch_counter_get_cntpct(), arch_timer_get_cntfrq() / USEC_PER_SEC);
}

void recode_timestamp_ext(int line, const char *name, u32 us)
{
	unsigned long flags;
	struct stamp *s;

	raw_spin_lock_irqsave(&lock, flags);
	if (linux_stamps.n < STAMPS) {
		s = &linux_stamps.s[linux_stamps.n++];
		s->us = us;
		s->line = line;
		strscpy(s->name, name, sizeof(s->name));
	}
	raw_spin_unlock_irqrestore(&lock, flags);
}

void recode_timestamp(int line, const char *name)
{
	recode_timestamp_ext(line, name, boottime_now());
}
EXPORT_SYMBOL(recode_timestamp);

/* one list under its heading: a list a boot loader never wrote (its count out of range) is not printed */
static void show(const char *heading, const struct stamps *l)
{
	u32 i, n = l->n;

	if (n == 0 || n > STAMPS)
		return;
	pr_crit("%s0x%p\n", heading, l);
	for (i = 0; i < n; i++)		/* a boot loader's name may fill its field: 31 characters at most */
		pr_crit("%03d time:%8u, diff:%8u, %.31s, %d\n", i, l->s[i].us, l->s[i].us - l->s[i ? i - 1 : 0].us,
			l->s[i].name, l->s[i].line);
	pr_crit("Total cost:%8u(us)\n", l->s[n - 1].us - l->s[0].us);
}

void recode_show(void)
{
	struct stamps *loaders = memremap(LOADER_STAMPS, 0x400 + sizeof(*loaders), MEMREMAP_WC);

	if (loaders) {
		show("IPL: ", loaders);
		show("BL: ", (void *)loaders + 0x400);
		memunmap(loaders);
	}
	show("Linux:", &linux_stamps);
}
EXPORT_SYMBOL(recode_show);
