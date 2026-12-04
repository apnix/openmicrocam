// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: the work (engine §6, §7, §9) — the CMDQs the passes program, a pass's threads, one input task from
 * its buffers to the hardware and back, the consumers a producer's thread runs in its own command queue, the source
 * passes' asynchronous output tasks, a module's direct-buffer task, and the internal memory (SRAM) a task may use.
 *
 * Who runs a pass: its own MAIN thread when the pass graph made it a root or the module wants its own thread; else
 * the thread of the root whose tree it is in, inside that root's round and with that root's CMDQ (sys_graph.c).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include "sys.h"

bool self_fence = true;
module_param_named(bSelfFence, self_fence, bool, 0444);
MODULE_PARM_DESC(bSelfFence, "enable/disable individual fence or not.");
bool cmdq_reset = true;
module_param_named(bEnableCmdqReset, cmdq_reset, bool, 0444);
MODULE_PARM_DESC(bEnableCmdqReset, "enable/disable cmdq reset feature.");

bool sram_change;

int MHAL_CMDQ_GetCmdqHWNumber(void);
int MHAL_CMDQ_GetFreeId(void);
int MHAL_CMDQ_GetSpecificId(int id);
int MHAL_CMDQ_ReleaseId(int id);
void *MHAL_CMDQ_GetSysCmdqService(int id, void *cfg, int flag);
int MHAL_CMDQ_ReleaseSysCmdqService(int id);

/* ======================================================================================================== */
/* CMDQs (engine §7.1)                                                                                       */
/* ======================================================================================================== */

/* the mhal service table's slots mi_sys calls (mhal-scl-jpe-cmdq.md §2.3) */
#define SVC(q, off)	(*(void **)((u8 *)(q)->svc + (off)))
typedef int (*svc_u16_fn)(void *svc, u16 v);
typedef int (*svc_read_fn)(void *svc, u16 *v);
typedef int (*svc_fn)(void *svc);
typedef int (*svc_idle_fn)(void *svc, u8 *idle);
typedef int (*svc_isr_fn)(void *svc, void (*cb)(s32 id));
typedef int (*svc_write_fn)(void *svc, u32 addr, u16 val, u16 mask);

static struct workqueue_struct *cmdq_wq;
static s32 reset_id;
static void reset_work_fn(struct work_struct *w);
static DECLARE_WORK(reset_work, reset_work_fn);
static DEFINE_MUTEX(cmdq_lock);

static void *cmdq_arg(struct sys_cmdq *q)
{
	return q && q->svc ? q->copy_b : NULL;
}

static void *cmdq_arg_a(struct sys_cmdq *q)
{
	return q && q->svc ? q->copy_a : NULL;
}

static void cmdq_isr_notify(s32 id)
{
	if (!cmdq_reset)
		return;
	reset_id = id;
	queue_work(cmdq_wq, &reset_work);
}

/* VENC, DISP and 0x23 take ids 4–7, ISP, SCL and LDC 0–3, when the chip has more than four; else any of 0–3 */
static s32 free_cmdq_id(struct sys_pass *dp)
{
	int n = MHAL_CMDQ_GetCmdqHWNumber(), first = 0, last = 4, id;

	if (n >= 5) {
		switch (dp->dev->mod) {
		case MOD_VENC:
		case MOD_DISP:
		case MOD_X23:
			first = 4, last = 8;
			break;
		case MOD_LDC:
		case MOD_ISP:
		case MOD_SCL:
			break;
		default:
			BUG();
		}
	}
	for (id = first; id < last; id++) {
		int got = MHAL_CMDQ_GetSpecificId(id);

		if (got != -1)
			return got < n ? got : -1;
	}
	id = MHAL_CMDQ_GetFreeId();
	return id < n ? id : -1;
}

static struct sys_cmdq *cmdq_get(struct sys_pass *dp)
{
	struct { u32 size, four, first, rsv; } cfg = { };
	struct sys_cmdq *q;
	u32 size = 0;
	s32 id;

	if (dp->cmdq_refused || !dp->ops.reject_cmdq || dp->ops.reject_cmdq(dp, dp->id, &size, dp->dev->usr))
		return NULL;
	switch (dp->dev->mod) {
	case MOD_VENC: case MOD_DISP: case MOD_LDC: case MOD_ISP: case MOD_SCL: case MOD_X23:
		break;
	default:
		BUG();
	}
	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return NULL;
	id = free_cmdq_id(dp);
	if (id < 0) {
		kfree(q);
		return NULL;
	}
	cfg.size = size;
	cfg.four = 4;
	q->svc = MHAL_CMDQ_GetSysCmdqService(id, &cfg, 0);
	if (!q->svc) {
		log_err("cmdq %d for mod %u dev %u: no service (size %u)\n", id, dp->dev->mod, dp->dev->id, size);
		MHAL_CMDQ_ReleaseId(id);
		kfree(q);
		/* mhal keeps the engine's private data of a refused service: asking again would fault in it */
		dp->cmdq_refused = true;
		return NULL;
	}
	memcpy(q->table_a, q->svc, sizeof(q->table_a));
	memcpy(q->table_b, q->svc, sizeof(q->table_b));
	q->copy_a = q->table_a;
	q->copy_b = q->table_b;
	q->id = id;
	q->magic = MAGIC_CMDQ;
	pr_notice("microcam_sys: cmdq %d to mod %u dev %u pass %u, 0x%x bytes\n", id, dp->dev->mod, dp->dev->id, dp->id,
		  size);
	atomic_set(&q->ref, 1);
	((svc_u16_fn)SVC(q, 0x10))(q->svc, 0);
	((svc_fn)SVC(q, 0x40))(q->svc);
	((svc_isr_fn)SVC(q, 0x90))(q->svc, cmdq_isr_notify);
	return q;
}

static struct sys_cmdq *cmdq_dup(struct sys_cmdq *q)
{
	if (q)
		BUG_ON(atomic_inc_return(&q->ref) > 100);
	return q;
}

static void cmdq_put(struct sys_cmdq *q)
{
	int left;

	if (!q)
		return;
	left = atomic_dec_return(&q->ref);
	BUG_ON(left < 0);
	if (left)
		return;
	((svc_fn)SVC(q, 0x94))(q->svc);
	pr_notice("microcam_sys: cmdq %d released\n", q->id);
	MHAL_CMDQ_ReleaseSysCmdqService(q->id);
	MHAL_CMDQ_ReleaseId(q->id);
	q->magic = 0;
	kfree(q);
}

static void cmdq_update_fence(struct sys_cmdq *q, u16 fence)
{
	if (q && self_fence)
		((svc_u16_fn)SVC(q, 0x10))(q->svc, fence);
}

static void cmdq_kick(struct sys_cmdq *q)
{
	u8 idle = 0;

	if (!q)
		return;
	((svc_idle_fn)SVC(q, 0x48))(q->svc, &idle);
	if (idle)
		q->idle_kicks++;
	q->kicks++;
	if (!self_fence) {
		q->fence++;
		((svc_u16_fn)SVC(q, 0x10))(q->svc, q->fence);
	}
	((svc_fn)SVC(q, 0x40))(q->svc);
	q->kicked = 1;
}

/* a thread gives its CMDQ back: every pass that ran on it and has nothing in flight lets go of it too, so the
 * queue's buffer returns to the pool at once */
static bool has_tasks(struct sys_pass *dp);

static void cmdq_forget(struct sys_cmdq *q)
{
	struct sys_dev *d;
	u32 p;

	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node)
		for (p = 0; p < d->npass; p++) {
			struct sys_pass *dp = &d->pass[p];

			mutex_lock(&cmdq_lock);
			if (dp->cmdq == q && list_empty(&dp->in_tasks) && list_empty(&dp->async_tasks)) {
				dp->cmdq = NULL;
				cmdq_put(q);
			}
			mutex_unlock(&cmdq_lock);
		}
	up_read(&devs_lock);
}

