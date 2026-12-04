// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: the procfs views and commands (ifaces §10) — the core's views under /proc/mi_modules, every device's
 * file mi_<mod><dev> (the core's part of it, then the module's) with the commands written to it, the dump_buffer
 * jobs, and the debug commands of mi_sys0. What these print is read by people and by scripts: the columns, headers
 * and texts are the vendor's.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/delay.h>
#include <asm/pgtable.h>
#include <linux/seq_file.h>
#include "sys.h"

/* ======================================================================================================== */
/* printing through a debug handle: into the file being read, or to the kernel log                          */
/* ======================================================================================================== */

static int to_seq(struct dbg h, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	seq_vprintf(h.file, fmt, ap);
	va_end(ap);
	return 0;
}

static int to_log(struct dbg h, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vprintk(fmt, ap);
	va_end(ap);
	return n;
}

static const struct dbg log_h = { to_log, NULL };

static void prefix(u32 mod, char *out, size_t n)
{
	snprintf(out, n, "mi_%s", mod_names[mod % MODULES]);
}

/* a number as the vendor's commands read it: 0x… hex or decimal; a stray character makes it 0 */
static u32 num(const char *s)
{
	u32 v = 0, d;
	size_t n = strlen(s), i = 0;

	if (s[0] == '0' && (s[1] | 0x20) == 'x') {
		for (i = 2; i < n && (u8)s[i] >= 0x20; i++) {
			char c = s[i] | 0x20;

			if (c >= 'a' && c <= 'f')
				d = c - 'a' + 10;
			else if (s[i] >= '0' && s[i] <= '9')
				d = s[i] - '0';
			else
				return 0;
			v = v * 16 + d;
		}
		return v;
	}
	for (; i < n && (u8)s[i] >= 0x20; i++) {
		if (s[i] < '0' || s[i] > '9')
			return 0;
		v = v * 10 + s[i] - '0';
	}
	return v;
}

static u32 dec(const char *s)
{
	unsigned long v = 0;

	return kstrtoul(s, 10, &v) ? simple_strtoul(s, NULL, 10) : v;
}

static u64 ref_bytes(struct bufref *r)
{
	switch (r->info.kind) {
	case BUF_FRAME:
		return r->info.frame.size;
	case BUF_RAW:
	case BUF_META:
		return r->info.raw.size;
	case BUF_MULTIPLANE: {
		u64 n = 0;
		u32 i;

		for (i = 0; i < r->info.planes.n && i < 4; i++)
			n += r->info.planes.p[i].size;
		return n;
	}
	case BUF_FBC:
		return r->info.fbc.size;
	}
	return 0;
}

static u64 list_bytes(struct list_head *l, bool port_list)
{
	struct bufref *r;
	u64 n = 0;

	if (port_list) {
		list_for_each_entry(r, l, port_node)
			n += ref_bytes(r);
	} else {
		list_for_each_entry(r, l, node)
			n += ref_bytes(r);
	}
	return n;
}

static u32 list_count(struct list_head *l, bool port_list)
{
	struct bufref *r;
	u32 n = 0;

	if (port_list) {
		list_for_each_entry(r, l, port_node)
			n++;
	} else {
		list_for_each_entry(r, l, node)
			n++;
	}
	return n;
}

/* the bytes queued at an input port, waiting for its pass */
static u64 in_pending(struct sys_in *p)
{
	struct sys_pass *dp = p->cp->dp;
	u64 n;

	mutex_lock(&dp->q_lock);
	n = list_bytes(&p->queued, true);
	mutex_unlock(&dp->q_lock);
	return n;
}

static u64 out_bytes(struct sys_out *o, struct list_head *l, u32 *count)
{
	u64 n;

	down(&o->lock);
	n = list_bytes(l, false);
	if (count)
		*count = list_count(l, false);
	up(&o->lock);
	return n;
}

/* ======================================================================================================== */
/* a device's file: the core's part (ifaces §10.3)                                                           */
/* ======================================================================================================== */

static const char *const step_names[STEPS] = {
	"OnPreProcessInputTask", "EnqueueInputTask", "BarrierInputTask", "CheckInputTaskStatus", "DequeueInputTask",
	"OnPollingAsyncOutputTaskConfig", "EnqueueAsyncOutputTask", "BarrierAsyncOutputTask", "CheckOutputTaskStatus",
	"DequeueOutputTask", "FinDMADispatch",
};

static u32 chns_on(struct sys_dev *d)
{
	u32 c, n = 0;

	for (c = 0; c < d->nchn; c++)
		n += d->chn[c].on;
	return n;
}

static void show_dev(struct dbg h, struct sys_dev *d, const char *name)
{
	u32 p, now, peak;

	h.print(h, "\n-----------------------------------------Common info for %s-----------------------------------------\n",
		name);
	h.print(h, "%8s%10s%9s%11s%12s%13s\n", "ChnNum", "EnChnNum", "PassNum", "InPortNum", "OutPortNum", "CollectSize");
	h.print(h, "%8d%10d%9d%11d%12d%13d\n", d->nchn, chns_on(d), d->npass, d->nin, d->nout, 0);
	h.print(h, "\n----------------------CMDQ kickoff counter-----------------------\n");
	for (p = 0; p < d->npass; p++) {
		s32 id;
		u32 kicks, idle;
		u16 fence;

		cmdq_counters(&d->pass[p], &id, &kicks, &fence, &idle);
		if (id < 0)
			continue;
		h.print(h, "%8s%12s%16s%16s%16s\n", "PassId", "CmdqId", "TotalKickoff", "KickoffFence", "Idle");
		h.print(h, "%8d%12d%16d%16d%16d\n", p, id, kicks, fence, idle);
	}
	mem_charged(tag_of(d, -1), &now, &peak);
	h.print(h, "%7s%20s%15s\n", "DevId", "current_buf_size", "Peak_buf_size");
	h.print(h, "%7d%20x%15x\n", d->id, now, peak);
	h.print(h, "%s\n", "each dev buf info:");
	mem_dump_chunks(h, tag_of(d, -1));
}

/* a channel's part of a pass is used: someone holds it, or a port of it is bound or read by a user */
static bool cpass_used(struct sys_cpass *cp)
{
	u32 k;

	if (atomic_read(&cp->users) > 0)
		return true;
	for (k = 0; k < cp->nin; k++)
		if (cp->in[k].peer)
			return true;
	for (k = 0; k < cp->nout; k++)
		if (!list_empty(&cp->out[k].inputs) || cp->out[k].user_depth)
			return true;
	return false;
}

static void show_chn(struct dbg h, struct sys_dev *d, const char *name)
{
	u32 c, p, k, n, now, peak;

	h.print(h, "\n------------------------------Common info for%s only dump enabled chn------------------------------\n",
		name);
	h.print(h, "%7s%8s%10s%11s%13s\n", "ChnId", "PassNum", "EnInPNum", "EnOutPNum", "MMAHeapName");
	for (c = 0; c < d->nchn; c++) {
		struct sys_chn *ch = &d->chn[c];

		if (!ch->on)
			continue;
		for (p = 0; p < d->npass; p++) {
			struct sys_cpass *cp = &ch->cp[p];

			h.print(h, "%7d", c);
			h.print(h, "%8d", p);
			for (k = n = 0; k < cp->nin; k++)
				n += cp->in[k].on;
			h.print(h, "%8d", n);
			for (k = n = 0; k < cp->nout; k++)
				n += cp->out[k].on;
			h.print(h, "%11d", n);
			h.print(h, "%13s\n", ch->heap[0] ? ch->heap : "(null)");
		}
	}
	for (c = 0; c < d->nchn; c++) {
		if (!d->chn[c].on)
			continue;
		mem_charged(tag_of(d, c), &now, &peak);
		h.print(h, "%7s%20s%15s%10s\n", "ChnId", "current_buf_size", "Peak_buf_size", "user_pid");
		h.print(h, "%7d", c);
		h.print(h, "%20x", now);
		h.print(h, "%15x", peak);
		h.print(h, "%10d\n", d->chn[c].user_pid);
		h.print(h, "%s\n", "each chn buf info:");
		mem_dump_chunks(h, tag_of(d, c));
	}
	for (c = 0; c < d->nchn; c++) {
		if (!d->chn[c].on)
			continue;
		for (p = 0; p < d->npass; p++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			if (!cpass_used(cp))
				continue;
			h.print(h, "---------------------------------chn%u pass%u pipeline delay in us---------------------------------\n",
				c, p);
			h.print(h, "%30s%15s%15s%15s%15s\n", "Flow", "Min", "Max", "Avg", "Diff");
			for (k = 0; k < STEPS; k++) {
				struct step_stat *st = &cp->steps[k];

				h.print(h, "%30s%15lld%15lld%15lld%15lld\n", step_names[k], st->n ? st->min : -1, st->max,
					st->n ? div64_s64(st->sum, st->n) : 0, st->last);
			}
		}
	}
}

