/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_vif: what its parts share — the vendor's mhal and mi_sys calls it stands on, the user ABI, and the module's
 * state. The vendor's module: docs/firmware/components/mi-capture.md §1, §3 («spec»); mhal's side: mhal-vif.md §9–§12
 * («mhal»); mi_sys's: mi_sys-1-engine.md («engine»).
 */
#ifndef MICROCAM_VIF_H
#define MICROCAM_VIF_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/timer.h>
#include <linux/proc_fs.h>
#include <microcam_linux.h>

/* ---- mhal VIF (mhal §9): 0 done, anything else refused ---- */
struct vif_mem {		/* what mhal takes its own buffers through (mhal §9.2) */
	int (*alloc)(u32 dev, const char *owner, u32 size, u64 *pa);
	int (*free)(u32 dev, u64 pa);
	void *(*map)(u64 pa, u32 size, u8 cached);
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
};
struct mhal_group {		/* 0x30 bytes (mhal §9.2) */
	u32 intf, work, hdr, clk_edge;
	u32 rsv[6];
	u32 mclk, scan;
};
struct mhal_dev {		/* 0x28 bytes (mhal §9.3) */
	u16 x, y, w, h;
	u32 fmt, precision;
	u32 interlaced;
	u32 rsv[5];
};
struct mhal_pipe {		/* 8 bytes (mhal §9.4) */
	u32 on;
	u32 halve;		/* YUV horizontal ½: the device's H2T1P */
};
struct mhal_port {		/* 0x28 bytes (mhal §9.5) */
	u32 on, fbc;
	u16 x, y, w, h;
	u32 out_h, out_w;
	u32 frames;		/* 0 realtime, 1 into DRAM */
	u32 fmt, rate, both_fields;
};
struct ring_elem {		/* one DRAM frame through mhal's queue, 0x58 bytes (mhal §12.3) */
	u64 pa[2];
	u32 rsv0[4];
	u32 stride[2];
	u16 x, y, w, h;
	u64 pts;		/* the frame's, from the dequeue */
	u32 kind;		/* 3 as mi_vif queues it */
	u32 field;
	u32 buf;		/* the mi_sys buffer the frame goes to: given back by the dequeue */
	u32 fmt, precision;
	u32 id_lo, id_hi;	/* the frame's number, from the dequeue */
	u32 error;
};
struct port_stat {		/* MHal_VIF_PortStatQuery's, 0x34 bytes (mhal §12.5) */
	u32 vb_fail;
	u8 fill, queue, dequeue, rsv;
	u32 starts, done, dropped;
	u32 in_w, in_h, out_w, out_h, sub_w, sub_h;
	u8 slots[8];
};
struct pad_mux { u32 pad, plane[4]; };	/* the group's devices → a sensor pad's planes (spec §3.7) */
typedef void (*vif_event)(u32 chn, u32 type, void *elem, void *data);
enum { EV_START = 0, EV_END = 1, EV_LINE = 2, EV_FIFO = 4 };

int MHal_VIF_Init(void);
int MHal_VIF_Deinit(void);
int MHal_VIF_GroupSetConfig(u32 g, struct mhal_group *c, struct vif_mem *m);
int MHal_VIF_GroupEnable(u32 g);
int MHal_VIF_GroupDisable(u32 g);
int MHal_VIF_GroupReset(u32 g, u32 kind);
int MHal_VIF_DevSetConfig(u32 dev, struct mhal_dev *c);
int MHal_VIF_DevEnable(u32 dev);
int MHal_VIF_DevDisable(u32 dev);
int MHal_VIF_DevReset(u32 dev, u32 kind);
int MHal_VIF_PipeSetConfig(u32 dev, u32 pipe, struct mhal_pipe *c);
int MHal_VIF_PortSetConfig(u32 pipe, u32 port, struct mhal_port *c);
int MHal_VIF_InputMask(u32 dev, u32 masked);
int MHal_VIF_GetInputMask(u32 dev, u8 *masked);
int MHal_VIF_RegisterEventCallback(u32 dev, u32 type, vif_event fn, u32 rsv, void *data);
int MHal_VIF_RegisterGetPtsCallback(int (*fn)(u64 *pts));
int MHal_VIF_PortStatQuery(u32 pipe, u32 port, struct port_stat *st);
int MHal_VIF_QueueFrameBuffer(u32 dev, u32 port, struct ring_elem *e);
int MHal_VIF_DequeueFrameBuffer(u32 dev, u32 port, struct ring_elem *e);
int MHal_VIF_QueryFrames(u32 dev, u32 port, u32 *n);
int MHal_VIF_SetVIFDev2SensorPadMux(u32 g, struct pad_mux *m);
int MHal_VIF_GetVIFDev2SensorPadMux(u32 g, struct pad_mux *m);

