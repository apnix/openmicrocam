// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_shadow: our bridge that lets a user-space process act as an MI module, in place of the vendor's
 * mi_shadow.ko on the YIZHAN 4K camera (SigmaStar SSC8836 / Mercury6). The vendor's module:
 * docs/firmware/components/mi_vdisp-mi_shadow.md §6, §7 («spec»).
 *
 * Interface: the vendor one. `/dev/mi_shadow` takes the same 14 ioctls in the MI wrapper with the same payloads and
 * MI codes (spec §6.2), so libmi_shadow and any program written for it work unchanged. A process registers an mi_sys
 * device of any module id; each mi_sys callback of that device (a bind or unbind, a proc view or command) becomes an
 * event the process collects with a blocking call and answers; each channel's input and output port has two buffer
 * places the process fills and empties, the buffers mapped into it.
 *
 * Not carried over: the debug_level / debug_file / debug_func files and the log lines they gate (as the other
 * modules of ours).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/fcntl.h>
#include <linux/idr.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/proc_fs.h>
#include <linux/kref.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mi_sys (mi_sys-1-engine.md §2–§4, mi_sys-2-interfaces.md §6.1) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg { dbg_print print; void *file; };
#define P(...) h.print(h, __VA_ARGS__)
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct port5 { u32 mod, dev, chn, pass, port; };
struct bind_caps { u32 lcm[3], types, lowest; };
typedef int (*bind_fn)(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr);
typedef int (*unbind_fn)(void *mdev, struct port5 *self, struct port5 *peer, void *usr);

struct pass {				/* 0x98 bytes */
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	void *in_meta;
	int (*in_enqueue)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	void *out_meta;
	int (*out_enqueue)(void *cmdq, u32 *task, void *usr);
	int (*out_barrier)(void *cmdq, u32 *task, void *usr);
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_poll)(void *cmdq, u32 *cfg, u32 one, void *usr);
	void *own_thread, *reject_cmdq, *barrier_bypass, *rsv3c;
	int (*in_caps)(void *mdev, struct port5 *self, struct port5 *peer, struct bind_caps *c, void *usr);
	int (*out_caps)(void *mdev, struct port5 *self, struct port5 *peer, struct bind_caps *c, void *usr);
	bind_fn bind_in, bind_in_after;
	unbind_fn unbind_in, unbind_in_after;
	bind_fn bind_out, bind_out_after;
	unbind_fn unbind_out, unbind_out_after;
	void *released, *in_ports, *out_ports, *inner_in, *inner_out;
	int (*reorder)(void *usr);
	void *in_rate, *out_rate, *self_barrier;
	s32 tasks;
	u16 rsv90, out_timeout;
	void *reset;
};
struct dev_info {			/* 0x298 bytes */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *in_pass, *out_pass, *sram, *sram_preempt, *sram_move;
	struct pass pass[4];
};
struct ext_conf { u16 stride_align, luma_align, chroma_align; u8 flag, rsv; };
#define BUFINFO_SIZE	0x108
#define BUFCONF_SIZE	0x78
enum { BUF_RAW = 0, BUF_FRAME = 1 };

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_SetInputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *e);
int mi_sys_SetOutputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *e);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_MmapBufToMultiUserVirAddr(void *h, void *buf, s32 *token, u32 a4, u8 flush);
void *mi_sys_UnmapBufToMultiUserVirAddr(void *h, s32 token, void **buf, u32 a4);

/* ---- the user ABI (spec §6.2, §7) ---- */
#define E(x)		((int)(0xA0142000u | (x)))
#define E_BUSY		E(0x12)
#define E_AGAIN		E(0x1C)
#define E_FAILED	E(0x1F)
#define WAIT_TIMEOUT	0x14		/* WaitCallBack: no event within the time asked */
#define DUMP_SIZE	0x8000
#define SLOTS		2
#define IN_HANDLES	0x40, 0x400
#define OUT_HANDLES	0x400, 0x800

enum { EV_BIND_IN, EV_BIND_OUT, EV_UNBIND_IN, EV_UNBIND_OUT, EV_DUMP_DEV = 5, EV_DUMP_CHN, EV_DUMP_IN, EV_DUMP_OUT,
	EV_HELP, EV_CMD = 0x0b, EV_EXIT = 0x13 };

/* a place's states (spec §7.3) */
enum { S_MIN, S_UNCONFIG, S_CONFIGED, S_PREPARED, S_USING, S_DONE, S_RETRY, S_POLLING, S_MAX };
static const char *const s_names[] = { "min", "unconfig", "configed", "prepared", "using", "done", "retry", "polling",
				       "max" };

struct slot {
	u32 status;
	u32 order;			/* the queue's order: the lowest is looked at first */
	u8 conf[BUFCONF_SIZE];
	void *buf;			/* mi_sys's MI_SYS_BufInfo_t */
	s32 handle;			/* the user's buffer handle while in use */
};
struct queue { bool on; u32 next; struct slot s[SLOTS]; };
struct chn { bool on; struct queue in, out; };