/* the FRC debug switch of mi_sys0's debug_frc: one port, or every one a −1 leaves open */
static struct {
	bool on;
	s32 mod, dev, chn, pass, port, dir;
} frc_dbg = { false, -1, -1, -1, -1, -1, -1 };

bool frc_debug_wants(struct sys_dev *d, u32 chn, u32 pass, u32 port, int dir)
{
	return frc_dbg.on && frc_dbg.mod == d->mod && (frc_dbg.dev == -1 || frc_dbg.dev == d->id) &&
	       (frc_dbg.chn == -1 || frc_dbg.chn == chn) && (frc_dbg.pass == -1 || frc_dbg.pass == pass) &&
	       (frc_dbg.port == -1 || frc_dbg.port == port) && (frc_dbg.dir == -1 || frc_dbg.dir == dir);
}

static void rate(struct dbg h, struct rate_win *w)
{
	u32 ms = w->ms ? w->ms : 1;

	h.print(h, "%10d/%4d%4d.%02d", w->per1000 / 1000, w->ms, w->per1000 / ms, w->per1000 * 100 / ms % 100);
}

static const char *const bind_hdr =
	"%7s%8s%8s%8s%16s%18s%12s%12s%13s%10s%13s%8s\n";
static const char *const bind_row = "%7d%8d%8d%8d%16d%18s%12d%12d%13d%10d%13d%8d\n";

static void show_in(struct dbg h, struct sys_dev *d, const char *name)
{
	u32 c, p, k;

	h.print(h, "\n-------------------------Input port common info for %s  only dump enabled port---------------------\n",
		name);
	h.print(h, "%7s%8s%8s%16s%16s%13s%25s%20s\n", "ChnId", "PassId", "PortId", "user_buf_quota", "UsrInjectQ_cnt",
		"BindInQ_cnt", "TotalPendingBuf_size", "usrLockedInjectCnt");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nin; k++) {
				struct sys_in *in = &d->chn[c].cp[p].in[k];

				if (!in->on)
					continue;
				h.print(h, "%7d%8d%8d", c, p, k);
				h.print(h, "%16d", 4);
				h.print(h, "%16d", atomic_read(&in->user_queued));
				h.print(h, "%13d", atomic_read(&in->bound_queued));
				h.print(h, "%25lld", in_pending(in));
				h.print(h, "%20d\n", atomic_read(&in->user_held));
			}
	h.print(h, "%7s%8s%8s%15s%20s%20s%20s%25s\n", "ChnId", "PassId", "PortId", "newPulseQ_cnt", "nextTodoPulseQ_cnt",
		"curWorkingQ_cnt", "workingTask_cnt", "lazzyRewindTask_cnt");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			for (k = 0; k < cp->nin; k++) {
				struct sys_in *in = &cp->in[k];
				struct bufref *r;
				u32 pulses = 0, working, lazy;

				if (!in->on)
					continue;
				mutex_lock(&cp->dp->q_lock);
				list_for_each_entry(r, &cp->dp->pulses, node)
					pulses += r->owner == in;
				working = list_count(&in->queued, true);
				lazy = list_count(&in->lazy, true);
				mutex_unlock(&cp->dp->q_lock);
				h.print(h, "%7d%8d%8d", c, p, k);
				h.print(h, "%15d", pulses);
				h.print(h, "%20d", 0);
				h.print(h, "%20d", working);
				h.print(h, "%20d", tasks_of_port(cp->dp, cp, k, -1, false));
				h.print(h, "%25d\n", lazy);
			}
		}
	h.print(h, "\n");
	h.print(h, bind_hdr, "ChnId", "PassId", "PortId", "Enable", "bind_module_id", "bind_module_name", "bind_DevId",
		"bind_ChnId", "bind_PortId", "bind_Type", "bind_Param", "enable");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nin; k++) {
				struct sys_in *in = &d->chn[c].cp[p].in[k];
				struct sys_out *o = in->peer;
				char peer[16];

				if (!o)
					continue;
				prefix(o->cp->chn->dev->mod, peer, sizeof(peer));
				h.print(h, bind_row, c, p, k, in->on, o->cp->chn->dev->mod, peer, o->cp->chn->dev->id,
					o->cp->chn->id, o->id, in->bind_type, in->ring_param, o->on);
			}
	h.print(h, "\n%7s%8s%8s%12s%12s%15s%7s%12s%12s%12s\n", "ChnId", "PassId", "PortId", "SrcFrmrate", "DstFrmrate",
		"GetFrame/Ms", "FPS", "FinishCnt", "RewindCnt", "DropCnt");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nin; k++) {
				struct sys_in *in = &d->chn[c].cp[p].in[k];
				struct rate_win *w = &in->win[1];
				u32 ms = w->ms ? w->ms : 1;

				if (!in->on)
					continue;
				h.print(h, "%7d%8d%8d", c, p, k);
				h.print(h, "%9d/%2d%9d/%2d%10d/%4d%4d.%02d", in->src_num, in->src_den, in->dst_num,
					in->dst_den, w->per1000 / 1000, w->ms, w->per1000 / ms, w->per1000 * 100 / ms % 100);
				h.print(h, "%12d%12d%12d\n", in->finished, in->rewound, in->dropped);
			}
	if (!frc_dbg.on)
		return;
	h.print(h, "%7s%8s%8s", "ChnId", "PassId", "PortId");
	h.print(h, "    Frame[%d]/Ms FPS[%d]", 0, 0);
	h.print(h, "    Frame[%d]/Ms FPS[%d]", 1, 1);
	h.print(h, "%12s%12s", "RcAlloc", "RcDispatch");
	h.print(h, "\n");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nin; k++) {
				struct sys_in *in = &d->chn[c].cp[p].in[k];

				if (!in->on)
					continue;
				h.print(h, "%7d%8d%8d", c, p, k);
				rate(h, &in->win[0]);
				rate(h, &in->win[1]);
				h.print(h, "%12d%12d", in->acc_alloc, in->acc_dispatch);
				h.print(h, "\n");
			}
}

