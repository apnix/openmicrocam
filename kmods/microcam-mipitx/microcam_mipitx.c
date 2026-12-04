// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_mipitx: MIPI CSI-2 transmitter driver in place of mi_mipitx.ko for the YIZHAN 4K
 * microscope camera (SigmaStar SSC8836 / Mercury6). Specification:
 * docs/firmware/components/panel-mipitx.md §6, §7 and mi_sys-1-engine.md §2–§4.
 *
 * Interface: /dev/mi_mipitx accepts the 16-byte MI ioctl wrapper (type 'i', nr 0x00..0x06).
 * The first open registers an mi_sys sink device (module id 0x1e, 1 channel, 1 input port) and
 * requests the CSI-TX interrupt; the last close stops and destroys the channel, releases the IRQ
 * and unregisters the device.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/interrupt.h>
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/string.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

static int thread_priority = 70;
module_param(thread_priority, int, 0644);
MODULE_PARM_DESC(thread_priority, "mi_sys worker thread priority");

/* ---- mhal MIPITX interface (panel-mipitx.md §7): 1 is success, 0 is failure ---- */
struct mhal_param {
	u32 w;
	u32 h;
	u32 data_type;
	u32 lanes;
	u8 dclk_delay;
	u8 pad0[3];
	u32 dclk;
	u32 lane_map[5];
	u8 polarity[5];
	u8 pad1[3];
};

struct mhal_proc {
	u8 trig;
	u8 pad[3];
	u32 total_pixels;
	u32 start_addr;
	u32 data_type;
};

int MhalMipiTxCsiCreateInstance(void **ctx);
int MhalMipiTxCsiDestroyInstance(void *ctx);
int MhalMipiTxCsiSetParamConfig(void *ctx, struct mhal_param *p);
int MhalMipiTxCsiGetParamConfig(void *ctx, struct mhal_param *p);
int MhalMipiTxCsiSetMipiTimingConfig(void *ctx, void *t);
int MhalMipiTxCsiGetMipiTimingConfig(void *ctx, void *t);
int MhalMipiTxCsiProcess(void *ctx, struct mhal_proc *p);
int MHalMipiTxCsiGetIrqNum(u32 *irq);
int MHalMipiTxCsiEnableIrq(u8 en);
int MHalMipiTxCsiCheckIrq(void);

/* ---- mi_sys interface (mi_sys-1-engine.md §2–§4) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

struct pass_ops {
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	void *in_meta;
	int (*in_enqueue)(void *cmdq, u32 *task, void *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	void *out_meta;
	void *out_enqueue;
	void *out_barrier;
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	void *out_poll;
	void *own_thread;
	void *reject_cmdq;
	void *barrier_bypass;
	void *rsv;
	int (*in_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*out_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_in_after;
	int (*unbind_in)(void *mdev, u32 *self, u32 *peer, void *usr);
	void *unbind_in_after;
	int (*bind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_out_after;
	int (*unbind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *unbind_out_after;
	void *more[9];
	u32 tasks;
	u16 rsv2, timeout_ms;
	void *reset;
};

struct dev_reg {
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *inter_in, *inter_out;
	void *sram, *sram_preempt, *sram_move;
	struct pass_ops pass[4];
};

struct buf_info {
	u64 pts;
	u64 sideband;
	u32 kind;
	u32 eos, seq, drop;
	struct {
		u32 tile, fmt, compress, scan, field, layout;
		u16 w, h;
		void *va[3];
		u64 phy[3];
	} f;
};

void *mi_sys_RegisterDev(struct dev_reg *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);

/* ---- User ABI (panel-mipitx.md §5, §6.3) ---- */
#define MOD_MIPITX	0x1e
#define CALLS		7
#define IRQ_FLAGS	(IRQF_SHARED | IRQF_ONESHOT)

#define E_MTX_INVALID_CHN	((int)0xa01e1002u)
#define E_MTX_ILLEGAL		((int)0xa01e1003u)
#define E_MTX_NOT_STOP		((int)0xa01e1014u)
#define E_MTX_EXIST		((int)0xa01e1016u)
#define E_MTX_FAIL		((int)0xa01e2004u)
#define E_MTX_NULL_PTR		((int)0xa01e2006u)