struct sdev {
	struct list_head node;
	struct kref ref;		/* the list's, and each caller's while it uses the device */
	u32 trace, trace_level;
	u32 mod, dev, nin, nout, nchn;
	void *sys;
	wait_queue_head_t ev_wq, res_wq, in_wq;
	s32 result;
	bool pending, ready, input;
	char *dump;
	u32 type;
	u32 a[4], b[4];
	u8 argc;
	char **argv;
	struct chn *chns;
};

/* a buffer mapped into a process, by its handle */
struct mapped { struct sdev *d; s32 token; };

static struct {
	bool on;
	struct list_head devs;
	struct rw_semaphore devs_lock;
	struct idr handles;
	struct mutex slots;		/* every place's state */
} mgr;
static DEFINE_MUTEX(api);
static struct proc_dir_entry *shadow_dir;

/* ---- places (spec §7.3) ---- */

static bool may_go(u32 from, u32 to)
{
	switch (to) {
	case S_UNCONFIG: return from == S_DONE || from == S_RETRY;
	case S_CONFIGED: return from == S_UNCONFIG;
	case S_PREPARED: return from == S_CONFIGED || from == S_POLLING;
	case S_USING: return from == S_PREPARED;
	case S_DONE: return from == S_PREPARED || from == S_USING;
	case S_RETRY: return from == S_USING;
	case S_POLLING: return from == S_CONFIGED;
	}
	return false;
}

/* a place goes to state `to`, when the state machine lets it, and to the queue's end (staying in its state too) */
static int move(struct queue *q, struct slot *s, u32 to)
{
	if (s->status != to && !may_go(s->status, to)) {
		pr_err("shadow: a place cannot go from %s to %s\n", s_names[s->status], s_names[to]);
		return E_FAILED;
	}
	s->status = to;
	s->order = ++q->next;
	return 0;
}

/* an unconfigured place asked for: an output's request goes with it */
static int configure(struct queue *q, struct slot *s, const void *conf)
{
	bool was = s->status == S_CONFIGED;
	int r = move(q, s, S_CONFIGED);

	if (!r && !was && conf)
		memcpy(s->conf, conf, sizeof(s->conf));
	return r;
}

/* mi_sys gave the place its buffer */
static int prepare(struct queue *q, struct slot *s, void *buf)
{
	bool was = s->status == S_PREPARED;
	int r = move(q, s, S_PREPARED);

	if (!r && !was)
		s->buf = buf;
	return r;
}

static void empty(struct slot *s)
{
	s->status = S_UNCONFIG;
	memset(s->conf, 0, sizeof(s->conf));
	s->buf = NULL;
}

/* mi_sys took the buffer back: the place is free again, at the queue's end */
static void release(struct queue *q, struct slot *s)
{
	empty(s);
	s->order = ++q->next;
}

/* the first place, in the queue's order, in one of the given states (a bit mask of them) */
static struct slot *find(struct queue *q, u32 states)
{
	struct slot *best = NULL;
	int i;

	for (i = 0; i < SLOTS; i++)
		if ((states & BIT(q->s[i].status)) && (!best || q->s[i].order < best->order))
			best = &q->s[i];
	return best;
}

static struct slot *holding(struct queue *q, void *buf)
{
	int i;

	for (i = 0; i < SLOTS; i++)
		if (q->s[i].buf == buf && buf)
			return &q->s[i];
	return NULL;
}

static void queue_init(struct queue *q)
{
	int i;

	memset(q, 0, sizeof(*q));
	for (i = 0; i < SLOTS; i++) {
		q->s[i].status = S_UNCONFIG;
		q->s[i].order = ++q->next;
	}
	q->on = true;
}

static void unmap_handle(struct sdev *d, s32 handle)
{
	struct mapped *m = idr_find(&mgr.handles, handle);
	void *buf;

	if (!m)
		return;
	idr_remove(&mgr.handles, handle);
	mi_sys_UnmapBufToMultiUserVirAddr(d->sys, m->token, &buf, 1);
	kfree(m);
}

/* a place in use is given back: its mapping and handle go */
static void unuse(struct sdev *d, struct slot *s)
{
	if (s->status == S_USING && s->handle) {
		unmap_handle(d, s->handle);
		s->handle = 0;
	}
}

/* every place back to unconfig; what mi_sys still has goes through «done» first: 0 only when all are unconfig */
static int queue_reset(struct sdev *d, struct queue *q)
{
	bool clean = true;
	int i;

	for (i = 0; i < SLOTS; i++) {
		struct slot *s = &q->s[i];

		unuse(d, s);
		switch (s->status) {
		case S_PREPARED: case S_USING: case S_DONE: case S_RETRY:
			s->status = S_DONE;
			break;
		default:
			empty(s);
		}
		clean &= s->status == S_UNCONFIG;
	}
	return clean ? 0 : E_BUSY;
}

