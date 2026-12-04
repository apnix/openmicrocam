// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: the devices the MI modules register, their channels and ports, the settings the modules make on
 * them, binding and the frame-rate control of a bind (engine §1–§5).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/gcd.h>
#include <linux/jiffies.h>
#include "sys.h"

DECLARE_RWSEM(devs_lock);
LIST_HEAD(devs);

/* ======================================================================================================== */
/* lookups                                                                                                   */
/* ======================================================================================================== */

struct sys_dev *dev_find(u32 mod, u32 id)
{
	struct sys_dev *d, *found = NULL;

	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node)
		if (d->mod == mod && d->id == id) {
			found = d;
			break;
		}
	up_read(&devs_lock);
	return found;
}

static struct sys_cpass *cpass_of(struct sys_dev *d, u32 chn, u32 pass)
{
	if (!d || chn >= d->nchn || pass >= d->npass)
		return NULL;
	return &d->chn[chn].cp[pass];
}

/* the device of (module, dev), for microcam_canvas, which finds it under this exported name (microcam_linux.h) */
void *_MI_SYS_IMPL_GetModDevInfoById(u32 mod, u32 dev, u32 rsv0, u32 rsv1)
{
	return dev_find(mod, dev);
}
EXPORT_SYMBOL(_MI_SYS_IMPL_GetModDevInfoById);

/* pass −1: the input side means the first pass, the output side the last */
struct sys_in *in_port(struct sys_dev *d, u32 chn, s32 pass, u32 port)
{
	struct sys_cpass *cp = cpass_of(d, chn, pass < 0 ? 0 : pass);

	return cp && port < cp->nin ? &cp->in[port] : NULL;
}

struct sys_out *out_port(struct sys_dev *d, u32 chn, s32 pass, u32 port)
{
	struct sys_cpass *cp;

	if (!d)
		return NULL;
	cp = cpass_of(d, chn, pass < 0 ? d->npass - 1 : pass);
	return cp && port < cp->nout ? &cp->out[port] : NULL;
}

/* a user's ChnPort names a pass-less port: the module tells which pass and port it is (engine §1.1) */
struct sys_in *in_by_chnport(struct chnport *cp)
{
	struct sys_dev *d = dev_find(cp->mod, cp->dev);
	struct chnport q = *cp;
	u32 pass = 0, port = cp->port;

	if (!d)
		return NULL;
	if (d->in_pass)
		d->in_pass(d, &q, &pass, &port);
	return in_port(d, cp->chn, pass, port);
}

struct sys_out *out_by_chnport(struct chnport *cp)
{
	struct sys_dev *d = dev_find(cp->mod, cp->dev);
	struct chnport q = *cp;
	u32 pass, port = cp->port;

	if (!d)
		return NULL;
	pass = d->npass - 1;
	if (d->out_pass)
		d->out_pass(d, &q, &pass, &port);
	return out_port(d, cp->chn, pass, port);
}

bool in_enabled(struct sys_in *p)
{
	return p && p->on && p->cp->chn->on;
}

bool out_enabled(struct sys_out *p)
{
	return p && p->on && p->cp->chn->on;
}

static void chnport5_of_in(struct sys_in *p, struct chnport5 *c)
{
	struct sys_dev *d = p->cp->chn->dev;

	*c = (struct chnport5){ d->mod, d->id, p->cp->chn->id, p->cp->pass, p->id };
}

static void chnport5_of_out(struct sys_out *p, struct chnport5 *c)
{
	struct sys_dev *d = p->cp->chn->dev;

	*c = (struct chnport5){ d->mod, d->id, p->cp->chn->id, p->cp->pass, p->id };
}

/* "<mod><dev>-in<chn>-<port>" / "-out", cut to 15 characters */
void port_names(struct sys_dev *d)
{
	const char *m = mod_names[d->mod % MODULES];
	u32 c, p, k;

	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			for (k = 0; k < cp->nin; k++)
				snprintf(cp->in[k].name, sizeof(cp->in[k].name), "%s%u-in%u-%u", m, d->id, c, k);
			for (k = 0; k < cp->nout; k++)
				snprintf(cp->out[k].name, sizeof(cp->out[k].name), "%s%u-out%u-%u", m, d->id, c, k);
		}
}

/* ======================================================================================================== */
/* registration (engine §2)                                                                                  */
/* ======================================================================================================== */

static void in_init(struct sys_in *p, struct sys_cpass *cp, u32 id)
{
	p->id = id;
	p->cp = cp;
	init_waitqueue_head(&p->slot_wq);
	INIT_LIST_HEAD(&p->bind_node);
	INIT_LIST_HEAD(&p->queued);
	INIT_LIST_HEAD(&p->lazy);
	INIT_LIST_HEAD(&p->dump_q);
	sema_init(&p->lock, 1);
	p->ext = (struct ext_conf){ 2, 1, 1, 0 };
	frc_reset_input(p);
}

