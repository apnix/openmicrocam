/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_vdisp: what its parts share — the mi_sys interface it stands on, the user ABI, the state.
 * The vendor's module: docs/firmware/components/mi_vdisp-mi_shadow.md §2–§5 («spec»).
 */
#ifndef MICROCAM_VDISP_H
#define MICROCAM_VDISP_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/timer.h>
#include <linux/proc_fs.h>
#include <microcam_linux.h>

/* ---- mi_sys (mi_sys-1-engine.md §2–§4, mi_sys-2-interfaces.md §6.1, §7.6) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg { dbg_print print; void *file; };
#define P(...) h.print(h, __VA_ARGS__)
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

struct port5 { u32 mod, dev, chn, pass, port; };	/* the port record bind callbacks get */
struct chnport { u32 mod, dev, chn, port; };
struct bind_caps { u32 lcm[3], types, lowest; };
#define BIND_FRAME	1

struct pass {				/* 0x98 bytes */
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	int (*in_meta)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_enqueue)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	int (*out_meta)(void *cmdq, u32 *task, void *usr);
	int (*out_enqueue)(void *cmdq, u32 *task, void *usr);
	int (*out_barrier)(void *cmdq, u32 *task, void *usr);
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_poll)(void *cmdq, u32 *cfg, u32 one, void *usr);
	int (*own_thread)(void *mdev, void *graph, void *usr);
	void *reject_cmdq, *barrier_bypass, *rsv3c;
	int (*in_caps)(void *mdev, struct port5 *self, struct port5 *peer, struct bind_caps *c, void *usr);
	int (*out_caps)(void *mdev, struct port5 *self, struct port5 *peer, struct bind_caps *c, void *usr);
	void *bind_in;
	int (*bind_in_after)(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr);
	int (*unbind_in)(void *mdev, struct port5 *self, struct port5 *peer, void *usr);
	void *unbind_in_after, *bind_out;
	int (*bind_out_after)(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr);
	int (*unbind_out)(void *mdev, struct port5 *self, struct port5 *peer, void *usr);
	void *unbind_out_after;
	int (*released)(void *mdev, struct chnport *cp, void *buf);
	void *more[7];
	void *self_barrier;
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

struct frame_data {			/* MI_SYS_FrameData_t, 0x68 bytes */
	u32 tile, fmt, compress, scan, field, layout;
	u16 w, h;
	u32 va[3];
	u64 pa[3];
	u32 stride[3];
	u32 size;
	u8 rest[0x68 - 0x50];
};
struct buf_info {			/* MI_SYS_BufInfo_t, 0x108 bytes */
	u64 pts;
	u32 side_lo, side_hi;
	u32 kind;
	u8 eos, usr, rsv0[2];
	u32 seq;
	u8 drop, rsv1[3];
	struct frame_data frame;
	u8 rest[0x108 - 0x88];
};
struct buf_conf {			/* MI_SYS_BufConf_t, 0x78 bytes */
	u32 kind, flags;
	u64 pts;
	u8 direct, rsv0[7];
	u16 w, h;
	u32 scan, fmt, compress;
	u8 rest[0x78 - 0x28];
};
struct rect16 { u16 x, y, w, h; };
#define BUF_FRAME	1

/* mi_sys's generic allocator and allocation headers (mi_sys-2-interfaces.md §7.6) */
struct alloc_head { u8 generic[0x20]; };
struct allocation_head { u8 generic[0x28]; struct buf_info info; u32 misys[2]; };

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_EnsureOutportBkRefFifoDepth(void *h, u32 chn, u32 pass, u32 port, u32 n);
int mi_sys_GetInputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *e);
int mi_sys_SetInputPortUsrAllocator(void *h, u32 chn, u32 pass, u32 port, void *allocator);
int mi_sys_SetPeerOutputPortCusAllocator(void *h, u32 chn, u32 pass, u32 port, void *allocator);
int mi_sys_BufFillPa(struct frame_data *f, u32 colour, struct rect16 *r);
int mi_sys_BufBlitPa(struct frame_data *dst, struct rect16 *dr, struct frame_data *src, struct rect16 *sr);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
int mi_sys_Mmap(u64 pa, u32 size, void **va, u8 cached);
int mi_sys_Munmap(void *va, u32 size);
void mi_sys_UnVmap(void *va);
void generic_allocator_init(void *allocator, void *ops);
int generic_allocator_on_ref(void *a);
int generic_allocator_on_unref(void *a);
void generic_allocation_init(void *allocation, void *ops);
void generic_allocation_on_ref(void *a);
void generic_allocation_on_unref(void *a);

/* ---- the user ABI (spec §2.2, §3.3) ---- */
#define MOD_VDISP	0x0e
#define E(x)		((int)(0xA00E2000u | (x)))
#define E_DEVID		E(0x01)
#define E_PARAM		E(0x03)
#define E_NOT_CONFIG	E(0x07)
#define E_FORMAT	E(0x08)
#define E_NOT_INIT	E(0x15)
#define E_INITED	E(0x16)
#define E_CHN_ON	E(0x18)
#define E_NOT_STOPPED	E(0x1B)
#define E_FAILED	E(0x1F)
#define E_OPEN		E(0x240)
#define E_NOT_OPEN	E(0x241)
#define E_NOT_CLOSED	E(0x242)
#define E_BOUND		E(0x243)

#define DEVS		4
#define CHNS		20
#define NORMAL		16		/* channels 0–15 write into the output frame; 16–19 are copied over it */
#define F_YUYV		0x00
#define F_NV12		0x0b

