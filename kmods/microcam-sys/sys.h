/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_sys: what its parts share — the layouts the MI modules and user space see (they are the interface), our
 * own objects of the engine, and the calls between the parts. The vendor's module: mi_sys-1-engine.md («engine») and
 * mi_sys-2-interfaces.md («ifaces») in docs/firmware/components.
 */
#ifndef MICROCAM_SYS_H
#define MICROCAM_SYS_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/kthread.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include "sys_boot.h"
#include <linux/idr.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <microcam_linux.h>

/* ---- the MI error codes of module SYS (ifaces §3.1) ---- */
#define E(x)		((int)(0xA0092000u | (x)))
#define E_PARAM		E(0x03)
#define E_UNEXIST	E(0x05)
#define E_NULL_PTR	E(0x06)
#define E_NOT_SUPPORT	E(0x08)
#define E_NOMEM		E(0x0c)
#define E_NOBUF		E(0x0d)
#define E_EMPTY		E(0x0e)
#define E_BUSY		E(0x12)
#define E_NOVASPACE	E(0x1d)
#define E_NOT_FREE	E(0x1e)
#define E_FAILED	E(0x1f)

#define MOD_SYS		9
#define MODULES		36		/* MI module ids 0..35 */
#define MAX_PASS	4
#define MAX_CHN		48
#define MAX_IN		16
#define MAX_OUT		8
#define DEFAULT_QUOTA	4

/* the M6 module ids mi_sys treats apart */
enum { MOD_VENC = 2, MOD_VDEC = 8, MOD_DISP = 0xf, MOD_LDC = 0x17, MOD_JPD = 0x20, MOD_ISP = 0x21, MOD_SCL = 0x22,
       MOD_X23 = 0x23 };

/* ======================================================================================================== */
/* The layouts others see                                                                                    */
/* ======================================================================================================== */

/* MI_SYS_ChnPort_t, and the five-word form the bind callbacks get (engine §1.1) */
struct chnport { u32 mod, dev, chn, port; };
struct chnport5 { u32 mod, dev, chn, pass, port; };

/* MI_SYS_BufInfo_t, 0x108 bytes (the M6 header) */
enum { BUF_RAW = 0, BUF_FRAME = 1, BUF_META = 2, BUF_MULTIPLANE = 3, BUF_FBC = 4 };
enum { LAYOUT_REALTIME = 0, LAYOUT_RING = 1, LAYOUT_NORMAL = 2 };
#define REALTIME_MAGIC	0x46414B45u		/* "FAKE": the address of a realtime buffer, which has no memory */

struct frame_data {		/* MI_SYS_FrameData_t, at BufInfo +0x20 */
	u32 tile, fmt, compress, scan, field, layout;
	u16 w, h;
	u32 va[3];
	u64 pa[3];
	u32 stride[3];
	u32 size;
	u16 ring_start, ring_h;
	u32 isp_kind, isp_gradient;
	u16 crop_x, crop_y, crop_w, crop_h;
};
struct raw_data { u32 va, rsv; u64 pa; u32 size, content; u8 eof, rsv1[7]; u64 seq; };
struct meta_data { u32 va, rsv; u64 pa; u32 size, extra, mod; };
struct sub_plane { u32 fmt, compress; u64 frame_id; u16 w, h; u32 va[2]; u32 rsv; u64 pa[2]; u16 stride[2]; u32 size; };
struct multi_plane { u8 n, rsv[7]; struct sub_plane p[4]; };
struct fbc_data {
	u32 tile, fmt, compress, layout;
	u16 w, h;
	u32 va[2];
	u32 rsv;
	u64 pa[2];
	u32 stride[2];
	u32 size;
	u16 ring_start, ring_end, ring_total, rsv1;
	u32 rsv2;
	u64 table_pa[2];
	u32 table_size[2];
};
struct buf_info {
	u64 pts;
	u32 side_lo, side_hi;		/* the sideband message (engine §5) */
	u32 kind;
	u8 eos, usr, rsv0[2];
	u32 seq;
	u8 drop, rsv1[3];
	union {
		struct frame_data frame;
		struct raw_data raw;
		struct meta_data meta;
		struct multi_plane planes;
		struct fbc_data fbc;
		u8 bytes[0xe8];
	};
};

/* MI_SYS_BufConf_t, 0x78 bytes */
struct frame_conf { u16 w, h; u32 scan, fmt, compress; };
struct frame_meta_conf {	/* a frame that exists already (bDirectBuf) */
	u16 w, h;
	u32 scan, fmt, compress;
	u32 va[3];
	u32 rsv;
	u64 pa[3];
	u16 stride[3];
	u16 rsv1;
	u32 size;
};
struct buf_conf {
	u32 kind;
	u32 flags;			/* MAP_VA: mapped for the kernel */
	u64 target_pts;
	u8 direct, rsv[7];
	union {
		struct frame_conf frame;
		struct { u32 size; } raw;
		struct { u8 n, rsv[3]; struct frame_conf frame; } planes;
		struct frame_meta_conf existing;
		struct fbc_data fbc;
		u8 bytes[0x60];
	};
};
#define MAP_VA		0x80000000u

/* MI_SYS_FrameBufExtraConfig_t: the buffer geometry a port asks for (engine §4.2) */
struct ext_conf {
	u16 stride_align, luma_align, chroma_align;
	u8 flag, rsv;
};
#define EXT_CONSUMER	0x01		/* flag bits after the merge: a consumer set its own flag */
#define EXT_CLEAR	0x10		/* … the padding is to be cleared */

struct rect16 { u16 x, y, w, h; };