static void out_init(struct sys_out *p, struct sys_cpass *cp, u32 id)
{
	p->id = id;
	p->cp = cp;
	p->quota = DEFAULT_QUOTA;
	p->fd = -1;
	INIT_LIST_HEAD(&p->bkref);
	INIT_LIST_HEAD(&p->fifo);
	INIT_LIST_HEAD(&p->inputs);
	sema_init(&p->lock, 1);
	init_waitqueue_head(&p->clear_wq);
	p->ext = (struct ext_conf){ 2, 1, 1, 0 };
	p->time_last_ns = 0;
}

static int chn_init(struct sys_dev *d, struct sys_chn *c, u32 id)
{
	u32 p;

	c->magic = MAGIC_CHN;
	c->id = id;
	c->dev = d;
	c->user_pid = -1;
	for (p = 0; p < d->npass; p++) {
		struct sys_cpass *cp = &c->cp[p];
		struct sys_pass *dp = &d->pass[p];
		u32 k;

		cp->magic = MAGIC_CPASS;
		cp->pass = p;
		cp->chn = c;
		cp->dp = dp;
		cp->nin = dp->nin;
		cp->nout = dp->nout;
		INIT_LIST_HEAD(&cp->graph_node);
		BUG_ON(!cp->nin && !cp->nout);
		cp->in = cp->nin ? kcalloc(cp->nin, sizeof(*cp->in), GFP_KERNEL) : NULL;
		cp->out = cp->nout ? kcalloc(cp->nout, sizeof(*cp->out), GFP_KERNEL) : NULL;
		if ((cp->nin && !cp->in) || (cp->nout && !cp->out))
			return E_NOMEM;
		for (k = 0; k < cp->nin; k++)
			in_init(&cp->in[k], cp, k);
		for (k = 0; k < cp->nout; k++)
			out_init(&cp->out[k], cp, k);
	}
	return 0;
}

static void chn_free(struct sys_dev *d, struct sys_chn *c)
{
	u32 p;

	for (p = 0; p < d->npass; p++) {
		kfree(c->cp[p].in);
		kfree(c->cp[p].out);
	}
}

static void pass_init(struct sys_dev *d, struct sys_pass *dp, u32 id, struct pass_ops *ops)
{
	dp->magic = MAGIC_PASS;
	dp->id = id;
	dp->dev = d;
	dp->ops = *ops;
	/* a single pass has the device's ports; more passes ask the module how many each has */
	if (d->npass == 1) {
		dp->nin = d->nin;
		dp->nout = d->nout;
	} else {
		dp->nin = ops->in_ports ? ops->in_ports(d, id, d->usr) : (id ? 1 : d->nin);
		dp->nout = ops->out_ports ? ops->out_ports(d, id, d->usr) : (id == d->npass - 1 ? d->nout : 1);
	}
	dp->max_tasks = ops->tasks;
	dp->out_timeout = ops->out_timeout;
	init_waitqueue_head(&dp->in_wq);
	init_waitqueue_head(&dp->out_wq);
	init_waitqueue_head(&dp->direct_wq);
	init_waitqueue_head(&dp->monitor_wq);
	mutex_init(&dp->q_lock);
	mutex_init(&dp->task_lock);
	mutex_init(&dp->done_lock);
	INIT_LIST_HEAD(&dp->pulses);
	INIT_LIST_HEAD(&dp->working);
	INIT_LIST_HEAD(&dp->lazy);
	INIT_LIST_HEAD(&dp->in_tasks);
	INIT_LIST_HEAD(&dp->async_tasks);
	INIT_LIST_HEAD(&dp->done_tasks);
	INIT_LIST_HEAD(&dp->graph_node);
	INIT_LIST_HEAD(&dp->barrier_node);
	INIT_LIST_HEAD(&dp->rt.out_tasks);
	INIT_LIST_HEAD(&dp->rt.barriers);
	INIT_LIST_HEAD(&dp->rt.round_tasks);
	atomic_set(&dp->binds, 0);
	atomic_set(&dp->wake, 0);
	dp->root = false;		/* no role until the pass graph gives one */
	dp->rt.owner = dp;
	dp->last_task = dp->bind_jiffies = jiffies;
	if (dp->nout)
		dp->autosync_seq = kcalloc(dp->nout, sizeof(u32), GFP_KERNEL);
}