static void show_out(struct dbg h, struct sys_dev *d, const char *name)
{
	u32 c, p, k;

	h.print(h, "\n----------------------Output port common info for %s  only for enabled port---------------------\n",
		name);
	h.print(h, "%7s%8s%8s%9s%13s%14s%20s%20s%20s\n", "ChnId", "PassId", "PortId", "usrDepth", "BufCntQuota",
		"usrLockedCnt", "totalOutPortInUsed", "DrvBkRefFifoQ_cnt", "DrvBkRefFifoQ_size");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nout; k++) {
				struct sys_out *o = &d->chn[c].cp[p].out[k];
				u32 n;
				u64 b;

				if (!o->on)
					continue;
				h.print(h, "%7d%8d%8d%9d%13d", c, p, k, o->user_depth, o->quota);
				h.print(h, "%14d%20d", atomic_read(&o->user_held), atomic_read(&o->alive));
				b = out_bytes(o, &o->bkref, &n);
				h.print(h, "%20d%20lld\n", n, b);
			}
	h.print(h, "%7s%8s%8s%17s%17s%20s%24s\n", "ChnId", "PassId", "PortId", "UsrGetFifoQ_cnt", "UsrGetFifoQ_size",
		"UsrGetFifoQ_seqnum", "UsrGetFifoQ_discardnum");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nout; k++) {
				struct sys_out *o = &d->chn[c].cp[p].out[k];
				u32 n;
				u64 b;

				if (!o->on)
					continue;
				b = out_bytes(o, &o->fifo, &n);
				h.print(h, "%7d%8d%8d", c, p, k);
				h.print(h, "%17d%17lld", n, b);
				h.print(h, "%20lld%24lld\n", o->fifo_in, o->fifo_dropped);
			}
	h.print(h, "%7s%8s%8s%17s%17s%13s\n", "ChnId", "PassId", "PortId", "workingTask_cnt", "finishedTask_cnt",
		"PipeBuf_cnt");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++) {
			struct sys_cpass *cp = &d->chn[c].cp[p];

			for (k = 0; k < cp->nout; k++) {
				struct sys_out *o = &cp->out[k];

				if (!o->on)
					continue;
				h.print(h, "%7d%8d%8d", c, p, k);
				h.print(h, "%17d%17d%13d\n", tasks_of_port(cp->dp, cp, -1, k, false),
					tasks_of_port(cp->dp, cp, -1, k, true), atomic_read(&o->in_tasks));
			}
		}
	h.print(h, "%7s%8s%8s%15s%7s%12s%12s%15s%12s\n", "ChnId", "PassId", "PortId", "GetFrame/Ms", "FPS", "FinishCnt",
		"RewindCnt", "GetTotalCnt", "GetOkCnt");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nout; k++) {
				struct sys_out *o = &d->chn[c].cp[p].out[k];

				if (!o->on)
					continue;
				h.print(h, "%7d%8d%8d", c, p, k);
				rate(h, &o->win[1]);
				h.print(h, "%12d%12d%15d%12d\n", o->finished, o->dropped, o->alloc_reqs, o->alloc_ok);
			}
	if (frc_dbg.on) {
		h.print(h, "%7s%8s%8s", "ChnId", "PassId", "PortId");
		h.print(h, "    Frame[%d]/Ms FPS[%d]", 0, 0);
		h.print(h, "    Frame[%d]/Ms FPS[%d]", 1, 1);
		h.print(h, "\n");
		for (c = 0; c < d->nchn; c++)
			for (p = 0; p < d->npass; p++)
				for (k = 0; k < d->chn[c].cp[p].nout; k++) {
					struct sys_out *o = &d->chn[c].cp[p].out[k];

					if (!o->on)
						continue;
					h.print(h, "%7d%8d%8d", c, p, k);
					rate(h, &o->win[0]);
					rate(h, &o->win[1]);
					h.print(h, "\n");
				}
	}
	h.print(h, "\n----------------------------------------BindPeerInputPortList---------------------------------------\n");
	h.print(h, bind_hdr, "ChnId", "PassId", "PortId", "Enable", "bind_module_id", "bind_module_name", "bind_DevId",
		"bind_ChnId", "bind_PortId", "bind_Type", "bind_Param", "enable");
	for (c = 0; c < d->nchn; c++)
		for (p = 0; p < d->npass; p++)
			for (k = 0; k < d->chn[c].cp[p].nout; k++) {
				struct sys_out *o = &d->chn[c].cp[p].out[k];
				struct sys_in *in;
				char peer[16];

				down(&o->lock);
				list_for_each_entry(in, &o->inputs, bind_node) {
					struct sys_dev *pd = in->cp->chn->dev;

					prefix(pd->mod, peer, sizeof(peer));
					h.print(h, bind_row, c, p, k, o->on, pd->mod, peer, pd->id, in->cp->chn->id, in->id,
						in->bind_type, in->ring_param, in->on);
				}
				up(&o->lock);
			}
}

/* the modules whose files show no core part: rgn, fb, hdmi, gfx, panel, cipher */
static bool core_part(u32 mod)
{
	switch (mod) {
	case 3: case 10: case 11: case 13: case 25: case 26:
		return false;
	}
	return true;
}

static void common_help(struct sys_dev *d)
{
	char name[16], entry[24];

	prefix(d->mod, name, sizeof(name));
	snprintf(entry, sizeof(entry), "%s%u", name, d->id);
	pr_info("-------------------------------%s start----------------------------------\n", "_MI_SYS_IMPL_Common_Help");
	pr_info("entry_name=%s  eModuleId=0x%x  DevId=0x%x   InputPortNum=0x%x   OutputPortNum=0x%x\n", entry, d->mod,
		d->id, d->nin, d->nout);
	pr_info("use     cat /proc/mi_modules/%s/%s     to get attr supported by MI_SYS and this module\n", name, entry);
	pr_info("use     echo help > /proc/mi_modules/%s/%s     to get help\n", name, entry);
	pr_info("use     echo dump_buffer parameter1 parameter2 parameter3 parameter4  parameter5 parameter6 > /proc/mi_modules/%s/%s     to dump buffer by MI_SYS\n",
		name, entry);
	pr_info("                         parameter1  chn_id: means channel id.\n");
	pr_info("                         parameter2  port_type: value is \"iport\" or \"oport\".\n");
	pr_info("                         parameter3  port_id: means port id of this channel.\n");
	pr_info("                         parameter4  Queue_name:for input port ,only can be \"UsrInject\" or  \"BindInput\";for output port ,only support \"UsrGetFifo\".\n");
	pr_info("                         parameter5  path:result file is stored in which dir,should be absolute path.\n");
	pr_info("                         parameter6  end_method:When will end dump process.only support \"bufnum=xxx\" ,or \"time=xxx\"(here unit is ms) or \"start/end\" pair.\n");
	pr_info("\n");
	pr_info("use     echo reset_counter [cmdq] [passid] > /proc/mi_modules/%s/%s     to reset debug counters\n", name,
		entry);
	pr_info("-------------------------------%s end----------------------------------\n", "_MI_SYS_IMPL_Common_Help");
}

static int devfile_show(struct seq_file *s, void *v)
{
	struct sys_dev *d = s->private;
	struct dbg h = { to_seq, s };
	dump_fn parts[] = { d->dumps.dev, d->dumps.chn, d->dumps.in_port, d->dumps.out_port };
	char name[16];
	int r = 0, i;

	prefix(d->mod, name, sizeof(name));
	if (core_part(d->mod)) {
		show_dev(h, d, name);
		show_chn(h, d, name);
		show_in(h, d, name);
		show_out(h, d, name);
	}
	for (i = 0; i < ARRAY_SIZE(parts) && !r; i++)
		if (parts[i])
			r = parts[i](h, d->id, d->usr);
	if (!r)
		return 0;
	common_help(d);
	if (d->dumps.help)
		d->dumps.help(log_h, d->id, d->usr);
	seq_printf(s, "the module's view failed: 0x%x\n", r);
	return r;
}

static int devfile_open(struct inode *i, struct file *f)
{
	return single_open(f, devfile_show, pde_data(i));
}

/* ---- the commands written to a device's file ---- */

typedef int (*own_cmd_fn)(struct sys_dev *d, struct dbg h, u32 argc, char **argv);

struct dev_cmd {
	struct list_head node;
	char name[32];
	u32 max_args;
	cmd_fn fn;			/* a module's */
	own_cmd_fn own;			/* the core's */
};

static int cmd_add(struct sys_dev *d, const char *name, u32 max_args, cmd_fn fn, own_cmd_fn own)
{
	struct dev_cmd *c = kzalloc(sizeof(*c), GFP_KERNEL);

	if (!c)
		return E_NOMEM;
	strscpy(c->name, name, sizeof(c->name));
	c->max_args = max_args;
	c->fn = fn;
	c->own = own;
	list_add_tail(&c->node, &d->cmds);
	return 0;
}

/* the words of a write: separated by spaces; a tab, a line end or a carriage return ends them */
static u32 words(char *buf, char **argv, u32 max)
{
	char *p = buf;
	u32 argc = 0;

	while (argc < max) {
		while (*p == ' ')
			p++;
		if (!*p || *p == '\t' || *p == '\n' || *p == '\r')
			break;
		argv[argc++] = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
			p++;
		if (!*p)
			break;
		if (*p != ' ') {
			*p = 0;
			break;
		}
		*p++ = 0;
	}
	return argc;
}

