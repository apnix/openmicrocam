/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP irq: the device's own interrupt on its inner line (§9.4). Only the VDE fall is unmasked there: the handler
 * notes whether it fell and when, counts the sync for regpath, runs the frame-lock monitor and clears the edge.
 * DeviceGetTimeZone answers from the note: the front porch after a fall, else unknown.
 */
#include <linux/ktime.h>
#include <linux/interrupt.h>
#include "irq.h"


enum { ZONE_NONE, ZONE_SYNC, ZONE_BACKPORCH, ZONE_ACTIVE, ZONE_FRONTPORCH };
static const char *const zone_names[] = { "unknown", "sync", "back porch", "active", "front porch" };

static struct {
	bool fell;		/* the last interrupt was a VDE fall */
	u64 fell_us;		/* … at this time */
	bool held;		/* our handler is on the line */
} zone[DISP_DEVS];

static u64 now_us(void)
{
	return div_u64(ktime_get_raw_ns(), NSEC_PER_USEC);
}

static irqreturn_t zone_isr(int virq, void *cookie)
{
	struct disp_dev *d = cookie;
	u8 dev = d->id;
	u64 at = now_us();
	u16 status = irq_get16(bank_dev(dev), 0x02);

	irq_dbg(DBG_IRQ, "dev%u time-zone interrupt, status %04x\n", dev, status);
	zone[dev].fell = status & 0x0010;
	if (zone[dev].fell) {
		zone[dev].fell_us = at;
		disp_ch_vde_fall(dev);
		irq_monitor_frame(dev);
	}
	irq_put(bank_dev(dev), 0x02, zone[dev].fell ? 0x0010 : 0);
	return IRQ_HANDLED;
}

static const char *const isr_name[DISP_DEVS] = { "mdisp_interisr0", "mdisp_interisr1" };

int disp_irq_dev_open(struct disp_dev *d)
{
	u32 virq = irq_lines[SLOT_INNER(d->id)];

	if (request_threaded_irq(virq, zone_isr, NULL, IRQF_SHARED | IRQF_ONESHOT, isr_name[d->id], d)) {
		irq_err("Attach Irq Fail\n");
		return DISP_CFGERR;
	}
	zone[d->id].held = true;
	irq_dbg(DBG_IRQ | DBG_ZONE, "dev%u time-zone handler on irq %u\n", d->id, virq);
	disable_irq(virq);
	enable_irq(virq);
	irq_put(bank_dev(d->id), 0x03, irq_get16(bank_dev(d->id), 0x03) & ~0x0010);
	return DISP_OK;
}

int disp_irq_dev_close(struct disp_dev *d)
{
	u32 virq = irq_lines[SLOT_INNER(d->id)];

	irq_dbg(DBG_IRQ, "dev%u time-zone handler off irq %u\n", d->id, virq);
	disable_irq(virq);
	if (zone[d->id].held)	/* a failed open left no handler to free */
		free_irq(virq, d);
	zone[d->id].held = false;
	irq_put(bank_dev(d->id), 0x03, irq_get16(bank_dev(d->id), 0x03) | 0x0010);
	return DISP_OK;
}

int disp_irq_timezone(struct disp_dev *d, MHAL_DISP_TimeZone_t *z)
{
	z->type = zone[d->id].fell ? ZONE_FRONTPORCH : ZONE_NONE;
	irq_dbg(DBG_IRQ | DBG_ZONE, "dev%u in the %s, %llu us after the last VDE fall\n", d->id, zone_names[z->type],
		now_us() - zone[d->id].fell_us);
	return DISP_OK;
}

int disp_irq_timezone_cfg(struct disp_dev *d, const MHAL_DISP_TimeZoneConfig_t *c)
{
	return DISP_NOTSUP;	/* this build's HAL takes no invalid-area config */
}