static void dev_free(struct sys_dev *d)
{
	u32 c, p;

	if (d->chn)
		for (c = 0; c < d->nchn; c++)
			chn_free(d, &d->chn[c]);
	for (p = 0; p < d->npass; p++)
		kfree(d->pass[p].autosync_seq);
	kvfree(d->chn);
	kvfree(d);
}

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dev_dumps *dumps, struct proc_dir_entry *dir)
{
	struct sys_dev *d;
	u32 c, p;

	BUG_ON(info->in_ports > MAX_IN || info->out_ports > MAX_OUT || info->passes > MAX_PASS ||
	       info->chns > MAX_CHN);
	d = dev_find(info->mod, info->dev);
	if (d)
		return d;
	d = kvzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return NULL;
	d->magic = MAGIC_DEV;
	d->mod = info->mod;
	d->id = info->dev;
	d->npass = info->passes;
	d->nchn = info->chns;
	d->nin = info->in_ports;
	d->nout = info->out_ports;
	d->chn_heap = info->chn_heap;
	d->per_chn_wake = info->wake_per_chn;
	d->priority = info->priority ? info->priority : 50;
	d->usr = usr;
	d->in_pass = info->in_pass;
	d->out_pass = info->out_pass;
	d->sram = info->sram;
	d->sram_preempt = info->sram_preempt;
	d->sram_move = info->sram_move;
	if (dumps)
		d->dumps = *dumps;
	INIT_LIST_HEAD(&d->cmds);
	mutex_init(&d->sram_lock);
	d->sram_pa = d->share_pa = d->sram_old = ~0ull;
	for (p = 0; p < d->npass; p++)
		pass_init(d, &d->pass[p], p, &info->pass[p]);
	d->chn = d->nchn ? kvcalloc(d->nchn, sizeof(*d->chn), GFP_KERNEL) : NULL;
	if (d->nchn && !d->chn)
		goto fail;
	for (c = 0; c < d->nchn; c++)
		if (chn_init(d, &d->chn[c], c))
			goto fail;
	port_names(d);
	dev_proc_create(d, dir);
	down_write(&devs_lock);
	list_add_tail(&d->node, &devs);
	up_write(&devs_lock);
	for (p = 0; p < d->npass; p++) {
		pass_threads_start(&d->pass[p]);
		d->pass[p].registered = true;
	}
	return d;
fail:
	dev_free(d);
	return NULL;
}
EXPORT_SYMBOL(mi_sys_RegisterDev);

int mi_sys_UnRegisterDev(struct sys_dev *d)
{
	u32 c, p;

	if (!d || d->magic != MAGIC_DEV)
		return E_PARAM;
	for (p = 0; p < d->npass; p++) {
		d->pass[p].registered = false;
		pass_threads_stop(&d->pass[p]);
	}
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			port_drop_all(&d->chn[c].cp[p]);
	down_write(&devs_lock);
	list_del(&d->node);
	up_write(&devs_lock);
	dev_proc_remove(d);
	mem_charges_forget(d);
	graph_dirty();
	d->magic = 0;
	dev_free(d);
	return 0;
}
EXPORT_SYMBOL(mi_sys_UnRegisterDev);

/* ======================================================================================================== */
/* channels and ports on and off                                                                             */
/* ======================================================================================================== */

static struct sys_dev *dev_of(void *h)
{
	struct sys_dev *d = h;

	BUG_ON(!d || d->magic != MAGIC_DEV);
	return d;
}

int mi_sys_EnableInputPort(void *h, u32 chn, s32 pass, u32 port)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);

	if (!p)
		return E_PARAM;
	p->on = true;
	return 0;
}
EXPORT_SYMBOL(mi_sys_EnableInputPort);

int mi_sys_EnableOutputPort(void *h, u32 chn, s32 pass, u32 port)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	if (!p)
		return E_PARAM;
	p->on = true;
	p->fifo_in = p->fifo_dropped = 0;
	return 0;
}
EXPORT_SYMBOL(mi_sys_EnableOutputPort);

/* off: its queued buffers go; blocking, it first waits for the buffers tasks still hold, up to `ms` (−1 forever) */
static int in_disable(struct sys_in *p, bool block, s32 ms)
{
	long left = ms < 0 ? MAX_SCHEDULE_TIMEOUT : msecs_to_jiffies(ms);

	if (!p->on)
		return 0;
	down(&p->lock);
	p->on = false;
	up(&p->lock);
	drain_inputs(p);
	frc_reset_input(p);
	if (!block)
		return 0;
	wait_event_timeout(p->slot_wq, !atomic_read(&p->user_queued) && !atomic_read(&p->bound_queued), left);
	if (atomic_read(&p->user_queued) || atomic_read(&p->bound_queued)) {
		p->on = true;
		return E_BUSY;
	}
	return 0;
}

static int out_disable(struct sys_out *p, bool block, s32 ms)
{
	long left = ms < 0 ? MAX_SCHEDULE_TIMEOUT : msecs_to_jiffies(ms);

	if (!p->on)
		return 0;
	down(&p->lock);
	p->on = false;
	up(&p->lock);
	if (block && atomic_read(&p->in_tasks)) {
		wait_event_timeout(p->clear_wq, !atomic_read(&p->in_tasks), left);
		if (atomic_read(&p->in_tasks)) {
			log_wrn("%s: %d buffers still in tasks\n", p->name, atomic_read(&p->in_tasks));
			p->on = true;
			return E_BUSY;
		}
	}
	flush_fifo(p);
	p->fifo_in = p->fifo_dropped = 0;
	frc_count_out(p, -1);
	return 0;
}

int mi_sys_DisableInputPort(void *h, u32 chn, s32 pass, u32 port)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);

	return p ? in_disable(p, false, 0) : E_PARAM;
}
EXPORT_SYMBOL(mi_sys_DisableInputPort);