/* ---- mi_sys (engine §2, §4, §5; mi_sys-2-interfaces.md §6) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
#define P(...) h.print(h, __VA_ARGS__)
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

struct chnport { u32 mod, dev, chn, port; };		/* MI_SYS_ChnPort_t */
struct chnport5 { u32 mod, dev, chn, pass, port; };	/* the same inside the kernel (engine §1.1) */
struct bind_attr { u32 lcm[3], type, param; };

struct pass {			/* the pass callback table, 0x98 bytes (engine §2.3); a source fills the output side */
	void *in_pre, *in_meta, *in_enqueue, *in_barrier;
	void *out_meta;
	int (*out_enqueue)(void *cmdq, u32 *task, void *usr);
	int (*out_barrier)(void *cmdq, u32 *task, void *usr);
	void *in_check, *in_dequeue;
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_poll)(void *mdev, u8 *meta, u32 rsv, void *usr);
	void *own_thread, *reject_cmdq, *barrier_bypass, *rsv;
	void *in_caps;
	int (*out_caps)(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, struct chnport5 *self, struct chnport5 *peer, struct bind_attr *a, void *usr);
	void *bind_in_after, *unbind_in;
	int (*unbind_in_after)(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr);
	int (*bind_out)(void *mdev, struct chnport5 *self, struct chnport5 *peer, struct bind_attr *a, void *usr);
	void *bind_out_after, *unbind_out;
	int (*unbind_out_after)(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr);
	void *more[9];
	u32 tasks;
	u16 thread_ms, timeout_ms;
	void *reset;
};
struct dev_info {		/* the registration record, 0x298 bytes (engine §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *in_pass, *out_pass, *sram, *sram_preempt, *sram_move;
	struct pass pass[4];
};
struct ext_conf { u16 stride_align, luma_align, chroma_align; u8 flag, rsv; };

/* MI_SYS_BufInfo_t as this build lays it out (spec §3.8) */
struct sub_plane {		/* one stitched group's part of a multi-plane buffer, 0x38 bytes */
	u32 fmt, rsv;
	u32 id_lo, id_hi;
	u16 w, h;
	u32 rsv1[3];
	u64 pa[2];
	u16 stride[2];
	u32 size;
};
struct buf_info {
	u64 pts;
	u32 side_lo, side_hi;	/* the sideband message (engine §5) */
	u32 kind;		/* 1 FRAME, 3 MULTIPLANE */
	u32 rsv0[3];
	union {
		struct {
			u32 rsv;
			u32 fmt, compress, scan, field, layout;
			u16 w, h;
			void *va[3];
			u64 pa[3];
			u32 stride[3], size;
			u32 rsv1[3];
			u16 crop_x, crop_y, crop_w, crop_h;
		} f;
		struct {
			u8 planes, rsv[7];
			struct sub_plane p[4];
		} m;
	};
};
#define BUF_FRAME	1
#define BUF_PLANES	3
enum { LAYOUT_REALTIME = 0, LAYOUT_RING = 1, LAYOUT_NORMAL = 2 };
enum { BIND_FRAME = 1, BIND_REALTIME = 4, BIND_RING = 0x10 };

/* the buffer one output port asks for in OnPollingAsyncOutputTaskConfig's block (engine §4.1) */
struct buf_conf {
	u32 kind, flags;
	u64 pts;
	u8 rsv0[8];
	union {
		struct { u16 w, h; u32 scan, fmt, compress; } f;
		struct { u8 planes, rsv[3]; u16 w, h; u32 rsv1, fmt, compress; } m;
	};
	u8 rsv1[0x78 - 0x2c];
};
struct poll_meta {
	u32 rsv;
	u8 want[8];		/* the port wants a buffer */
	u8 rsv1[0xc];
	struct buf_conf conf[8];
};

/* the task words mi_sys hands the callbacks (engine §1.2) */
#define T_CHN		0
#define T_SEQ		2		/* the module's own number for the task */
#define T_OUT_BUF(p)	(0xd + (p))	/* the port's struct buf_info *, or 0 */
#define T_NO_BUF	0x2c		/* byte offset of eight flags: the port got no buffer (rate control) */
#define T_REWIND	0x56		/* byte offset of eight flags: the port's buffer goes back unused */
#define TB(t, off)	(((u8 *)(t))[off])

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_SetOutputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *e);
int mi_sys_GetOutputPortSidebandMsg(void *h, u32 chn, u32 pass, u32 port, u64 *msg);
int mi_sys_UnBindChnPort(struct chnport *src, struct chnport *dst);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_GetCurPts(u64 *pts);
int mi_sys_RecodeTimeStamp(u32 line, const char *name);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);

/* the ISP's sideband word on VIF's port 0 once it takes realtime tasks (spec §3.8) */
static inline bool isp_ready(u64 msg)
{
	return (msg >> 61) == 4 && (msg & 1);
}