struct chn_attr {
	u32 w;
	u32 h;
	u32 fmt;
	u32 lanes;
	u8 dclk_delay;
	u8 pad[3];
	u32 dclk;
	u32 lane_swap_uptr;
};

struct attr_payload {
	u32 chn;
	struct chn_attr attr;
};

struct timing_payload {
	u32 chn;
	u8 cfg[9];
	u8 pad[3];
};

#define PAYLOAD_MAX	sizeof(struct attr_payload)

/* ---- Device state ---- */
enum {
	ST_CREATED = 0,
	ST_STARTED = 1,
	ST_STOPPED = 2,
};

struct mtx_state {
	u8 created;
	void *inst;
	u32 chn_id;
	u32 status;
	u32 mi_fmt;
	struct mhal_param param;
	u32 clearbuf;
	void *sys_dev;
	u8 open_cnt;
	u16 chn_cnt;
	atomic_t in_flight;
	u32 rewind_cnt;
	u32 irq;
	bool irq_bound;
	u32 isr_cnt;
	u32 send_cnt;
	u64 last_enq_us;
	u64 last_isr_us;
	u64 isr_inv_us;
	u64 pro_to_isr_us;
	u64 isr_to_pro_us;
	u64 last_done_us;
	u64 finish_cnt;
};

static DEFINE_MUTEX(mtx_gate);
static struct mtx_state mtx;
static struct proc_dir_entry *mtx_dir;

static u64 mono_us(void)
{
	return div_u64(ktime_get_ns(), 1000);
}

static bool fmt_supported(u32 fmt)
{
	return fmt == 0 || (fmt >= 0x0e && fmt <= 0x10) || (fmt >= 0x14 && fmt <= 0x1f);
}

static u32 mi_fmt_to_mhal(u32 fmt)
{
	if (fmt >= 0x14 && fmt <= 0x1f)
		return 5; /* RAW8 */
	return 4; /* YUV422 */
}

/* ---- Interrupt and mi_sys pass callbacks ---- */

static irqreturn_t mipitx_isr(int irq, void *data)
{
	struct mtx_state *s = data;
	u64 now;

	if (!(MHalMipiTxCsiCheckIrq() & 1))
		return IRQ_HANDLED;
	s->isr_cnt++;
	now = mono_us();
	if (s->last_isr_us)
		s->isr_inv_us = now - s->last_isr_us;
	s->last_isr_us = now;
	s->pro_to_isr_us = now - s->last_enq_us;
	if (s->sys_dev)
		mi_sys_NotifyWakeupISREvent(s->sys_dev, 0);
	return IRQ_HANDLED;
}

static int pass_in_pre(void *cmdq, u32 *task, u8 *meta, void *usr)
{
	struct buf_info *b;

	if (!meta || !task)
		return 2;
	if (task[0] != 0 || !mtx.created)
		return 2;
	b = *(struct buf_info **)(task + 3);
	if (mtx.status != ST_STARTED || !b || b->kind != 1 ||
	    !fmt_supported(b->f.fmt) || b->f.w != mtx.param.w || b->f.h != mtx.param.h)
		return 2;
	if (atomic_read(&mtx.in_flight) < 2) {
		meta[4] = 0;
		return 0;
	}
	mtx.rewind_cnt++;
	return 1;
}

static int pass_in_enqueue(void *cmdq, u32 *task, void *out, void *usr)
{
	struct buf_info *b;
	struct mhal_proc proc = { 0 };
	u64 now;
	int ok;

	if (!task || task[0] != 0 || !mtx.created)
		return 3;
	b = *(struct buf_info **)(task + 3);
	proc.trig = 1;
	proc.total_pixels = (u32)b->f.w * (u32)b->f.h;
	proc.start_addr = (u32)b->f.phy[0];
	proc.data_type = mtx.param.data_type;

	now = mono_us();
	mtx.last_enq_us = now;
	if (mtx.last_isr_us)
		mtx.isr_to_pro_us = now - mtx.last_isr_us;

	ok = MhalMipiTxCsiProcess(mtx.inst, &proc);
	atomic_inc(&mtx.in_flight);
	mtx.send_cnt++;
	return ok == 1 ? 0 : 3;
}