int mi_sys_BlockingDisableInputPort(void *h, u32 chn, s32 pass, u32 port, s32 ms)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);

	return p ? in_disable(p, true, ms) : E_PARAM;
}
EXPORT_SYMBOL(mi_sys_BlockingDisableInputPort);

int mi_sys_DisableOutputPort(void *h, u32 chn, s32 pass, u32 port)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	return p ? out_disable(p, false, 0) : E_PARAM;
}
EXPORT_SYMBOL(mi_sys_DisableOutputPort);

int mi_sys_BlockingDisableOutputPort(void *h, u32 chn, s32 pass, u32 port, s32 ms)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	return p ? out_disable(p, true, ms) : E_PARAM;
}
EXPORT_SYMBOL(mi_sys_BlockingDisableOutputPort);

/* the inner ports of a multi-pass device: pass p's output feeds pass p+1's input (engine §2.3 slots 0x74 / 0x78) */
static void inner_ports(struct sys_dev *d, u32 chn, bool on)
{
	u32 p;

	if (d->npass < 2)
		return;
	for (p = 0; p < d->npass; p++) {
		struct pass_ops *o = &d->pass[p].ops;
		u32 port;

		if (p + 1 < d->npass) {
			port = o->inner_out ? o->inner_out(d, chn, p, d->usr) : 0;
			if (port != 0xffff && port < d->pass[p].nout) {
				struct sys_out *out = out_port(d, chn, p, port);

				if (on)
					out->on = true;
				else
					out_disable(out, false, 0);
			}
		}
		if (p > 0) {
			port = o->inner_in ? o->inner_in(d, chn, p, d->usr) : 0;
			if (port != 0xffff && port < d->pass[p].nin) {
				struct sys_in *in = in_port(d, chn, p, port);

				if (on)
					in->on = true;
				else
					in_disable(in, false, 0);
			}
		}
	}
}

int mi_sys_EnableChannel(void *h, u32 chn)
{
	struct sys_dev *d = dev_of(h);

	if (chn >= d->nchn)
		return E_PARAM;
	inner_ports(d, chn, true);
	if (current->mm)
		d->chn[chn].user_pid = current->tgid;
	d->chn[chn].on = true;
	return 0;
}
EXPORT_SYMBOL(mi_sys_EnableChannel);

int mi_sys_DisableChannel(void *h, u32 chn)
{
	struct sys_dev *d = dev_of(h);

	if (chn >= d->nchn)
		return E_PARAM;
	if (d->chn[chn].on) {
		inner_ports(d, chn, false);
		d->chn[chn].on = false;
	}
	return 0;
}
EXPORT_SYMBOL(mi_sys_DisableChannel);

/* ======================================================================================================== */
/* port settings (engine §4.2, §4.7, §5)                                                                     */
/* ======================================================================================================== */

static u16 lcm16(u16 a, u16 b)
{
	if (a == b || !b)
		return a;
	if (!a)
		return b;
	return (u16)((u32)a * b / gcd(a, b));
}

void ext_merge(struct ext_conf *to, struct ext_conf *from)
{
	to->stride_align = lcm16(to->stride_align, from->stride_align);
	to->luma_align = lcm16(to->luma_align, from->luma_align);
	to->chroma_align = lcm16(to->chroma_align, from->chroma_align);
}

static void ext_store(struct ext_conf *to, struct ext_conf *e)
{
	to->stride_align = lcm16(e->stride_align ? e->stride_align : 2, 2);
	to->luma_align = e->luma_align ? e->luma_align : 1;
	to->chroma_align = e->chroma_align ? e->chroma_align : 1;
	to->flag = e->flag;
}

int mi_sys_SetOutputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	if (!p || !e)
		return E_PARAM;
	ext_store(&p->ext, e);
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetOutputPortBufExtConf);

int mi_sys_SetInputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);

	if (!p || !e)
		return E_PARAM;
	ext_store(&p->ext, e);
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetInputPortBufExtConf);

/* the producer's geometry merged with every consumer's */
static void ext_of_out(struct sys_out *p, struct ext_conf *e)
{
	struct sys_in *in;

	*e = p->ext;
	down(&p->lock);
	list_for_each_entry(in, &p->inputs, bind_node) {
		ext_merge(e, &in->ext);
		if (in->ext.flag)
			e->flag |= EXT_CONSUMER;
		if (in->clear)
			e->flag |= EXT_CLEAR;
	}
	up(&p->lock);
	if (p->clear)
		e->flag |= EXT_CLEAR;
}

int mi_sys_GetOutputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	if (!p || !e)
		return E_PARAM;
	ext_of_out(p, e);
	return 0;
}
EXPORT_SYMBOL(mi_sys_GetOutputPortBufExtConf);

int mi_sys_GetInputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);

	if (!p || !e)
		return E_PARAM;
	memset(e, 0, sizeof(*e));
	if (p->bound && p->peer)
		ext_of_out(p->peer, e);
	return 0;
}
EXPORT_SYMBOL(mi_sys_GetInputPortBufExtConf);

int mi_sys_SetOutputPortBufClearConf(void *h, u32 chn, s32 pass, u32 port, u8 on)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	if (!p)
		return E_PARAM;
	p->clear = on;
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetOutputPortBufClearConf);

