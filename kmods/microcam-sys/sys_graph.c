// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: the pass graph (engine §8). After every change of the binds (and of a user depth, and a user's first
 * GetBuf on an unbound port) the graph is worked out again: which device pass is a root that runs its own MAIN
 * round, which is run inside a root's round with the root's CMDQ, which is the one consumer a root kicks after its
 * own kick-off (the delay node), and for every bound input how its buffers reach it (the infer type).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/rwsem.h>
#include <linux/workqueue.h>
#include "sys.h"

static DECLARE_RWSEM(graph_lock);
static struct workqueue_struct *graph_wq;
static bool dirty;
bool graph_dump_bind;

static void graph_work_fn(struct work_struct *w);
static DECLARE_WORK(graph_work, graph_work_fn);

void graph_read_lock(void)
{
	down_read(&graph_lock);
}

void graph_read_unlock(void)
{
	up_read(&graph_lock);
}

void graph_write_lock(void)
{
	down_write(&graph_lock);
}

void graph_write_unlock(void)
{
	up_write(&graph_lock);
}

void graph_dirty(void)
{
	dirty = true;
	if (graph_wq)
		queue_work(graph_wq, &graph_work);
}

void graph_on_bind(struct sys_in *p)
{
	struct sys_pass *dp = p->cp->dp;

	if (atomic_inc_return(&dp->binds) == 1)
		dp->bind_jiffies = jiffies;
	p->infer = 0;
	graph_dirty();
}

void graph_on_unbind(struct sys_in *p)
{
	struct sys_pass *dp = p->cp->dp;

	BUG_ON(atomic_dec_return(&dp->binds) < 0);
	p->infer = 0;
	allocator_unref(p->ring);
	p->ring = NULL;
	graph_dirty();
}

/* ---- the work: one run over every device pass ---- */

struct walk {
	struct list_head pending;	/* roots whose tree is still to grow */
	struct list_head set;		/* channel passes of the current root's tree */
};

static bool takes_cmdq(struct sys_pass *dp)
{
	u32 size = 0;

	return dp->ops.reject_cmdq && !dp->ops.reject_cmdq(dp, dp->id, &size, dp->dev->usr);
}

static bool cpass_used(struct sys_cpass *cp)
{
	u32 k;

	if (atomic_read(&cp->users))
		return true;
	for (k = 0; k < cp->nin; k++)
		if (cp->in[k].bound)
			return true;
	for (k = 0; k < cp->nout; k++)
		if (!list_empty(&cp->out[k].inputs) || cp->out[k].user_depth)
			return true;
	return false;
}

#define for_each_pass(d, dp, p) \
	list_for_each_entry(d, &devs, node) \
		for (p = 0, dp = &d->pass[0]; p < d->npass; p++, dp = &d->pass[p])

static void make_root(struct walk *w, struct sys_pass *dp)
{
	if (dp->t_root)
		return;
	dp->t_root = true;
	if (!(dp->t_ring_in && !takes_cmdq(dp)))
		dp->individual = false;
	list_add_tail(&dp->graph_node, &w->pending);
}

/* the producer lets its consumer `dp` run in its own round */
static bool joins(struct sys_pass *prod, struct sys_pass *dp)
{
	if (dp->t_ring_in)
		return true;
	return takes_cmdq(prod) && (!prod->nin || !prod->ops.out_poll) && dp->nin < 2;
}

static void add_cpass(struct walk *w, struct sys_cpass *cp, u32 root_chn)
{
	if (cp->in_set)
		return;
	cp->in_set = true;
	cp->root_chn = root_chn;
	list_add_tail(&cp->graph_node, &w->set);
	cp->dp->graph_cnt++;
	cp->dp->t_done = true;
}

static void cut_cpass(struct sys_cpass *cp)
{
	u32 k;

	if (!cp->in_set)
		return;
	cp->in_set = false;
	list_del_init(&cp->graph_node);
	cp->dp->graph_cnt--;
	for (k = 0; k < cp->nout; k++) {
		struct sys_in *in;

		list_for_each_entry(in, &cp->out[k].inputs, bind_node)
			cut_cpass(in->cp);
	}
}

/* step 3: the root's tree, breadth first over the binds that let a consumer run in the producer's round */
static void grow(struct walk *w, struct sys_pass *root)
{
	struct sys_dev *d = root->dev;
	struct sys_cpass *cp;
	u32 c, k;

	for (c = 0; c < d->nchn; c++) {
		cp = &d->chn[c].cp[root->id];
		if (cpass_used(cp))
			add_cpass(w, cp, c);
	}
	root->t_done = true;
	list_for_each_entry(cp, &w->set, graph_node) {
		for (k = 0; k < cp->nout; k++) {
			struct sys_in *in;

			list_for_each_entry(in, &cp->out[k].inputs, bind_node) {
				struct sys_pass *dp = in->cp->dp;

				if (!dp->registered || dp->t_root || dp == root)
					continue;
				if (!joins(cp->dp, dp))
					continue;
				if (dp->ops.self_barrier)
					continue;
				add_cpass(w, in->cp, cp->root_chn);
			}
		}
	}
}