static int pass_in_barrier(void *cmdq, u32 *task, u32 zero, void *usr)
{
	return 0;
}

static int pass_in_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	u64 now;
	int done = (mtx.send_cnt <= mtx.isr_cnt) ? 1 : 0;

	if (done)
		mtx.last_done_us = mono_us();
	now = mono_us();
	if (mtx.last_done_us && (now - mtx.last_done_us) > 3000000ULL)
		return 3;
	return done;
}

static int pass_in_dequeue(void *cmdq, u32 *task, void *usr)
{
	mtx.finish_cnt++;
	if (atomic_read(&mtx.in_flight) > 0)
		atomic_dec(&mtx.in_flight);
	return 1;
}

static int pass_out_done(void *cmdq, u32 *task, u32 ms, void *usr)
{
	return 1;
}

static int pass_out_deq(void *cmdq, u32 *task, void *usr)
{
	return 1;
}

static int pass_in_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	caps[3] = 1; /* FRAME_BASE */
	return 0;
}

static int pass_out_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	return 0;
}

static int pass_bind_stub(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

static int pass_unbind_in(void *mdev, u32 *self, u32 *peer, void *usr)
{
	return 0;
}

/* ---- Procfs views and command ---- */

static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	if (dev != 0)
		return E_MTX_FAIL;
	h.print(h, "\r\n-------------------------- start dump MipiTx DEV info --------------------------------\n");
	h.print(h, "%8s%8s%10s%10s\n", "IsrCnt", "IsrInv", "ProToIsr", "IsrToPro");
	h.print(h, "%8d%8llu%10llu%10llu\n",
		mtx.isr_cnt, mtx.isr_inv_us, mtx.pro_to_isr_us, mtx.isr_to_pro_us);
	return 0;
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	if (dev != 0)
		return E_MTX_FAIL;
	h.print(h, "\r\n-------------------------- start dump MipiTx Chn info --------------------------------\n");
	h.print(h, "%7s%8s%7s%8s%7s%9s%10s%8s%6s%12s%14s%11s\n",
		"ChnId", "Status", "Width", "Height", "Pixel", "LaneNum",
		"Dclk", "DclkDl", "atom", "SendBufCnt", "FinishBufCnt", "RewindCnt");
	if (mtx.created) {
		h.print(h, "%7d%8d%7d%8d%7d%9d%10d%8d%6d%12d%14llu%11d\n",
			mtx.chn_id, mtx.status, mtx.param.w, mtx.param.h, mtx.param.data_type,
			mtx.param.lanes, mtx.param.dclk, mtx.param.dclk_delay,
			atomic_read(&mtx.in_flight), mtx.send_cnt, mtx.finish_cnt, mtx.rewind_cnt);
	}
	return 0;
}