/* the hardware has passed `fence` (16-bit, wrapping); an idle queue that has not is taken as done */
static bool cmdq_fence_done(struct sys_cmdq *q, u16 fence)
{
	u16 hw;
	u8 idle = 0;

	if (!q || !q->kicked)
		return true;
	((svc_read_fn)SVC(q, 0x14))(q->svc, &hw);
	if ((u16)(hw - fence) <= 0x7fff)
		return true;
	((svc_idle_fn)SVC(q, 0x48))(q->svc, &idle);
	if (!idle)
		return false;
	((svc_read_fn)SVC(q, 0x14))(q->svc, &hw);
	if ((u16)(hw - fence) > 0x7fff && hw != q->fence)
		log_wrn("cmdq %d idle at fence 0x%x, task 0x%x\n", q->id, hw, fence);
	return true;
}

/* a CMDQ error: every pass on that queue resets it from its own thread */
static void reset_work_fn(struct work_struct *w)
{
	struct sys_dev *d;
	bool flagged = false;
	u32 p;

	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node)
		for (p = 0; p < d->npass; p++) {
			struct sys_pass *dp = &d->pass[p];

			if (!dp->cmdq || dp->cmdq->id != reset_id)
				continue;
			if (!flagged) {
				dp->cmdq->reset_pending = 1;
				log_wrn("cmdq %d reset (fence 0x%x, generation %u)\n", reset_id, dp->cmdq->fence,
					dp->cmdq->reset_gen);
				flagged = true;
			}
			wake_up(&dp->in_wq);
			wake_up(&dp->out_wq);
		}
	up_read(&devs_lock);
}

/* the kick-off counters of the CMDQ a pass holds, for the device's file (id −1: none) */
void cmdq_counters(struct sys_pass *dp, s32 *id, u32 *kicks, u16 *fence, u32 *idle)
{
	mutex_lock(&cmdq_lock);
	if (dp->cmdq) {
		*id = dp->cmdq->id;
		*kicks = dp->cmdq->kicks;
		*fence = dp->cmdq->fence;
		*idle = dp->cmdq->idle_kicks;
	} else {
		*id = -1;
	}
	mutex_unlock(&cmdq_lock);
}

void cmdq_counters_reset(struct sys_pass *dp)
{
	mutex_lock(&cmdq_lock);
	if (dp->cmdq)
		dp->cmdq->kicks = dp->cmdq->idle_kicks = 0;
	mutex_unlock(&cmdq_lock);
}

int cmdq_init(void)
{
	cmdq_wq = alloc_workqueue("mi_cmdq_wq", WQ_UNBOUND, 1);
	return cmdq_wq ? 0 : E_NOMEM;
}

void cmdq_exit(void)
{
	if (cmdq_wq)
		destroy_workqueue(cmdq_wq);
}

/* ======================================================================================================== */
/* the internal memory a task may use (engine §9)                                                            */
/* ======================================================================================================== */

static DEFINE_MUTEX(sram_lock);		/* every device's SRAM state */
static DECLARE_WAIT_QUEUE_HEAD(sram_wq);	/* a moved block reached every task of its device */


/* the internal-memory path runs on the M6 platform only (engine §9) */
static bool sram_platform(void)
{
	const char *n = mc_platform_name();

	return n && !strcmp(n, "M6");
}

/* VENC 0 and every VDEC share one block */
static bool sram_sharer(struct sys_dev *d)
{
	return (d->mod == MOD_VENC && d->id == 0) || d->mod == MOD_VDEC;
}

static bool sram_has_block(struct sys_dev *d)
{
	return d->sram_size && d->sram_pa != ~0ull;
}

static bool dev_has_tasks(struct sys_dev *d)
{
	u32 p;
	bool any = false;

	for (p = 0; d && p < d->npass; p++) {
		mutex_lock(&d->pass[p].task_lock);
		any |= !list_empty(&d->pass[p].in_tasks) || !list_empty(&d->pass[p].async_tasks);
		mutex_unlock(&d->pass[p].task_lock);
	}
	return any;
}

/* every task of the device in flight carries the block's present address */
static bool sram_in_tasks(struct sys_dev *d)
{
	struct sys_task *t;
	struct sys_otask *o;
	bool all = true;
	u32 p;

	for (p = 0; p < d->npass; p++) {
		struct sys_pass *dp = &d->pass[p];

		mutex_lock(&dp->task_lock);
		list_for_each_entry(t, &dp->in_tasks, node)
			all &= t->info.sram == d->sram_pa;
		list_for_each_entry(o, &dp->async_tasks, node)
			all &= o->info.sram == d->sram_pa;
		mutex_unlock(&dp->task_lock);
	}
	return all;
}

/* a moved block is settled once every task in flight has its new address; the memory it left goes then */
static bool sram_settle(struct sys_dev *d)
{
	u64 old = ~0ull;
	bool done;

	mutex_lock(&sram_lock);
	done = d->sram_state != 1 || sram_in_tasks(d);
	if (done && d->sram_state == 1) {
		d->sram_state = 0;
		old = d->sram_old;
		d->sram_old = ~0ull;
	}
	mutex_unlock(&sram_lock);
	if (old != ~0ull)
		mma_free(old);
	if (done)
		wake_up(&sram_wq);
	return done;
}

/* VENC 0 and VDEC: a partner's block is used when it is big enough; a sharer follows its partner's block */
static int sram_share(struct sys_dev *d, u32 size, bool *shared)
{
	struct sys_dev *x, *p = NULL;
	int r = 0;

	*shared = false;
	if (!sram_sharer(d))
		return 0;
	if (sram_has_block(d)) {
		mutex_lock(&sram_lock);
		if (!d->sram_own && d->partner) {
			d->sram_kind = d->partner->sram_kind;
			d->sram_pa = d->partner->sram_pa;
			d->sram_size = d->partner->sram_size;
			d->sram_movable = d->partner->sram_movable;
		}
		mutex_unlock(&sram_lock);
		return 0;
	}
	down_read(&devs_lock);
	list_for_each_entry(x, &devs, node)
		if (x != d && sram_sharer(x) && x->mod != d->mod && sram_has_block(x) && !x->sram_kind)
			p = x;
	up_read(&devs_lock);
	if (!p)
		return 0;
	mutex_lock(&sram_lock);
	p->partner = d;
	if (p->sram_size < size) {
		r = E_FAILED;
	} else {
		d->sram_own = false;
		d->sram_kind = p->sram_kind;
		d->sram_pa = p->sram_pa;
		d->sram_size = p->sram_size;
		d->sram_movable = p->sram_movable;
		d->partner = p;
		*shared = true;
	}
	mutex_unlock(&sram_lock);
	return r;
}

/* another device's movable block, still in the internal memory, goes out to DRAM; its old place is returned */
static struct sys_dev *sram_evict(u32 size, u64 *old)
{
	struct sys_dev *x, *v = NULL;
	u64 dram;

	down_read(&devs_lock);
	list_for_each_entry(x, &devs, node)
		if (x->sram_own && !x->sram_kind && x->sram_movable && sram_has_block(x)) {
			v = x;
			break;
		}
	up_read(&devs_lock);
	if (!v || mma_alloc(NULL, "SRAM", v->sram_size, &dram, (u32)tag_of(v, -1), tag_of(v, -1) >> 32))
		return NULL;
	mutex_lock(&sram_lock);
	*old = v->sram_pa;
	if (v->partner && v->partner->sram_pa == v->sram_pa) {
		v->partner->sram_pa = dram;
		v->partner->sram_kind = 1;
		v->partner->sram_state = 1;
	}
	v->sram_pa = dram;
	v->sram_kind = 1;
	v->sram_state = 1;
	v->sram_old = ~0ull;
	mutex_unlock(&sram_lock);
	sram_change = true;
	log_info("mod %u dev %u: its internal memory 0x%llx moved to 0x%llx\n", v->mod, v->id, *old, dram);
	return v;
}