/* the pass callback table, 0x98 bytes (engine §2.3) */
struct sys_task;
struct pass_ops {
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);		/* 0x00 */
	int (*in_meta)(void *cmdq, u32 *task, u32 *out, void *usr);		/* 0x04 */
	int (*in_enqueue)(void *cmdq, u32 *task, u32 *out, void *usr);		/* 0x08 */
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);		/* 0x0c */
	int (*out_meta)(void *cmdq, u32 *out, void *usr);			/* 0x10 */
	int (*out_enqueue)(void *cmdq, u32 *out, void *usr);			/* 0x14 */
	int (*out_barrier)(void *cmdq, u32 *out, void *usr);			/* 0x18 */
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);		/* 0x1c */
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);			/* 0x20 */
	int (*out_check)(void *cmdq, u32 *out, u32 ms, void *usr);		/* 0x24 */
	int (*out_dequeue)(void *cmdq, u32 *out, void *usr);			/* 0x28 */
	int (*out_poll)(void *cmdq, u32 *meta, u32 one, void *usr);		/* 0x2c */
	int (*own_thread)(void *mdev, void *graph, void *usr);			/* 0x30 */
	int (*reject_cmdq)(void *pass, u32 id, u32 *size, void *usr);		/* 0x34 */
	int (*barrier_bypass)(void *word, u32 id, void *usr);			/* 0x38 */
	void *rsv3c;								/* 0x3c */
	int (*in_caps)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *caps, void *usr);	/* 0x40 */
	int (*out_caps)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *caps, void *usr);	/* 0x44 */
	int (*bind_in)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *attr, void *usr);	/* 0x48 */
	int (*bind_in_after)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *attr, void *usr);
	int (*unbind_in)(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr);		/* 0x50 */
	int (*unbind_in_after)(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr);
	int (*bind_out)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *attr, void *usr);	/* 0x58 */
	int (*bind_out_after)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *attr, void *usr);
	int (*unbind_out)(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr);		/* 0x60 */
	int (*unbind_out_after)(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr);
	int (*released)(void *mdev, struct chnport *cp, struct buf_info *b);	/* 0x68 */
	int (*in_ports)(void *mdev, u32 pass, void *usr);			/* 0x6c */
	int (*out_ports)(void *mdev, u32 pass, void *usr);			/* 0x70 */
	u32 (*inner_in)(void *mdev, u32 chn, u32 pass, void *usr);		/* 0x74 */
	u32 (*inner_out)(void *mdev, u32 chn, u32 pass, void *usr);		/* 0x78 */
	int (*reorder)(void *usr);						/* 0x7c */
	void (*in_rate)(void *mdev, struct chnport *cp, void *stats);		/* 0x80 */
	void (*out_rate)(void *mdev, struct chnport *cp, void *stats);		/* 0x84 */
	void *self_barrier;							/* 0x88: present or not */
	s32 tasks;								/* 0x8c */
	u16 rsv90, out_timeout;							/* 0x90, 0x92 */
	int (*reset)(void *mdev, u32 pass, void *usr);				/* 0x94 */
};