static ssize_t devfile_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	struct sys_dev *d = pde_data(file_inode(f));
	char buf[256] = "", *argv[32];
	struct dev_cmd *c, *found = NULL;
	u32 argc;
	int r;

	if (copy_from_user(buf, u, min_t(size_t, n, 0xff))) {
		pr_info("mi_sys: the command could not be read\n");
		return (int)E_FAILED;
	}
	argc = words(buf, argv, ARRAY_SIZE(argv));
	if (!argc)
		return n;
	list_for_each_entry(c, &d->cmds, node)
		if (!strcmp(c->name, argv[0])) {
			found = c;
			break;
		}
	if (!found) {
		log_info("command %s not found\n", argv[0]);
		return n;
	}
	if (argc - 1 > found->max_args) {
		log_info("command %s takes at most %u arguments\n", argv[0], found->max_args);
		return n;
	}
	r = found->own ? found->own(d, log_h, argc, argv) : found->fn(log_h, d->id, argc, argv, d->usr);
	if (!r)
		return n;
	common_help(d);
	if (d->dumps.help)
		d->dumps.help(log_h, d->id, d->usr);
	pr_info("mi_sys: command %s failed: 0x%x\n", argv[0], r);
	return (int)E_FAILED;
}

static const struct proc_ops devfile_ops = PROC_OPS(devfile_open, seq_read, devfile_write, seq_lseek, single_release);

static int cmd_help(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	common_help(d);
	return d->dumps.help ? d->dumps.help(h, d->id, d->usr) : 0;
}

/* reset_counter [cmdq] [passid]: the CMDQ kick-off counters, of every pass or of one */
static int cmd_reset(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	u32 pass = ~0u, p;

	if (argc > 3) {
		h.print(h, "Too many params, max number is %d, see help for more information.\n", 3);
		return E_PARAM;
	}
	if (argc == 3) {
		pass = num(argv[2]);
		if (pass >= d->npass) {
			h.print(h, "Invalid pass ID: %d\n", pass);
			return E_PARAM;
		}
	}
	if (argc >= 2 && strncmp("cmdq", argv[1], 4)) {
		h.print(h, "Reset %s counter is not supported, see help for more information.\n", argv[1]);
		return E_NOT_SUPPORT;
	}
	for (p = 0; p < d->npass; p++)
		if (pass == ~0u || pass == p)
			cmdq_counters_reset(&d->pass[p]);
	return 0;
}

/* ======================================================================================================== */
/* dump_buffer: a port's buffers into files, by a worker 3 s after the command (ifaces §10.3)               */
/* ======================================================================================================== */

enum { Q_INJECT = 1, Q_BIND = 2, Q_FIFO = 3 };

struct dump_job {
	struct list_head node;
	struct delayed_work work;
	struct sys_dev *d;
	char mod[16];
	u32 dev, chn, port;
	u32 iport;			/* 1 an input port, 2 an output port */
	u32 queue;
	char dir[128];
	s32 bufnum, ms;
	u32 start_end;			/* 1 start, 2 end, 0 neither */
	u8 stop;
};

static LIST_HEAD(dump_jobs);
static DEFINE_MUTEX(dump_lock);
static DECLARE_WAIT_QUEUE_HEAD(dump_wq);
static atomic_t dumping = ATOMIC_INIT(0);

static const char *queue_name(u32 q)
{
	return q == Q_INJECT ? "UsrInject" : q == Q_BIND ? "BindInput" : "GetFifo";
}

/* a new buffer at an output FIFO or an input port: a running job looks */
void dump_wake(void)
{
	if (atomic_read(&dumping))
		wake_up(&dump_wq);
}

/* an input port being dumped keeps a copy of the newest buffer that came in */
void dump_offer(struct sys_in *p, struct bufref *r)
{
	LIST_HEAD(old);
	struct bufref *x, *n;
	u32 count = 0;

	mutex_lock(&dump_lock);
	list_add_tail(&r->node, &p->dump_q);
	list_for_each_entry(x, &p->dump_q, node)
		count++;
	while (count-- > 1)
		list_move_tail(p->dump_q.next, &old);
	mutex_unlock(&dump_lock);
	list_for_each_entry_safe(x, n, &old, node) {
		list_del_init(&x->node);
		ref_put(x);
	}
	wake_up(&dump_wq);
}

static int dump_file(struct dump_job *j, struct bufref *r, u32 idx)
{
	struct buf_info *b = &r->info;
	char path[320];
	struct file *f;
	loff_t pos = 0;
	u64 pa;
	u32 len, lead;
	size_t l;
	u8 *va;
	int r2 = 0;

	l = snprintf(path, sizeof(path), "%s%s%s__%u__%u__%s__%u__%s", j->dir,
		     j->dir[0] && j->dir[strlen(j->dir) - 1] == '/' ? "" : "/", j->mod, j->dev, j->chn,
		     j->iport == 1 ? "iport" : "oport", j->port, queue_name(j->queue));
	if (b->kind == BUF_RAW) {
		pa = b->raw.pa;
		len = b->raw.size;
		snprintf(path + l, sizeof(path) - l, "%s__%u__%u__%llu.bin", "RAW", idx, len, b->pts);
	} else if (b->kind == BUF_FRAME) {
		pa = b->frame.pa[0];
		len = b->frame.size;
		snprintf(path + l, sizeof(path) - l, "%s__%u__%hu__%hu__%llu.bin", "FRAME", idx, b->frame.w, b->frame.h,
			 b->pts);
	} else {
		return E_PARAM;
	}
	if (!len || b->frame.layout == LAYOUT_REALTIME)
		return E_FAILED;
	lead = pa & 0xfff;
	va = mem_vmap(pa - lead, len + lead, false);
	if (!va)
		return E_FAILED;
	scoped_with_init_fs()
		f = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
	if (IS_ERR(f)) {
		r2 = E_FAILED;
	} else {
		if (kernel_write(f, va + lead, len, &pos) != len)
			r2 = E_FAILED;
		filp_close(f, NULL);
	}
	mem_vunmap(va);
	return r2;
}

/* the next buffer not yet written, held for the write: from the port's copy, or from the output FIFO */
static struct bufref *dump_next(struct dump_job *j, struct sys_in *in, struct sys_out *o)
{
	struct bufref *r, *got = NULL;

	if (in) {
		mutex_lock(&dump_lock);
		list_for_each_entry(r, &in->dump_q, node)
			if (!r->dumped) {
				r->dumped = 1;
				got = ref_dup(r, NULL, NULL, r->chn);
				break;
			}
		mutex_unlock(&dump_lock);
	} else {
		down(&o->lock);
		list_for_each_entry(r, &o->fifo, node)
			if (!r->dumped) {
				r->dumped = 1;
				got = ref_dup(r, NULL, NULL, r->chn);
				break;
			}
		up(&o->lock);
	}
	return got;
}

static int dump_one(struct dump_job *j, struct sys_in *in, struct sys_out *o, u32 idx, long wait)
{
	struct bufref *r = NULL;
	int e;

	wait_event_timeout(dump_wq, j->stop || (r = dump_next(j, in, o)), wait);
	if (!r)
		return 1;
	e = dump_file(j, r, idx);
	ref_put(r);
	return e;
}

static void dump_run(struct dump_job *j, struct sys_in *in, struct sys_out *o)
{
	u32 idx = 0;
	u64 start = sys_mono_ns();
	int e = 0;

	if (j->bufnum >= 0) {
		s32 left;

		for (left = j->bufnum; left > 0 && !j->stop && e <= 0; left--) {
			e = dump_one(j, in, o, idx, 500);
			if (!e)
				idx++;
			else if (e == 1)
				e = 0;
		}
	} else if (j->ms >= 0) {
		while (!j->stop && e <= 0 && div_u64(sys_mono_ns() - start, 1000000) < (u64)j->ms) {
			e = dump_one(j, in, o, idx, 1);
			if (!e)
				idx++;
			else if (e == 1)
				e = 0;
		}
	} else {
		while (!j->stop && e <= 0) {
			e = dump_one(j, in, o, idx, 1);
			if (!e)
				idx++;
			else if (e == 1)
				e = 0;
		}
	}
	if (e < 0)
		log_err("dump_buffer %s chn %u port %u: failed (0x%x)\n", j->mod, j->chn, j->port, e);
}