/* waits until the moved block is in every task of its device; true when it is, else its old place is freed later */
static bool sram_wait_settled(struct sys_dev *v, u64 old)
{
	if (wait_event_timeout(sram_wq, sram_settle(v), 1000))
		return true;
	mutex_lock(&sram_lock);
	if (v->sram_state == 1) {
		v->sram_old = old;
		mutex_unlock(&sram_lock);
		log_err("mod %u dev %u: its tasks still use the internal memory it left\n", v->mod, v->id);
		return false;
	}
	mutex_unlock(&sram_lock);
	return true;
}

/* the free internal memory is enough but in pieces: the movable blocks slide down until it fits (up to 11 moves) */
static int sram_squeeze(struct sys_dev *d, u32 size, u64 *pa)
{
	u64 tag, from, to;
	u32 n;

	for (n = 0; n < 11 && sram_compact(&tag, &from, &to); n++) {
		struct sys_dev *v = NULL, *x;

		down_read(&devs_lock);
		list_for_each_entry(x, &devs, node)
			if (tag_of(x, -1) == tag)
				v = x;
		up_read(&devs_lock);
		if (v) {
			mutex_lock(&sram_lock);
			if (v->partner && v->partner->sram_pa == from) {
				v->partner->sram_pa = to;
				v->partner->sram_state = 1;
			}
			v->sram_pa = to;
			v->sram_state = 1;
			mutex_unlock(&sram_lock);
			sram_change = true;
			sram_wait_settled(v, ~0ull);
			sram_change = false;
		}
		if (!sram_alloc(d, size, pa))
			return 0;
	}
	return E_NOMEM;
}

/* MI_SYS_PreAllocSramBuf: the device's block of `size` (engine §9) */
static int sram_take(struct sys_dev *d, u32 size, bool movable)
{
	struct sys_dev *v;
	bool shared;
	u32 want = size, other = 0, round;
	u8 need = 0, keep = 0;
	u64 pa, old;
	int r;

	mutex_lock(&d->sram_lock);
	r = sram_share(d, size, &shared);
	if (r || shared)
		goto out;
	if (sram_sharer(d) && d->partner && d->partner->sram) {
		d->partner->sram(d->partner, d->partner->id, &need, &other, &keep);
		want = max(want, other);
	}
	if (sram_has_block(d)) {
		if (d->sram_size == want)
			goto settled;
		if (!d->sram_own || dev_has_tasks(d) || dev_has_tasks(d->partner)) {
			r = E_FAILED;
			goto out;
		}
		if (!d->sram_state)
			d->sram_state = 2;
		mma_free(d->sram_pa);
		d->sram_pa = ~0ull;
		d->sram_size = 0;
	}
	for (round = 0; ; round++) {
		d->sram_movable = false;
		if (!sram_alloc(d, want, &pa) || !sram_squeeze(d, want, &pa))
			break;
		v = round < 13 ? sram_evict(want, &old) : NULL;
		if (!v) {
			log_err("mod %u dev %u: no internal memory for 0x%x\n", d->mod, d->id, want);
			r = E_FAILED;
			goto out;
		}
		if (sram_wait_settled(v, old))
			mma_free(old);
		sram_change = false;
	}
	mutex_lock(&sram_lock);
	d->sram_own = true;
	d->sram_pa = pa;
	d->sram_kind = 0;
	d->sram_size = want;
	d->sram_movable = movable;
	mutex_unlock(&sram_lock);
settled:
	if (d->sram_state == 2)
		d->sram_state = 0;
out:
	mutex_unlock(&d->sram_lock);
	return r;
}

/* MI_SYS_FreeSramBuf: a sharer's block stays with its partner; an own block goes */
static void sram_give(struct sys_dev *d)
{
	struct sys_dev *p;

	if (!sram_has_block(d) || !d->sram)
		return;
	mutex_lock(&sram_lock);
	p = d->partner;
	if (sram_sharer(d) && p && sram_platform()) {
		p->sram_own = true;
		p->partner = NULL;
		if (d->sram_own)
			mma_retag(d->sram_pa, tag_of(p, -1));
		p->sram_pa = d->sram_pa;
		p->sram_size = d->sram_size;
	} else if (d->sram_own) {
		mma_free(d->sram_pa);
	}
	d->sram_own = false;
	d->partner = NULL;
	d->sram_pa = ~0ull;
	d->sram_size = 0;
	d->sram_kind = 0;
	mutex_unlock(&sram_lock);
}

/* show_sram: each device's block, and the blocks devices use of another's */
int sram_debug(struct dbg h)
{
	struct sys_dev *d;
	char m[16];

	h.print(h, "Dump Sram Info:\n");
	h.print(h, "%9s%8s%14s%11s%8s%18s%13s%13s\n", "Module", "DevId", "phySramAddr", "SramSize", "eSram",
		"AllowPreemption", "SramStatus", "IsAllocDev");
	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node) {
		if (d->sram_pa == ~0ull)
			continue;
		snprintf(m, sizeof(m), "mi_%s", mod_names[d->mod % MODULES]);
		h.print(h, "%9s%8d%14llx%11x", m, d->id, d->sram_pa, d->sram_size);
		h.print(h, "%8d%18d%13d%13d\n", d->sram_kind, d->sram_movable, d->sram_state, d->sram_own);
	}
	h.print(h, "Dump Use PreDevSram Info:\n");
	h.print(h, "%9s%8s%14s%11s%8s%13s\n", "Module", "DevId", "phySramAddr", "SramSize", "eSram", "SramStatus");
	list_for_each_entry(d, &devs, node) {
		if (d->share_pa == ~0ull)
			continue;
		snprintf(m, sizeof(m), "mi_%s", mod_names[d->mod % MODULES]);
		h.print(h, "%9s%8d%14llx%11x", m, d->id, d->share_pa, d->share_size);
		h.print(h, "%8d%13d\n", d->share_kind, 0);
	}
	up_read(&devs_lock);
	return 0;
}

/* the device's own block for a task, input or polled (engine §9): the device's sram hook asks, the block is taken or goes */
static int sram_ask(struct sys_dev *d, u64 *pa, u32 *size, u32 *kind, u8 *keep)
{
	u8 need = 0;
	u32 want = 0;

	*keep = 0;
	if (!d->sram || !sram_platform())
		return 0;
	d->sram(d, d->id, &need, &want, keep);
	if (need) {
		if (sram_take(d, want, d->sram_preempt && d->sram_preempt(d, d->id)))
			return 2;
		*pa = d->sram_pa;
		*size = d->sram_size;
		*kind = d->sram_kind;
	} else if (d->sram_own) {
		sram_give(d);
	}
	return 0;
}

/* the task's SRAM: the device's own, or for a REALTIME / HW_RING consumer its producer's */
static int sram_step(struct sys_pass *dp, struct sys_task *t)
{
	struct sys_dev *d = dp->dev;
	u8 keep;
	u32 k;

	t->info.sram = ~0ull;
	if (sram_ask(d, &t->info.sram, &t->info.sram_size, &t->info.sram_kind, &keep))
		return 2;
	if (!keep)
		return 0;
	for (k = 0; k < t->cp->nin; k++) {
		struct sys_in *p = &t->cp->in[k];
		struct sys_dev *pd;

		if ((p->bind_type != BIND_REALTIME && p->bind_type != BIND_RING) || !p->peer)
			continue;
		pd = p->peer->cp->chn->dev;
		if (pd->sram_state == 2)
			return 2;
		t->info.sram = pd->sram_pa;
		t->info.sram_size = pd->sram_size;
		t->info.sram_kind = pd->sram_kind;
		break;
	}
	return 0;
}

/* ======================================================================================================== */
/* one input task (engine §4.1)                                                                              */
/* ======================================================================================================== */

static struct kmem_cache *task_cache;

/* a step of a task done: its time from the task's start, in µs */
static void step_done(struct sys_cpass *cp, u32 step, u64 origin)
{
	struct step_stat *st = &cp->steps[step];
	s64 us = div_s64((s64)(sys_mono_ns() - origin), 1000);

	st->last = us;
	if (!st->n || us < st->min)
		st->min = us;
	if (us > st->max)
		st->max = us;
	st->sum += us;
	st->n++;
}