static void queue_deinit(struct sdev *d, struct queue *q)
{
	int i;

	for (i = 0; i < SLOTS; i++)
		unuse(d, &q->s[i]);
	q->on = false;
}

/* ---- events (spec §7.2) ---- */

static void port4(u32 *to, struct port5 *p)
{
	if (p) {
		to[0] = p->mod;
		to[1] = p->dev;
		to[2] = p->chn;
		to[3] = p->port;
	} else {
		memset(to, 0, 16);
	}
}

/* an mi_sys callback becomes the process's event; the process's answer is the callback's */
static int raise(struct sdev *d, u32 type, struct port5 *a, struct port5 *b, u8 argc, char **argv)
{
	d->type = type;
	d->result = E_FAILED;
	port4(d->a, a);
	port4(d->b, b);
	if (argv) {
		d->argc = argc;
		d->argv = argv;
	}
	d->pending = true;
	wake_up_interruptible(&d->ev_wq);
	if (type == EV_EXIT) {
		d->result = 0;
		return 0;
	}
	if (!wait_event_timeout(d->res_wq, d->ready, 10))
		pr_info("shadow: device %u: no answer to event %u\n", d->dev, type);
	d->ready = false;
	return d->result;
}

static void exit_events(struct sdev *d)
{
	d->type = EV_EXIT;
	d->pending = true;
	wake_up_interruptible(&d->ev_wq);
	wake_up(&d->res_wq);
}

static int bind_in(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr)
{
	return raise(usr, EV_BIND_IN, self, peer, 0, NULL);
}

static int bind_out(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr)
{
	return raise(usr, EV_BIND_OUT, self, peer, 0, NULL);
}

static int unbind_in(void *mdev, struct port5 *self, struct port5 *peer, void *usr)
{
	return raise(usr, EV_UNBIND_IN, self, peer, 0, NULL);
}

static int unbind_out(void *mdev, struct port5 *self, struct port5 *peer, void *usr)
{
	return raise(usr, EV_UNBIND_OUT, self, peer, 0, NULL);
}

static int caps(void *mdev, struct port5 *self, struct port5 *peer, struct bind_caps *c, void *usr)
{
	c->types = 0x15;	/* frame, realtime, ring */
	return 0;
}

static int reorder(void *usr)
{
	return 1;
}

/* the proc views: the process writes the device's view into the dump buffer before it answers */
static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	struct sdev *d = usr;
	char *p, *e;

	raise(d, EV_DUMP_DEV, NULL, NULL, 0, NULL);
	d->dump[DUMP_SIZE - 1] = 0;
	for (p = d->dump; *p; p = e) {
		e = strchrnul(p, '\n');
		if (*e)
			e++;
		P("%.*s", (int)(e - p), p);
	}
	return 0;
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	return raise(usr, EV_DUMP_CHN, NULL, NULL, 0, NULL), 0;
}

static int dump_in(struct dbg h, u32 dev, void *usr)
{
	return raise(usr, EV_DUMP_IN, NULL, NULL, 0, NULL), 0;
}

static int dump_out(struct dbg h, u32 dev, void *usr)
{
	return raise(usr, EV_DUMP_OUT, NULL, NULL, 0, NULL), 0;
}

/* help goes to the kernel log, line by line (lines end at a newline or 0xff, at most 255 characters) */
static int dump_help(struct dbg h, u32 dev, void *usr)
{
	struct sdev *d = usr;
	char line[256];
	u32 i = 0, n = 0;

	raise(d, EV_HELP, NULL, NULL, 0, NULL);
	for (i = 0; i < DUMP_SIZE && d->dump[i]; i++) {
		char c = d->dump[i];

		if (c != '\n' && c != (char)0xff && n < sizeof(line) - 1) {
			line[n++] = c;
			continue;
		}
		line[n] = 0;
		pr_info("%s\n", line);
		n = 0;
		if (c != '\n' && c != (char)0xff)
			line[n++] = c;
	}
	if (n) {
		line[n] = 0;
		pr_info("%s\n", line);
	}
	return 0;
}

static struct dumps shadow_dumps = {
	.dev = dump_dev, .chn = dump_chn, .in_port = dump_in, .out_port = dump_out, .help = dump_help,
};

