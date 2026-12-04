// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — the MMU of the device window.
 *
 * Devices see the window at MIU 0x6000_0000 and up; the MMU maps it page by page (128 KiB << mode, 1024 entries)
 * onto one region of DRAM, the region index in the control register. sys allocates the window's pages and calls
 * these to map them.
 */
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/spinlock.h>
#include "miu.h"

#define MMU_CTRL		MIU_REG(BANK_MMU, 0x50)
#define MMU_ENTRY		MIU_REG(BANK_MMU, 0x51)
#define MMU_WDATA		MIU_REG(BANK_MMU, 0x52)
#define MMU_RDATA		MIU_REG(BANK_MMU, 0x53)
#define MMU_IRQ			MIU_REG(BANK_MMU, 0x59)
#define MMU_COLLIDED		MIU_REG(BANK_MMU, 0x5A)
#define MMU_GO			MIU_REG(BANK_MMU, 0x5B)
#define MMU_BAD_ENTRY		MIU_REG(BANK_MMU, 0x5C)
#define MMU_BAD_CLIENT		MIU_REG(BANK_MMU, 0x5D)

#define CTRL_ON			0x0001
#define CTRL_PAGE		0x0006
#define CTRL_RESET		0x0030
#define CTRL_READY		0x0040
#define ENTRY_WRITE		0x8000
#define ENTRIES			1024
#define ENTRY_NONE		0x3FF
#define IRQ_MASKS		0x002A		/* collision, bad read, bad write */
#define WINDOW_CPU_BASE		0x1A0000000ULL	/* where the CPU would reach the window's pages */

static DEFINE_SPINLOCK(mmu_lock);
static u8 page_mode;
static s16 region = -1, spare_region = -1;
static miu_mmu_notify_fn notify;

u8 miu_mmu_page_mode(void)
{
	return page_mode;
}

bool miu_mmu_has_spare(void)
{
	return spare_region != -1;
}

bool miu_mmu_region_is(u16 r)
{
	return region == r;
}

u64 MDrv_MIU_GetMmuBaseAddr(void)
{
	return WINDOW_CPU_BASE;
}

int MDrv_MMU_SetPageSize(u8 mode)
{
	unsigned long flags;
	u16 ctrl;

	spin_lock_irqsave(&mmu_lock, flags);
	page_mode = mode;
	ctrl = miu_rd(MMU_CTRL) & ~CTRL_PAGE;
	if (mode == 1 || mode == 2)
		ctrl |= mode << 1;
	miu_wr(MMU_CTRL, ctrl);
	spin_unlock_irqrestore(&mmu_lock, flags);
	return 0;
}

/* The DRAM region the window maps into and the spare one, each counted in window sizes (128 MiB << mode). */
int MDrv_MMU_SetRegion(u16 r, u16 spare)
{
	unsigned long flags;
	unsigned int bits;

	spin_lock_irqsave(&mmu_lock, flags);
	bits = page_mode < 3 ? 5 - page_mode : 0;
	region = r;
	spare_region = spare;
	if (r >> bits || spare >> bits) {
		spin_unlock_irqrestore(&mmu_lock, flags);
		pr_err("miu: MMU region %#x / %#x out of range\n", r, spare);
		return -1;
	}
	miu_wr(MMU_CTRL, (miu_rd(MMU_CTRL) & 0x7F) | spare << 12 | r << 7);
	spin_unlock_irqrestore(&mmu_lock, flags);
	return 0;
}

static void entry_write(u16 entry, u16 page)
{
	miu_wr(MMU_WDATA, page);
	miu_wr(MMU_ENTRY, ENTRY_WRITE | entry);
	miu_wr(MMU_GO, 1);
}

int MDrv_MMU_Map(u16 virt_page, u16 phys_page)
{
	unsigned long flags;

	if (virt_page >= ENTRIES || phys_page >= ENTRIES) {
		pr_err("miu: MMU entry out of range (%#x -> %#x)\n", virt_page, phys_page);
		return -1;
	}
	spin_lock_irqsave(&mmu_lock, flags);
	entry_write(virt_page, phys_page);
	spin_unlock_irqrestore(&mmu_lock, flags);
	return 0;
}

int MDrv_MMU_UnMap(u16 virt_page)
{
	unsigned long flags;

	if (virt_page >= ENTRIES) {
		pr_err("miu: MMU entry out of range (%#x)\n", virt_page);
		return -1;
	}
	spin_lock_irqsave(&mmu_lock, flags);
	entry_write(virt_page, ENTRY_NONE);
	spin_unlock_irqrestore(&mmu_lock, flags);
	return 0;
}