/* the tasks in flight on a channel's pass that carry a buffer of one input port, or of one output port */
u32 tasks_of_port(struct sys_pass *dp, struct sys_cpass *cp, s32 in_port, s32 out_port, bool done)
{
	struct sys_task *t;
	struct sys_otask *o;
	u32 n = 0;

	mutex_lock(&dp->task_lock);
	if (in_port >= 0) {
		list_for_each_entry(t, &dp->in_tasks, node)
			n += t->cp == cp && t->ref[in_port];
	} else {
		list_for_each_entry(o, done ? &dp->done_tasks : &dp->async_tasks, node)
			n += o->cp == cp && o->info.buf[out_port];
	}
	mutex_unlock(&dp->task_lock);
	return n;
}

static struct sys_task *task_new(struct sys_pass *dp, struct sys_cpass *cp)
{
	struct sys_task *t = kmem_cache_zalloc(task_cache, GFP_KERNEL);

	if (!t)
		return NULL;
	INIT_LIST_HEAD(&t->node);
	t->dp = dp;
	t->cp = cp;
	t->min_pts = ~0ull;
	t->start_ns = sys_mono_ns();
	t->info.chn = cp->chn->id;
	t->info.sram = ~0ull;
	return t;
}

static void task_free(struct sys_task *t)
{
	kmem_cache_free(task_cache, t);
}

static void task_finish_inputs(struct sys_task *t)
{
	u32 k;

	for (k = 0; k < MAX_IN; k++)
		if (t->ref[k]) {
			in_finish_buf(t->ref[k]);
			t->ref[k] = NULL;
		}
}

static void task_rewind_inputs(struct sys_task *t, bool lazy)
{
	u32 k;

	for (k = 0; k < MAX_IN; k++)
		if (t->ref[k]) {
			in_rewind_buf(t->ref[k], lazy);
			t->ref[k] = NULL;
		}
}

/* the buffers the module asked for, port by port; none at all and none blocked by rate control: no memory */
static int prepare_outputs(struct sys_task *in, struct sys_otask *t, struct pre_meta *m)
{
	struct sys_cpass *cp = t->cp;
	u32 p, got = 0;

	/* pass-through: the output is the input buffer itself */
	if (in && cp->nout == 1 && m->pass_through && m->want[0] && cp->nin == 1 && in->ref[0]) {
		struct bufref *r = ref_dup(in->ref[0], NULL, NULL, cp->chn->id);

		if (!r)
			return E_NOMEM;
		t->info.buf[0] = &r->info;
		return 0;
	}
	for (p = 0; p < t->info.nports; p++) {
		struct sys_out *o = &cp->out[p];
		struct buf_conf *c = &m->conf[p];
		struct bufref *r;
		bool blocked;

		if (!m->want[p] || !out_enabled(o))
			continue;
		if (list_empty(&o->inputs) && !o->user_depth && !t->dp->nin) {
			t->info.no_buf[p] = 1;
			continue;
		}
		switch (c->kind) {
		case BUF_RAW:
		case BUF_META:
			if (!c->raw.size)
				goto bad;
			break;
		case BUF_FRAME:
			if (!c->frame.w || !c->frame.h || c->frame.scan > 1 || c->frame.fmt > 0x53)
				goto bad;
			break;
		case BUF_MULTIPLANE:
			if (!c->planes.frame.w || !c->planes.frame.h || c->planes.frame.scan > 1 ||
			    c->planes.frame.fmt > 0x53)
				goto bad;
			break;
		default:
			goto bad;
		}
		if (t->direct_only) {
			r = direct_out_buf(t, o, p);
			blocked = false;
		} else {
			r = out_get_buf(o, c, &blocked);
		}
		if (r) {
			atomic_inc(&o->in_tasks);
			if (!out_enabled(o)) {
				out_rewind(r, t->direct_only);
				r = NULL;
			}
		}
		t->info.no_buf[p] = blocked;
		if (o->lowlat) {
			t->info.lowlat[p] = o->lowlat_param;
			t->info.lowlat_due |= 1u << p;
		}
		if (r) {
			BUG_ON(r->chn != cp->chn->id);
			t->info.buf[p] = &r->info;
			got++;
		} else if (blocked) {
			got++;
		}
	}
	return got ? 0 : E_NOMEM;
bad:
	log_wrn("mod %u chn %u port %u: bad buffer configuration\n", cp->chn->dev->mod, cp->chn->id, p);
	for (p = 0; p < MAX_OUT; p++)
		if (t->info.buf[p]) {
			out_rewind(container_of(t->info.buf[p], struct bufref, info), t->direct_only);
			t->info.buf[p] = NULL;
		}
	return E_PARAM;
}

/* before a pass's tasks go into another CMDQ, those of the old one must have finished */
static void process_done(struct sys_rt *rt, struct sys_pass *dp);

static void switch_cmdq(struct sys_rt *rt, struct sys_pass *dp)
{
	unsigned long start = jiffies;

	if (dp->cmdq == rt->cmdq)
		return;
	while (!list_empty(&dp->in_tasks) || !list_empty(&dp->async_tasks) || !list_empty(&dp->done_tasks)) {
		struct sys_cmdq *now = rt->cmdq;

		rt->cmdq = dp->cmdq;
		process_done(rt, dp);
		rt->cmdq = now;
		msleep(1);
		if (time_after(jiffies, start + HZ)) {
			log_wrn("mod %u dev %u pass %u: waiting for its tasks to switch CMDQ\n", dp->dev->mod,
				dp->dev->id, dp->id);
			start = jiffies;
		}
	}
	mutex_lock(&cmdq_lock);
	cmdq_put(dp->cmdq);
	dp->cmdq = cmdq_dup(rt->cmdq);
	mutex_unlock(&cmdq_lock);
}

static int kick_task(struct sys_rt *rt, struct sys_pass *dp, struct sys_task *t)
{
	struct sys_dev *d = dp->dev;
	struct sys_cpass *cp = t->cp;
	struct pre_meta *m;
	struct sys_otask *o = NULL;
	u32 p, maxp = 0;
	int r;

	switch_cmdq(rt, dp);
	if (!cp->chn->on)
		return 3;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return 2;
	r = dp->ops.in_pre ? dp->ops.in_pre(cmdq_arg(rt->cmdq), (u32 *)&t->info, (u8 *)m, d->usr) : 0;
	if (r) {
		cp->pre[r & 3]++;
		kfree(m);
		if (r == 1)
			return 2;
		if (r == 2)
			return 3;
		BUG();
	}
	cp->pre[0]++;
	step_done(cp, STEP_PRE, t->start_ns);
	if (sram_step(dp, t)) {
		kfree(m);
		return 2;
	}
	for (p = 0; p < dp->nout && p < MAX_OUT; p++)
		if (m->want[p])
			maxp = p + 1;
	if (maxp) {
		o = kzalloc(sizeof(struct sys_otask), GFP_KERNEL);
		if (o) {
			INIT_LIST_HEAD(&o->node);
			INIT_LIST_HEAD(&o->round_node);
			o->dp = dp;
			o->cp = cp;
			o->start_ns = t->start_ns;
			o->pts = t->min_pts;
			o->info.chn = t->info.chn;
			o->info.nports = maxp;
			o->info.sram = t->info.sram;
			o->info.sram_size = t->info.sram_size;
			o->info.sram_kind = t->info.sram_kind;
			o->direct = t->direct;
			o->direct_only = t->direct != NULL;
			BUG_ON(maxp > cp->nout);
			if (prepare_outputs(t, o, m)) {
				kfree(o);
				o = NULL;
			} else {
				struct buf_info *src = t->info.buf[0];

				o->fence = t->fence;
				o->info.fence = t->fence;
				o->cmdq = rt->cmdq;
				/* the ISP information of the input frame travels with every output frame */
				if (src && src->kind == BUF_FRAME)
					for (p = 0; p < maxp; p++) {
						struct buf_info *b = o->info.buf[p];

						if (b && b->kind == BUF_FRAME) {
							b->frame.isp_kind = src->frame.isp_kind;
							b->frame.isp_gradient = src->frame.isp_gradient;
						}
					}
				if (dp->ops.in_meta)
					dp->ops.in_meta(cmdq_arg(rt->cmdq), (u32 *)&t->info, (u32 *)&o->info, d->usr);
				kick_realtime(rt, o);
			}
		}
	}
	kfree(m);
	r = dp->ops.in_enqueue(cmdq_arg(rt->cmdq), (u32 *)&t->info, o ? (u32 *)&o->info : NULL, d->usr);
	cp->enq[r & 3]++;
	step_done(cp, STEP_ENQ, t->start_ns);
	t->enq_jiffies = jiffies;
	dp->last_task = jiffies;
	if (r != 2)
		wake_up(&dp->monitor_wq);
	if (o && o->direct)
		o->direct->out_res = r;
	switch (r) {
	case 0:
		if (o) {
			o->enq_jiffies = jiffies;
			mutex_lock(&dp->task_lock);
			list_add_tail(&o->node, &dp->async_tasks);
			mutex_unlock(&dp->task_lock);
			list_add_tail(&o->round_node, &rt->round_tasks);
		}
		break;
	case 1:
		if (o) {
			kick_lowlat(rt, o);
			finish_out_task(rt, o);
		}
		break;
	default:
		if (o)
			drop_out_task(rt, o);
		break;
	}
	return r;
}

