// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Interrupt-callback dispatch table (60 event rows x 8 listener slots).
 * Specification: docs/firmware/components/mhal-core.md §3.4.
 */
#include <linux/kernel.h>
#include <linux/spinlock.h>
#include <asm/barrier.h>

#include <mhal/core.h>
#include <mhal/isrcb.h>

struct cb_entry {
	mhal_isrcb_fn handler;
	void *cookie;
};

static struct cb_entry irq_rows[MHAL_ISRCB_MAX_ID][MHAL_ISRCB_SLOTS];
static DEFINE_SPINLOCK(irq_rows_lock);

static struct cb_entry *validate_handle(void *handle)
{
	uintptr_t base = (uintptr_t)&irq_rows[0][0];
	uintptr_t end = base + sizeof(irq_rows);
	uintptr_t addr = (uintptr_t)handle;

	if (addr < base || addr >= end)
		return NULL;
	if (((addr - base) % sizeof(struct cb_entry)) != 0)
		return NULL;
	return (struct cb_entry *)handle;
}

int ISRCB_EarlyInit(void)
{
	unsigned long flags;

	spin_lock_irqsave(&irq_rows_lock, flags);
	memset(irq_rows, 0, sizeof(irq_rows));
	spin_unlock_irqrestore(&irq_rows_lock, flags);
	return 0;
}

void *ISRCB_RegisterCallback(u32 id, mhal_isrcb_fn fn, void *ctx)
{
	unsigned long flags;
	struct cb_entry *chosen = NULL;
	u32 idx;

	if (id >= MHAL_ISRCB_MAX_ID)
		return NULL;

	spin_lock_irqsave(&irq_rows_lock, flags);
	for (idx = 0; idx < MHAL_ISRCB_SLOTS; idx++) {
		if (!irq_rows[id][idx].handler) {
			chosen = &irq_rows[id][idx];
			WRITE_ONCE(chosen->cookie, ctx);
			smp_wmb();
			WRITE_ONCE(chosen->handler, fn);
			break;
		}
	}
	spin_unlock_irqrestore(&irq_rows_lock, flags);
	return chosen;
}

void ISRCB_UnRegisterCallback(void *handle)
{
	unsigned long flags;
	struct cb_entry *entry = validate_handle(handle);

	if (!entry)
		return;

	spin_lock_irqsave(&irq_rows_lock, flags);
	WRITE_ONCE(entry->handler, NULL);
	smp_wmb();
	WRITE_ONCE(entry->cookie, NULL);
	spin_unlock_irqrestore(&irq_rows_lock, flags);
}

void ISRCB_Proc(u32 id)
{
	struct cb_entry *row;
	u32 idx;

	if (id >= MHAL_ISRCB_MAX_ID)
		return;

	row = irq_rows[id];
	for (idx = 0; idx < MHAL_ISRCB_SLOTS; idx++) {
		mhal_isrcb_fn fn = READ_ONCE(row[idx].handler);

		if (!fn)
			continue;
		smp_rmb();
		fn(READ_ONCE(row[idx].cookie));
	}
}