/* ---- the user ABI (spec §3.3; mi-user-abi.md §4) ---- */
#define E(x) ((int)(0xA0062000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_NOT_CONFIG	E(0x07)
#define E_NOT_SUPPORT	E(0x08)
#define E_PORTID	E(0x80)
#define E_DEV_OFF	E(0x81)
#define E_DEV_ON	E(0x82)
#define E_PORT_ON	E(0x84)
#define E_BARE		0x1f		/* the bare number some refusals answer: not an MI code */
#define POLL_NOTHING	0x1c		/* OnPollingAsyncOutputTaskConfig: no port wants a buffer */

#define MOD_VIF		6
#define MOD_ISP		0x21
#define MOD_SCL		0x22
#define MOD_NONE	0x24		/* a port's peer once unbound */

#define GROUPS		4
#define GROUP_DEVS	4
#define DEVS		(GROUPS * GROUP_DEVS)
#define PORTS		2
#define PIPES		8
#define NONE		0xff		/* no pipe, no owner */
#define REWIND_MAX	100		/* asking rounds in a row before one is answered «nothing» */

struct u_rect { u16 x, y, w, h; };
struct u_size { u16 w, h; };
struct u_group {		/* MI_VIF_GroupAttr_t */
	u32 intf, work, hdr, clk_edge, mclk, scan;
	u32 stitch;		/* the groups the group's devices take their planes from */
};
struct u_dev {			/* MI_VIF_DevAttr_t */
	u32 pixel;
	struct u_rect rect;
	u32 field;
	u8 halve, rsv[3];	/* H2T1P */
};
struct u_port {			/* MI_VIF_OutputPortAttr_t */
	struct u_rect cap;
	struct u_size dest;
	u32 pixel, rate;
};
struct u_stat {			/* MI_VIF_DevPortStat_t */
	u8 on, rsv[3];
	u32 starts, fps, lost, vb_fail, w, h;
};
struct u_status {		/* MI_VIF_DevStatus_t */
	u32 group;
	u8 created, rsv[3];
	u32 on, pad, plane;
};
struct u_callback {		/* MI_VIF_CallBackParam_t, and the node a registered one becomes */
	u32 mode, irq;
	void (*fn)(u64 data);
	u32 data_lo, data_hi;
	struct list_head link;
};

/* ---- state ---- */

struct vif_port {
	bool on;
	u8 id;
	struct u_port now;	/* what the frames are made with: `set` taken at each poll */
	struct u_port set;	/* SetOutputPortAttr's */
	u32 fbc;		/* the frames go compressed */
	u32 mhal_fmt, precision;
	u64 frame_id;		/* of the last frame dequeued */
	atomic_t in_flight;
	u16 depth;		/* initatom: tasks in flight before the poll stops asking */
	struct chnport5 peer;
	struct bind_attr bind;
	u32 ready;		/* frames mhal holds for the port */
	u8 seen;		/* set from the first task's no-buffer flag: from then on one task a frame */
	u32 extra_lines;
	u32 fps_n;
	u64 fps_since, fps_now;	/* µs */
	u8 fps, fps_hundredths;
	u32 no_buf;		/* tasks the port got no buffer in */
	u32 delivered;
	u32 dump_left;
	char dump_path[0x80];
	u8 erase;		/* erasebuffer: zero each DRAM buffer before it is queued */
	u8 fps_min, fps_min_frac;
	u64 last_pts;
	u64 pts_max, pts_min;	/* ptsth's window: a DRAM frame's PTS step outside it is logged; max 0: no upper end */
	u64 addr0;		/* buffers queued without an address */
	bool drop;		/* the port is going off and its frames stopped: each task's check answers it dropped */
};

struct vif_dev {
	/* kept for the module's life */
	struct list_head on_start, on_end, on_line;	/* callbacks of in-kernel users (spec §3.12) */
	spinlock_t start_lock, end_lock, line_lock;
	struct timer_list timer;	/* usetimer */
	/* from here on cleared as its group is made and taken down */
	u32 id;			/* the device SetDevAttr named: a stitched device holds its master's */
	bool on;
	void *sys;		/* mi_sys device: master devices only */
	struct u_dev attr;
	struct mhal_dev cfg;	/* what mhal was last given */
	struct vif_port ports[PORTS];
	struct rw_semaphore lock;	/* the ioctls write, mi_sys's callbacks read */
	u32 pipe;		/* NONE until a task claims one */
	u8 want_pipe;		/* NONE: any */
	bool masked;		/* the input was masked by us and waits to be let through */
	bool keep_timer;	/* usetimer's pulse runs on past its sixth tick */
	u32 starts;		/* frame starts */
	u32 seq;		/* tasks queued */
	u32 n_poll, n_enq, n_barrier, n_check, n_deq;
	u32 polled;		/* the frame start the last asking poll answered */
	u32 master;
	u32 streak;		/* asking rounds in a row */
	u32 n_drop;
	u8 class;		/* pipes it may take: those of the same class */
};
#define DEV_CLEARED	offsetof(struct vif_dev, id)