/* ======================================================================================================== */
/* barriers: a pass's BarrierInputTask for task n is written just before its task n+1, or at the round's end */
/* ======================================================================================================== */

static void barrier_issue(struct sys_rt *rt, struct sys_pass *dp)
{
	if (!dp->barrier_due)
		return;
	dp->barrier_due = false;
	list_del_init(&dp->barrier_node);
	if (dp->ops.in_barrier)
		dp->ops.in_barrier(cmdq_arg_a(rt->cmdq), (u32 *)&dp->barrier_task->info, 0, dp->dev->usr);
	dp->barrier_task->cp->bar++;
	step_done(dp->barrier_task->cp, STEP_BAR, dp->barrier_task->start_ns);
	cmdq_update_fence(rt->cmdq, dp->barrier_fence);
}

static void barrier_add(struct sys_rt *rt, struct sys_pass *dp, struct sys_task *t)
{
	if (dp->barrier_due)
		barrier_issue(rt, dp);
	dp->barrier_due = true;
	dp->barrier_task = t;
	dp->barrier_fence = t->fence;
	list_add_tail(&dp->barrier_node, &rt->barriers);
}

static void barrier_cancel(struct sys_pass *dp, struct sys_task *t)
{
	if (dp->barrier_due && dp->barrier_task == t) {
		dp->barrier_due = false;
		list_del_init(&dp->barrier_node);
	}
}

static void barriers_flush(struct sys_rt *rt)
{
	while (!list_empty(&rt->barriers))
		barrier_issue(rt, list_first_entry(&rt->barriers, struct sys_pass, barrier_node));
}

/* ======================================================================================================== */
/* task completion (engine §7.2)                                                                             */
/* ======================================================================================================== */

static u32 ms_since(unsigned long j)
{
	return jiffies_to_msecs(jiffies - j);
}

static void dequeue(struct sys_rt *rt, struct sys_pass *dp)
{
	struct sys_dev *d = dp->dev;
	struct sys_otask *o, *on;
	struct sys_task *t, *tn;
	bool reorder;
	int r;
	struct sys_cpass *cp;
	u64 start_ns;

	if (!mutex_trylock(&dp->done_lock))
		return;
	reorder = dp->ops.reorder && dp->ops.reorder(d->usr);

	/* output tasks, in the order they went */
	list_for_each_entry_safe(o, on, &dp->async_tasks, node) {
		u32 ms = ms_since(o->enq_jiffies);

		if (!cmdq_fence_done(o->cmdq, o->fence)) {
			if (reorder)
				continue;
			break;
		}
		r = dp->ops.out_check ? dp->ops.out_check(cmdq_arg(o->cmdq), (u32 *)&o->info, ms, d->usr) : 1;
		/* every answer is counted, a task still running (0) too; so the input check's below */
		o->cp->out_res[r % 5]++;
		if (r == 0) {
			if (ms > (dp->out_timeout ? dp->out_timeout : 5000) && !(ms % 1000 < 20))
				log_wrn("mod %u dev %u chn %u: output task running %u ms\n", d->mod, d->id, o->info.chn, ms);
			if (reorder)
				continue;
			break;
		}
		if (r == 4) {
			deliver_lowlat(o);
			continue;
		}
		step_done(o->cp, STEP_OUT_CHECK, o->start_ns);
		mutex_lock(&dp->task_lock);
		list_del_init(&o->node);
		mutex_unlock(&dp->task_lock);
		/* the dequeue call's answer is not used: the check's answer r decides, 1 the buffers go on, any other they go
		 * back unshown */
		if (dp->ops.out_dequeue)
			dp->ops.out_dequeue(cmdq_arg(o->cmdq), (u32 *)&o->info, d->usr);
		step_done(o->cp, STEP_OUT_DEQ, o->start_ns);
		if (o->direct)
			o->direct->out_res = r;
		/* both calls free the task */
		cp = o->cp;
		start_ns = o->start_ns;
		if (r == 1)
			finish_out_task(rt, o);
		else
			drop_out_task(rt, o);
		step_done(cp, STEP_DISPATCH, start_ns);
	}
	/* input tasks */
	list_for_each_entry_safe(t, tn, &dp->in_tasks, node) {
		u32 ms = ms_since(t->enq_jiffies);
		u16 limit = dp->ops.rsv90;

		if (!cmdq_fence_done(dp->cmdq, t->fence))
			break;
		r = dp->ops.in_check ? dp->ops.in_check(cmdq_arg(dp->cmdq), (u32 *)&t->info, ms, d->usr) : 1;
		t->cp->in_res[r % 5]++;
		if (r == 0) {
			if (ms > (limit ? limit : 5000) && ms % 1000 < 20)
				log_wrn("mod %u dev %u chn %u: input task running %u ms\n", d->mod, d->id, t->info.chn, ms);
			break;
		}
		step_done(t->cp, STEP_IN_CHECK, t->start_ns);
		mutex_lock(&dp->task_lock);
		list_del_init(&t->node);
		mutex_unlock(&dp->task_lock);
		if (dp->ops.in_dequeue)
			dp->ops.in_dequeue(cmdq_arg(dp->cmdq), (u32 *)&t->info, d->usr);
		step_done(t->cp, STEP_IN_DEQ, t->start_ns);
		if (t->direct)
			t->direct->in_res = r;
		if ((r & ~2) == 1)
			task_finish_inputs(t);
		else
			task_rewind_inputs(t, t->lazy);
		task_free(t);
	}
	mutex_unlock(&dp->done_lock);
	if (d->sram_state == 1)
		sram_settle(d);
}

/* a CMDQ error: the pass resets and drops what was queued in the old generation */
static void cmdq_reset_pass(struct sys_rt *rt, struct sys_pass *dp)
{
	struct sys_cmdq *q = rt->cmdq;
	struct sys_otask *o, *on;
	struct sys_task *t, *tn;

	if (!q || !q->reset_pending)
		return;
	((svc_fn)SVC(q, 0x38))(q->svc);
	q->reset_pending = 0;
	q->reset_gen++;
	q->fence++;
	cmdq_update_fence(q, q->fence);
	if (dp->ops.reset)
		dp->ops.reset(dp->dev, dp->id, dp->dev->usr);
	list_for_each_entry_safe(o, on, &dp->async_tasks, node) {
		list_del_init(&o->node);
		drop_out_task(rt, o);
	}
	list_for_each_entry_safe(t, tn, &dp->in_tasks, node) {
		list_del_init(&t->node);
		task_finish_inputs(t);
		task_free(t);
	}
}