static int dump_empty(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int cmd_clearbuf(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	if (argc < 3) {
		h.print(h, "Unsupport command count: %d.\n", argc);
		return E_MTX_ILLEGAL;
	}
	if (!mtx.created) {
		h.print(h, "channelID[%d] is not Supported or not Create.\n", 0);
		return E_MTX_ILLEGAL;
	}
	mtx.clearbuf = (u32)simple_strtoul(argv[2], NULL, 10);
	return 0;
}

static struct dumps mtx_dumps = {
	.dev = dump_dev,
	.chn = dump_chn,
	.in_port = dump_empty,
	.out_port = dump_empty,
	.help = dump_empty,
};

/* ---- Channel operations ---- */

static int op_create_chn(u32 chn, const struct chn_attr *a)
{
	struct mhal_param p;
	u32 swap[5];

	if (!a)
		return E_MTX_NULL_PTR;
	if (chn != 0)
		return E_MTX_INVALID_CHN;
	if (mtx.created)
		return E_MTX_EXIST;
	if (mtx.chn_cnt != 0)
		return E_MTX_INVALID_CHN;

	if (MhalMipiTxCsiCreateInstance(&mtx.inst) != 1)
		return E_MTX_FAIL;

	memset(&p, 0, sizeof(p));
	p.w = a->w;
	p.h = a->h;
	p.data_type = mi_fmt_to_mhal(a->fmt);
	p.lanes = a->lanes;
	p.dclk_delay = a->dclk_delay;
	p.dclk = a->dclk;
	mtx.mi_fmt = a->fmt;

	if (a->lane_swap_uptr) {
		if (copy_from_user(swap, (void __user *)(uintptr_t)a->lane_swap_uptr, sizeof(swap)))
			return E_MTX_FAIL;
		p.lane_map[0] = swap[4];
		p.lane_map[1] = swap[0];
		p.lane_map[2] = swap[1];
		p.lane_map[3] = swap[2];
		p.lane_map[4] = swap[3];
	} else {
		p.lane_map[0] = 2;
		p.lane_map[1] = 0;
		p.lane_map[2] = 1;
		p.lane_map[3] = 3;
		p.lane_map[4] = 4;
	}

	if (MhalMipiTxCsiSetParamConfig(mtx.inst, &p) != 1)
		return E_MTX_FAIL;

	mtx.chn_cnt++;
	mtx.created = 1;
	mtx.chn_id = 0;
	mtx.status = ST_CREATED;
	mtx.param = p;
	if (mtx.chn_cnt == 1)
		MHalMipiTxCsiEnableIrq(1);
	return 0;
}

static int op_destroy_chn(u32 chn)
{
	if (chn != 0 || !mtx.created)
		return E_MTX_INVALID_CHN;
	if (mtx.status == ST_STARTED)
		return E_MTX_NOT_STOP;
	if (MhalMipiTxCsiDestroyInstance(mtx.inst) != 1)
		return E_MTX_FAIL;

	mtx.created = 0;
	mtx.inst = NULL;
	mtx.chn_id = 0;
	mtx.status = ST_CREATED;
	mtx.mi_fmt = 0;
	memset(&mtx.param, 0, sizeof(mtx.param));
	mtx.clearbuf = 0;
	mtx.chn_cnt--;
	if (mtx.chn_cnt == 0)
		MHalMipiTxCsiEnableIrq(0);
	return 0;
}

static int op_get_attr(u32 chn, struct chn_attr *a)
{
	struct mhal_param p;
	u32 swap[5];

	if (!a)
		return E_MTX_NULL_PTR;
	if (chn != 0 || !mtx.created)
		return E_MTX_INVALID_CHN;

	memset(&p, 0, sizeof(p));
	if (MhalMipiTxCsiGetParamConfig(mtx.inst, &p) != 1)
		return E_MTX_FAIL;

	a->w = p.w;
	a->h = p.h;
	a->fmt = mtx.mi_fmt;
	a->lanes = p.lanes;
	a->dclk_delay = p.dclk_delay;
	a->dclk = p.dclk;
	if (a->lane_swap_uptr) {
		/* back in the order CreateChannel took it: mhal's channel 0 is the caller's last word */
		swap[0] = p.lane_map[1];
		swap[1] = p.lane_map[2];
		swap[2] = p.lane_map[3];
		swap[3] = p.lane_map[4];
		swap[4] = p.lane_map[0];
		if (copy_to_user((void __user *)(uintptr_t)a->lane_swap_uptr, swap, sizeof(swap)))
			return E_MTX_FAIL;
	}
	return 0;
}

static int op_start_chn(u32 chn)
{
	if (chn != 0 || !mtx.created)
		return E_MTX_INVALID_CHN;
	if (mtx.status == ST_STARTED)
		return E_MTX_ILLEGAL;
	mi_sys_EnableInputPort(mtx.sys_dev, 0, (u32)-1, 0);
	mi_sys_EnableChannel(mtx.sys_dev, 0);
	mtx.status = ST_STARTED;
	return 0;
}

static int op_stop_chn(u32 chn)
{
	if (chn != 0 || !mtx.created)
		return E_MTX_INVALID_CHN;
	if (mtx.status != ST_STARTED)
		return E_MTX_ILLEGAL;
	mi_sys_DisableInputPort(mtx.sys_dev, 0, (u32)-1, 0);
	mi_sys_DisableChannel(mtx.sys_dev, 0);
	mtx.status = ST_STOPPED;
	return 0;
}

static int op_set_timing(u32 chn, const u8 *cfg)
{
	u8 copy[9];

	if (!cfg)
		return E_MTX_NULL_PTR;
	if (chn != 0 || !mtx.created)
		return E_MTX_INVALID_CHN;
	memcpy(copy, cfg, sizeof(copy));
	if (MhalMipiTxCsiSetMipiTimingConfig(mtx.inst, copy) != 1)
		return E_MTX_FAIL;
	return 0;
}

static int op_get_timing(u32 chn, u8 *cfg)
{
	u8 copy[9] = { 0 };

	if (!cfg)
		return E_MTX_NULL_PTR;
	if (chn != 0 || !mtx.created)
		return E_MTX_INVALID_CHN;
	if (MhalMipiTxCsiGetMipiTimingConfig(mtx.inst, copy) != 1)
		return E_MTX_FAIL;
	memcpy(cfg, copy, sizeof(copy));
	return 0;
}

/* ---- Device open/close lifecycle ---- */

static int dev_up(void)
{
	struct dev_reg *reg;

	if (mtx.open_cnt++ != 0)
		return 0;

	reg = kzalloc(sizeof(*reg), GFP_KERNEL);
	if (!reg) {
		mtx.open_cnt = 0;
		return -1;
	}
	reg->mod = MOD_MIPITX;
	reg->dev = 0;
	reg->in_ports = 1;
	reg->out_ports = 1;
	reg->chns = 1;
	reg->passes = 1;
	reg->priority = thread_priority;
	reg->pass[0].in_pre = pass_in_pre;
	reg->pass[0].in_enqueue = pass_in_enqueue;
	reg->pass[0].in_barrier = pass_in_barrier;
	reg->pass[0].in_check = pass_in_check;
	reg->pass[0].in_dequeue = pass_in_dequeue;
	reg->pass[0].out_check = pass_out_done;
	reg->pass[0].out_dequeue = pass_out_deq;
	reg->pass[0].in_caps = pass_in_caps;
	reg->pass[0].out_caps = pass_out_caps;
	reg->pass[0].bind_in = pass_bind_stub;
	reg->pass[0].unbind_in = pass_unbind_in;
	reg->pass[0].bind_out = pass_bind_stub;
	reg->pass[0].unbind_out = pass_bind_stub;

	mtx.sys_dev = mi_sys_RegisterDev(reg, &mtx, &mtx_dumps, mtx_dir);
	kfree(reg);
	if (!mtx.sys_dev) {
		mtx.open_cnt = 0;
		return -1;
	}
	mi_sys_RegistCommand("clearbuf", 0, cmd_clearbuf, mtx.sys_dev);

	mtx.irq = 0;
	MHalMipiTxCsiGetIrqNum(&mtx.irq);
	if (mtx.irq && !request_irq(mtx.irq, mipitx_isr, IRQ_FLAGS, "MI_MipiTx-IRQ", &mtx))
		mtx.irq_bound = true;
	return 0;
}

static void dev_down(void)
{
	if (mtx.open_cnt == 0)
		return;
	if (--mtx.open_cnt > 0)
		return;

	if (mtx.irq_bound) {
		free_irq(mtx.irq, &mtx);
		mtx.irq_bound = false;
	}
	if (mtx.chn_cnt && mtx.created) {
		if (mtx.status == ST_STARTED)
			op_stop_chn(0);
		op_destroy_chn(0);
	}
	if (mtx.sys_dev) {
		mi_sys_UnRegisterDev(mtx.sys_dev);
		mtx.sys_dev = NULL;
	}
	memset(&mtx, 0, sizeof(mtx));
}

/* ---- Ioctl dispatch and misc device ---- */

static int run_call(unsigned int nr, void *p)
{
	u32 chn;

	if (!p)
		return E_MTX_NULL_PTR;
	chn = *(u32 *)p;
	switch (nr) {
	case 0x00: return op_create_chn(chn, &((struct attr_payload *)p)->attr);
	case 0x01: return op_destroy_chn(chn);
	case 0x02: return op_get_attr(chn, &((struct attr_payload *)p)->attr);
	case 0x03: return op_start_chn(chn);
	case 0x04: return op_stop_chn(chn);
	case 0x05: return op_get_timing(chn, ((struct timing_payload *)p)->cfg);
	case 0x06: return op_set_timing(chn, ((struct timing_payload *)p)->cfg);
	}
	return -EIO;
}

struct mi_wrap {
	u32 len, pad;
	u64 ptr;
};

static long mipitx_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	void __user *user;
	struct mi_wrap w;
	void *p;
	long r;

	if (_IOC_TYPE(cmd) != 'i' || nr >= CALLS)
		return -EIO;
	if (!arg) {
		mutex_lock(&mtx_gate);
		r = run_call(nr, NULL);
		mutex_unlock(&mtx_gate);
		return r;
	}
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(dir & (_IOC_READ | _IOC_WRITE)) || ((dir & _IOC_WRITE) && !w.len))
		return -EINVAL;
	p = kzalloc(max_t(size_t, w.len, PAYLOAD_MAX), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	user = (void __user *)(uintptr_t)w.ptr;
	if ((dir & _IOC_WRITE) && copy_from_user(p, user, w.len)) {
		kfree(p);
		return -EFAULT;
	}
	mutex_lock(&mtx_gate);
	r = run_call(nr, p);
	mutex_unlock(&mtx_gate);
	if ((dir & _IOC_READ) && copy_to_user(user, p, w.len))
		r = -EFAULT;
	kfree(p);
	return r;
}