static void dump_work(struct work_struct *w)
{
	struct dump_job *j = container_of(to_delayed_work(w), struct dump_job, work);
	struct sys_dev *d = j->d;
	struct bufref *r, *n;
	LIST_HEAD(left);

	atomic_inc(&dumping);
	if (j->iport == 1) {
		struct sys_in *in = in_port(d, j->chn, 0, j->port);

		if (in) {
			if (j->queue == Q_INJECT)
				in->dump_inject = 1;
			else
				in->dump_bind = 1;
			dump_run(j, in, NULL);
			in->dump_inject = in->dump_bind = 0;
			mutex_lock(&dump_lock);
			list_splice_init(&in->dump_q, &left);
			mutex_unlock(&dump_lock);
		}
	} else {
		struct sys_out *o = out_port(d, j->chn, -1, j->port);

		if (o) {
			bool forced = !o->user_depth;

			/* a FIFO nobody reads holds one frame while it is dumped */
			if (forced)
				o->user_depth = 1;
			dump_run(j, NULL, o);
			if (forced)
				o->user_depth = 0;
		}
	}
	atomic_dec(&dumping);
	list_for_each_entry_safe(r, n, &left, node) {
		list_del_init(&r->node);
		ref_put(r);
	}
	mutex_lock(&dump_lock);
	list_del(&j->node);
	mutex_unlock(&dump_lock);
	kfree(j);
}

static void dump_usage(struct dbg h, const char *name, u32 dev)
{
	h.print(h, "support and only support %d parameters!\n", 6);
	h.print(h, "such as:\n");
	h.print(h, "echo dump_buffer channel_id port_type port_id Queue_name path stop_method > /proc/mi_modules/%s/%s%d\n",
		name, name, dev);
}

/* dump_buffer <chn> iport|oport <port> UsrInject|BindInput|UsrGetFifo <dir> bufnum=N|time=ms|start|end */
static int cmd_dump(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	struct dump_job *j, *x;
	char name[16];
	u32 chn, port, i, iport, queue;
	const char *m;

	prefix(d->mod, name, sizeof(name));
	if (argc != 7) {
		dump_usage(h, name, d->id);
		return E_PARAM;
	}
	for (i = 1; i < 7; i++)
		h.print(h, "argv[%d]=%s \n", i, argv[i]);
	chn = num(argv[1]);
	if (chn >= d->nchn) {
		h.print(h, "u32ChnId %u should less than %u !!!\n", chn, d->nchn);
		return E(0x02);
	}
	port = num(argv[3]);
	if (!strncmp("iport", argv[2], 5)) {
		if (port >= d->nin) {
			h.print(h, "input port %u: the device has %u\n", port, d->nin);
			return E_FAILED;
		}
		if (strncmp("UsrInject", argv[4], 9) && strncmp("BindInput", argv[4], 9)) {
			h.print(h, "an input port's queue is UsrInject or BindInput\n");
			return E_PARAM;
		}
		iport = 1;
	} else if (!strncmp("oport", argv[2], 5)) {
		if (port >= d->nout) {
			h.print(h, "output port %u: the device has %u\n", port, d->nout);
			return E_FAILED;
		}
		if (strncmp("UsrGetFifo", argv[4], 10)) {
			h.print(h, "an output port's queue is UsrGetFifo\n");
			return E_PARAM;
		}
		iport = 2;
	} else {
		h.print(h, "the port type is iport or oport\n");
		return E_PARAM;
	}
	m = argv[6];
	if (strncmp("bufnum=", m, 7) && strncmp("time=", m, 5) && strncmp("start", m, 5) && strncmp("end", m, 3)) {
		h.print(h, "the end is bufnum=N, time=ms, start or end\n");
		return E_PARAM;
	}
	queue = !strncmp("UsrInject", argv[4], 9) ? Q_INJECT : !strncmp("BindInput", argv[4], 9) ? Q_BIND : Q_FIFO;
	/* end: the start job of the same port and directory stops */
	if (!strncmp("end", m, 3)) {
		mutex_lock(&dump_lock);
		list_for_each_entry(x, &dump_jobs, node)
			if (x->start_end == 1 && x->d == d && x->chn == chn && x->iport == iport && x->port == port &&
			    x->queue == queue && !strcmp(x->dir, argv[5])) {
				x->stop = 1;
				break;
			}
		mutex_unlock(&dump_lock);
		wake_up(&dump_wq);
		return 0;
	}
	j = kzalloc(sizeof(*j), GFP_KERNEL);
	if (!j) {
		h.print(h, "no memory for the dump\n");
		return E_NOMEM;
	}
	j->d = d;
	strscpy(j->mod, name, sizeof(j->mod));
	j->dev = d->id;
	j->chn = chn;
	j->iport = iport;
	j->port = port;
	j->queue = queue;
	strscpy(j->dir, argv[5], sizeof(j->dir));
	j->bufnum = !strncmp("bufnum=", m, 7) ? (s32)num(m + 7) : -1;
	j->ms = !strncmp("time=", m, 5) ? (s32)num(m + 5) : -1;
	j->start_end = !strncmp("start", m, 5) ? 1 : 0;
	mutex_lock(&dump_lock);
	list_for_each_entry(x, &dump_jobs, node)
		if (x->d == d && x->chn == chn && x->iport == iport && x->port == port && x->queue == queue) {
			mutex_unlock(&dump_lock);
			kfree(j);
			return E_PARAM;
		}
	list_add_tail(&j->node, &dump_jobs);
	mutex_unlock(&dump_lock);
	INIT_DELAYED_WORK(&j->work, dump_work);
	schedule_delayed_work(&j->work, msecs_to_jiffies(3000));
	return 0;
}

/* a device goes: its jobs end first */
static void dump_stop_dev(struct sys_dev *d)
{
	struct dump_job *j;
	bool any;

	do {
		any = false;
		mutex_lock(&dump_lock);
		list_for_each_entry(j, &dump_jobs, node)
			if (j->d == d) {
				j->stop = 1;
				any = true;
				if (cancel_delayed_work(&j->work)) {
					list_del(&j->node);
					kfree(j);
					break;
				}
			}
		mutex_unlock(&dump_lock);
		if (any) {
			wake_up(&dump_wq);
			msleep(10);
		}
	} while (any);
}

static int jobs_show(struct seq_file *s, void *v)
{
	struct dump_job *j;

	seq_printf(s, "%20s%15s%15s%10s%10s%15s%10s%15s%30s%15s%20s\n", "delay_worker_id", "module_name", "force_stop",
		   "dev_id", "chn_id", "port_type", "port_id", "Queue_name", "stored_dir", "dump_method",
		   "dump_method_value");
	mutex_lock(&dump_lock);
	list_for_each_entry(j, &dump_jobs, node) {
		seq_printf(s, "%20p%15s%15d%10u%10u%15s%10u%15s%30s", j, j->mod, j->stop, j->dev, j->chn,
			   j->iport == 1 ? "iport" : "oport", j->port, queue_name(j->queue), j->dir);
		if (j->bufnum != -1)
			seq_printf(s, "%15s%20d\n", "bufnum", j->bufnum);
		else if (j->ms != -1)
			seq_printf(s, "%15s%20d\n", "time", j->ms);
		else
			seq_printf(s, "%15s%20s\n", "start_end", j->start_end == 1 ? "start" : "end");
	}
	mutex_unlock(&dump_lock);
	return 0;
}

static int jobs_open(struct inode *i, struct file *f)
{
	return single_open(f, jobs_show, NULL);
}

/* force_stop_dump <id>: the job of that id (its address, as the view shows it) stops */
static ssize_t jobs_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char buf[100] = "", *p = buf;
	struct dump_job *j;
	uintptr_t id;

	if (copy_from_user(buf, u, min_t(size_t, n, 99)))
		return -EFAULT;
	while (*p == ' ')
		p++;
	if (strncmp(p, "force_stop_dump ", 16)) {
		log_info("echo force_stop_dump <delay_worker_id> > mi_dump_buffer_delay_worker\n");
		return n;
	}
	p += 16;
	while (*p == ' ')
		p++;
	id = num(p);
	mutex_lock(&dump_lock);
	list_for_each_entry(j, &dump_jobs, node)
		if ((uintptr_t)j == id)
			j->stop = 1;
	mutex_unlock(&dump_lock);
	wake_up(&dump_wq);
	return n;
}