/* step 3, the counts: a pass reached through part of its binds runs on its own; two channels fed from one root
 * channel ("MutiRender") leave the tree */
static void prune(struct walk *w, struct sys_pass *root)
{
	struct sys_cpass *cp, *n;
	bool again = true;

	while (again) {
		again = false;
		list_for_each_entry_safe(cp, n, &w->set, graph_node) {
			struct sys_pass *dp = cp->dp;
			struct sys_dev *d = dp->dev;
			u32 c;

			if (dp == root || !cp->in_set)
				continue;
			if (dp->graph_cnt != atomic_read(&dp->binds)) {
				for (c = 0; c < d->nchn; c++)
					cut_cpass(&d->chn[c].cp[dp->id]);
				make_root(w, dp);
				again = true;
				break;
			}
			if (dp->nin == 1) {
				for (c = 0; c < d->nchn; c++) {
					struct sys_cpass *o = &d->chn[c].cp[dp->id];

					if (o != cp && o->in_set && o->root_chn == cp->root_chn) {
						for (c = 0; c < d->nchn; c++)
							cut_cpass(&d->chn[c].cp[dp->id]);
						again = true;
						break;
					}
				}
				if (again)
					break;
			}
		}
	}
}

/* step 4: of the consumers bound from the tree, the self-barrier node with the best score is kicked after the
 * root's own kick-off; the others without a ring input run on their own */
static void pick_delay(struct walk *w, struct sys_pass *root)
{
	struct sys_pass *best = NULL;
	s32 best_score = -1;
	struct sys_cpass *cp;
	struct sys_dev *d;
	struct sys_pass *dp;
	u32 p, k;

	for_each_pass(d, dp, p) {
		dp->score = 0;
		dp->phase = 0;
	}
	list_for_each_entry(cp, &w->set, graph_node)
		for (k = 0; k < cp->nout; k++) {
			struct sys_in *in;

			list_for_each_entry(in, &cp->out[k].inputs, bind_node) {
				dp = in->cp->dp;
				if (in->cp->in_set || dp->t_root || !dp->registered)
					continue;
				switch (in->bind_type) {
				case BIND_FRAME:
					dp->score += 1;
					break;
				case BIND_REALTIME:
					dp->score += 1000;
					break;
				case BIND_RING:
					dp->score += 10000;
					break;
				case BIND_AUTOSYNC:
					dp->score += 10002;
					break;
				}
				dp->phase = 1;
			}
		}
	for_each_pass(d, dp, p) {
		if (dp->phase != 1)
			continue;
		if (!dp->ops.self_barrier) {
			if (!dp->t_ring_in)
				make_root(w, dp);
			continue;
		}
		if ((dp->t_ring_in && dp->score <= 9999) || dp->ring_out)
			continue;
		if (dp->score > best_score) {
			best = dp;
			best_score = dp->score;
		}
	}
	if (best) {
		struct sys_dev *bd = best->dev;
		u32 c;

		best->t_delay = true;
		for (c = 0; c < bd->nchn; c++)
			if (cpass_used(&bd->chn[c].cp[best->id]))
				add_cpass(w, &bd->chn[c].cp[best->id], c);
	}
}

/* step 5: REALTIME consumers outside the tree join it */
static void realtime_descendants(struct walk *w)
{
	struct sys_cpass *cp;
	bool added = true;
	u32 k;

	while (added) {
		added = false;
		list_for_each_entry(cp, &w->set, graph_node)
			for (k = 0; k < cp->nout; k++) {
				struct sys_in *in;

				list_for_each_entry(in, &cp->out[k].inputs, bind_node) {
					struct sys_pass *dp = in->cp->dp;

					if (in->bind_type != BIND_REALTIME || in->cp->in_set || dp->t_root ||
					    !dp->registered || dp->nin != 1)
						continue;
					add_cpass(w, in->cp, cp->root_chn);
					added = true;
				}
			}
	}
}

/* step 6: every other bound consumer of the tree runs on its own */
static void external_roots(struct walk *w)
{
	struct sys_cpass *cp;
	u32 k;

	list_for_each_entry(cp, &w->set, graph_node)
		for (k = 0; k < cp->nout; k++) {
			struct sys_in *in;

			list_for_each_entry(in, &cp->out[k].inputs, bind_node) {
				struct sys_pass *dp = in->cp->dp;

				if (in->cp->in_set || !dp->registered || dp->t_ring_in)
					continue;
				make_root(w, dp);
			}
		}
}