/* trace <level> [<flag>]: kept here; level 7 lists every enabled channel's places (spec §7.6) */
static int cmd_trace(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct sdev *d = usr;
	unsigned long level = 8, flag = 2;
	u32 c, i, k;

	if (argc > 1 && kstrtoul(argv[1], 0, &level))
		level = 8;
	if (argc > 2 && kstrtoul(argv[2], 0, &flag))
		flag = 2;
	if (level < 8)
		d->trace_level = level;
	if (flag < 2)
		d->trace = flag;
	if (level != 7)
		return 0;
	P("--------------------- %s %d dump stl -----------------------\n", "shadow", d->dev);
	mutex_lock(&mgr.slots);
	for (c = 0; c < d->nchn; c++) {
		if (!d->chns[c].on)
			continue;
		P("Channel[%d] Queue List >>>>\n", c);
		P(" %6s %5s %5s %8s %8s %6s\n", "Queue", "ChnId", "index", "status", "bufinfo", "inlist");
		for (k = 0; k < 2; k++) {
			struct queue *q = k ? &d->chns[c].out : &d->chns[c].in;

			for (i = 0; i < SLOTS; i++)
				P(" %6s %5d %5d %8s %8p %6s\n", k ? "Output" : "Input", c, i, s_names[q->s[i].status],
				  q->s[i].buf, q->s[i].status != S_MIN ? "yes" : "no");
		}
	}
	mutex_unlock(&mgr.slots);
	P("--------------------- %s %d dump end -----------------------\n", "shadow", d->dev);
	return 0;
}

/* the other commands are the registering process's: forwarded as events 0x0b–0x11 */
#define FORWARD(name, n) \
static int cmd_##name(struct dbg h, u32 dev, u32 argc, char **argv, void *usr) \
{ \
	return raise(usr, EV_CMD + (n), NULL, NULL, argc, argv), 0; \
}
FORWARD(log_level, 0)
FORWARD(sem_check, 1)
FORWARD(auto_check, 2)
FORWARD(en_workmode, 3)
FORWARD(en_chn, 4)
FORWARD(dump_all, 5)
FORWARD(dump_image, 6)

/* ---- the pass (spec §7.4) ---- */

static struct chn *chn_of(struct sdev *d, u32 chn)
{
	return chn < d->nchn ? &d->chns[chn] : NULL;
}

static void *in_buf(u32 *task)
{
	return (void *)task[3];
}

static void *out_buf(u32 *task)
{
	return (void *)task[0x34 / 4];
}

static int on_pre(void *cmdq, u32 *task, u8 *meta, void *usr)
{
	struct chn *c = chn_of(usr, task[0]);
	int r;

	if (!c || !c->on)
		return 2;
	mutex_lock(&mgr.slots);
	r = find(&c->in, BIT(S_CONFIGED)) ? 0 : 1;
	mutex_unlock(&mgr.slots);
	if (!r)
		meta[4] = 0;	/* no output buffer wanted */
	return r;
}

static int in_enqueue(void *cmdq, u32 *task, u32 *out, void *usr)
{
	struct sdev *d = usr;
	struct chn *c = chn_of(d, task[0]);
	struct slot *s;
	int r = 2;

	if (!in_buf(task) || !c)
		return 3;
	mutex_lock(&mgr.slots);
	s = find(&c->in, BIT(S_CONFIGED));
	if (s && !prepare(&c->in, s, in_buf(task))) {
		d->input = true;
		wake_up_interruptible(&d->in_wq);
		r = 0;
	}
	mutex_unlock(&mgr.slots);
	return r;
}

static int zero(void)
{
	return 0;
}

static int in_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct chn *c = chn_of(usr, task[0]);
	struct slot *s;
	int r = 0;

	if (!c)
		return 0;
	mutex_lock(&mgr.slots);
	s = holding(&c->in, in_buf(task));
	if (s)
		r = s->status == S_DONE ? 1 : s->status == S_RETRY ? 2 : 0;
	mutex_unlock(&mgr.slots);
	return r;
}

static int in_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct chn *c = chn_of(usr, task[0]);
	struct slot *s;
	int r = 3;

	if (!c)
		return 3;
	mutex_lock(&mgr.slots);
	s = holding(&c->in, in_buf(task));
	if (s) {
		r = s->status == S_DONE ? 1 : s->status == S_RETRY ? 2 : 3;
		release(&c->in, s);
	}
	mutex_unlock(&mgr.slots);
	return r;
}

static int out_poll(void *cmdq, u32 *cfg, u32 one, void *usr)
{
	struct chn *c = chn_of(usr, cfg[0]);
	struct slot *s;
	int r = E_AGAIN;

	if (!c || !c->on)
		return E_AGAIN;
	mutex_lock(&mgr.slots);
	s = find(&c->out, BIT(S_POLLING));
	if (!s)
		s = find(&c->out, BIT(S_CONFIGED));
	if (s) {
		memcpy((u8 *)cfg + 0x18, s->conf, BUFCONF_SIZE);
		((u8 *)cfg)[4] = 1;
		move(&c->out, s, S_POLLING);
		r = 0;
	}
	mutex_unlock(&mgr.slots);
	return r;
}

/* the size a RAW request asks for must be the buffer's; a FRAME request takes a frame of the width and height it
 * asks for */