static const struct proc_ops jobs_ops = PROC_OPS(jobs_open, seq_read, jobs_write, seq_lseek, single_release);

/* ======================================================================================================== */
/* mi_sys0: every device's counters, and the core's debug commands (ifaces §10.4)                           */
/* ======================================================================================================== */

static int all_modules_show(struct dbg h, u32 dev, void *usr)
{
	struct sys_dev *d;
	char name[16];
	u32 c, p;

	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node) {
		bool head = true;

		for (c = 0; c < d->nchn; c++) {
			if (!d->chn[c].on)
				continue;
			if (head) {
				prefix(d->mod, name, sizeof(name));
				h.print(h, "-------------module: %s   devId:%d  ------------\n", name, d->id);
				h.print(h, "chn pre  suc     busy     drop  Enq  run     done    retry     drop      bar checkin  run     done    retry     drop checkout  run     done    retry     drop\n");
				head = false;
			}
			for (p = 0; p < d->npass; p++) {
				struct sys_cpass *cp = &d->chn[c].cp[p];

				h.print(h, "%2d%10x%9x%9x%10x%9x%9x%9x%9x%13x%9x%9x%9x%14x%9x%9x%9x\n", c, cp->pre[0],
					cp->pre[1], cp->pre[2], cp->enq[0], cp->enq[1], cp->enq[2], cp->enq[3], cp->bar,
					cp->in_res[0], cp->in_res[1], cp->in_res[2], cp->in_res[3], cp->out_res[0],
					cp->out_res[1], cp->out_res[2], cp->out_res[3]);
			}
		}
	}
	up_read(&devs_lock);
	return 0;
}

static struct sys_dev *dev_by_args(char **argv)
{
	u32 mod = dec(argv[1]) & 0xff;

	return mod < MODULES ? dev_find(mod, dec(argv[2])) : NULL;
}

static u32 debug_ring;

static int cmd_debug_ring(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	if (argc != 2) {
		h.print(h, "input parameters are wrong!\nEnable debug ring mode:echo debug_ring 1\nDisable debug ring mode:echo debug_ring 0\n");
		return E_PARAM;
	}
	debug_ring = dec(argv[1]);
	log_wrn("cmdq debug ring mode %u\n", debug_ring);
	return 0;
}

static int cmd_debug_frc(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	frc_dbg.mod = frc_dbg.dev = frc_dbg.chn = frc_dbg.pass = frc_dbg.port = frc_dbg.dir = -1;
	if (argc < 2 || argc > 8) {
		h.print(h, "input parameters are wrong!\nSwitch enable debug FRC:echo debug_frc on [Modid] [Devid] [Chnid] [Passid] [Portid] \"in/out\" > /proc/mi_modules/mi_sys0 \nSwitch disable debug FRC:echo debug_frc \"off\" > /proc/mi_modules/mi_sys0 \n");
		return E_PARAM;
	}
	if (argc >= 3)
		frc_dbg.mod = dec(argv[2]);
	if (argc >= 4)
		frc_dbg.dev = dec(argv[3]);
	if (argc >= 5)
		frc_dbg.chn = dec(argv[4]);
	if (argc >= 6)
		frc_dbg.pass = dec(argv[5]);
	if (argc >= 7)
		frc_dbg.port = dec(argv[6]);
	if (argc == 8)
		frc_dbg.dir = !strncmp(argv[7], "in", 2) ? 0 : !strncmp(argv[7], "out", 3) ? 1 : -1;
	if (!strncmp(argv[1], "off", 3)) {
		frc_dbg.on = false;
		h.print(h, "Switch disbable debug FRC\n");
	} else if (!strncmp(argv[1], "on", 2)) {
		frc_dbg.on = true;
		h.print(h, "Switch enable debug FRC, Modid:%d, Dev:%d, Chn:%d, Pass:%d, Port:%d, BufType:%d\n", frc_dbg.mod,
			frc_dbg.dev, frc_dbg.chn, frc_dbg.pass, frc_dbg.port, frc_dbg.dir);
	}
	return 0;
}

static int cmd_show_sram(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	return sram_debug(h);
}

static int cmd_show_threads(struct sys_dev *d, struct dbg h, u32 argc, char **argv)
{
	struct task_struct *p, *t;

	if (argc != 1) {
		h.print(h, "input parameters are wrong!\nShow thread info:echo show_threads > /proc/mi_modules/mi_sys/mi_sys0\n");
		return E_PARAM;
	}
	rcu_read_lock();
	for_each_process_thread(p, t) {
		pr_info("%-15.15s %c %5d %6d 0x%08lx\n", t->comm, task_state_to_char(t),
			task_pid_nr(t), task_pid_nr(rcu_dereference(t->real_parent)), (unsigned long)t->flags);
		mc_show_stack(t);
	}
	rcu_read_unlock();
	return 0;
}

static int cmd_depth(struct sys_dev *self, struct dbg h, u32 argc, char **argv)
{
	u32 v[8] = { 0x24 }, i;
	struct sys_dev *d;

	if (argc >= 8) {
		for (i = 1; i < 8; i++)
			v[i] = dec(argv[i]);
		d = dev_by_args(argv);
		if (d && v[3] < d->nchn && v[4] < d->npass && v[5] < d->chn[v[3]].cp[v[4]].nout) {
			struct sys_out *o = &d->chn[v[3]].cp[v[4]].out[v[5]];

			o->user_depth = v[6];
			o->quota = v[7];
			return 0;
		}
	}
	h.print(h, "input parameters are wrong!\narg[1] = %d ,arg[2] = %d , arg[3] = %d , arg[4] = %d , arg[5] = %d , arg[6] = %d , arg[7] = %d \nEx:echo set_ouputport_depth [Modid] [Devid] [Chnid] [Passid] [Portid] u32UserFrameDepth u32BufQueueDepth > /proc/mi_modules/mi_sys/mi_sys0 \n",
		v[1] & 0xff, v[2], v[3], v[4], v[5], v[6], v[7]);
	return E_PARAM;
}

/* set_thread_priority <mod> <dev> <prio>: a device's threads; with module 9 the thread of pid <dev> */
static int cmd_priority(struct sys_dev *self, struct dbg h, u32 argc, char **argv)
{
	u32 mod = 0x24, dev = 0, prio = 0, p;
	struct sys_dev *d;

	if (argc >= 4) {
		mod = dec(argv[1]) & 0xff;
		dev = dec(argv[2]);
		prio = dec(argv[3]);
		if (mod == MOD_SYS) {
			struct task_struct *t = NULL, *x, *y;

			rcu_read_lock();
			for_each_process_thread(x, y)
				if (task_pid_nr(y) == dev)
					t = y;
			if (t)
				get_task_struct(t);
			rcu_read_unlock();
			if (t) {
				set_priority(t, prio);
				put_task_struct(t);
			}
			return 0;
		}
		d = mod < MODULES ? dev_find(mod, dev) : NULL;
		if (d) {
			prio = min_t(u32, prio, 100);
			for (p = 0; p < d->npass; p++) {
				if (d->pass[p].main)
					set_priority(d->pass[p].main, prio);
				if (d->pass[p].async)
					set_priority(d->pass[p].async, prio);
			}
			return 0;
		}
	}
	h.print(h, "input parameters are wrong!\narg[1] = %d ,arg[2] = %d , arg[3] = %d \nEx :echo set_thread_priority [Modid] [Devid] [u32Priority] > /proc/mi_modules/mi_sys/mi_sys0 \n",
		mod, dev, prio);
	return E_PARAM;
}

/* debug_mmu addsize_before|addsize_after|delay_unmap <v>, debug_log <0|1> [..] [..] [modules a,b,c] */
static int cmd_debug_mmu(struct sys_dev *self, struct dbg h, u32 argc, char **argv)
{
	unsigned long v;

	if (argc < 3) {
		h.print(h, "input parameters are wrong!\nEx :echo debug_mmu [addsize_before] or [addsize_after] [size] > /proc/mi_modules/mi_sys/mi_sys0 \n");
		return E_PARAM;
	}
	v = simple_strtoul(argv[2], NULL, 0);
	if (strcmp(argv[1], "debug_log"))
		return mem_mmu_debug(argv[1], v) == E_PARAM ? 0 : 0;
	if (!v) {
		mem_mmu_log(0);
	} else if (argc < 6) {
		mem_mmu_log(~0ull);
	} else {
		char *p = argv[5], *t;
		u64 mask = 0;
		int i = 0;

		while (i < 16 && (t = strsep(&p, ","))) {
			unsigned long m = simple_strtoul(t, NULL, 0);

			pr_info("index: %d module_id :%lu\n", i++, m);
			if (m < MODULES)
				mask |= BIT_ULL(m);
		}
		mem_mmu_log(mask);
	}
	return 0;
}