struct u_out {				/* MI_VDISP_OutputPortAttr_t, 0x20 bytes */
	u32 bg, fmt;
	u64 pts;
	u32 rate, w, h, rsv;
};
struct u_chn {				/* MI_VDISP_InputChnAttr_t, 0x14 bytes */
	u32 x, y, w, h, free_run;
};

/* ---- state ---- */
enum { DEV_CLOSED, DEV_OPEN, DEV_STARTED, DEV_STOPPED, DEV_CLOSING };
enum { CHN_UNSET, CHN_SET, CHN_ON, CHN_OFF };
enum { F_SKIP = 1, F_COMPLETE = 2, F_FRESH = 4 };

struct rect { u32 x, y, w, h; };

/* one output frame mi_sys gave us: where it is, who has written into it */
struct vframe {
	struct list_head node;		/* on the device's queue, oldest first */
	u32 id;
	u32 flags;
	u32 fmt, w, h, planes, size;
	u64 pa[2];
	u32 stride[2];
	u64 pts;
	u32 taken, filled, drawn;	/* channel bits: allocated into, released, released with picture */
	u32 inflight;			/* places handed out and not yet released */
	u32 nrects;
	struct rect rects[CHNS];	/* what the normal channels drew */
};

struct vdisp_dev;

/* the allocator mi_sys calls for one normal channel's producer */
struct valloc {
	struct alloc_head head;
	struct vdisp_dev *d;
	u32 chn;
};

/* one place in an output frame lent to a producer */
struct vplace {
	struct allocation_head head;
	struct hlist_node hash;
	struct vdisp_dev *d;
	struct vframe *f;
	u32 chn;
	struct rect r;
	void *kva, *uva;		/* the whole frame mapped for the kernel / the user */
	u32 map_len;
};

struct overlay_buf { struct list_head node; struct buf_info *b; bool copied; };

struct vchn {
	struct u_chn a;
	u32 state;
	bool bound;
	struct chnport peer;
	/* normal channels: their place in the frames */
	bool place;			/* a rectangle is registered */
	bool place_on;			/* producers may allocate */
	struct vframe *target;		/* the frame its next allocation goes into; NULL: the next queued */
	bool pts_set;
	s64 pts_off;
	u32 early;
	u32 first_id;			/* the first frame with its current rectangle */
	u64 allocs;
	/* overlay channels */
	struct list_head overlays;
	bool overlay_on;
	u64 recv;
	bool dump_in;
	char dump_dir[0x80];
	struct file *dump_file;
	loff_t dump_pos;
};

struct vdisp_dev {
	u32 id;
	u32 state;
	void *sys;
	struct mutex lock;		/* control calls and the composing thread's frame work */
	spinlock_t q;			/* frames, places, overlay lists: the allocation callbacks may run anywhere */
	struct vchn chn[CHNS];
	bool out_set, out_bound;
	struct u_out out;
	u64 next_pts, interval_us, deadline_us, sent;
	struct list_head frames;
	u32 nframes, next_id;
	bool accepting;
	struct vframe *prev;		/* the last finished frame, kept for copies from it */
	u32 enabled_mask;		/* normal channels whose rectangle a frame waits for */
	atomic_t allocators;
	struct timer_list timer;
	bool timer_on;
	struct hlist_head places[64];
	bool dump_out;
	char dump_dir[0x80];
	struct file *dump_file;
	loff_t dump_pos;
};

extern struct vdisp_dev devs[DEVS];
extern struct mutex api;
extern bool inited;
extern unsigned short bufq_depth;
extern struct proc_dir_entry *vdisp_dir;
extern struct dumps vdisp_dumps;
u64 now_us(void);

/* vdisp_main.c */
int vd_init(void);
int vd_exit(void);
int vd_open(u32 dev);
int vd_close(u32 dev);
int vd_set_out(u32 dev, u32 port, struct u_out *a);
int vd_get_out(u32 dev, u32 port, struct u_out *a);
int vd_set_chn(u32 dev, u32 chn, struct u_chn *a);
int vd_get_chn(u32 dev, u32 chn, struct u_chn *a);
int vd_enable(u32 dev, u32 chn);
int vd_disable(u32 dev, u32 chn);
int vd_start(u32 dev);
int vd_stop(u32 dev);

/* vdisp_frame.c */
extern const struct pass vdisp_pass;
struct valloc *valloc_new(struct vdisp_dev *d, u32 chn);
void valloc_put(struct valloc *a);
void place_set(struct vdisp_dev *d, u32 chn);
void place_enable(struct vdisp_dev *d, u32 chn, bool on);
void frames_accept(struct vdisp_dev *d, bool on);
bool frames_busy(struct vdisp_dev *d);
void frames_drop(struct vdisp_dev *d);
void overlays_drop(struct vdisp_dev *d, u32 chn);
void check_alignment(struct vdisp_dev *d, u32 chn);
void vdisp_frame_init(void);

/* vdisp_proc.c */
void proc_commands(struct vdisp_dev *d);
void dump_out_frame(struct vdisp_dev *d, struct vframe *f);
void dump_out_close(struct vdisp_dev *d);
int dump_out_open(struct vdisp_dev *d);
void dump_in_open(struct vdisp_dev *d, u32 chn);
void dump_in_close(struct vdisp_dev *d, u32 chn);
void dump_in_frame(struct vdisp_dev *d, u32 chn, u32 fmt, const u64 *pa, const u32 *stride, struct rect *r);

#endif