struct vif_group {
	u8 id;
	bool created;
	bool live;		/* set up in mhal: taken down at destroy */
	struct u_group attr;
	u32 planes;		/* groups stitched into its devices' buffers */
	struct vif_dev devs[GROUP_DEVS];
};

struct vif_pipe {
	u8 owner;		/* NONE: free */
	bool claimed;
	struct mhal_pipe cfg;	/* its `on` also tells «configured» */
	u32 rank;		/* the search takes the lowest */
	struct mhal_port ports[PORTS];
	u8 class;
};

extern struct vif_group groups[GROUPS];
extern struct vif_mem vif_mem;
extern struct vif_pipe pipes[PIPES];
extern struct mutex api, pipe_lock;
extern struct proc_dir_entry *vif_dir;
extern u32 chip, chip_rev;
extern bool port1_errata;	/* M6 revision 0: inputs are let through only once every port is set up */
extern u16 fifo_full;		/* FIFO-full recoveries pending (the fifofull command) */
extern u32 fifo_full_dev;
extern u32 want_pipe[DEVS];
extern bool use_reset, fbc_mode, support_irq;
extern unsigned int thread_priority;

static inline struct vif_dev *dev_of(u32 dev)
{
	return &groups[(dev >> 2) & (GROUPS - 1)].devs[dev & 3];
}
static inline struct vif_group *group_of(u32 dev)
{
	return &groups[(dev >> 2) & (GROUPS - 1)];
}
#define for_each_stitched(g, u) for (u = 0; u < GROUPS; u++) if ((g)->attr.stitch & BIT(u))
u64 now_us(void);
int pixel_to_mhal(u32 pixel, u32 *fmt, u32 *precision);
const char *pixel_name(u32 pixel, char *buf);

/* vif_dev.c */
int vif_init(void);
int vif_deinit(void);
int group_create(u32 g, struct u_group *a);
int group_create_ext(u32 g, struct u_group *a, struct pad_mux *m);
int group_destroy(u32 g);
int group_get(u32 g, struct u_group *a);
int dev_set(u32 dev, struct u_dev *a);
int dev_get(u32 dev, struct u_dev *a);
int dev_enable(u32 dev);
int dev_disable(u32 dev);
int port_set(u32 dev, u32 port, struct u_port *a);
int port_get(u32 dev, u32 port, struct u_port *a);
int port_enable(u32 dev, u32 port);
int port_disable(u32 dev, u32 port);
int dev_query(u32 dev, u32 port, struct u_stat *s);
int dev_status(u32 dev, struct u_status *s);
int callback_add(u32 dev, struct u_callback *c);
int callback_remove(u32 dev, struct u_callback *c);

/* vif_task.c */
extern const struct pass vif_pass;
int unmask_input(u32 dev);
void frame_start(struct vif_dev *d);
void on_start(u32 chn, u32 type, void *elem, void *data);
void on_end(u32 chn, u32 type, void *elem, void *data);
void on_line(u32 chn, u32 type, void *elem, void *data);
void on_fifo_full(u32 chn, u32 type, void *elem, void *data);

/* vif_proc.c */
extern struct dumps vif_dumps;
void proc_register(void *sys);
void tick(struct timer_list *t);
void frame_dump(struct vif_dev *d, u32 *task);

/* the exported interface, the vendor's */
int MI_VIF_CreateDevGroup(u32 g, struct u_group *a);
int MI_VIF_CreateDevGroupExt(u32 g, struct u_group *a, struct pad_mux *m);
int MI_VIF_DestroyDevGroup(u32 g);
int MI_VIF_GetDevGroupAttr(u32 g, struct u_group *a);
int MI_VIF_SetDevAttr(u32 dev, struct u_dev *a);
int MI_VIF_GetDevAttr(u32 dev, struct u_dev *a);
int MI_VIF_EnableDev(u32 dev);
int MI_VIF_DisableDev(u32 dev);
int MI_VIF_GetDevStatus(u32 dev, struct u_status *s);
int MI_VIF_SetOutputPortAttr(u32 dev, u32 port, struct u_port *a);
int MI_VIF_GetOutputPortAttr(u32 dev, u32 port, struct u_port *a);
int MI_VIF_EnableOutputPort(u32 dev, u32 port);
int MI_VIF_DisableOutputPort(u32 dev, u32 port);
int MI_VIF_Query(u32 dev, u32 port, struct u_stat *s);
int MI_VIF_CallBackTask_Register(u32 dev, struct u_callback *c);
int MI_VIF_CallBackTask_UnRegister(u32 dev, struct u_callback *c);

#endif