/* debug_mem_peak <heap> <low> <high>: the heap's peaks counted again, printed once when they pass a mark */
static int cmd_mem_peak(struct sys_dev *self, struct dbg h, u32 argc, char **argv)
{
	if (argc < 4) {
		h.print(h, "input parameters are wrong!\nEx :echo debug_mem_peak [heap] [low] [high] > /proc/mi_modules/mi_sys/mi_sys0 \n");
		return E_PARAM;
	}
	mem_peak_rearm(argv[1], simple_strtoul(argv[2], NULL, 0), simple_strtoul(argv[3], NULL, 0));
	return 0;
}

bool sys_backtrace;

static int cmd_backtrace(struct sys_dev *self, struct dbg h, u32 argc, char **argv)
{
	if (argc != 2) {
		h.print(h, "input parameters are wrong!\nargc : %d\nEx :echo enable_backtrace 1 or 0 > /proc/mi_modules/mi_sys/mi_sys0 \n",
			argc);
		return E_PARAM;
	}
	sys_backtrace = dec(argv[1]) != 0;
	return 0;
}

/* set_inputport_pattern <mod> <dev> <chn> <pass> <port> <on>: the port repeats its last buffer */
static int cmd_pattern(struct sys_dev *self, struct dbg h, u32 argc, char **argv)
{
	u32 v[7] = { 0x24 }, i;
	struct sys_dev *d;
	struct sys_in *in;

	if (argc >= 7) {
		for (i = 1; i < 7; i++)
			v[i] = dec(argv[i]);
		d = dev_by_args(argv);
		in = d && v[3] < d->nchn && v[4] < d->npass ? in_port(d, v[3], v[4], v[5]) : NULL;
		if (in) {
			in->keep_last = v[6] & 0xff;
			return 0;
		}
	}
	h.print(h, "input parameters are wrong argc num =%d!\narg[1] = %d ,arg[2] = %d , arg[3] = %d ,arg[4] = %d,arg[5] = %d,arg[6] = %d \nEx :echo set_inputport_pattern [Modid] [Devid] [ChnId] [PassId] [InputPortId] [bEnable] > /proc/mi_modules/mi_sys/mi_sys0 \n",
		argc, v[1] & 0xff, v[2], v[3], v[4], v[5], v[6] & 0xff);
	return E_PARAM;
}

/* mi_sys0's own commands: the most arguments each takes, and what its help line says it takes */
static const struct { const char *name; u32 max; own_cmd_fn fn; const char *args; } self_cmds[] = {
	{ "debug_ring", 2, cmd_debug_ring, "1|0" },
	{ "debug_frc", 8, cmd_debug_frc, "on <mod> <dev> <chn> <pass> <port> in|out, or off" },
	{ "show_sram", 0, cmd_show_sram, "" },
	{ "show_threads", 1, cmd_show_threads, "" },
	{ "set_ouputport_depth", 8, cmd_depth, "<mod> <dev> <chn> <pass> <port> <user depth> <queue depth>" },
	{ "set_thread_priority", 4, cmd_priority, "<mod> <dev> <priority>" },
	{ "debug_mmu", 6, cmd_debug_mmu, "addsize_before|addsize_after|delay_unmap <value>, or debug_log 1|0 [<w> <w> <module ids a,b,...>]" },
	{ "debug_mem_peak", 4, cmd_mem_peak, "<heap> <low> <high>" },
	{ "enable_backtrace", 2, cmd_backtrace, "1|0" },
	{ "set_inputport_pattern", 7, cmd_pattern, "<mod> <dev> <chn> <pass> <port> 1|0" },
};

/* mi_sys0's help: its own commands after the ones every device has */
static int self_help(struct dbg h, u32 dev, void *usr)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(self_cmds); i++)
		pr_info("use     echo %s%s%s > /proc/mi_modules/mi_sys/mi_sys0\n", self_cmds[i].name,
			*self_cmds[i].args ? " " : "", self_cmds[i].args);
	return 0;
}

void sys_proc_self_commands(struct sys_dev *d)
{
	u32 i;

	d->dumps.dev = all_modules_show;
	d->dumps.help = self_help;
	for (i = 0; i < ARRAY_SIZE(self_cmds); i++)
		cmd_add(d, self_cmds[i].name, self_cmds[i].max, NULL, self_cmds[i].fn);
}

/* ======================================================================================================== */
/* a device's file and its commands, made and removed with the device                                       */
/* ======================================================================================================== */

int dev_proc_create(struct sys_dev *d, struct proc_dir_entry *dir)
{
	char name[32];

	cmd_add(d, "help", 0, NULL, cmd_help);
	cmd_add(d, "dump_buffer", 6, NULL, cmd_dump);
	cmd_add(d, "reset_counter", 3, NULL, cmd_reset);
	snprintf(name, sizeof(name), "mi_%s%u", mod_names[d->mod % MODULES], d->id);
	d->proc = proc_create_data(name, 0444, dir ? dir : sys_proc_root(), &devfile_ops, d);
	return d->proc ? 0 : E_FAILED;
}

void dev_proc_remove(struct sys_dev *d)
{
	struct dev_cmd *c, *n;

	if (d->proc)
		proc_remove(d->proc);
	dump_stop_dev(d);
	list_for_each_entry_safe(c, n, &d->cmds, node) {
		list_del(&c->node);
		kfree(c);
	}
}

int mi_sys_RegistCommand(const char *name, u32 max_args, cmd_fn fn, struct sys_dev *d)
{
	if (!d || d->magic != MAGIC_DEV || !name || !fn)
		return E_PARAM;
	return cmd_add(d, name, max_args, fn, NULL);
}
EXPORT_SYMBOL(mi_sys_RegistCommand);

/* ======================================================================================================== */
/* the core's views (ifaces §10.1)                                                                           */
/* ======================================================================================================== */

static struct proc_dir_entry *pe_global, *pe_bufq, *pe_log, *pe_graph, *pe_py, *pe_dump, *pe_protect, *pe_stat,
			     *pe_sigma;

static int global_show(struct seq_file *s, void *v)
{
	static const char *const slot[] = { "", "2", "3" };
	unsigned int i;

	seq_puts(s, "miu_and_lx_info:\n");
	seq_printf(s, "ARM_MIU0_BUS_BASE 0x%llx       ARM_MIU0_BASE_ADDR 0x%llx\n", 0x20000000ull, 0ull);
	seq_printf(s, "ARM_MIU1_BUS_BASE 0x%llx       ARM_MIU1_BASE_ADDR 0x%llx\n", 0x200000000ull, 0x80000000ull);
	seq_printf(s, "ARM_MIU2_BUS_BASE 0x%llx       ARM_MIU2_BASE_ADDR 0x%llx\n", ~0ull, ~0ull);
	for (i = 0; i < ARRAY_SIZE(slot); i++) {	/* three LX_MEM slots, each printed; ~0 for an unset slot */
		struct boot_area lx = { NULL, ~0ul, ~0ul };
		const char *pad = i ? "" : " ";

		boot_linux(i, &lx);
		seq_printf(s, "lx_mem%s_addr%s 0x%lx     lx_mem%s_size%s 0x%lx\n", slot[i], pad, (unsigned long)lx.start,
			   slot[i], pad, (unsigned long)lx.size);
	}
	miu_whitelists(s);
	seq_puts(s, "PAGE_OFFSET - the virtual address of the start of the kernel image\n");
	seq_puts(s, "TASK_SIZE - the maximum size of a user space task\n");
	seq_printf(s, "%15s%15s%15s%15s\n", "PAGE_OFFSET", "TASK_SIZE", "VMALLOC_START", "VMALLOC_END");
	seq_printf(s, "%15lx%15lx%15lx%15lx\n", PAGE_OFFSET, (unsigned long)TASK_SIZE, (unsigned long)VMALLOC_START,
		   (unsigned long)VMALLOC_END);
	seq_printf(s, "%s\n", sys_version);
	return 0;
}