int mi_sys_SetInputPortBufClearConf(void *h, u32 chn, s32 pass, u32 port, u8 on)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);

	if (!p)
		return E_PARAM;
	p->clear = on;
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetInputPortBufClearConf);

int mi_sys_SetInputPortSidebandMsg(void *h, u32 chn, s32 pass, u32 port, u64 msg)
{
	struct sys_in *p;

	if (pass < 0)
		return 0;
	p = in_port(dev_of(h), chn, pass, port);
	if (!p)
		return E_PARAM;
	p->sideband = msg;
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetInputPortSidebandMsg);

#define SIDE_TYPE(m)	((u32)((m) >> 61))
#define SIDE_ACKED	(1ull << 60)

/* every bound consumer's message: equal ones combine, a different one makes it 0 (engine §5.2) */
int mi_sys_GetOutputPortSidebandMsg(void *h, u32 chn, s32 pass, u32 port, u64 *msg)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);
	struct sys_in *in;
	bool conflict = false;
	u64 m = 0;

	if (!p || !msg)
		return E_PARAM;
	down(&p->lock);
	list_for_each_entry(in, &p->inputs, bind_node) {
		if (!in->sideband || conflict)
			continue;
		if (!m) {
			m = in->sideband;
		} else if (m != in->sideband) {
			log_info("%s: sideband 0x%llx against 0x%llx\n", p->name, m, in->sideband);
			m = 0;
			conflict = true;
		}
	}
	up(&p->lock);
	*msg = m;
	return 0;
}
EXPORT_SYMBOL(mi_sys_GetOutputPortSidebandMsg);

int set_depth(struct sys_out *o, u32 user, u32 queue)
{
	if (user > queue)
		return E_PARAM;
	o->user_depth = user;
	o->quota = queue;
	graph_dirty();
	return 0;
}

int mi_sys_SetChnOutputPortDepth(struct chnport *cp, u32 user, u32 queue)
{
	struct sys_out *o = cp ? out_by_chnport(cp) : NULL;

	return o ? set_depth(o, user, queue) : E_PARAM;
}
EXPORT_SYMBOL(mi_sys_SetChnOutputPortDepth);

int mi_sys_SetOutputPortUserFIFOBlockMode(void *h, u32 chn, u32 port, u8 on)
{
	struct sys_out *p = out_port(dev_of(h), chn, -1, port);

	BUG_ON(on > 1);
	if (!p)
		return E_PARAM;
	p->block = on;
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetOutputPortUserFIFOBlockMode);

int mi_sys_SetOutputPortBufForceAlloc(void *h, u32 chn, u32 port, u8 on)
{
	struct sys_out *p = out_port(dev_of(h), chn, -1, port);

	if (!p)
		return E_PARAM;
	p->force = on;
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetOutputPortBufForceAlloc);

int mi_sys_EnsureOutportBkRefFifoDepth(void *h, u32 chn, s32 pass, u32 port, u32 n)
{
	struct sys_out *p = out_port(dev_of(h), chn, pass, port);

	if (!p || (s32)n > (s32)p->quota - 1)
		return E_PARAM;
	down(&p->lock);
	p->bkref_depth = n;
	while (p->bkref_cnt > n) {
		struct bufref *r = list_first_entry(&p->bkref, struct bufref, node);

		list_del_init(&r->node);
		p->bkref_cnt--;
		up(&p->lock);
		ref_put(r);
		down(&p->lock);
	}
	up(&p->lock);
	return 0;
}
EXPORT_SYMBOL(mi_sys_EnsureOutportBkRefFifoDepth);

int mi_sys_SetOutputPortUsrAllocator(void *h, u32 chn, u32 port, struct sys_allocator *a)
{
	struct sys_out *p = out_port(dev_of(h), chn, -1, port);
	struct sys_allocator *old;

	if (!p || !list_empty(&p->inputs))
		return E_FAILED;
	allocator_ref(a);
	old = p->user_alloc;
	p->user_alloc = a;
	allocator_unref(old);
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetOutputPortUsrAllocator);

int mi_sys_SetInputPortUsrAllocator(void *h, u32 chn, s32 pass, u32 port, struct sys_allocator *a)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);
	struct sys_allocator *old;

	if (!p)
		return E_PARAM;
	allocator_ref(a);
	old = p->user_alloc;
	p->user_alloc = a;
	allocator_unref(old);
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetInputPortUsrAllocator);

/* the consumer decides where its producer allocates (mi_vdisp) */
int mi_sys_SetPeerOutputPortCusAllocator(void *h, u32 chn, s32 pass, u32 port, struct sys_allocator *a)
{
	struct sys_in *p = in_port(dev_of(h), chn, pass, port);
	struct sys_allocator *old;

	if (!p)
		return E_PARAM;
	if (!p->peer)
		return E_PARAM;
	allocator_ref(a);
	old = p->peer->user_alloc;
	p->peer->user_alloc = a;
	allocator_unref(old);
	return 0;
}
EXPORT_SYMBOL(mi_sys_SetPeerOutputPortCusAllocator);