/* the registration record, 0x298 bytes (engine §2.2) */
struct dev_info {
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	int (*in_pass)(void *mdev, struct chnport *cp, u32 *pass, u32 *port);
	int (*out_pass)(void *mdev, struct chnport *cp, u32 *pass, u32 *port);
	int (*sram)(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
	int (*sram_preempt)(void *mdev, u32 dev);
	int (*sram_move)(void *mdev, u32 dev);
	struct pass_ops pass[MAX_PASS];
};

/* MI_SYS_DEBUG_HANDLE_t, passed by value, and a device's procfs callbacks (ifaces §10.3) */
struct dbg;
typedef int (*dbg_print_fn)(struct dbg h, const char *fmt, ...);
struct dbg { dbg_print_fn print; void *file; };
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dev_dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

/* the bind attribute the bind callbacks get (engine §3.2) */
struct bind_attr { u32 lcm[3], type, param; };
enum { BIND_FRAME = 1, BIND_LOWLAT = 2, BIND_REALTIME = 4, BIND_AUTOSYNC = 8, BIND_RING = 0x10 };
struct bind_caps { u32 lcm[3], types, lowest; };

/* the task words handed to the callbacks (engine §1.2, §4.1): an input task's, 0x64 bytes */
struct in_info {
	u32 chn;
	u32 nbufs;			/* the input ports carrying a buffer: the highest + 1 */
	u32 mod_word;			/* the module's own */
	struct buf_info *buf[MAX_IN];
	u16 fence, rsv;
	u32 sram_kind, rsv1;
	u64 sram;
	u32 sram_size;
};
/* … and an output task's, 0x7c bytes */
struct out_info {
	u32 chn;
	u32 nports;			/* the output ports with a buffer or a decision: the highest + 1 */
	u32 mod_word;
	u32 lowlat[MAX_OUT];		/* the port's low-latency parameter */
	u8 no_buf[MAX_OUT];		/* the port got no buffer: no consumer wants this frame */
	struct buf_info *buf[MAX_OUT];
	u16 fence;
	u8 rewind[MAX_OUT];		/* set by the module: the buffer goes back unshown */
	u8 partial[MAX_OUT];		/* set by the module: the frame is partly written */
	u8 rsv[2];
	u32 lowlat_due;			/* the ports still to deliver on the final completion */
	u32 sram_kind;
	u64 sram;
	u32 sram_size;
};

/* the block OnPreProcessInputTask fills (engine §4.1) */
struct pre_meta {
	u32 rsv;
	u8 want[MAX_OUT];
	u8 pass_through;
	u8 rsv1[11];
	struct buf_conf conf[MAX_OUT];
};

/* the direct-buffer task a module hands mi_sys_DoDirectBufTask (SCL's StretchBuf): 0xc78 bytes */
struct direct_rec {
	void *dev;
	u32 pass, chn;
	u32 in_wait, out_wait;		/* non-zero: the side is a real buffer */
	u32 rsv;
	struct buf_conf in[MAX_IN];
	u8 rsv1[0xc0];
	struct buf_conf out[MAX_OUT];
	u8 rsv2[0xc78 - 0x858 - MAX_OUT * 0x78];
};

/* mi_sys's allocator objects as callers build their own (engine §4.3, ifaces §7.6) */
struct sys_allocation;
struct allocator_ops {
	int (*on_ref)(void *a);
	int (*on_unref)(void *a);
	void (*on_release)(void *a);
	struct sys_allocation *(*alloc)(void *a, const char *owner, struct buf_conf *c, struct ext_conf *e);
	int (*suit)(void *a, struct buf_conf *c);
};
struct sys_allocator {		/* 0x20 bytes */
	atomic_t ref;
	u32 magic;			/* 'MALC' */
	struct list_head node;
	const struct allocator_ops *ops;
	u32 rsv;
	u32 tag_lo, tag_hi;		/* charged to: the producing device and channel */
};
struct allocation_ops {
	void (*on_ref)(void *a);
	void (*on_unref)(void *a);
	void (*on_release)(void *a);
	int (*map_user)(void *a, struct buf_info *b);
	void (*unmap_user)(void *a);
	int (*vmap_kern)(void *a, struct buf_info *b);
	void (*vunmap_kern)(void *a);
	void (*hook)(void *a);
};
struct sys_allocation {		/* 0x140 bytes; a caller's own fields follow */
	u32 magic;			/* 'ALLC' */
	atomic_t ref;
	struct allocation_ops ops;	/* copied in */
	struct buf_info info;
	void (*own_release)(void *a);	/* +0x130: the allocator's release, while the port's wrapper is in */
	struct sys_out *port;		/* +0x134 */
	u32 rsv[2];
};
#define MAGIC_ALLOCATOR	0x4D414C43	/* 'MALC' */
#define MAGIC_ALLOCATION 0x414C4C43	/* 'ALLC' */

/* the ring pool's records (engine §10) */
struct ring_content {		/* 0x50 bytes */
	u64 ext_flags, pts, seq;
	u8 eos, rsv[7];
	u64 pa;
	void *va;
	u32 len;
	u8 rest[0x20];
};
struct ring_config { u32 size, min, align, rsv[3], rings; u8 flag, rsv1[3]; };

/* ======================================================================================================== */
/* Our objects                                                                                               */
/* ======================================================================================================== */

struct sys_dev;
struct sys_pass;
struct sys_chn;
struct sys_cpass;
struct sys_in;
struct sys_out;
struct bufref;

typedef void (*ref_release_fn)(struct bufref *r, void *owner);

/* a buffer reference: one holder's hold on an allocation (engine §1.2 'BUFR') */
struct bufref {
	struct sys_allocation *a;	/* NULL: a realtime descriptor, no memory */
	ref_release_fn release;
	void *owner;
	struct buf_info info;		/* what the modules and user space see; the allocation's, copied */
	u32 chn;
	u32 conf_flags;
	struct list_head node;		/* in the one queue that holds it */
	struct list_head port_node;	/* an input port's own list of its queued buffers */
	u64 queued;			/* ns, monotonic: when it was queued to an input port */
	u32 peer_seq;
	u8 lazy;
	u8 kernel_mapped;
	struct direct_task *direct;	/* a buffer of a module's direct task */
	u8 dumped;			/* written by a dump_buffer job */
};

/* a statistic window of one second (engine §4.4) */
struct rate_win {
	u32 per1000, ms;		/* the last closed window: frames × 1000 over ms */
	u32 n;
	unsigned long start;
};

struct sys_in {
	bool on;
	u32 id;
	struct sys_cpass *cp;
	u64 sideband;
	u32 src_num, src_den, dst_num, dst_den;	/* the rates the bind declared */
	struct rate_win win[2];
	s32 acc_dispatch, acc_alloc;		/* acc_alloc −1: time mode */
	s32 meas_num, meas_den;			/* the measured source rate, −1 / −1 unset */
	u32 offered, accepted;
	u32 finished, rewound, dropped;
	atomic_t user_held, user_queued, bound_queued;
	bool keep_last;
	struct bufref *last;
	wait_queue_head_t slot_wq;		/* a user GetBuf waits here for a free slot */
	struct list_head bind_node;		/* in the producer's list */
	u32 bind_type;
	bool bound;
	struct list_head queued;		/* its buffers in the pass's working queue, by time */
	struct list_head lazy;			/* … rewound lazily */
	struct sys_out *peer;
	struct sys_allocator *ring;		/* HW_RING: the ring heap the producer allocates from */
	u32 ring_param;
	struct ext_conf ext;
	u8 clear;
	u32 infer;				/* 0 unbound, 1 own thread, 2 run in the producer's thread, 3 ring */
	struct sys_allocator *user_alloc;	/* where a user GetBuf allocates */
	bool picture_mode;
	struct semaphore lock;
	u32 bind_q_cnt, inject_q_cnt;		/* for the bufqueue view */
	u8 dump_inject, dump_bind;		/* a dump_buffer job wants a copy of what comes in */
	struct list_head dump_q;		/* that copy: the newest buffer only */
	char name[16];
};

struct sys_out {
	bool on;
	u32 id;
	struct sys_cpass *cp;
	u32 user_depth, bkref_depth, quota;
	bool block;
	atomic_t user_held, alive, in_tasks;
	struct rate_win win[2];
	u64 time_last_ns;
	s32 time_carry_ms;
	u32 finished, dropped;
	struct list_head bkref;			/* the driver back-reference queue */
	u32 bkref_cnt;
	struct list_head fifo;			/* the user FIFO */
	u32 fifo_cnt;
	u64 fifo_in, fifo_dropped;
	struct sys_allocator *user_alloc;
	struct sys_allocator *priv_alloc;
	struct semaphore lock;
	struct list_head inputs;		/* bound consumers */
	wait_queue_head_t clear_wq;		/* BlockingDisable waits for its buffers in tasks */
	s32 fd;
	void *poll;
	u32 seq;
	struct ext_conf ext;
	u8 clear, force, lowlat;
	u32 lowlat_param;
	u32 alloc_reqs, alloc_ok;
	char name[16];
};

/* the time from an input task's start to each step of its pass, in µs (engine §6.4; the device file's table) */
enum { STEP_PRE, STEP_ENQ, STEP_BAR, STEP_IN_CHECK, STEP_IN_DEQ, STEP_POLL, STEP_OUT_ENQ, STEP_OUT_BAR,
       STEP_OUT_CHECK, STEP_OUT_DEQ, STEP_DISPATCH, STEPS };
struct step_stat { s64 last, min, max, sum; u64 n; };

/* a channel's part of one pass */
struct sys_cpass {
	u32 magic;			/* 'MCAS' */
	u32 pass;
	u32 nin, nout;
	atomic_t users, direct;
	struct sys_chn *chn;
	struct sys_pass *dp;
	struct sys_in *in;
	struct sys_out *out;
	u32 root_chn;
	struct list_head graph_node;
	bool in_set;
	/* counters for the views */
	u32 pre[4], enq[4], in_res[5], out_res[5], bar;
	struct step_stat steps[STEPS];
	unsigned long last_drop_log;
};

struct sys_chn {
	u32 magic;			/* 'MCHN' */
	bool on;
	u32 id;
	struct sys_dev *dev;
	struct sys_cpass cp[MAX_PASS];
	char heap[0x40];		/* SetChnMMAConf */
	pid_t user_pid;			/* the process that enabled it; −1: none */
};

/* a CMDQ the engine holds for a pass (engine §7.1) */
struct sys_cmdq {
	u32 magic;			/* 'QDMC' */
	s32 id;
	void *svc;			/* mhal's service */
	void *copy_a, *copy_b;		/* what the callbacks get: copies of its table */
	u16 fence;
	u8 kicked;
	u16 reset_gen;
	u8 reset_pending;
	atomic_t ref;
	u32 kicks, idle_kicks;
	u8 table_a[0x98], table_b[0x98];
};

/* an input task (engine §1.2) */
struct sys_task {
	struct list_head node;
	struct sys_pass *dp;
	struct sys_cpass *cp;
	u64 min_pts;
	u64 first_queued;
	u64 start_ns;			/* when it was made: the origin of its steps' times */
	unsigned long enq_jiffies;
	u8 lazy;
	u16 fence;
	struct bufref *ref[MAX_IN];
	struct in_info info;
	struct direct_task *direct;
};

/* an output task, also the async ones of a source pass */
struct sys_otask {
	struct list_head node;
	struct list_head round_node;	/* in the kicking thread's round, until its ring consumers are kicked */
	struct sys_pass *dp;
	struct sys_cpass *cp;
	struct sys_cmdq *cmdq;
	unsigned long enq_jiffies;
	u64 start_ns;
	u64 pts;
	u16 fence, rsv;
	struct out_info info;
	bool direct_only;
	struct direct_task *direct;
};

/* a module's direct-buffer task as we keep it while it runs */
struct direct_task {
	struct sys_pass *dp;
	struct direct_rec rec;
	atomic_t bufs;			/* direct buffers still held */
	int in_res, out_res;
	bool blocking;
	struct list_head node;
};

/* the run context of one worker thread: the CMDQ it holds and what it completes */
struct sys_rt {
	struct sys_cmdq *cmdq;
	struct sys_pass *owner;
	struct list_head out_tasks;	/* output tasks queued on the hardware by this thread */
	struct sys_pass *delay;		/* the delay node to kick after the producer's own kick-off */
	bool delay_phase;
	struct list_head barriers;	/* passes whose barrier is still to be written this round */
	struct list_head round_tasks;	/* output tasks queued this round */
	char name[16];
};

struct sys_pass {
	u32 magic;			/* 'MPAS' */
	u32 id;
	struct sys_dev *dev;
	struct pass_ops ops;
	u32 nin, nout;
	u32 max_tasks;
	u16 out_timeout;
	struct task_struct *main, *async;
	struct sys_rt rt;
	wait_queue_head_t in_wq, out_wq, direct_wq, monitor_wq;
	struct mutex q_lock;		/* the pass's input queues */
	struct list_head pulses;	/* new buffers not yet applied */
	struct list_head working;	/* buffers in time order */
	struct list_head lazy;		/* rewound lazily */
	bool pulse;
	atomic_t wake;			/* a change that ends a MAIN sleep */
	struct mutex task_lock;
	struct mutex done_lock;		/* one thread completes the pass's tasks at a time */
	struct list_head in_tasks;	/* input tasks queued on the hardware */
	struct list_head async_tasks;	/* output tasks of the async thread */
	struct list_head done_tasks;	/* output tasks finished, to be completed */
	struct sys_cmdq *cmdq;		/* the CMDQ the pass's tasks were last given */
	bool cmdq_refused;		/* mhal refused it a service once */
	unsigned long bind_jiffies, last_task;
	/* the pass graph (engine §8) */
	bool root, delay, ring_in, ring_out, individual, registered;
	bool t_root, t_delay, t_ring_in, t_done;
	atomic_t binds;
	struct list_head graph_node;
	s32 graph_cnt, score;
	u32 phase;
	u32 *autosync_seq;		/* per output port, for HW_AUTOSYNC */
	/* the later barrier (engine §6.4) */
	struct list_head barrier_node;
	bool barrier_due;
	struct sys_cpass *barrier_cp;
	struct sys_task *barrier_task;
	struct sys_rt *barrier_rt;
	u16 barrier_fence;
	u32 doorbell;			/* NeedIndividualWorkThread's word: a register the producer's CMDQ rings */
	u32 applied;			/* new buffers applied, counted */
	/* counters */
	u32 rounds, kicks;
};

struct sys_dev {
	u32 magic;			/* 'MSYS' */
	u32 mod, id, npass, nchn, nin, nout;
	u8 chn_heap, per_chn_wake;
	u32 priority;
	void *usr;
	int (*in_pass)(void *mdev, struct chnport *cp, u32 *pass, u32 *port);
	int (*out_pass)(void *mdev, struct chnport *cp, u32 *pass, u32 *port);
	int (*sram)(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
	int (*sram_preempt)(void *mdev, u32 dev);
	int (*sram_move)(void *mdev, u32 dev);
	struct dev_dumps dumps;
	struct list_head node;
	struct sys_pass pass[MAX_PASS];
	struct sys_chn *chn;
	struct proc_dir_entry *proc;
	struct list_head cmds;
	/* SRAM (engine §9) */
	struct mutex sram_lock;
	u32 sram_state;			/* 0 settled, 1 moved and not yet in every task, 2 changing size */
	bool sram_own;			/* the block is this device's, not its partner's */
	bool sram_movable;		/* AllowPreemptionSram said another device may take it */
	u32 sram_kind;			/* 1: the block was moved out to DRAM */
	u64 sram_pa;
	u32 sram_size;
	u64 sram_old;			/* the internal memory it left, freed once every task has the new address */
	u64 share_pa;
	u32 share_size, share_kind;
	struct sys_dev *partner;		/* VENC 0 and VDEC share one block */
};

#define MAGIC_DEV	0x4D535953
#define MAGIC_PASS	0x4D504153
#define MAGIC_CHN	0x4D43484E
#define MAGIC_CPASS	0x4D434153
#define MAGIC_CMDQ	0x434D4451

/* ======================================================================================================== */
/* Shared state and the calls between the parts                                                              */
/* ======================================================================================================== */

/* sys_main.c */
extern int debug_level;
extern bool self_fence, cmdq_reset;
extern struct mutex api_lock;		/* the /dev/mi_sys calls, one at a time */
extern struct sys_dev *sys_self;	/* our own device SYS/0 */
extern const char *const mod_names[MODULES];
extern const char sys_version[];
int sys_init_count(void);
int sys_exit_count(void);
struct proc_dir_entry *sys_proc_root(void);
void sys_log(int level, const char *fmt, ...) __printf(2, 3);
#define LOG_ERR		1
#define LOG_WRN		2
#define LOG_INFO	5
#define log_err(...)	sys_log(LOG_ERR, __VA_ARGS__)
#define log_wrn(...)	sys_log(LOG_WRN, __VA_ARGS__)
#define log_info(...)	sys_log(LOG_INFO, __VA_ARGS__)
u64 sys_now_us(void);
u64 sys_mono_ns(void);

/* the tag a device's (chn −1) or a channel's memory carries: the device's address and the channel (engine §4.3) */
static inline u64 tag_of(struct sys_dev *d, s32 chn)
{
	u32 lo = (u32)(uintptr_t)d << 16 | (chn >= 0 ? (u32)chn << 9 | 0x8000 : 0);

	return (u64)(0x4D4E0000 | (u32)(uintptr_t)d >> 16) << 32 | lo;
}

/* sys_mem.c — memory (ifaces §7) */
extern bool mmu_on;
int sysmem_init(void);
void sysmem_exit(void);
u64 miu_to_cpu(u64 miu);
u64 cpu_to_miu(u64 cpu);
int mma_alloc(const char *heap, const char *owner, u32 size, u64 *pa, u32 tag_lo, u32 tag_hi);
int mma_free(u64 pa);
void *mem_vmap(u64 pa, u32 size, bool cached);
void mem_vunmap(void *va);
int mem_flush(void *va, u32 size);
int mem_map_user(u64 pa, u32 size, bool cached, void **va);
int mem_unmap_user(void *va, u32 size);
int priv_heap_alloc(struct sys_dev *d, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, bool top);
int priv_heap_free(struct sys_dev *d, u32 chn, u64 pa);
int priv_pool_config(u32 *conf, u32 tag);
void allocator_ref(struct sys_allocator *a);
void allocator_unref(struct sys_allocator *a);
struct sys_allocator *default_allocator(struct sys_chn *c);
struct sys_allocator *meta_allocator(void);
struct sys_allocator *direct_allocator(void);
struct sys_allocator *ring_allocator_create(u32 param);
u32 buf_size(struct buf_conf *c, struct ext_conf *e, u32 *offset, u32 *stride);
void fill_bufinfo(struct buf_info *b, struct buf_conf *c, struct ext_conf *e, u64 pa, bool contiguous);
void fill_bufinfo_planes(struct buf_info *b, struct buf_conf *c, struct ext_conf *e, u64 *pa, u32 planes);
void clear_padding(struct buf_info *b, struct buf_conf *c, struct ext_conf *e);
void generic_allocator_init(struct sys_allocator *a, const struct allocator_ops *ops);
int generic_allocator_on_ref(struct sys_allocator *a);
int generic_allocator_on_unref(struct sys_allocator *a);
void generic_allocation_init(struct sys_allocation *a, const struct allocation_ops *ops);
void generic_allocation_on_ref(struct sys_allocation *a);
void generic_allocation_on_unref(struct sys_allocation *a);
void generic_allocation_on_ref_fn(void *a);
void generic_allocation_on_unref_fn(void *a);
struct proc_dir_entry *mma_proc_dir(void);
int mmaheap_protect(const char *name, u32 *ids, u32 n, u8 on);
extern bool mmu_pool;
extern char *default_config_path;
int buf_map_kernel(struct sys_allocation *a, struct buf_info *b);
int buf_map_user(struct sys_allocation *a, struct buf_info *b);
void buf_unmap_user(struct sys_allocation *a);
int mem_dump_heaps(struct seq_file *s);
int miu_protect_add(u8 idx, u8 kind, const char *clients, u32 start, u32 end, u8 on);
bool miu_protect_enabled(void);
int miu_protect_mma(u8 idx, u64 start, u64 end, u8 on);
int bdma_fill(u64 pa, u32 len, u32 val);
int bdma_copy(u64 dst, u64 src, u32 len);
int bdma_fill_frame(struct frame_data *f, u32 val, struct rect16 *r);
int bdma_blit_frame(struct frame_data *d, struct rect16 *dr, struct frame_data *s, struct rect16 *sr);
int mma_record_user(u64 pa, pid_t tgid, u32 kind);
void mem_charge(u64 tag, s64 bytes);
void mem_charged(u64 tag, u32 *now, u32 *peak);
void mem_charges_forget(struct sys_dev *d);
int mem_dump_chunks(struct dbg h, u64 tag);
int mem_stat(struct dbg h);
int mem_peak_rearm(const char *heap, u32 low, u32 high);
int mem_mmu_debug(const char *what, u32 val);
void mem_mmu_log(u64 mask);
int miu_protect_status(struct seq_file *s);
int miu_whitelists(struct seq_file *s);
int mma_heaps_free(u32 *pages);
int sram_alloc(struct sys_dev *d, u32 size, u64 *pa);
bool sram_compact(u64 *tag, u64 *from, u64 *to);
int mma_retag(u64 pa, u64 tag);
void sys_suspend_mem(void);
int sys_resume_mem(void);

/* sys_dev.c — devices, ports, binding (engine §1–§5) */
extern struct rw_semaphore devs_lock;
extern struct list_head devs;
struct sys_dev *dev_find(u32 mod, u32 id);
void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dev_dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(struct sys_dev *d);
struct sys_in *in_port(struct sys_dev *d, u32 chn, s32 pass, u32 port);
struct sys_out *out_port(struct sys_dev *d, u32 chn, s32 pass, u32 port);
struct sys_in *in_by_chnport(struct chnport *cp);
struct sys_out *out_by_chnport(struct chnport *cp);
bool in_enabled(struct sys_in *p);
bool out_enabled(struct sys_out *p);
int bind_ports(struct chnport *src, struct chnport *dst, u32 src_fps, u32 dst_fps, u32 type, u32 param);
int unbind_ports(struct chnport *src, struct chnport *dst);
int get_bind_by_dest(struct chnport *dst, struct chnport *src, u32 *type);
void port_names(struct sys_dev *d);
void frc_reset_input(struct sys_in *p);
bool frc_accept_alloc(struct sys_in *p, struct sys_out *o);
void frc_step_alloc(struct sys_in *p);
bool frc_accept_dispatch(struct sys_in *p);
void frc_step_dispatch(struct sys_in *p);
void frc_count_out(struct sys_out *o, int block);
void frc_count_in(struct sys_in *p, int block);
void ext_merge(struct ext_conf *to, struct ext_conf *from);
int set_depth(struct sys_out *o, u32 user, u32 queue);

/* sys_flow.c — buffers between ports (engine §4) */
struct bufref *ref_new(struct sys_allocation *a, struct buf_info *info, ref_release_fn rel, void *owner, u32 chn);
struct bufref *ref_dup(struct bufref *r, ref_release_fn rel, void *owner, u32 chn);
void ref_put(struct bufref *r);
struct bufref *realtime_ref(struct buf_conf *c, ref_release_fn rel, void *owner, u32 chn, struct ext_conf *e);
void out_ref_released(struct bufref *r, void *owner);
struct bufref *out_get_buf(struct sys_out *o, struct buf_conf *c, bool *blocked);
void out_rewind(struct bufref *r, bool direct);
void finish_out_task(struct sys_rt *rt, struct sys_otask *t);
void drop_out_task(struct sys_rt *rt, struct sys_otask *t);
int enqueue_to_input(struct sys_rt *rt, struct bufref *r, struct sys_in *p, struct sys_out *from, bool inject);
void apply_pulses(struct sys_pass *dp);
void apply_pulses_latest(struct sys_pass *dp);
int take_inputs(struct sys_task *t, struct sys_cpass *cp, bool lazy, u64 now);
void deliver_lowlat(struct sys_otask *t);
int user_mma_free(u64 pa);
void in_finish_buf(struct bufref *r);
void in_rewind_buf(struct bufref *r, bool lazy);
void fifo_add(struct sys_out *o, struct bufref *r);
void flush_fifo(struct sys_out *o);
void kick_realtime(struct sys_rt *rt, struct sys_otask *t);
void kick_lowlat(struct sys_rt *rt, struct sys_otask *t);
void dispatch_frame_base(struct sys_rt *rt, struct sys_otask *t);
void drain_inputs(struct sys_in *p);
void port_drop_all(struct sys_cpass *cp);
int user_out_get(struct chnport *cp, struct buf_info *info, s32 *handle, u32 flags, pid_t tgid);
int user_out_put(s32 handle);
int user_in_get(struct chnport *cp, struct buf_conf *c, struct buf_info *info, s32 *handle, s32 ms, u32 flags, pid_t tgid);
int user_in_put(s32 handle, struct buf_info *info, bool drop);
int user_inject(s32 handle, struct chnport *dst);
int user_dup(s32 handle, s32 *dup);
int user_picture_set(s32 handle, struct buf_info *info, u32 fps);
int user_picture_enable(s32 handle);
int user_picture_disable(s32 handle);
void handles_free_process(pid_t tgid);
int handles_init(void);
void handles_exit(void);
int map_buf_multi(void *h, struct buf_info *b, s32 *token, u32 a4, u8 flush);
struct buf_info *unmap_buf_multi(void *h, s32 token, u32 a4);
int out_kernel_get(struct chnport *cp, struct buf_info *info, s32 *handle, u32 flags);

/* sys_work.c — threads, tasks, CMDQ (engine §6, §7, §9) */
int pass_threads_start(struct sys_pass *dp);
void pass_threads_stop(struct sys_pass *dp);
void pass_wake(struct sys_pass *dp);
int kick_sync_consumer(struct sys_rt *rt, struct sys_pass *dp, s32 chn);
struct bufref *direct_out_buf(struct sys_otask *t, struct sys_out *o, u32 p);
void direct_buf_done(struct direct_task *dt);
int work_init(void);
void work_exit(void);
int direct_task_run(struct direct_rec *rec, s32 ms);
void cmdq_reset_notify(s32 id);
int cmdq_init(void);
void cmdq_exit(void);
extern bool sram_change;
int sram_debug(struct dbg h);
void set_priority(struct task_struct *t, u32 prio);
void cmdq_counters(struct sys_pass *dp, s32 *id, u32 *kicks, u16 *fence, u32 *idle);
void cmdq_counters_reset(struct sys_pass *dp);
u32 tasks_of_port(struct sys_pass *dp, struct sys_cpass *cp, s32 in_port, s32 out_port, bool done);

/* sys_graph.c — the pass graph (engine §8) */
void graph_read_lock(void);
void graph_read_unlock(void);
void graph_write_lock(void);
void graph_write_unlock(void);
void graph_on_bind(struct sys_in *p);
void graph_on_unbind(struct sys_in *p);
void graph_dirty(void);
void graph_run_now(void);
int graph_init(void);
void graph_exit(void);
int graph_dump_py(struct seq_file *s);
extern bool graph_dump_bind;

/* sys_ring.c — ring pools (engine §10): their exports only */

/* sys_misc.c — /dev/mi_poll, the HW timer, the MI log, the config tables, procfs */
int misc_init(void);
void misc_exit(void);
int poll_dev_init(void);
void poll_dev_exit(void);
void poll_wake(void *obj);
int poll_get(struct sys_out *o, u32 *id);
int config_load(void);
void config_unload(void);
int log_init(void);
void log_exit(void);

/* sys_proc.c — the procfs views and commands (ifaces §10) */
int proc_init(void);
void proc_exit(void);
int dev_proc_create(struct sys_dev *d, struct proc_dir_entry *dir);
void dev_proc_remove(struct sys_dev *d);
void sys_proc_self_commands(struct sys_dev *d);
void dump_wake(void);
void dump_offer(struct sys_in *p, struct bufref *r);
bool frc_debug_wants(struct sys_dev *d, u32 chn, u32 pass, u32 port, int dir);
extern bool sys_backtrace;
int hwtimer_register(void *h, void (*cb)(void *), void *arg, u32 period, u32 *slot);
int hwtimer_unregister(void *h, u32 slot);
int hwtimer_enable(void *h, u32 slot);
int hwtimer_disable(void *h, u32 slot);

/* the exported interface and the functions the files share, each definition checked against its line here */
struct chn_buf_info;
struct cust_ops;
struct mmap_rec;
struct poll_obj;
struct unbind_arg;
typedef int (*poll_state_fn)(void *obj);
typedef void (*poll_release_fn)(void *obj);
void *_MI_SYS_IMPL_GetModDevInfoById(u32 mod, u32 dev, u32 rsv0, u32 rsv1);
int mi_sys_EnableInputPort(void *h, u32 chn, s32 pass, u32 port);
int mi_sys_EnableOutputPort(void *h, u32 chn, s32 pass, u32 port);
int mi_sys_DisableInputPort(void *h, u32 chn, s32 pass, u32 port);
int mi_sys_BlockingDisableInputPort(void *h, u32 chn, s32 pass, u32 port, s32 ms);
int mi_sys_DisableOutputPort(void *h, u32 chn, s32 pass, u32 port);
int mi_sys_BlockingDisableOutputPort(void *h, u32 chn, s32 pass, u32 port, s32 ms);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_SetOutputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e);
int mi_sys_SetInputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e);
int mi_sys_GetOutputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e);
int mi_sys_GetInputPortBufExtConf(void *h, u32 chn, s32 pass, u32 port, struct ext_conf *e);
int mi_sys_SetOutputPortBufClearConf(void *h, u32 chn, s32 pass, u32 port, u8 on);
int mi_sys_SetInputPortBufClearConf(void *h, u32 chn, s32 pass, u32 port, u8 on);
int mi_sys_SetInputPortSidebandMsg(void *h, u32 chn, s32 pass, u32 port, u64 msg);
int mi_sys_GetOutputPortSidebandMsg(void *h, u32 chn, s32 pass, u32 port, u64 *msg);
int mi_sys_SetChnOutputPortDepth(struct chnport *cp, u32 user, u32 queue);
int mi_sys_SetOutputPortUserFIFOBlockMode(void *h, u32 chn, u32 port, u8 on);
int mi_sys_SetOutputPortBufForceAlloc(void *h, u32 chn, u32 port, u8 on);
int mi_sys_EnsureOutportBkRefFifoDepth(void *h, u32 chn, s32 pass, u32 port, u32 n);
int mi_sys_SetOutputPortUsrAllocator(void *h, u32 chn, u32 port, struct sys_allocator *a);
int mi_sys_SetInputPortUsrAllocator(void *h, u32 chn, s32 pass, u32 port, struct sys_allocator *a);
int mi_sys_SetPeerOutputPortCusAllocator(void *h, u32 chn, s32 pass, u32 port, struct sys_allocator *a);
int mi_sys_GetChnBufInfo(void *h, u32 chn, s32 pass, struct chn_buf_info *info);
int mi_sys_UnBindChnPort(u32 soc, struct unbind_arg *a);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_NotifyWakeupISREventByChn(void *h, u32 pass, u32 chn);
int mi_sys_DoDirectBufTask(struct direct_rec *rec, s32 ms);
struct proc_dir_entry *MI_COMMON_RealGetSelfDir(struct proc_dir_entry *dir);
int mi_sys_GetCurPts(u64 *pts);
int mi_sys_MiPts2BootTimePts(u64 pts, u64 *out);
int mi_sys_RecodeTimeStamp(int line, const char *name);
int mi_sys_Init(void);
int mi_sys_Exit(void);
int MI_SYS_Init(u16 soc);
int MI_SYS_Exit(u16 soc);
int MI_SYS_BindChnPort(u16 soc, struct chnport *s, struct chnport *d, u32 sf, u32 df);
int MI_SYS_BindChnPort2(u16 soc, struct chnport *s, struct chnport *d, u32 sf, u32 df, u32 type, u32 param);
int MI_SYS_UnBindChnPort(u16 soc, struct chnport *s, struct chnport *d);
int MI_SYS_GetBindbyDest(u16 soc, struct chnport *d, struct chnport *s, u32 *type);
int MI_SYS_GetVersion(u16 soc, char *v);
int MI_SYS_GetCurPts(u16 soc, u64 *pts);
int MI_SYS_InitPtsBase(u16 soc, u64 pts);
int MI_SYS_SyncPts(u16 soc, u64 pts);
int MI_SYS_SetReg(u16 soc, u32 a, u16 v, u16 m);
int MI_SYS_GetReg(u16 soc, u32 a, u16 *v);
int MI_SYS_ReadUuid(u16 soc, u64 *u);
int MI_SYS_Va2Pa(void *va, u64 *pa);
int MI_SYS_Mmap(u64 pa, u32 size, void **va, u8 cached);
int MI_SYS_Munmap(void *va, u32 size);
int MI_SYS_FlushInvCache(void *va, u32 len);
int MI_SYS_SetChnMMAConf(u16 soc, u32 mod, u32 dev, u32 chn, char *heap);
int MI_SYS_GetChnMMAConf(u16 soc, u32 mod, u32 dev, u32 chn, char *buf, u32 len);
int MI_SYS_ChnInputPortGetBuf(struct chnport *cp, struct buf_conf *c, struct buf_info *b, s32 *h, s32 ms);
int MI_SYS_ChnInputPortPutBuf(s32 h, struct buf_info *b, u8 drop);
int MI_SYS_ChnOutputPortGetBuf(struct chnport *cp, struct buf_info *b, s32 *h);
int MI_SYS_ChnOutputPortPutBuf(s32 h);
int MI_SYS_ChnPortInjectBuf(s32 h, struct chnport *d);
int MI_SYS_SetChnOutputPortDepth(u16 soc, struct chnport *cp, u32 user, u32 queue);
int MI_SYS_GetChnOutputPortDepth(u16 soc, struct chnport *cp, u32 *user, u32 *queue);
int MI_SYS_MMA_Alloc(u16 soc, char *heap, u32 size, u64 *pa);
int MI_SYS_MMA_Free(u16 soc, u64 pa);
int MI_SYS_MemsetPa(u16 soc, u64 pa, u32 v, u32 len);
int MI_SYS_MemcpyPa(u16 soc, u64 d, u64 s, u32 len);
int MI_SYS_BufFillPa(u16 soc, struct frame_data *f, u32 v, struct rect16 *r);
int MI_SYS_BufBlitPa(u16 soc, struct frame_data *d, struct rect16 *dr, struct frame_data *s, struct rect16 *sr);
int MI_SYS_ConfigPrivateMMAPool(u16 soc, void *c);
int MI_SYS_ChnInputPortSetUserPicture(s32 h, struct buf_info *b, u32 *fps);
int MI_SYS_EnableUserPicture(s32 h);
int MI_SYS_DisableUserPicture(s32 h);
int MI_SYS_GetFd(struct chnport *cp, s32 *fd);
int MI_SYS_CloseFd(s32 fd);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *pa);
int mi_sys_MMA_Free(u64 pa);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_Mmap(u64 pa, u32 size, void **va, u8 cached);
int mi_sys_Munmap(void *va, u32 size);
u64 mi_sys_Miu2Cpu_BusAddr(u64 miu);
u64 mi_sys_Cpu2Miu_BusAddr(u64 cpu);
int mi_sys_MemcpyPa(u64 d, u64 s, u32 len);
int mi_sys_MemsetPa(u64 pa, u32 v, u32 len);
int mi_sys_BufFillPa(struct frame_data *f, u32 v, struct rect16 *r);
int mi_sys_BufBlitPa(struct frame_data *d, struct rect16 *dr, struct frame_data *s, struct rect16 *sr);
int mi_sys_SetMiuProtect(u8 miu, u8 blk, const char *ids, u32 start, u32 end, u8 on);
int mi_sys_setMiuProtectMMa(const char *heap, u32 *ids, u32 n, u8 on);
int mi_sys_IsMmuMma(u8 *on);
int mi_sys_GetChnMMAConf(u32 mod, u32 dev, u32 chn, char *buf, u32 len);
int mi_sys_GetModuleMMaHeapName(struct sys_dev *d, char *name, u32 len, u32 size);
int mi_sys_PrivateDevChnHeapAlloc(struct sys_dev *d, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8
	top);