static int global_open(struct inode *i, struct file *f)
{
	return single_open(f, global_show, NULL);
}

static const struct proc_ops global_ops = PROC_OPS(global_open, seq_read, NULL, seq_lseek, single_release);

static int bufq_show(struct seq_file *s, void *v)
{
	struct sys_dev *d;
	u32 c, p, k;

	down_read(&devs_lock);
	seq_puts(s, "dump Queues in input port only for enabled port:\n");
	seq_printf(s, "%8s%8s%7s%12s%12s%16s%16s%22s\n", "ModId", "DevId", "ChnId", "PassId", "InPortId",
		   "UsrInjectQ_cnt", "BindInQ_cnt", "InputPendingQueueSize");
	list_for_each_entry(d, &devs, node)
		for (c = 0; c < d->nchn; c++)
			for (p = 0; p < d->npass; p++)
				for (k = 0; k < d->chn[c].cp[p].nin; k++) {
					struct sys_in *in = &d->chn[c].cp[p].in[k];

					if (!in->on)
						continue;
					seq_printf(s, "%8d%8d", d->mod, d->id);
					seq_printf(s, "%7d%12d%12d", c, p, k);
					seq_printf(s, "%16d", atomic_read(&in->user_queued));
					seq_printf(s, "%16d", atomic_read(&in->bound_queued));
					seq_printf(s, "%22lld\n", in_pending(in));
				}
	seq_puts(s, "dump Queues in output port only for enabled port:\n");
	seq_printf(s, "%8s%8s%7s%12s%12s%20s%20s%17s%17s\n", "ModId", "DevId", "ChnId", "PassId", "OutPortId",
		   "DrvBkRefFifoQ_cnt", "DrvBkRefFifoQ_size", "UsrGetFifoQ_cnt", "UsrGetFifoQ_size");
	list_for_each_entry(d, &devs, node)
		for (c = 0; c < d->nchn; c++)
			for (p = 0; p < d->npass; p++)
				for (k = 0; k < d->chn[c].cp[p].nout; k++) {
					struct sys_out *o = &d->chn[c].cp[p].out[k];
					u32 nb, nf;
					u64 bb, bf;

					if (!o->on)
						continue;
					bb = out_bytes(o, &o->bkref, &nb);
					bf = out_bytes(o, &o->fifo, &nf);
					seq_printf(s, "%8d%8d", d->mod, d->id);
					seq_printf(s, "%7d%12d%12d", c, p, k);
					seq_printf(s, "%20d%20lld", nb, bb);
					seq_printf(s, "%17d%17lld\n", nf, bf);
				}
	up_read(&devs_lock);
	return 0;
}

static int bufq_open(struct inode *i, struct file *f)
{
	return single_open(f, bufq_show, NULL);
}

static ssize_t accept_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	return n;
}

static const struct proc_ops bufq_ops = PROC_OPS(bufq_open, seq_read, accept_write, seq_lseek, single_release);

static int graphc_show(struct seq_file *s, void *v)
{
	seq_printf(s, "dump bind %s\n", graph_dump_bind ? "on" : "off");
	return 0;
}

static int graphc_open(struct inode *i, struct file *f)
{
	return single_open(f, graphc_show, NULL);
}

static ssize_t graphc_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char buf[32];

	if (n >= sizeof(buf) || copy_from_user(buf, u, n))
		return -EINVAL;
	buf[n] = 0;
	if (!strcmp(buf, "dump bind on\n"))
		graph_dump_bind = true;
	else if (!strcmp(buf, "dump bind off\n"))
		graph_dump_bind = false;
	else
		return -EINVAL;
	return n;
}

static const struct proc_ops graphc_ops = PROC_OPS(graphc_open, seq_read, graphc_write, seq_lseek, single_release);

static int py_show(struct seq_file *s, void *v)
{
	return graph_dump_py(s);
}

static int py_open(struct inode *i, struct file *f)
{
	return single_open(f, py_show, NULL);
}

static const struct proc_ops py_ops = PROC_OPS(py_open, seq_read, NULL, seq_lseek, single_release);

static int stat_show(struct seq_file *s, void *v)
{
	struct dbg h = { to_seq, s };

	return mem_stat(h);
}

static int stat_open(struct inode *i, struct file *f)
{
	return single_open(f, stat_show, NULL);
}

static const struct proc_ops stat_ops = PROC_OPS(stat_open, seq_read, NULL, seq_lseek, single_release);

static int protect_show(struct seq_file *s, void *v)
{
	return miu_protect_status(s);
}

static int protect_open(struct inode *i, struct file *f)
{
	return single_open(f, protect_show, NULL);
}

static void protect_usage(const char *block_word)
{
	pr_info("\n====================================================================================\n");
	pr_info("Usage:  ------------------------------------------------------------------------------\n");
	pr_info("set_miu_block3_status miu_number %s ProtectId Start_address End_address 1/0-\n", block_word);
	pr_info("Parameters:\n");
	pr_info("miu_number:                0,1,2\n");
	pr_info("miu_block_id:                0,1,2\n");
	pr_info("ProtectId :                You can check in mhal_miu.c in kernel\n");
	pr_info("Start_address~End_address: The area you want to protect(Add MIU_BUS_BASE)\n");
	pr_info("\n=======================================================================\n");
}

/* set_miu_block3_status <miu> <block> <ids a,b,c> <start> <end> <1|0>: a protect block set or cleared */
static ssize_t protect_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	char buf[0x96] = "", *p = buf, *argv[7] = { };
	size_t len = min_t(size_t, n, 0x95);
	int i, r;

	if (!miu_protect_enabled())
		return 0;
	if (copy_from_user(buf, u, len))
		return -EFAULT;
	if (n < 2) {
		protect_usage("miu_block_id");
		return -EFAULT;
	}
	for (i = 0; i < 7 && (argv[i] = strsep(&p, " ")); i++)
		;
	if (strcmp(argv[0], "set_miu_block3_status")) {
		protect_usage("Block_id");
		return len;
	}
	if (!argv[6]) {
		pr_info("Too few arguments!!!\n");
		return len;
	}
	r = miu_protect_add(simple_strtoul(argv[1], NULL, 0), simple_strtoul(argv[2], NULL, 0), argv[3],
			    simple_strtoul(argv[4], NULL, 0), simple_strtoul(argv[5], NULL, 0),
			    simple_strtoul(argv[6], NULL, 0));
	if (!r)
		pr_info("\nSet miu Success!!!\n");
	else
		pr_info("\nSet miu Fail!!! ret =:%d\n", r);
	return len;
}

static const struct proc_ops protect_ops = PROC_OPS(protect_open, seq_read, protect_write, seq_lseek, single_release);

extern const struct proc_ops log_info_ops;

int proc_init(void)
{
	struct proc_dir_entry *top = sys_proc_root();

	pe_sigma = proc_mkdir("Sigmastar", NULL);
	pe_global = proc_create("mi_global_info", 0444, top, &global_ops);
	pe_bufq = proc_create("mi_bufqueue_status", 0666, top, &bufq_ops);
	pe_log = proc_create("mi_log_info", 0666, top, &log_info_ops);
	pe_graph = proc_create("mi_graph_contrl", 0666, top, &graphc_ops);
	pe_py = proc_create("mi_infer_graph.py", 0444, top, &py_ops);
	pe_dump = proc_create("mi_dump_buffer_delay_worker", 0444, top, &jobs_ops);
	pe_protect = proc_create("miu_protect", 0444, mma_proc_dir(), &protect_ops);
	pe_stat = proc_create("mem_stat", 0444, mma_proc_dir(), &stat_ops);
	return 0;
}

void proc_exit(void)
{
	proc_remove(pe_stat);
	proc_remove(pe_protect);
	proc_remove(pe_dump);
	proc_remove(pe_py);
	proc_remove(pe_graph);
	proc_remove(pe_log);
	proc_remove(pe_bufq);
	proc_remove(pe_global);
	proc_remove(pe_sigma);
}