/* the queue counters a module reads (mi_sys_ChnBufInfo_t, 0xbc bytes) */
struct chn_buf_info {
	u32 chn, nin;
	u16 in_bound[MAX_IN], in_user[MAX_IN], in_held[MAX_IN];
	u32 nout;
	u16 out_user[MAX_OUT], out_depth[MAX_OUT], out_tasks[MAX_OUT], rsv[MAX_OUT], out_alive[MAX_OUT];
};

int mi_sys_GetChnBufInfo(void *h, u32 chn, s32 pass, struct chn_buf_info *info)
{
	struct sys_dev *d = dev_of(h);
	struct sys_cpass *cp = cpass_of(d, chn, pass < 0 ? 0 : pass);
	u32 k;

	BUILD_BUG_ON(sizeof(struct chn_buf_info) != 0xbc);
	if (!cp || !info)
		return E_PARAM;
	memset(info, 0, sizeof(*info));
	info->chn = chn;
	info->nin = cp->nin;
	for (k = 0; k < cp->nin; k++) {
		info->in_bound[k] = atomic_read(&cp->in[k].bound_queued);
		info->in_user[k] = atomic_read(&cp->in[k].user_queued);
	}
	info->nout = cp->nout;
	for (k = 0; k < cp->nout; k++) {
		info->out_user[k] = atomic_read(&cp->out[k].user_held);
		info->out_depth[k] = cp->out[k].user_depth;
		info->out_tasks[k] = atomic_read(&cp->out[k].in_tasks);
		info->out_alive[k] = atomic_read(&cp->out[k].alive);
	}
	return 0;
}
EXPORT_SYMBOL(mi_sys_GetChnBufInfo);

/* ======================================================================================================== */
/* frame-rate control (engine §4.4)                                                                          */
/* ======================================================================================================== */

static void set_rate(struct sys_in *p, u32 src, u32 dst)
{
	p->src_num = src & 0xffff;
	p->src_den = src >> 16 ? src >> 16 : 1;
	p->dst_num = dst & 0xffff;
	p->dst_den = dst >> 16 ? dst >> 16 : 1;
	p->acc_alloc = p->acc_dispatch = 0;
	p->offered = p->accepted = 0;
	if (src == (u32)-1 && dst != (u32)-1 && p->dst_num)
		p->acc_alloc = -1;
}

void frc_reset_input(struct sys_in *p)
{
	p->meas_num = p->meas_den = -1;
}

static bool meas_set(struct sys_in *p)
{
	return (p->meas_den != -1 && p->meas_den != 0 && p->meas_num != 0) ||
	       (p->meas_den == -1 && p->meas_num != -1 && p->meas_num != 0);
}

static void rate_of(struct sys_in *p, u32 *num, u32 *den)
{
	if (meas_set(p)) {
		*num = p->meas_num;
		*den = p->meas_den;
	} else {
		*num = p->src_num;
		*den = p->src_den;
	}
}

static bool same_rate(struct sys_in *p)
{
	return p->src_num == p->dst_num && p->src_den == p->dst_den;
}

bool frc_accept_alloc(struct sys_in *p, struct sys_out *o)
{
	u32 n, d, need;

	if (!in_enabled(p))
		return false;
	if (p->acc_alloc == -1) {
		u64 now = sys_mono_ns(), interval;
		s64 since;

		if (o->force) {
			o->force = 0;
			o->time_last_ns = now;
			return true;
		}
		if (!p->dst_num)
			return false;
		interval = div_u64((u64)p->dst_den * 1000, p->dst_num);
		since = div_s64(now - o->time_last_ns, 1000000) + o->time_carry_ms;
		if (!o->time_last_ns || since >= (s64)interval) {
			o->time_carry_ms = o->time_last_ns ? since - interval : 0;
			if (o->time_carry_ms > (s64)interval)
				o->time_carry_ms = 0;
			o->time_last_ns = now;
			return true;
		}
		return false;
	}
	if (!p->offered || same_rate(p))
		return true;
	rate_of(p, &n, &d);
	need = n * p->dst_den;
	if (p->acc_alloc >= (s32)need) {
		p->acc_alloc -= need;
		return true;
	}
	return false;
}

void frc_step_alloc(struct sys_in *p)
{
	u32 n, d;

	if (p->acc_alloc == -1)
		return;
	rate_of(p, &n, &d);
	p->acc_alloc += d * p->dst_num;
}

bool frc_accept_dispatch(struct sys_in *p)
{
	u32 n, d, need;
	bool ok;

	if (p->acc_alloc == -1)
		return true;
	p->offered++;
	if (p->offered == 1 || same_rate(p)) {
		ok = true;
	} else {
		rate_of(p, &n, &d);
		need = n * p->dst_den;
		ok = p->acc_dispatch >= (s32)need;
		if (ok)
			p->acc_dispatch -= need;
	}
	if (ok)
		p->accepted++;
	return ok;
}

void frc_step_dispatch(struct sys_in *p)
{
	u32 n, d;

	if (p->acc_alloc == -1)
		return;
	rate_of(p, &n, &d);
	p->acc_dispatch += d * p->dst_num;
}