u16 MDrv_MMU_MapQuery(u16 virt_page)
{
	unsigned long flags;
	u16 page;

	if (virt_page >= ENTRIES) {
		pr_err("miu: MMU entry out of range (%#x)\n", virt_page);
		return 0xFFFF;
	}
	spin_lock_irqsave(&mmu_lock, flags);
	miu_wr(MMU_ENTRY, virt_page);
	miu_wr(MMU_GO, 1);
	ndelay(100);
	page = miu_rd(MMU_RDATA);
	spin_unlock_irqrestore(&mmu_lock, flags);
	return page;
}

int MDrv_MMU_Enable(u8 on)
{
	unsigned long flags;
	u16 ctrl, irq;

	spin_lock_irqsave(&mmu_lock, flags);
	ctrl = miu_rd(MMU_CTRL);
	irq = miu_rd(MMU_IRQ);
	ctrl = on ? ctrl | CTRL_ON : ctrl & ~CTRL_ON;
	irq = on ? irq & ~IRQ_MASKS : irq | IRQ_MASKS;
	miu_wr(MMU_CTRL, ctrl);
	miu_wr(MMU_IRQ, irq);
	spin_unlock_irqrestore(&mmu_lock, flags);
	return 0;
}

/* Every entry back to its reset value; the hardware says when it is done. */
int MDrv_MMU_Reset(void)
{
	unsigned long flags;
	int tries, ret = -1;

	spin_lock_irqsave(&mmu_lock, flags);
	miu_wr(MMU_CTRL, 0);
	miu_wr(MMU_CTRL, CTRL_RESET);
	for (tries = 0; tries < 100; tries++) {
		if (miu_rd(MMU_CTRL) & CTRL_READY) {
			miu_wr(MMU_CTRL, 0);
			ret = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&mmu_lock, flags);
	if (ret)
		pr_err("miu: the MMU's page table did not reset\n");
	return ret;
}

void MDrv_MMU_CallbackFunc(miu_mmu_notify_fn fn)
{
	unsigned long flags;

	spin_lock_irqsave(&mmu_lock, flags);
	notify = fn;
	spin_unlock_irqrestore(&mmu_lock, flags);
}

/*
 * The MMU's interrupt: what happened goes to sys's handler as status bits — bit 0 two clients met on one entry,
 * bit 1 a read of an entry that maps nothing, bit 2 such a write — with the entry and the client. Each cause
 * is cleared by writing the flags back with its clear bit, then 0.
 */
#define MMU_COLLISION		0x0040
#define MMU_BAD_ACCESS		0x0180		/* a bad read or a bad write */
#define MMU_BAD_WRITE		0x0200		/* the bad access was a write */

static const struct {
	u16 flag, clear;
} mmu_causes[] = { { MMU_COLLISION, 0x0001 }, { 0x0080, 0x0004 }, { 0x0100, 0x0010 } };

void miu_mmu_fault(void)
{
	u16 entry = 0, client = 0, irq, clear = 0;
	unsigned int status = 0, i;
	unsigned long flags;
	u8 is_write = 0;

	spin_lock_irqsave(&mmu_lock, flags);
	irq = miu_rd(MMU_IRQ);
	for (i = 0; i < ARRAY_SIZE(mmu_causes); i++) {
		if (irq & mmu_causes[i].flag) {
			status |= 1 << i;
			clear |= mmu_causes[i].clear;
		}
	}
	/* a bad access names its own entry and client; a collision alone, only the entry */
	if (irq & MMU_BAD_ACCESS) {
		entry = miu_rd(MMU_BAD_ENTRY);
		client = miu_rd(MMU_BAD_CLIENT) & 0x7F;
		is_write = !!(irq & MMU_BAD_WRITE);
	} else if (irq & MMU_COLLISION) {
		entry = miu_rd(MMU_COLLIDED);
	}
	if (status) {
		miu_wr(MMU_IRQ, irq | clear);
		miu_wr(MMU_IRQ, 0);
	}
	if (notify)
		notify(status, entry, client, is_write);
	else
		pr_err("miu: MMU status %#x, entry %#x, client %#x, write %d\n", status, entry, client, is_write);
	spin_unlock_irqrestore(&mmu_lock, flags);
}