static bool size_fits(const u8 *conf, const u8 *buf)
{
	u32 ckind = *(u32 *)conf, bkind = *(u32 *)(buf + 0x10);
	u32 size = bkind == BUF_RAW ? *(u32 *)(buf + 0x30) : *(u32 *)(buf + 0x6c);

	if (bkind != BUF_RAW && bkind != BUF_FRAME)
		return true;
	if (ckind == BUF_RAW)
		return size == *(u32 *)(conf + 0x18);
	if (ckind == BUF_FRAME)
		return bkind == BUF_FRAME && *(u32 *)(buf + 0x38) == *(u32 *)(conf + 0x18);
	return false;
}

static int out_enqueue(void *cmdq, u32 *task, void *usr)
{
	struct chn *c = chn_of(usr, task[0]);
	struct slot *s;
	int r = 2;

	if (!c || !c->on)
		return 3;
	mutex_lock(&mgr.slots);
	s = find(&c->out, BIT(S_POLLING));
	if (s) {
		if (!out_buf(task) || !size_fits(s->conf, out_buf(task))) {
			if (out_buf(task))
				pr_info("shadow: channel %u: the buffer is not the size asked for, the request dropped\n",
					task[0]);
			release(&c->out, s);
			r = 3;
		} else {
			prepare(&c->out, s, out_buf(task));
			r = 0;
		}
	}
	mutex_unlock(&mgr.slots);
	return r;
}

static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct chn *c = chn_of(usr, task[0]);
	struct slot *s;
	int r = 0;

	if (!c)
		return 0;
	mutex_lock(&mgr.slots);
	s = holding(&c->out, out_buf(task));
	if (s)
		r = s->status == S_DONE ? 1 : s->status == S_RETRY ? 3 : 0;
	mutex_unlock(&mgr.slots);
	return r;
}

static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct chn *c = chn_of(usr, task[0]);
	struct slot *s;
	int r = 3;

	if (!c)
		return 3;
	mutex_lock(&mgr.slots);
	s = holding(&c->out, out_buf(task));
	if (s) {
		r = s->status == S_DONE ? 1 : 3;
		release(&c->out, s);
	}
	mutex_unlock(&mgr.slots);
	return r;
}

static const struct pass shadow_pass = {
	.in_pre = on_pre,
	.in_enqueue = in_enqueue,
	.in_barrier = (void *)zero,
	.out_enqueue = out_enqueue,
	.out_barrier = (void *)zero,
	.in_check = in_check,
	.in_dequeue = in_dequeue,
	.out_check = out_check,
	.out_dequeue = out_dequeue,
	.out_poll = out_poll,
	.in_caps = caps,
	.out_caps = caps,
	.bind_in = bind_in,
	.unbind_in = unbind_in,
	.bind_out = bind_out,
	.unbind_out = unbind_out,
	.reorder = reorder,
	.tasks = 2,
};

/* ---- devices (spec §7.1) ---- */

static struct sdev *dev_by_handle(u32 h)
{
	struct sdev *d;

	list_for_each_entry(d, &mgr.devs, node)
		if ((u32)(uintptr_t)d->sys == h)
			return d;
	return NULL;
}

static void dev_release(struct kref *ref)
{
	struct sdev *d = container_of(ref, struct sdev, ref);

	kfree(d->chns);
	vfree(d->dump);
	kfree(d);
}

/* the device by its handle, held: a caller that sleeps on it keeps it after another process took it down */
static struct sdev *dev_get(u32 h)
{
	struct sdev *d;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(h);
	if (d)
		kref_get(&d->ref);
	up_read(&mgr.devs_lock);
	return d;
}

static void dev_put(struct sdev *d)
{
	kref_put(&d->ref, dev_release);
}

/* off the list already: its places, channels and mi_sys device go, the memory with the last reference */
static void dev_teardown(struct sdev *d)
{
	u32 c;

	exit_events(d);
	for (c = 0; c < d->nchn; c++) {
		mutex_lock(&mgr.slots);
		queue_deinit(d, &d->chns[c].in);
		queue_deinit(d, &d->chns[c].out);
		mutex_unlock(&mgr.slots);
		if (d->chns[c].on)
			mi_sys_DisableChannel(d->sys, c);
	}
	if (d->sys)
		mi_sys_UnRegisterDev(d->sys);
	dev_put(d);
}