/* one frame counted in a one-second window; true when the window closed */
static bool win_count(struct rate_win *w)
{
	unsigned long now = jiffies;

	if (!w->start)
		w->start = now;
	w->n++;
	if (time_before(now, w->start + HZ))
		return false;
	w->ms = jiffies_to_msecs(now - w->start);
	if (!w->ms)
		w->ms = 1000;
	w->per1000 = w->n * 1000;
	w->n = 0;
	w->start = now;
	return true;
}

/* block 0: the producer asking for buffers; when its window closes, the consumers learn the real source rate */
void frc_count_out(struct sys_out *o, int block)
{
	struct sys_in *p;

	if (block < 0) {
		memset(o->win, 0, sizeof(o->win));
		o->time_last_ns = 0;
		o->time_carry_ms = 0;
		return;
	}
	if (!win_count(&o->win[block]))
		return;
	if (block == 1) {
		struct sys_pass *dp = o->cp->dp;

		if (dp->ops.out_rate) {
			struct chnport cp = { o->cp->chn->dev->mod, o->cp->chn->dev->id, o->cp->chn->id, o->id };

			dp->ops.out_rate(o->cp->chn->dev, &cp, &o->win[1]);
		}
		return;
	}
	list_for_each_entry(p, &o->inputs, bind_node) {
		u32 per = o->win[0].per1000, ms = o->win[0].ms;

		if (!in_enabled(p) || same_rate(p))
			continue;
		if (!meas_set(p) && p->acc_alloc != -1) {
			u64 ratio = per ? div_u64((u64)ms * p->dst_num, per * p->dst_den) : 2;

			if (ratio > 1) {
				log_info("%s: measured rate %u/%u differs too much from %u/%u, keeping declared rate\n",
					 p->name, per, ms, p->dst_num, p->dst_den);
				continue;
			}
			p->acc_alloc = p->acc_alloc / (s32)p->src_den * ms;
			p->acc_dispatch = p->acc_dispatch / (s32)p->src_den * ms;
		}
		p->meas_num = per;
		p->meas_den = ms;
	}
}

void frc_count_in(struct sys_in *p, int block)
{
	if (win_count(&p->win[block]) && block == 1 && p->cp->dp->ops.in_rate) {
		struct sys_dev *d = p->cp->chn->dev;
		struct chnport cp = { d->mod, d->id, p->cp->chn->id, p->id };

		p->cp->dp->ops.in_rate(d, &cp, &p->win[1]);
	}
}

/* ======================================================================================================== */
/* binding (engine §3)                                                                                       */
/* ======================================================================================================== */

static DEFINE_MUTEX(bind_lock);

/* REALTIME > HW_RING > FRAME_BASE > HW_AUTOSYNC; SW_LOW_LATENCY never */
static u32 pick_type(u32 mask)
{
	if (mask & BIND_REALTIME)
		return BIND_REALTIME;
	if (mask & BIND_RING)
		return BIND_RING;
	if (mask & BIND_FRAME)
		return BIND_FRAME;
	if (mask & BIND_AUTOSYNC)
		return BIND_AUTOSYNC;
	return 0;
}

/* an input of the consumer pass already bound REALTIME must come from the same producer port */
static bool realtime_conflict(struct sys_in *in, struct sys_out *out)
{
	struct sys_dev *d = in->cp->chn->dev;
	u32 c;

	for (c = 0; c < d->nchn; c++) {
		struct sys_in *o = in_port(d, c, in->cp->pass, 0);

		if (!o || !o->bound || o->bind_type != BIND_REALTIME || !o->peer)
			continue;
		if (o->peer->cp->dp != out->cp->dp || o->peer->cp != out->cp || o->peer->id != out->id)
			return true;
	}
	return false;
}