/* the pass's tasks are completed, and those of every consumer it drives, down the tree */
static void process_done(struct sys_rt *rt, struct sys_pass *dp)
{
	struct sys_dev *d = dp->dev;
	u32 c, k;

	dequeue(rt, dp);
	for (c = 0; c < d->nchn; c++) {
		struct sys_cpass *cp = &d->chn[c].cp[dp->id];

		for (k = 0; k < cp->nout; k++) {
			struct sys_in *in;

			list_for_each_entry(in, &cp->out[k].inputs, bind_node) {
				struct sys_pass *cdp = in->cp->dp;

				if (in->infer >= 2 && !cdp->individual && cdp != dp && !cdp->root)
					process_done(rt, cdp);
			}
		}
	}
}

/* ======================================================================================================== */
/* a round of kick-offs (engine §6.2, §6.4)                                                                  */
/* ======================================================================================================== */

/* the oldest due queued buffer of a channel not yet served this round */
static struct bufref *next_entry(struct sys_pass *dp, unsigned long *mask, u64 now, bool *lazy)
{
	struct bufref *r;

	mutex_lock(&dp->q_lock);
	list_for_each_entry(r, &dp->lazy, node)
		if (!test_bit(r->chn, mask) && r->queued <= now) {
			*lazy = true;
			mutex_unlock(&dp->q_lock);
			return r;
		}
	list_for_each_entry(r, &dp->working, node)
		if (!test_bit(r->chn, mask) && r->queued <= now) {
			*lazy = false;
			mutex_unlock(&dp->q_lock);
			return r;
		}
	mutex_unlock(&dp->q_lock);
	return NULL;
}

static u32 tasks_in_flight(struct sys_pass *dp)
{
	struct sys_task *t;
	u32 n = 0;

	mutex_lock(&dp->task_lock);
	list_for_each_entry(t, &dp->in_tasks, node)
		n++;
	mutex_unlock(&dp->task_lock);
	return n;
}

static u32 task_limit(struct sys_pass *dp, struct sys_rt *rt)
{
	s32 n = dp->max_tasks;

	if (n <= 0)
		return rt->cmdq ? 2 : 1;
	if (n > 4 * (s32)dp->dev->nchn) {
		log_wrn("microcam_sys: mod %u asked %d tasks for %d channels, capping at %d\n", dp->dev->mod,
			n, dp->dev->nchn, 4 * dp->dev->nchn);
		n = 4 * dp->dev->nchn;
	}
	return n;
}

/* kick the due input sets of `dp` (one channel, or all with chn −1) in rt's thread and CMDQ; returns tasks kicked */
static int kick_pass(struct sys_rt *rt, struct sys_pass *dp, s32 only_chn)
{
	DECLARE_BITMAP(mask, MAX_CHN);
	struct sys_dev *d = dp->dev;
	u64 now = sys_mono_ns();
	int kicked = 0, r;
	bool lazy, batch = false;

	bitmap_fill(mask, MAX_CHN);
	if (only_chn >= 0)
		clear_bit(only_chn, mask);
	else
		bitmap_zero(mask, MAX_CHN);
	if (dp->ops.barrier_bypass)
		batch = dp->ops.barrier_bypass(cmdq_arg(rt->cmdq), dp->id, d->usr);
	for (;;) {
		struct bufref *e;
		struct sys_task *t;
		struct sys_cpass *cp;

		if (tasks_in_flight(dp) >= task_limit(dp, rt))
			break;
		e = next_entry(dp, mask, now, &lazy);
		if (!e)
			break;
		cp = &d->chn[e->chn].cp[dp->id];
		t = task_new(dp, cp);
		if (!t)
			break;
		t->lazy = lazy;
		if (!take_inputs(t, cp, lazy, now)) {
			task_free(t);
			set_bit(e->chn, mask);
			continue;
		}
		if (dp->ops.barrier_bypass)
			batch = dp->ops.barrier_bypass(cmdq_arg_a(rt->cmdq), dp->id, d->usr);
		else
			process_done(rt, dp);
		t->fence = rt->cmdq ? ++rt->cmdq->fence : 0xffff;
		t->info.fence = t->fence;
		if (!batch || !kicked)
			barrier_add(rt, dp, t);
		r = kick_task(rt, dp, t);
		if (t->direct)
			t->direct->in_res = r;
		switch (r) {
		case 0:
			set_bit(t->info.chn, mask);
			mutex_lock(&dp->task_lock);
			list_add_tail(&t->node, &dp->in_tasks);
			mutex_unlock(&dp->task_lock);
			kicked++;
			break;
		case 2:
			barrier_cancel(dp, t);
			set_bit(t->info.chn, mask);
			task_rewind_inputs(t, true);
			task_free(t);
			break;
		default:
			barrier_cancel(dp, t);
			task_finish_inputs(t);
			task_free(t);
			break;
		}
		if (r == 0 && !batch)
			break;
	}
	return kicked;
}

void notify_pulse(struct sys_rt *rt, struct sys_pass *dp);

/* a consumer driven by this thread runs now, in this thread's CMDQ (engine §8.4) */
int kick_sync_consumer(struct sys_rt *rt, struct sys_pass *dp, s32 chn)
{
	if (dp->delay && !rt->delay_phase) {
		BUG_ON(rt->delay && rt->delay != dp);
		rt->delay = dp;
		return 1;
	}
	apply_pulses_latest(dp);
	if (dp->individual) {
		notify_pulse(rt, dp);
		return 1;
	}
	return kick_pass(rt, dp, chn);
}

/* an individual consumer runs in its own thread; the producer's CMDQ rings its doorbell when it has one */
void notify_pulse(struct sys_rt *rt, struct sys_pass *dp)
{
	u32 bell = dp->doorbell;

	atomic_inc(&dp->wake);
	wake_up(&dp->in_wq);
	if (rt->cmdq && bell - 0x100201u < 0xa22feu)
		((svc_write_fn)SVC(rt->cmdq, 0x18))(rt->cmdq->svc, bell, (dp->applied & 3) + 0x926, 0xffff);
}

static bool pass_runs_itself(struct sys_pass *dp)
{
	return dp->root || dp->individual;
}

static bool has_queued(struct sys_pass *dp)
{
	bool any;

	mutex_lock(&dp->q_lock);
	any = !list_empty(&dp->working) || !list_empty(&dp->lazy) || !list_empty(&dp->pulses);
	mutex_unlock(&dp->q_lock);
	return any;
}

/* tasks in flight of the pass or of a consumer it drives */
static bool has_tasks(struct sys_pass *dp)
{
	struct sys_dev *d = dp->dev;
	u32 c, k;

	if (!list_empty(&dp->in_tasks) || !list_empty(&dp->async_tasks))
		return true;
	for (c = 0; c < d->nchn; c++) {
		struct sys_cpass *cp = &d->chn[c].cp[dp->id];

		for (k = 0; k < cp->nout; k++) {
			struct sys_in *in;

			list_for_each_entry(in, &cp->out[k].inputs, bind_node) {
				struct sys_pass *cdp = in->cp->dp;

				if (in->infer >= 2 && !cdp->individual && !cdp->root && cdp != dp && has_tasks(cdp))
					return true;
			}
		}
	}
	return false;
}