/* payload: module id, device id, input ports, output ports, channels; the handle back at +0x14 */
static int sh_register(u32 *k)
{
	struct dev_info info = { .mod = k[0], .dev = k[1], .in_ports = k[2], .out_ports = k[3], .chns = k[4],
				 .passes = 1 };
	struct sdev *d;
	u32 c;

	if (!mgr.on)
		return E_FAILED;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return E_FAILED;
	kref_init(&d->ref);
	d->chns = kcalloc(k[4] ? k[4] : 1, sizeof(*d->chns), GFP_KERNEL);
	d->dump = vzalloc(DUMP_SIZE);
	if (!d->chns || !d->dump) {
		kfree(d->chns);
		vfree(d->dump);
		kfree(d);
		return E_FAILED;
	}
	d->mod = k[0];
	d->dev = k[1];
	d->nin = k[2];
	d->nout = k[3];
	d->nchn = k[4];
	init_waitqueue_head(&d->ev_wq);
	init_waitqueue_head(&d->res_wq);
	init_waitqueue_head(&d->in_wq);
	for (c = 0; c < d->nchn; c++) {
		queue_init(&d->chns[c].in);
		queue_init(&d->chns[c].out);
	}
	info.pass[0] = shadow_pass;
	down_write(&mgr.devs_lock);
	d->sys = mi_sys_RegisterDev(&info, d, &shadow_dumps, shadow_dir);
	if (!d->sys) {
		up_write(&mgr.devs_lock);
		dev_put(d);
		return E_FAILED;
	}
	mi_sys_RegistCommand("trace", 2, cmd_trace, d->sys);
	mi_sys_RegistCommand("log_level", 2, cmd_log_level, d->sys);
	mi_sys_RegistCommand("sem_check", 2, cmd_sem_check, d->sys);
	mi_sys_RegistCommand("auto_check", 2, cmd_auto_check, d->sys);
	mi_sys_RegistCommand("en_workmode", 3, cmd_en_workmode, d->sys);
	mi_sys_RegistCommand("en_chn", 3, cmd_en_chn, d->sys);
	mi_sys_RegistCommand("dump_all", 2, cmd_dump_all, d->sys);
	mi_sys_RegistCommand("dump_image", 4, cmd_dump_image, d->sys);
	list_add_tail(&d->node, &mgr.devs);
	up_write(&mgr.devs_lock);
	k[5] = (u32)(uintptr_t)d->sys;
	return 0;
}

static int sh_unregister(u32 h)
{
	struct sdev *d;

	down_write(&mgr.devs_lock);
	d = dev_by_handle(h);
	if (d)
		list_del(&d->node);
	up_write(&mgr.devs_lock);
	if (!d)
		return E_FAILED;
	dev_teardown(d);
	return 0;
}

/* ---- the calls on buffers ---- */

/* the process gets a prepared buffer of a port, mapped into it; without one, a free place asks mi_sys for one */
static int get_buf(u32 *k, bool input)
{
	u8 *p = (u8 *)k;
	struct sdev *d;
	struct chn *c;
	struct queue *q;
	struct slot *s;
	struct mapped *m;
	s32 token = 0;
	int r = E_AGAIN, id;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(k[0]);
	c = d ? chn_of(d, k[1]) : NULL;
	if (!c || (input && !c->on)) {
		up_read(&mgr.devs_lock);
		return E_FAILED;
	}
	q = input ? &c->in : &c->out;
	mutex_lock(&mgr.slots);
	s = find(q, BIT(S_PREPARED));
	if (!s) {
		if (!find(q, BIT(S_CONFIGED) | BIT(S_POLLING))) {
			s = find(q, BIT(S_UNCONFIG));
			if (s)
				configure(q, s, input ? NULL : p + 0x120);
		}
		mutex_unlock(&mgr.slots);
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
		up_read(&mgr.devs_lock);
		return E_AGAIN;
	}
	r = E_FAILED;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (m && !mi_sys_MmapBufToMultiUserVirAddr(d->sys, s->buf, &token, 1, 1)) {
		m->d = d;
		m->token = token;
		id = input ? idr_alloc(&mgr.handles, m, IN_HANDLES, GFP_KERNEL) :
			     idr_alloc(&mgr.handles, m, OUT_HANDLES, GFP_KERNEL);
		if (id >= 0) {
			memcpy(p + 0x10, s->buf, BUFINFO_SIZE);
			k[0x118 / 4] = id;
			s->handle = id;
			move(q, s, S_USING);
			m = NULL;
			r = 0;
		} else {
			void *b;

			mi_sys_UnmapBufToMultiUserVirAddr(d->sys, token, &b, 1);
		}
	}
	if (r)
		move(q, s, S_DONE);
	mutex_unlock(&mgr.slots);
	kfree(m);
	up_read(&mgr.devs_lock);
	return r;
}

/* the process is through with a buffer: done, or back to mi_sys unused (retry) */
static int done_buf(u32 h, s32 handle, u32 to)
{
	struct sdev *d;
	struct mapped *m;
	void *buf = NULL;
	struct slot *s = NULL;
	u32 c;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(h);
	mutex_lock(&mgr.slots);
	m = idr_find(&mgr.handles, handle);
	if (!d || !m) {
		mutex_unlock(&mgr.slots);
		up_read(&mgr.devs_lock);
		pr_info("shadow: buffer %d is no longer the process's: its channel or port was switched off\n", handle);
		return 0;
	}
	idr_remove(&mgr.handles, handle);
	mi_sys_UnmapBufToMultiUserVirAddr(m->d->sys, m->token, &buf, 1);
	kfree(m);
	for (c = 0; c < d->nchn && !s; c++) {
		s = holding(&d->chns[c].out, buf);
		if (s) {
			s->handle = 0;
			move(&d->chns[c].out, s, to);
			break;
		}
		s = holding(&d->chns[c].in, buf);
		if (s) {
			s->handle = 0;
			move(&d->chns[c].in, s, to);
		}
	}
	mutex_unlock(&mgr.slots);
	mi_sys_NotifyWakeupISREvent(d->sys, 0);
	up_read(&mgr.devs_lock);
	return 0;
}