static int bind_one(struct sys_out *out, struct sys_in *in, u32 src_fps, u32 dst_fps, u32 want, u32 param)
{
	struct sys_pass *ip = in->cp->dp, *op = out->cp->dp;
	struct sys_dev *id = in->cp->chn->dev, *od = out->cp->chn->dev;
	struct bind_caps ci = { }, co = { };
	struct bind_attr attr = { };
	struct chnport5 s5, d5;
	struct sys_in *other;
	u32 mask = want;
	int k;

	if (id == od || in->picture_mode)
		return E_PARAM;
	/* a module that cannot tell what binds it takes is not bound */
	if (!op->ops.out_caps || !ip->ops.in_caps)
		return E_NOT_SUPPORT;
	if (out->on && out->user_depth && want != BIND_FRAME)
		return E_PARAM;
	down(&out->lock);
	if (in->bound) {
		int r = E_PARAM;

		if (in->peer == out && (want & in->bind_type)) {
			set_rate(in, src_fps, dst_fps);
			r = 0;
		}
		up(&out->lock);
		return r;
	}
	list_for_each_entry(other, &out->inputs, bind_node) {
		if (other->bind_type == BIND_REALTIME || other->bind_type == BIND_RING) {
			up(&out->lock);
			return E_BUSY;
		}
		mask &= ~(BIND_REALTIME | BIND_RING);
	}
	up(&out->lock);
	if (!mask || realtime_conflict(in, out))
		return E_BUSY;
	chnport5_of_in(in, &d5);
	chnport5_of_out(out, &s5);
	op->ops.out_caps(od, &s5, &d5, (u32 *)&co, od->usr);
	ip->ops.in_caps(id, &d5, &s5, (u32 *)&ci, id->usr);
	for (k = 0; k < 3; k++)
		attr.lcm[k] = lcm16(ci.lcm[k], co.lcm[k]);
	mask &= ci.types & co.types;
	attr.type = pick_type(mask);
	if (!attr.type) {
		log_wrn("bind %s -> %s: no common type (in 0x%x out 0x%x asked 0x%x)\n", out->name, in->name,
			ci.types, co.types, want);
		return E_NOT_SUPPORT;
	}
	attr.param = ci.lowest & co.lowest;
	attr.param &= -attr.param;
	if (attr.type == BIND_RING) {
		attr.param = param;
		in->ring_param = param;
	}
	in->bind_type = attr.type;
	set_rate(in, 1, 1);
	ip->bind_jiffies = jiffies;
	if (ip->ops.bind_in)
		ip->ops.bind_in(id, &d5, &s5, (u32 *)&attr, id->usr);
	if (op->ops.bind_out)
		op->ops.bind_out(od, &s5, &d5, (u32 *)&attr, od->usr);
	graph_write_lock();
	down(&out->lock);
	list_add_tail(&in->bind_node, &out->inputs);
	in->peer = out;
	in->bound = true;
	set_rate(in, src_fps, dst_fps);
	up(&out->lock);
	graph_on_bind(in);
	graph_write_unlock();
	if (ip->ops.bind_in_after)
		ip->ops.bind_in_after(id, &d5, &s5, (u32 *)&attr, id->usr);
	if (op->ops.bind_out_after)
		op->ops.bind_out_after(od, &s5, &d5, (u32 *)&attr, od->usr);
	return 0;
}

static int unbind_one(struct sys_out *out, struct sys_in *in)
{
	struct sys_pass *ip = in->cp->dp, *op = out->cp->dp;
	struct sys_dev *id = in->cp->chn->dev, *od = out->cp->chn->dev;
	struct chnport5 s5, d5;

	if (!in->bound || in->peer != out)
		return E_PARAM;
	chnport5_of_in(in, &d5);
	chnport5_of_out(out, &s5);
	if (ip->ops.unbind_in)
		ip->ops.unbind_in(id, &d5, &s5, id->usr);
	if (op->ops.unbind_out)
		op->ops.unbind_out(od, &s5, &d5, od->usr);
	graph_write_lock();
	down(&out->lock);
	list_del_init(&in->bind_node);
	in->peer = NULL;
	in->bound = false;
	in->bind_type = 0;
	up(&out->lock);
	frc_reset_input(in);
	drain_inputs(in);
	graph_on_unbind(in);
	graph_write_unlock();
	if (ip->ops.unbind_in_after)
		ip->ops.unbind_in_after(id, &d5, &s5, id->usr);
	if (op->ops.unbind_out_after)
		op->ops.unbind_out_after(od, &s5, &d5, od->usr);
	return 0;
}

int bind_ports(struct chnport *src, struct chnport *dst, u32 src_fps, u32 dst_fps, u32 type, u32 param)
{
	struct sys_out *out = out_by_chnport(src);
	struct sys_in *in = in_by_chnport(dst);
	int r;

	if (!out || !in)
		return E_PARAM;
	mutex_lock(&bind_lock);
	r = bind_one(out, in, src_fps, dst_fps, type, param);
	mutex_unlock(&bind_lock);
	return r;
}

int unbind_ports(struct chnport *src, struct chnport *dst)
{
	struct sys_out *out = out_by_chnport(src);
	struct sys_in *in = in_by_chnport(dst);
	int r;

	if (!out || !in)
		return E_PARAM;
	mutex_lock(&bind_lock);
	r = unbind_one(out, in);
	mutex_unlock(&bind_lock);
	return r;
}

int get_bind_by_dest(struct chnport *dst, struct chnport *src, u32 *type)
{
	struct sys_in *in = in_by_chnport(dst);
	struct sys_out *out;

	if (!in)
		return E_UNEXIST;
	out = in->peer;
	if (!in->bound || !out)
		return E_UNEXIST;
	*src = (struct chnport){ out->cp->chn->dev->mod, out->cp->chn->dev->id, out->cp->chn->id, out->id };
	*type = in->bind_type;
	return 0;
}

/* a module unbinds from inside: the five-word ChnPorts of both sides (isp, scl, vif) */
struct unbind_arg { struct chnport src, dst; };

int mi_sys_UnBindChnPort(u32 soc, struct unbind_arg *a)
{
	return a ? unbind_ports(&a->src, &a->dst) : E_PARAM;
}
EXPORT_SYMBOL(mi_sys_UnBindChnPort);