static void pass_round(struct sys_pass *dp)
{
	struct sys_rt *rt = &dp->rt;

	/* nothing to do: the module is not asked anything (its devices may not exist yet) */
	if (!has_queued(dp) && !has_tasks(dp) && !(rt->cmdq && rt->cmdq->reset_pending))
		return;
	if (!rt->cmdq) {
		rt->cmdq = cmdq_get(dp);
		if (rt->cmdq)
			dp->cmdq = cmdq_dup(rt->cmdq);
	}
	cmdq_reset_pass(rt, dp);
	apply_pulses(dp);
	process_done(rt, dp);
	rt->delay = NULL;
	rt->delay_phase = false;
	kick_pass(rt, dp, -1);
	while (!list_empty(&rt->round_tasks)) {
		struct sys_otask *o = list_first_entry(&rt->round_tasks, struct sys_otask, round_node);

		list_del_init(&o->round_node);
		kick_lowlat(rt, o);
	}
	if (rt->delay) {
		struct sys_pass *delay = rt->delay;

		rt->delay_phase = true;
		kick_sync_consumer(rt, delay, -1);
		rt->delay_phase = false;
		rt->delay = NULL;
	}
	barriers_flush(rt);
	cmdq_kick(rt->cmdq);
	dp->rounds++;
}

static int async_round(struct sys_pass *dp);

static int main_thread(void *arg)
{
	struct sys_pass *dp = arg;
	struct sys_rt *rt = &dp->rt;

	while (!kthread_should_stop()) {
		int seen = atomic_read(&dp->wake);

		graph_read_lock();
		if (!pass_runs_itself(dp)) {
			/* driven from a producer's round: its CMDQ goes back once its tasks are done */
			if (rt->cmdq) {
				bool own = dp->cmdq == rt->cmdq;

				while (own && has_tasks(dp)) {
					process_done(rt, dp);
					msleep(1);
				}
				cmdq_forget(rt->cmdq);
				mutex_lock(&cmdq_lock);
				cmdq_put(rt->cmdq);
				rt->cmdq = NULL;
				mutex_unlock(&cmdq_lock);
			}
			if (has_queued(dp) && time_after(jiffies, dp->last_task + 2 * HZ)) {
				log_info("microcam_sys: mod %u dev %u pass %u input idle for >2s\n",
					 dp->dev->mod, dp->dev->id, dp->id);
				dp->last_task = jiffies;
			}
			graph_read_unlock();
			wait_event_interruptible_timeout(dp->in_wq, pass_runs_itself(dp) || kthread_should_stop(), 10);
			continue;
		}
		/* a pass without input ports is polled by its MAIN thread (engine §6.1) */
		if (!dp->nin) {
			bool did = async_round(dp);

			graph_read_unlock();
			if (did)
				continue;
		} else {
			pass_round(dp);
			graph_read_unlock();
		}
		if (atomic_read(&dp->wake) != seen)
			continue;
		wait_event_interruptible_timeout(dp->in_wq, atomic_read(&dp->wake) != seen || kthread_should_stop() ||
						 (rt->cmdq && rt->cmdq->reset_pending),
						 has_tasks(dp) ? 1 : (has_queued(dp) ? msecs_to_jiffies(100) : 10));
	}
	if (rt->cmdq) {
		switch_cmdq(rt, dp);
		cmdq_put(dp->cmdq);
		dp->cmdq = NULL;
		cmdq_put(rt->cmdq);
		rt->cmdq = NULL;
	}
	return 0;
}

/* ======================================================================================================== */
/* the polled output tasks: a source's in its MAIN thread, a pass with inputs' in its ASYNC thread (engine §6.1) */
/* ======================================================================================================== */

static u32 async_pending(struct sys_pass *dp)
{
	struct sys_otask *o;
	u32 n = 0;

	mutex_lock(&dp->task_lock);
	list_for_each_entry(o, &dp->async_tasks, node)
		n++;
	mutex_unlock(&dp->task_lock);
	return n;
}

/* one channel's polled output task: 1 when the module was given one */
static int async_task(struct sys_pass *dp, u32 c)
{
	struct sys_dev *d = dp->dev;
	struct sys_rt *rt = &dp->rt;
	struct sys_cpass *cp = &d->chn[c].cp[dp->id];
	struct pre_meta *m;
	struct sys_otask *o;
	u32 p, maxp = 0;
	u64 start_ns;
	u8 keep;
	int r;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return 0;
	m->rsv = c;
	start_ns = sys_mono_ns();
	r = dp->ops.out_poll(cmdq_arg(rt->cmdq), (u32 *)m, 1, d->usr);
	step_done(cp, STEP_POLL, start_ns);
	cp->pre[r & 3]++;
	if (r) {
		kfree(m);
		return 0;
	}
	/* a source's frames carry no time yet: the block it feeds stamps them (engine §6.5) */
	for (p = 0; p < dp->nout && p < MAX_OUT; p++)
		if (m->want[p]) {
			m->conf[p].target_pts = ~0ull;
			maxp = p + 1;
		}
	if (!maxp) {
		kfree(m);
		return 0;
	}
	o = kzalloc(sizeof(struct sys_otask), GFP_KERNEL);
	if (!o) {
		kfree(m);
		return 0;
	}
	INIT_LIST_HEAD(&o->node);
	INIT_LIST_HEAD(&o->round_node);
	o->dp = dp;
	o->cp = cp;
	o->start_ns = start_ns;
	o->info.chn = c;
	o->info.nports = maxp;
	o->info.sram = ~0ull;
	/* a polled task asks for its block as an input task does; none to be had: no task this round */
	if (sram_ask(d, &o->info.sram, &o->info.sram_size, &o->info.sram_kind, &keep)) {
		kfree(o);
		kfree(m);
		return 0;
	}
	o->cmdq = rt->cmdq;
	o->fence = rt->cmdq ? ++rt->cmdq->fence : 0xffff;
	o->info.fence = o->fence;
	r = prepare_outputs(NULL, o, m);
	kfree(m);
	if (r) {
		kfree(o);
		return 0;
	}
	if (dp->ops.out_meta)
		dp->ops.out_meta(cmdq_arg(rt->cmdq), (u32 *)&o->info, d->usr);
	kick_realtime(rt, o);
	r = dp->ops.out_enqueue(cmdq_arg(rt->cmdq), (u32 *)&o->info, d->usr);
	step_done(cp, STEP_OUT_ENQ, start_ns);
	cp->enq[r & 3]++;
	o->enq_jiffies = jiffies;
	switch (r) {
	case 0:
		mutex_lock(&dp->task_lock);
		list_add_tail(&o->node, &dp->async_tasks);
		mutex_unlock(&dp->task_lock);
		if (dp->ops.out_barrier)
			dp->ops.out_barrier(cmdq_arg_a(rt->cmdq), (u32 *)&o->info, d->usr);
		step_done(cp, STEP_OUT_BAR, start_ns);
		cp->bar++;
		cmdq_update_fence(rt->cmdq, o->fence);
		kick_lowlat(rt, o);
		break;
	case 1:
		kick_lowlat(rt, o);
		finish_out_task(rt, o);
		break;
	default:
		drop_out_task(rt, o);
		break;
	}
	cmdq_kick(rt->cmdq);
	return 1;
}

/* every channel that is on is polled once a round, the first one in turn, until the pass's task limit (engine §6.5) */
static int async_round(struct sys_pass *dp)
{
	struct sys_dev *d = dp->dev;
	u32 i, n = max_t(u32, d->nchn, 1), start = dp->rounds++ % n;
	int did = 0;

	process_done(&dp->rt, dp);
	for (i = 0; i < d->nchn; i++) {
		u32 c = (start + i) % d->nchn;

		if (!d->chn[c].on)
			continue;
		if (dp->max_tasks > 0 && async_pending(dp) >= (u32)dp->max_tasks)
			break;
		did |= async_task(dp, c);
	}
	return did;
}

static int async_thread(void *arg)
{
	struct sys_pass *dp = arg;

	while (!kthread_should_stop()) {
		int seen = atomic_read(&dp->wake), did;

		graph_read_lock();
		did = async_round(dp);
		graph_read_unlock();
		if (did || atomic_read(&dp->wake) != seen)
			continue;
		wait_event_interruptible_timeout(dp->out_wq, atomic_read(&dp->wake) != seen || kthread_should_stop(),
						 has_tasks(dp) ? 1 : 10);
	}
	return 0;
}

/* ======================================================================================================== */
/* threads                                                                                                   */
/* ======================================================================================================== */