static bool input_ready(struct sdev *d)
{
	bool any = false;
	u32 c;

	mutex_lock(&mgr.slots);
	for (c = 0; c < d->nchn && !any; c++)
		any = d->chns[c].on && find(&d->chns[c].in, BIT(S_PREPARED));
	mutex_unlock(&mgr.slots);
	return any;
}

/* 0 when an input task is there, E_AGAIN when none came within `ms` */
static int wait_input(u32 h, u32 ms)
{
	struct sdev *d = dev_get(h);
	int r = 0;

	if (!d)
		return E_FAILED;
	if (!input_ready(d) &&
	    wait_event_interruptible_timeout(d->in_wq, d->input || input_ready(d), msecs_to_jiffies(ms)) <= 0 &&
	    !d->input && !input_ready(d))
		r = E_AGAIN;
	d->input = false;
	dev_put(d);
	return r;
}

/* payload: handle, 0, type, port A, port B, argc, eight user pointers for the command's words, the time-out in ms */
static int wait_event_call(u32 *k)
{
	u8 *p = (u8 *)k;
	struct sdev *d;
	int r = 0;
	u32 i;

	if (!mgr.on)
		return E_FAILED;
	d = dev_get(k[0]);
	if (!d) {
		k[2] = EV_EXIT;
		return E_FAILED;
	}
	if (!d->pending && wait_event_interruptible_timeout(d->ev_wq, d->pending, msecs_to_jiffies(k[0x80 / 4])) <= 0 &&
	    !d->pending) {
		dev_put(d);
		return WAIT_TIMEOUT;
	}
	if (d->type == EV_EXIT) {
		k[2] = EV_EXIT;
		dev_put(d);
		return 0;
	}
	d->pending = false;
	k[2] = d->type;
	if (d->type <= EV_UNBIND_OUT) {
		memcpy(k + 3, d->a, 16);
		memcpy(k + 7, d->b, 16);
	} else if (d->type >= 10 && d->type <= 0x11 && d->argv) {
		p[0x2c] = d->argc;
		for (i = 0; i < d->argc && i < 8; i++) {
			void __user *to = (void __user *)(uintptr_t)k[0x30 / 4 + i];

			if (to && d->argv[i] && copy_to_user(to, d->argv[i], strlen(d->argv[i])))
				r = -EFAULT;
		}
	}
	dev_put(d);
	return r;
}

static int set_result(u32 h, s32 r)
{
	struct sdev *d;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(h);
	if (d) {
		d->result = r;
		d->ready = true;
		wake_up(&d->res_wq);
	}
	up_read(&mgr.devs_lock);
	return d ? 0 : E_FAILED;
}

/* the places of a channel's ports reset; true when mi_sys has every buffer back, else it is woken to give them */
static bool places_back(struct sdev *d, struct queue *in, struct queue *out)
{
	int busy_in = 0, busy_out = 0;
	bool back;

	mutex_lock(&mgr.slots);
	if (in)
		busy_in = queue_reset(d, in);
	if (out)
		busy_out = queue_reset(d, out);
	mutex_unlock(&mgr.slots);
	back = !busy_in && !busy_out;
	if (!back)
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	return back;
}

/*
 * payload: handle, channel, port, enable, whole channel, input port (else output). Switched off only with its
 * buffers back: E_BUSY until then, the caller asks again.
 */
static int set_status_call(u32 *k)
{
	u8 *p = (u8 *)k;
	u32 chn = k[1], port = k[2];
	bool on = p[0xc], whole = p[0xd], input = p[0xe];
	struct sdev *d;
	struct chn *c;
	int r;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(k[0]);
	c = d ? chn_of(d, chn) : NULL;
	if (!c)
		r = d || on ? E_FAILED : 0;
	else if (!on && !places_back(d, whole || input ? &c->in : NULL, whole || !input ? &c->out : NULL))
		r = E_BUSY;
	else if (whole)
		r = on ? mi_sys_EnableChannel(d->sys, chn) : mi_sys_DisableChannel(d->sys, chn);
	else if (input)
		r = on ? mi_sys_EnableInputPort(d->sys, chn, 0, port) : mi_sys_DisableInputPort(d->sys, chn, 0, port);
	else
		r = on ? mi_sys_EnableOutputPort(d->sys, chn, 0, port) : mi_sys_DisableOutputPort(d->sys, chn, 0, port);
	if (c && whole && r != E_BUSY)
		c->on = on;
	up_read(&mgr.devs_lock);
	return r;
}