static void work_out(void)
{
	struct walk w = { LIST_HEAD_INIT(w.pending), LIST_HEAD_INIT(w.set) };
	struct sys_dev *d;
	struct sys_pass *dp;
	u32 p, c, k;

	/* step 1 */
	for_each_pass(d, dp, p) {
		dp->t_root = dp->t_delay = dp->t_ring_in = dp->t_done = false;
		dp->ring_out = false;
		dp->graph_cnt = 0;
		INIT_LIST_HEAD(&dp->graph_node);
		dp->individual = dp->ops.own_thread ? dp->ops.own_thread(d, &dp->doorbell, d->usr) != 0 : false;
		for (c = 0; c < d->nchn; c++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			cp->in_set = false;
			INIT_LIST_HEAD(&cp->graph_node);
		}
	}
	for_each_pass(d, dp, p)
		for (c = 0; c < d->nchn; c++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			for (k = 0; k < cp->nin; k++)
				if (cp->in[k].bound && cp->in[k].bind_type == BIND_RING) {
					dp->t_ring_in = true;
					cp->in[k].peer->cp->dp->ring_out = true;
				}
		}
	/* step 2 */
	for_each_pass(d, dp, p) {
		bool cond = atomic_read(&dp->binds) > 0 && dp->nin == 1 && takes_cmdq(dp), lone = false;

		if (!dp->registered)
			continue;
		if (cond && !dp->t_ring_in) {
			if (dp->individual)
				lone = true;
			for (c = 0; c < d->nchn && !lone; c++) {
				struct sys_in *in = in_port(d, c, p, 0);
				struct sys_pass *prod = in && in->bound && in->peer ? in->peer->cp->dp : NULL;

				if (prod && (!takes_cmdq(prod) || (prod->nin && prod->ops.out_poll)))
					lone = true;
			}
		}
		if (!cond || lone)
			make_root(&w, dp);
	}
	/* steps 3–6 for every root, new ones included */
	while (!list_empty(&w.pending)) {
		struct sys_pass *root = list_first_entry(&w.pending, struct sys_pass, graph_node);
		struct sys_cpass *cp, *n;

		list_del_init(&root->graph_node);
		grow(&w, root);
		prune(&w, root);
		pick_delay(&w, root);
		realtime_descendants(&w);
		external_roots(&w);
		list_for_each_entry_safe(cp, n, &w.set, graph_node)
			list_del_init(&cp->graph_node);
	}
	/* step 8: commit, and every input's way in */
	for_each_pass(d, dp, p) {
		dp->root = dp->t_root || !dp->t_done;
		dp->delay = dp->t_delay;
		dp->ring_in = dp->t_ring_in;
	}
	for_each_pass(d, dp, p)
		for (c = 0; c < d->nchn; c++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			for (k = 0; k < cp->nin; k++) {
				struct sys_in *in = &cp->in[k];

				if (!in->bound) {
					in->infer = 0;
				} else if (in->bind_type == BIND_RING) {
					in->infer = 3;
					if (!in->ring)
						in->ring = ring_allocator_create(in->ring_param);
					continue;
				} else {
					in->infer = !dp->root && !dp->ring_in ? 2 : 1;
				}
				allocator_unref(in->ring);
				in->ring = NULL;
			}
		}
}

static void graph_work_fn(struct work_struct *w)
{
	struct sys_dev *d;
	struct sys_pass *dp;
	u32 p;

	if (!dirty)
		return;
	down_write(&graph_lock);
	down_read(&devs_lock);
	dirty = false;
	work_out();
	for_each_pass(d, dp, p)
		pass_wake(dp);
	up_read(&devs_lock);
	up_write(&graph_lock);
}

void graph_run_now(void)
{
	graph_dirty();
	flush_work(&graph_work);
}

/* /proc/mi_modules/mi_infer_graph.py: the graph as a script that draws it */
int graph_dump_py(struct seq_file *s)
{
	static const char *const types[] = { "", "FRAME_BASE", "SW_LOW_LATENCY", "", "REALTIME", "", "", "",
					     "HW_AUTOSYNC" };
	struct sys_dev *d;
	struct sys_pass *dp;
	u32 p, c, k;

	seq_puts(s, "# the MI pass graph: nodes are device passes, edges binds\nnodes = {\n");
	down_read(&graph_lock);
	down_read(&devs_lock);
	for_each_pass(d, dp, p)
		seq_printf(s, "  '%s%u_P%u': {'root': %d, 'delay': %d, 'ring_in': %d, 'individual': %d},\n",
			   mod_names[d->mod % MODULES], d->id, p, dp->root, dp->delay, dp->ring_in, dp->individual);
	seq_puts(s, "}\nedges = [\n");
	for_each_pass(d, dp, p)
		for (c = 0; c < d->nchn; c++)
			for (k = 0; k < d->chn[c].cp[p].nin; k++) {
				struct sys_in *in = &d->chn[c].cp[p].in[k];
				struct sys_out *o = in->peer;

				if (!in->bound || !o)
					continue;
				seq_printf(s, "  ('%s', '%s', '%s', %u),\n", o->name, in->name,
					   in->bind_type == BIND_RING ? "HW_RING" :
					   in->bind_type < ARRAY_SIZE(types) ? types[in->bind_type] : "?", in->infer);
			}
	up_read(&devs_lock);
	up_read(&graph_lock);
	seq_puts(s, "]\n");
	return 0;
}

int graph_init(void)
{
	graph_wq = alloc_workqueue("mi_wq", WQ_UNBOUND, 1);
	return graph_wq ? 0 : E_NOMEM;
}

void graph_exit(void)
{
	if (graph_wq) {
		flush_workqueue(graph_wq);
		destroy_workqueue(graph_wq);
		graph_wq = NULL;
	}
}