int mi_sys_PrivateDevChnHeapFree(struct sys_dev *d, u32 chn, u64 pa);
int mi_sys_FreeMMAPReservedArea(const char *name);
struct mm_struct *mi_sys_GetCur_UserMapCtx(void);
int mi_sys_Read_Uuid(u64 *u);
void mi_sys_ProductHashGuard(void);
struct sys_allocation *mi_sys_AllocMMALowLevelBufAllocation(struct sys_dev *d, u32 chn, struct buf_conf *c);
int mi_sys_ChnOutputPortGetBufPa(struct chnport *cp, struct buf_info *b, s32 *h, u32 flags);
int mi_sys_ChnOutputPortPutBuf(s32 h);
int mi_sys_ChnOutputPortPutBufPa(s32 h);
int mi_sys_MmapBufToMultiUserVirAddr(void *h, struct buf_info *b, s32 *token, u32 a4, u8 flush);
struct buf_info *mi_sys_UnmapBufToMultiUserVirAddr(void *h, s32 token, struct buf_info **b, u32 a4);
int MI_COMMON_CreatePoll(struct poll_obj **slot, poll_state_fn state, poll_release_fn release);
int MI_COMMON_PollRelease(struct poll_obj **slot);
int MI_COMMON_WakeUpClient(struct poll_obj *o);
int poll_close(int fd);
int mi_sys_RegisterHwTimer(void *h, void (*cb)(void *), void *arg, u32 period, u32 *slot);
int mi_sys_UnRegisterHwTimer(void *h, u32 slot);
int mi_sys_EnableTimer(void *h, u32 slot);
int mi_sys_DisableTimer(void *h, u32 slot);
int mi_sys_ModTimer(void *h, u32 slot, u32 period);
int MI_COMMON_Print(const char *fmt, ...);
int MI_COMMON_Info(const char *fmt, ...);
int MI_COMMON_Warning(const char *fmt, ...);
int MI_COMMON_Error(const char *fmt, ...);
int MI_SYS_LOG_IMPL_PrintLog(const char *fmt, ...);
int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_rec **out);
int MI_SYSCFG_GetMemoryInfo(void **out);
void *MI_SYSCFG_GetPanelInfo(u32 intf, u32 timing);
void *MI_SYSCFG_GetPqTbl(u32 *size);
u8 MI_SYSCFG_GetDLCTableCount(void);
int MI_COMMON_SetupDebugFile(const char *name, void *set, void *show);
int MI_COMMON_UnloadDebugFile(const char *name);
int MI_COMMON_SetupDebugRawFile(const char *name, void *set, void *show);
int MI_COMMON_UnloadDebugRawFile(const char *name);
int heap_exists(const char *name);
struct sys_allocator *mi_sys_cust_allocator_create(const char *name, struct cust_ops *ops, void *priv);
int mi_sys_RingPool_Create(void *h, u32 chn, u32 unused, const char *owner, struct ring_config *cfg, void **out);
int mi_sys_RingPool_Destroy(void *h, u32 chn, void *handle);
int mi_sys_RingPool_EnsureTailSpaceTimeout(void *h, s32 ms, struct ring_content *out, struct ring_content *hint, u8
	reset_empty);