static int mipitx_open(struct inode *ino, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&mtx_gate);
	dev_up();
	mutex_unlock(&mtx_gate);
	return 0;
}

static int mipitx_release(struct inode *ino, struct file *f)
{
	mutex_lock(&mtx_gate);
	dev_down();
	mutex_unlock(&mtx_gate);
	return 0;
}

static const struct file_operations mipitx_fops = {
	.owner = THIS_MODULE,
	.open = mipitx_open,
	.unlocked_ioctl = mipitx_ioctl,
	.release = mipitx_release,
};

static struct miscdevice mipitx_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_mipitx",
	.fops = &mipitx_fops,
	.mode = 0660,
};

static int __init microcam_mipitx_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct mhal_param) != 0x34 || sizeof(struct mhal_proc) != 0x10);
	BUILD_BUG_ON(sizeof(struct chn_attr) != 0x1c || sizeof(struct attr_payload) != 0x20 ||
		     sizeof(struct timing_payload) != 0x10);
	BUILD_BUG_ON(sizeof(struct dev_reg) != 0x298 || sizeof(struct pass_ops) != 0x98);
	BUILD_BUG_ON(offsetof(struct pass_ops, in_caps) != 0x40 || offsetof(struct pass_ops, bind_in) != 0x48 ||
		     offsetof(struct pass_ops, unbind_out) != 0x60);
	BUILD_BUG_ON(offsetof(struct buf_info, kind) != 0x10 || offsetof(struct buf_info, f.fmt) != 0x24 ||
		     offsetof(struct buf_info, f.w) != 0x38 || offsetof(struct buf_info, f.phy) != 0x48);

	mtx_dir = proc_mkdir("mi_modules/mi_mipitx", NULL);
	if (!mtx_dir)
		return -ENOENT;
	r = misc_register(&mipitx_misc);
	if (r)
		proc_remove(mtx_dir);
	return r;
}

static void __exit microcam_mipitx_exit(void)
{
	misc_deregister(&mipitx_misc);
	mutex_lock(&mtx_gate);
	mtx.open_cnt = mtx.open_cnt ? 1 : 0;
	dev_down();
	mutex_unlock(&mtx_gate);
	proc_remove(mtx_dir);
}

module_init(microcam_mipitx_init);
module_exit(microcam_mipitx_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: MIPI CSI-2 transmitter driver in place of mi_mipitx");