static int ext_conf(u32 *k, bool input)
{
	struct sdev *d;
	int r = E_FAILED;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(k[0]);
	if (d)
		r = input ? mi_sys_SetInputPortBufExtConf(d->sys, k[1], 0, k[2], (struct ext_conf *)(k + 3)) :
			    mi_sys_SetOutputPortBufExtConf(d->sys, k[1], 0, k[2], (struct ext_conf *)(k + 3));
	up_read(&mgr.devs_lock);
	return r;
}

static int stop_waiter(u32 h)
{
	struct sdev *d;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(h);
	if (d) {
		d->type = EV_EXIT;
		d->pending = true;
		d->ready = true;
		wake_up_interruptible(&d->ev_wq);
		wake_up(&d->res_wq);
		d->ready = false;
	}
	up_read(&mgr.devs_lock);
	return d ? 0 : E_FAILED;
}

static int copy_dump(u32 h, u32 from)
{
	struct sdev *d;
	int r = E_FAILED;

	down_read(&mgr.devs_lock);
	d = dev_by_handle(h);
	if (d && from)
		r = copy_from_user(d->dump, (void __user *)(uintptr_t)from, DUMP_SIZE) ? -EFAULT : 0;
	up_read(&mgr.devs_lock);
	return r;
}

/* ---- the module's life: the first open sets it up, any opener's close takes every device down (spec §6.1) ---- */

static void sh_init(void)
{
	if (mgr.on) {
		pr_info("shadow: already set up by an earlier open\n");
		return;
	}
	idr_init(&mgr.handles);
	mgr.on = true;
}

static void sh_deinit(void)
{
	struct sdev *d, *t;
	LIST_HEAD(gone);

	if (!mgr.on)
		return;
	down_write(&mgr.devs_lock);
	list_splice_init(&mgr.devs, &gone);
	up_write(&mgr.devs_lock);
	list_for_each_entry_safe(d, t, &gone, node) {
		list_del(&d->node);
		dev_teardown(d);
	}
	idr_destroy(&mgr.handles);
	mgr.on = false;
}

/* ---- /dev/mi_shadow (spec §6.2) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	int r;

	switch (nr) {
	case 0x6: return wait_input(k[0], k[1]);
	case 0x7: return wait_event_call(k);
	case 0x8: return set_result(k[0], k[1]);
	case 0x9: return set_status_call(k);
	case 0xa: return ext_conf(k, true);
	case 0xb: return ext_conf(k, false);
	}
	mutex_lock(&api);
	switch (nr) {
	case 0x0: r = sh_register(k); break;
	case 0x1: r = sh_unregister(k[0]); break;
	case 0x2: r = get_buf(k, false); break;
	case 0x3: r = get_buf(k, true); break;
	case 0x4: r = done_buf(k[0], k[1], S_DONE); break;
	case 0x5: r = done_buf(k[0], k[1], S_RETRY); break;
	case 0xc: r = stop_waiter(k[0]); break;
	case 0xd: r = copy_dump(k[0], k[1]); break;
	default: r = -EIO;
	}
	mutex_unlock(&api);
	return r;
}

#define PAYLOAD_MAX	0x1a0

static long shadow_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0xd)
		return -EIO;
	if (!arg)
		return -EINVAL;
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) || ((_IOC_DIR(cmd) & _IOC_WRITE) && !w.len))
		return -EINVAL;
	k = kzalloc(PAYLOAD_MAX, GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(k);
		return -EFAULT;
	}
	ret = dispatch(nr, k);
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

static int shadow_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	sh_init();
	mutex_unlock(&api);
	return 0;
}

static int shadow_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	sh_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations shadow_fops = {
	.owner = THIS_MODULE,
	.open = shadow_open,
	.unlocked_ioctl = shadow_ioctl,
	.release = shadow_release,
};

static struct miscdevice shadow_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_shadow",
	.fops = &shadow_fops,
	.mode = 0660,
};

static int __init microcam_shadow_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || sizeof(struct dev_info) != 0x298);
	BUILD_BUG_ON(offsetof(struct pass, reorder) != 0x7c || offsetof(struct pass, tasks) != 0x8c);
	INIT_LIST_HEAD(&mgr.devs);
	init_rwsem(&mgr.devs_lock);
	mutex_init(&mgr.slots);
	shadow_dir = proc_mkdir("mi_modules/mi_shadow", NULL);
	if (!shadow_dir)
		return -ENOENT;
	r = misc_register(&shadow_misc);
	if (r) {
		proc_remove(shadow_dir);
		return r;
	}
	pr_info("module [shadow] init\n");
	return 0;
}

static void __exit microcam_shadow_exit(void)
{
	misc_deregister(&shadow_misc);
	mutex_lock(&api);
	sh_deinit();
	mutex_unlock(&api);
	proc_remove(shadow_dir);
}

module_init(microcam_shadow_init);
module_exit(microcam_shadow_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: user-space MI module bridge in place of mi_shadow");