/* the CamOs rule: 1–70 a nice level, 71–99 real time round robin */
void set_priority(struct task_struct *t, u32 prio)
{
	struct sched_attr a = { .size = sizeof(a), .sched_policy = SCHED_RR };

	if (prio > 70 && prio <= 100) {
		a.sched_priority = prio < 95 ? (prio - 71) * 93 / 23 + 1 : min_t(u32, prio, 99);
		sched_setattr_nocheck(t, &a);
	} else if (prio > 0) {
		set_user_nice(t, prio <= 50 ? 19 - (int)prio * 19 / 50 : 50 - (int)prio);
	}
}

int pass_threads_start(struct sys_pass *dp)
{
	struct sys_dev *d = dp->dev;
	const char *m = mod_names[d->mod % MODULES];

	if (dp->nin || dp->ops.out_poll) {
		dp->main = kthread_create(main_thread, dp, "%s%u_P%u_MAIN", m, d->id, dp->id);
		if (IS_ERR(dp->main)) {
			dp->main = NULL;
			return E_FAILED;
		}
		set_priority(dp->main, d->priority);
		wake_up_process(dp->main);
	}
	if (dp->nin && dp->ops.out_poll) {
		dp->async = kthread_create(async_thread, dp, "%s%u_P%u_ASYNC", m, d->id, dp->id);
		if (IS_ERR(dp->async)) {
			dp->async = NULL;
			return E_FAILED;
		}
		set_priority(dp->async, d->priority);
		wake_up_process(dp->async);
	}
	return 0;
}

void pass_threads_stop(struct sys_pass *dp)
{
	if (dp->async)
		kthread_stop(dp->async);
	if (dp->main)
		kthread_stop(dp->main);
	dp->async = dp->main = NULL;
}

void pass_wake(struct sys_pass *dp)
{
	atomic_inc(&dp->wake);
	wake_up(&dp->in_wq);
	wake_up(&dp->out_wq);
}

/* a module's interrupt path: its pass's threads look again (engine §6.2) */
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass)
{
	struct sys_dev *d = h;

	if (!d || d->magic != MAGIC_DEV || pass >= d->npass)
		return E_PARAM;
	pass_wake(&d->pass[pass]);
	return 0;
}
EXPORT_SYMBOL(mi_sys_NotifyWakeupISREvent);

int mi_sys_NotifyWakeupISREventByChn(void *h, u32 pass, u32 chn)
{
	return mi_sys_NotifyWakeupISREvent(h, pass);
}
EXPORT_SYMBOL(mi_sys_NotifyWakeupISREventByChn);

/* ======================================================================================================== */
/* a module's direct-buffer task: buffers that exist already run through one pass (ifaces §6.1; SCL StretchBuf) */
/* ======================================================================================================== */

static DEFINE_MUTEX(direct_lock);
static LIST_HEAD(directs);

static void direct_free(struct direct_task *dt)
{
	mutex_lock(&direct_lock);
	list_del(&dt->node);
	mutex_unlock(&direct_lock);
	kfree(dt);
}

/* one of its buffers went: the blocking caller is woken, a non-blocking task goes with its last */
void direct_buf_done(struct direct_task *dt)
{
}

static void direct_ref_released(struct bufref *r, void *owner)
{
	struct direct_task *dt = r->direct;

	if (atomic_dec_return(&dt->bufs))
		return;
	if (dt->blocking) {
		wake_up(&dt->dp->direct_wq);
		return;
	}
	atomic_dec(&dt->dp->dev->chn[dt->rec.chn].cp[dt->dp->id].direct);
	direct_free(dt);
}

/* an output buffer of the task: the module's existing buffer, as an mi_sys buffer */
struct bufref *direct_out_buf(struct sys_otask *t, struct sys_out *o, u32 p)
{
	struct direct_task *dt = t->direct;
	struct buf_conf *c = &dt->rec.out[p];
	struct sys_allocator *al = direct_allocator();
	struct sys_allocation *a;
	struct bufref *r;
	u64 pa;

	if (!al || (c->kind != BUF_FRAME && c->kind != BUF_FBC))
		return NULL;
	if (!(c->kind == BUF_FRAME ? c->existing.size : c->fbc.size))
		return NULL;
	a = al->ops->alloc(al, "directbuf_out", c, &o->ext);
	if (!a)
		return NULL;
	r = ref_new(a, NULL, direct_ref_released, o, t->cp->chn->id);
	if (!r)
		return NULL;
	r->direct = dt;
	pa = c->kind == BUF_FRAME ? c->existing.pa[0] : c->fbc.pa[0];
	fill_bufinfo_planes(&r->info, c, &o->ext, &pa, 1);
	atomic_inc(&dt->bufs);
	return r;
}

int direct_task_run(struct direct_rec *rec, s32 ms)
{
	struct sys_dev *d = rec->dev;
	struct sys_pass *dp;
	struct sys_cpass *cp;
	struct direct_task *dt;
	struct sys_allocator *al = direct_allocator();
	u32 k;
	int r = 0;

	BUG_ON(!d || d->magic != MAGIC_DEV || rec->pass >= d->npass || rec->chn >= d->nchn);
	dp = &d->pass[rec->pass];
	cp = &d->chn[rec->chn].cp[rec->pass];
	dt = kzalloc(sizeof(*dt), GFP_KERNEL);
	if (!dt)
		return E_NOMEM;
	dt->dp = dp;
	dt->rec = *rec;
	dt->in_res = rec->in_wait ? 0 : 1;
	dt->out_res = rec->out_wait ? 0 : 1;
	dt->blocking = ms != 0;
	atomic_set(&dt->bufs, 0);
	mutex_lock(&direct_lock);
	list_add_tail(&dt->node, &directs);
	mutex_unlock(&direct_lock);
	atomic_inc(&cp->direct);
	for (k = 0; k < cp->nin && al; k++) {
		struct buf_conf *c = &dt->rec.in[k];
		struct sys_in *p = &cp->in[k];
		struct sys_allocation *a;
		struct bufref *ref;
		u64 pa;

		if ((c->kind != BUF_FRAME && c->kind != BUF_FBC) || !(c->kind == BUF_FRAME ? c->existing.pa[0] :
								     c->fbc.pa[0]))
			continue;
		a = al->ops->alloc(al, "directbuf_in", c, &p->ext);
		ref = a ? ref_new(a, NULL, direct_ref_released, p, cp->chn->id) : NULL;
		if (ref)
			ref->direct = dt;
		if (!ref) {
			log_err("direct task: no buffer for input %u\n", k);
			r = E_NOMEM;
			break;
		}
		pa = c->kind == BUF_FRAME ? c->existing.pa[0] : c->fbc.pa[0];
		fill_bufinfo_planes(&ref->info, c, &p->ext, &pa, 1);
		ref->queued = sys_mono_ns();
		ref->owner = p;
		atomic_inc(&dt->bufs);
		mutex_lock(&dp->q_lock);
		list_add_tail(&ref->node, &dp->pulses);
		dp->pulse = true;
		mutex_unlock(&dp->q_lock);
	}
	if (atomic_read(&dt->bufs) > 0) {
		apply_pulses(dp);
		pass_wake(dp);
		if (!dt->blocking)
			return r;
		wait_event(dp->direct_wq, atomic_read(&dt->bufs) <= 0);
	}
	r = (dt->in_res == 1 && dt->out_res == 1) ? 0 : E_FAILED;
	atomic_dec(&cp->direct);
	direct_free(dt);
	return r;
}

int mi_sys_DoDirectBufTask(struct direct_rec *rec, s32 ms)
{
	return direct_task_run(rec, ms);
}
EXPORT_SYMBOL(mi_sys_DoDirectBufTask);

int work_init(void)
{
	task_cache = kmem_cache_create("mi_sys_inputtask", sizeof(struct sys_task), 0, 0, NULL);
	if (!task_cache)
		return E_NOMEM;
	return cmdq_init();
}

void work_exit(void)
{
	cmdq_exit();
	kmem_cache_destroy(task_cache);
}