int mi_sys_RingPool_EnsureTailSpaceInISR(void *h, struct ring_content *out, struct ring_content *hint, u8 reset_empty);
int mi_sys_RingPool_AppendTailContentTailRecord(void *h, u32 chn, u8 isr, u8 close, struct ring_content *c);
int mi_sys_RingPool_GetHeadRecordTimeout(void *h, u32 chn, struct ring_content *out, u8 mark, s32 ms);
int mi_sys_Ringpool_GetHeadRecordInISR(void *h, u32 chn, struct ring_content *out, u8 mark);
int mi_sys_RingPool_GetHeadRecordUnrelease(void *h, u32 chn, struct ring_content *out, u32 unused, s32 ms);
int mi_sys_RingPool_ReleaseHeadRecord(void *h, u32 chn, u8 isr);
int mi_sys_RingPool_ReleaseTailRecord(void *h, u8 isr);
int mi_sys_RingPool_CancelUnFinishedTailRecord(void *h, struct ring_content *c, u8 isr, u8 lock);
int mi_sys_Ringpool_GetRecordTotalNum(void *h, u32 chn, u8 isr, u32 *n);
int mi_sys_Ringpool_GetRecordUnreadNum(void *h, u32 chn, u8 isr, u32 *n);
int mi_sys_Ringpool_GetHeadRecordTotalNum(void *h, u32 chn, u8 isr, u32 *n);
int mi_sys_RingPool_GetRingPoolTotalSpace(void *h, struct ring_content *out);
int mi_sys_RingPool_GetRingPoolConfig(void *h, struct ring_config *cfg);
int mi_sys_RingPool_SetRecordMinAllocSize(void *h, u32 size);
int mi_sys_RingPool_DumpRecordInfo(void *h);
int ring_init(void);
void ring_exit(void);
int mi_sys_RegistCommand(const char *name, u32 max_args, cmd_fn fn, struct sys_dev *d);

#endif
