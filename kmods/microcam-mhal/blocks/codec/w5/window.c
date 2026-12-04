// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "w5": the host register window, its FIO side door, the bounded waits and the command operation.
 * The window sits at a fixed RIU address (banks 1A29–1A2C); the DT "vpu-bit" resource names it too but is not needed.
 */
#include <linux/ktime.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/spinlock.h>
#include <linux/delay.h>
#include <mhal/core.h>
#include "w5_priv.h"

#define W5_WINDOW_BANK	0x1a29

static DEFINE_SPINLOCK(window_lock);
static unsigned long window_flags;

static void __iomem *reg(u32 off)
{
	return mhal_riu_direct(W5_WINDOW_BANK, 0) + off;
}

u32 w5_rd(u32 off)
{
	return readl(reg(off));
}

void w5_wr(u32 off, u32 v)
{
	writel(v, reg(off));
}

static u32 now_ms(void)
{
	return div_u64(ktime_get_raw_ns(), NSEC_PER_MSEC);
}

/*
 * The FIO door: bit 16 of the control word makes it a write; bit 31 says it is done. A door that is not done after
 * FIO_POLLS looks is left: a write is given up, a read answers all ones.
 */
#define FIO_POLLS	10000

static bool fio_go(u32 ctrl)
{
	int n;

	w5_wr(H_FIO_CTRL, ctrl);
	for (n = 0; n < FIO_POLLS; n++)
		if (w5_rd(H_FIO_CTRL) & 0x80000000)
			return true;
	return false;
}

u32 w5_fio_rd(u32 addr)
{
	return fio_go(addr & 0xffff) ? w5_rd(H_FIO_DATA) : ~0u;
}

void w5_fio_wr(u32 addr, u32 v)
{
	w5_wr(H_FIO_DATA, v);
	fio_go((addr & 0xffff) | 0x10000);
}

/* a register that stays set: where the VCPU runs, sampled a few times a millisecond apart */
#define STUCK_SAMPLES	5

int w5_wait_zero(u32 off)
{
	u32 t0 = now_ms();
	int n;

	while (w5_rd(off))
		if (now_ms() - t0 > W5_WAIT_MS)
			goto stuck;
	return W5_OK;
stuck:
	for (n = 0; n < STUCK_SAMPLES; n++) {
		printk("w5: register %03x still set after %u ms, VCPU PC %08x\n", off, W5_WAIT_MS, w5_rd(H_VCPU_PC));
		mdelay(1);
	}
	return W5_TIMEOUT;
}

void w5_delay_ms(u32 ms)
{
	mdelay(ms);
}

u32 w5_ms(void)
{
	return now_ms();
}

int w5_wait_fio(u32 addr, u32 want)
{
	u32 t0 = now_ms();

	while (w5_fio_rd(addr) != want)
		if (now_ms() - t0 > W5_WAIT_MS)
			return W5_TIMEOUT;
	return W5_OK;
}

void w5_lock(unsigned long *flags)
{
	spin_lock_irqsave(&window_lock, *flags);
}

void w5_unlock(unsigned long flags)
{
	spin_unlock_irqrestore(&window_lock, flags);
}

/*
 * The instance word: the client's CMD_INSTANCE_INFO, (codec standard << 16) | index; negative for the commands that
 * name no instance (VPU init, sleep, wake, GET_VPU_INFO), which leave 0x110 to their own arguments.
 */
void w5_op_begin(int inst_word)
{
	unsigned long flags;

	w5_lock(&flags);
	window_flags = flags;
	if (inst_word >= 0)
		w5_wr(H_INSTANCE_INFO, inst_word);
}

void w5_op_end(void)
{
	w5_unlock(window_flags);
}

/* fail reasons the firmware gives that the clients treat as states, not errors (mainline WAVE5_SYSERR_*) [S] */
#define FAIL_QUEUEING		0x00000001
#define FAIL_NOT_READY		0x00000800

int w5_start(u32 cmd, u32 opt, u32 trigger, u32 *reason)
{
	if (opt != ~0u)
		w5_wr(H_QUERY_OPTION, opt);
	w5_wr(H_BUSY, 1);
	w5_wr(H_COMMAND, cmd);
	w5_wr(trigger, 1);
	if (w5_wait_zero(H_BUSY))
		return W5_TIMEOUT;
	if (w5_rd(H_RET_SUCCESS))
		return W5_OK;
	if (reason)
		*reason = w5_rd(H_RET_FAIL_REASON);
	return W5_FAIL;
}

/* opt: the QUERY option, ~0 when the command has none; a client command's refusal is told apart by its reason */
int w5_op_issue(u32 cmd, u32 opt, u32 *reason)
{
	u32 why = 0;
	int r = w5_start(cmd, opt, H_HOST_INT_REQ, &why);

	if (reason)
		*reason = why;
	if (r != W5_FAIL)
		return r;
	if (why == FAIL_QUEUEING)
		return W5_QUEUE_FULL;
	if (why == FAIL_NOT_READY)
		return W5_NOT_READY;
	return W5_FAIL;
}

int w5_cmd(int inst_word, u32 cmd, u32 opt, u32 *reason)
{
	int r;

	w5_op_begin(inst_word);
	r = w5_op_issue(cmd, opt, reason);
	w5_op_end();
	return r;
}
