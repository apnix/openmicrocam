/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_scl: what its parts share — the vendor's mhal and mi_sys calls it stands on, the user ABI, and the module's
 * state. The vendor's module: docs/firmware/components/mi-capture.md §1, §6 («spec»); mhal's side:
 * mhal-scl-jpe-cmdq.md §3 («mhal»); mi_sys's: mi_sys-1-engine.md («engine»).
 */
#ifndef MICROCAM_SCL_H
#define MICROCAM_SCL_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/proc_fs.h>
#include <linux/irqreturn.h>
#include <microcam_linux.h>

/* ---- mhal SCL (mhal §3.5): every call answers 1 for done, 0 for refused ---- */
struct mhal_mem {		/* what mhal takes its memory through */
	int (*alloc)(const char *name, u32 size, u64 *pa);
	int (*free)(u64 pa);
	void *(*map)(u64 pa, u32 size, u8 cached);
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
};
struct mhal_irq {		/* one interrupt source of a pipe */
	u32 rsv;
	u32 mode;		/* the IRQ mode bits */
	u32 pipe;		/* the pipe's input: 0 ISP, 1 frame, 2 VIF, 3 rotation */
	u32 sub;		/* 1: the second frame-read DMA */
	u32 ports, ports2;	/* the HW scalers the device owns */
	u8 on, rsv1[3];
};
struct mhal_attach { u16 max_w, max_h; u32 pipe, sub, ports; };
struct mhal_crop { u32 port; u8 on, rsv; u16 x, y, w, h; u16 rsv1; };
struct mhal_dma { u32 port, fmt, compress, mode; u16 match_line, rsv; };
struct mhal_size { u32 port, mode, arg; u16 w, h; };
struct mhal_flip { u32 port; u8 mirror, flip, rsv[2]; };
struct mhal_rot { u32 rot; };
struct mhal_frame {		/* one port of a Process call, indexed by mhal port (mhal §3.9) */
	u64 pa[3];
	u32 stride[3];
	u32 rsv;
	u64 ring_end[3];	/* the handshake ring: its ends, then its starts (as mi_scl fills them) */
	u64 ring_start[3];
	u16 ring_h, slot, start_line, rsv1;
	u8 on, rsv2[7];
};
#define MHAL_PORTS	11	/* 0..5 the scalers, 9 rotation out, 10 the input */
#define MPORT_ROT_OUT	9
#define MPORT_IN	10
#define MPORT_NONE	0xb
enum { WM_FRAME = 0, WM_DUAL, WM_RING, WM_IMI, WM_EMI, WM_REMI, WM_LOW };	/* write modes (mhal §3.7) */

int MHalVpeSclInit(struct mhal_mem *mem, u32 unused);
int MHalVpeSclDeInit(void);
int MHalVpeCreateSclInstance(void **inst);
int MHalVpeDestroySclInstance(void *inst);
int MHalVpeSclInstanceAttach(void *inst, struct mhal_attach *a);
int MHalVpeSclInstanceDetach(void *inst);
int MHalVpeSclGetIrqNum(u32 *irq, struct mhal_irq *q);
int MHalVpeSclEnableIrq(struct mhal_irq *q);
u32 MHalVpeSclCheckIrq(struct mhal_irq *q);
int MHalVpeSclClearIrq(u32 mode);
int MHalVpeSclPreCropConfig(void *inst, struct mhal_crop *c);
int MHalVpeSclDmaPortConfig(void *inst, struct mhal_dma *c);
int MHalVpeSclPortSizeConfig(void *inst, struct mhal_size *c);
int MHalVpeSclPortMirrorFlipConfig(void *inst, struct mhal_flip *c);
int MHalVpeSclRotationConfig(void *inst, struct mhal_rot *c);
int MHalVpeSclProcess(void *inst, void *cmdq, struct mhal_frame *f);
int MHalVpeSclSetWaitDone(void *inst, void *cmdq, u32 kind);
int MHalVpeSclGetActiveBuf(struct mhal_frame *f);
int MHalVpeSclReset(void *inst);
int MHalVpeSclGetQpHistogram(void *inst, u32 port, u32 *v);

/* the interrupt bits CheckIrq answers (mhal §3.5, §3.12) */
#define IRQ_VSYNC	0x1
#define IRQ_DONE	0x2
#define IRQ_TAG		0x4	/* never seen: with VSYNC and DONE together (3) the frame's tag is taken */
#define IRQ_PORT(p)	(0x10 << (p))	/* a port's line-count match: its frame is partly written */

/* ---- the CMDQ interface mi_sys hands a task (mhal §2.3) ---- */
struct cmdq {
	u8 rsv[0x14];
	int (*read_tag)(struct cmdq *q, u16 *v);
};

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

struct chnport;
struct pass {			/* the pass callback table, 0x98 bytes (engine §2.3) */
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	int (*in_meta)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_enqueue)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	void *out_meta;
	void *out_enqueue;
	void *out_barrier;
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	void *out_poll;
	int (*own_thread)(void *mdev, void *graph, void *usr);
	u8 (*reject_cmdq)(void *pass, u32 id, u32 *size, void *usr);
	void *barrier_bypass;
	void *rsv;
	int (*in_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*out_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_in_after;
	void *unbind_in;
	int (*unbind_in_after)(void *mdev, u32 *self, u32 *peer, void *usr);
	int (*bind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_out_after;
	void *unbind_out;
	int (*unbind_out_after)(void *mdev, u32 *self, u32 *peer, void *usr);
	void *released;
	int (*in_ports)(void *mdev, u32 pass, void *usr);
	int (*out_ports)(void *mdev, u32 pass, void *usr);
	void *more[6];
	u32 tasks;		/* in flight at once */
	u16 thread_ms, timeout_ms;
	int (*reset)(void *mdev, u32 pass, void *usr);
};
struct dev_info {		/* the registration record, 0x298 bytes (engine §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	int (*in_pass)(void *mdev, struct chnport *cp, u32 *pass, u32 *id);
	int (*out_pass)(void *mdev, struct chnport *cp, u32 *pass, u32 *id);
	int (*sram)(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
	int (*sram_preempt)(void);
	int (*sram_move)(void);
	struct pass pass[4];
};
struct ext_conf { u16 stride_align, luma_align, chroma_align; u8 flag, rsv; };
struct chnport { u32 mod, dev, chn, port; };		/* MI_SYS_ChnPort_t */
struct chnport5 { u32 mod, dev, chn, pass, port; };	/* the same inside the kernel (engine §1.1) */
struct bind_attr { u32 lcm[3], type, param; };

/* MI_SYS_BufInfo_t as this build lays it out (mi_venc.md §7.4) */
struct buf_info {
	u64 pts;
	u32 side_lo, side_hi;	/* the sideband message (engine §5) */
	u32 kind;		/* 1 FRAME */
	u8 eos, rsv0[3];
	u32 seq;
	u8 drop, rsv1[3];
	u32 tile, fmt, compress, scan, field, layout;
	u16 w, h;
	void *va[3];
	u64 pa[3];
	u32 stride[3], size;
	u16 ring_start, ring_h;
	u32 isp_kind, gradient;
	u16 crop_x, crop_y, crop_w, crop_h;
};
#define BUF_FRAME	1
enum { LAYOUT_REALTIME = 0, LAYOUT_RING = 1, LAYOUT_NORMAL = 2 };
enum { BIND_FRAME = 1, BIND_REALTIME = 4, BIND_AUTOSYNC = 8, BIND_RING = 0x10 };

/* the buffer settings of one output port in OnPreProcessInputTask's block (engine §4.1) */
struct buf_conf {
	u32 kind, flags;
	u64 pts;
	u8 direct, rsv0[7];
	u16 w, h;
	u32 scan, fmt, compress;
	u8 rsv1[0x78 - 0x28];
};
struct pre_meta {
	u32 rsv;
	u8 want[8];		/* the port wants a buffer */
	u8 same[8];
	u8 rsv1[4];
	struct buf_conf conf[8];
};

/* the task words mi_sys hands the callbacks (engine §1.2, §4.1) */
#define T_CHN		0	/* both */
#define T_VALID		1	/* input: 1 when it carries a frame */
#define T_COUNT		2	/* both: the done count it waits for, without a CMDQ */
#define T_IN_BUF	3	/* input: struct buf_info * */
#define T_IN_TAG	(0x4c / 4)	/* input: u16, the CMDQ tag */
#define T_IN_SRAM_KIND	(0x50 / 4)
#define T_IN_SRAM	(0x58 / 4)	/* u64 */
#define T_IN_SRAM_SIZE	(0x60 / 4)
#define T_OUT_LOW(p)	(3 + (p))	/* output: the port's low-latency line count */
#define T_OUT_BUF(p)	(0xd + (p))	/* output: the port's struct buf_info *, or 0 */
#define T_OUT_TAG	(0x54 / 4)	/* output: u16 */
#define T_OUT_SKIP	0x56		/* output: byte offset of six flags, the port's buffer is not delivered */
#define T_OUT_PART	0x5e		/* output: byte offset of six flags, the port's frame is partly written */
#define T_OUT_SRAM_KIND	(0x6c / 4)
#define T_OUT_SRAM	(0x70 / 4)	/* u64 */
#define T_OUT_SRAM_SIZE	(0x78 / 4)
#define TB(t, off)	(((u8 *)(t))[off])

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_BlockingDisableInputPort(void *h, u32 chn, u32 pass, u32 port, u32 ms);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_BlockingDisableOutputPort(void *h, u32 chn, u32 pass, u32 port, u32 ms);
int mi_sys_SetInputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *e);
int mi_sys_SetOutputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *e);
int mi_sys_SetOutputPortBufClearConf(void *h, u32 chn, u32 pass, u32 port, u8 on);
int mi_sys_SetInputPortSidebandMsg(void *h, u32 chn, u32 pass, u32 port, u64 msg);
int mi_sys_GetOutputPortSidebandMsg(void *h, u32 chn, u32 pass, u32 port, u64 *msg);
int mi_sys_SetChnOutputPortDepth(struct chnport *cp, u32 user, u32 queue);
int mi_sys_UnBindChnPort(struct chnport *src, struct chnport *dst);
int mi_sys_DoDirectBufTask(void *task, s32 ms);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_GetCurPts(u64 *pts);
int mi_sys_RecodeTimeStamp(u32 line, const char *name);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *pa);
int mi_sys_MMA_Free(u64 pa);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_MemcpyPa(u64 dst, u64 src, u32 len);
u64 mi_sys_Miu2Cpu_BusAddr(u64 miu);
int mi_sys_SetMiuProtect(u8 idx, u8 kind, const char *clients, u32 start, u32 end, u8 on);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);

/* mi_rgn's two hooks (rgn-gop.md §3.5), microcam_rgn's or the vendor's */
struct rgn_cmd {
	u32 mod, dev, chn, port;
	u8 on, dbuf, del_delay, rsv;
	u32 w, h, x, y, rsv1;
	u32 path;		/* 0: an SCL output port */
	u32 idx;		/* the HW scaler output */
};
int mi_rgn_Process(struct rgn_cmd *c, void *cmdq);
int mi_rgn_NotifyFrameDone(struct chnport *cp);

/* ---- the user ABI (spec §6.3, mi-user-abi.md §4) ---- */
#define E(x) ((int)(0xA0222000u | (x)))
#define E_DEV		E(0x00)
#define E_PORTID	E(0x02)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_REFUSED	E(0x07)
#define E_NOMEM		E(0x09)
#define E_REGISTER	E(0x0C)

#define MOD_VENC	2
#define MOD_DISP	0xf
#define MOD_JPD		0x20
#define MOD_ISP		0x21
#define MOD_SCL		0x22
#define VENC_JPEG_DEV	8
#define DEVS		4
#define CHNS		0x22		/* 0x20, 0x21: device 3's own channels */
#define PORTS		6
#define SOURCES		6		/* a device's role bits: the pipes' interrupt sources */
#define HW_NONE		6		/* a port with no HW scaler */
#define ROT_DEV		3
#define ROT_CHN_SCALE	0x20		/* device 3's channel for StretchBuf */
#define ROT_CHN_VDEC	0x21		/* … and for mi_vdec's */

/* the channel's instance type: the role of its device, 4 when it rotates (spec §6.1, §6.7) */
enum { T_ISP = 0, T_FRAME = 1, T_VIF = 2, T_FRAME2 = 3, T_ROTATE = 4 };
static inline bool reads_frames(u32 type) { return type == T_FRAME || type == T_FRAME2 || type == T_ROTATE; }

/* pixel formats (MI_SYS_PixelFormat_e) */
enum { F_YUYV = 0, F_ARGB = 1, F_ABGR = 2, F_BGRA = 3, F_SP422 = 0xa, F_NV12 = 0xb, F_NV21 = 0xc, F_UYVY = 0xe,
       F_YVYU = 0xf, F_VYUY = 0x10, F_P422 = 0x11, F_P420 = 0x12, F_NV12_TILE = 0x36 };
#define OUT_FORMATS	0x7dc0fu	/* SetOutputPortParam takes these */
#define IN_FORMATS	0x64c0fu	/* an input frame in these, NV21 / YVYU / VYUY but for rotation */

struct u_rect { u16 x, y, w, h; };
struct u_size { u16 w, h; };
struct u_out {			/* MI_SCL_OutPortParam_t */
	struct u_rect crop;
	struct u_size size;
	u8 mirror, flip, rsv[2];
	u32 fmt;
	u32 compress;
};
struct u_direct {		/* MI_SCL_DirectBuf_t */
	u32 fmt, w, h, rsv;
	u64 pa[2];
	u32 stride[2], size, rsv1;
};

/* ---- state ---- */

/* a rate kept over one-second windows (spec §6.11 views) */
struct fps { u32 n; u64 since, last; u8 whole, hundredths; };

struct scl_port {
	bool on;
	u32 id;
	u8 hw;			/* its HW scaler, HW_NONE without one */
	u32 hw_bit;		/* 1 << hw, 0xffff without */
	u32 mport;		/* the mhal port: the scaler, MPORT_ROT_OUT, or MPORT_NONE */
	bool own_crop;		/* the caller set a crop */
	struct u_out set;	/* as SetOutputPortParam stored it */
	struct u_out now;	/* the frame's: the crop resolved, the size aligned for the consumer */
	struct mhal_crop crop;	/* what mhal was last given */
	struct mhal_dma dma;
	struct mhal_size size;
	struct mhal_flip flip;
	u32 stride[3];		/* of the last frame */
	u16 scaled_w, scaled_h;	/* the source area the scaler reads */
	u32 hist, gradient;	/* the QP histogram per pixel: now, and the one the next frames carry */
	bool tiled;		/* its consumer, a rotating display, takes tiled frames */
	struct chnport5 peer;	/* the bound consumer */
	struct bind_attr bind;
	u64 got, missed, done;
	struct fps rate;
	u8 fps_min, fps_min_frac;	/* fpsth: a rate below this is logged */
	u16 fps_min_hundredths;
	bool protect, protect_next;	/* protectport: an MIU write window on its buffers during a frame */
	char clients[0x40];
	/* pattern: a picture every frame of the port is overwritten with */
	u8 pattern_on;
	u16 pattern_w, pattern_h, pattern_stride;
	u64 pattern_pa;
	u32 pattern_size;
	u16 dumped_w, dumped_h;	/* dumptaskfile: the size last dumped */
	u64 last_pts;
	u64 pts_max, pts_min;	/* ptsth: a gap outside them is logged */
};

struct scl_chn {
	struct rw_semaphore lock;	/* the ioctls write, mi_sys's callbacks read */
	bool started;
	u32 dev, id;
	u32 rot;		/* MI_SCL_ChnParam_t */
	void *inst;		/* mhal instance */
	u32 type;
	bool attached;
	bool programmed;	/* a frame's settings went to mhal */
	struct scl_port ports[PORTS];
	/* the input */
	struct chnport5 src;
	struct bind_attr src_bind;	/* type 0 until bound; then FRAME till the first task says otherwise */
	struct u_rect crop;		/* the frame's input area */
	struct u_rect user_crop;	/* SetInputPortCrop's, or the buffer's crop window */
	bool user_crop_on;
	struct u_rect zoom;		/* the ISP's zoom window, from the input's sideband */
	u32 in_fmt, in_compress, in_layout, in_stride;
	struct mhal_size in_size;	/* the input port's, for frame reads */
	struct mhal_dma in_dma;
	struct mhal_rot rot_cfg;
	struct mhal_frame *frame;	/* the frame given to mhal (MHAL_PORTS entries) */
	atomic_t in_flight;
	/* figures */
	u64 t_pre, t_pre_end, t_enq, t_enq_end, t_barrier, t_barrier_end, t_deq, t_deq_end;
	u64 n_pre, n_enq, n_barrier, n_in_check, n_out_check, n_deq, n_drop;
	u32 n_idle, n_enq_no_out;
	u64 process_max;		/* the longest Process call, us */
	u32 dbg;			/* debuglv of the channel */
	bool clear_q;			/* clearbindq: drop its input */
	bool clear_in;			/* clearbuf: zero each input frame */
	u16 dump_left;			/* dumptaskfile */
	char dump_path[0x21];
	bool dump_changed_only;
	s32 dump_port;
	int (*vdec_done)(void *buf, u32 result);	/* mi_vdec's, on channel 0x21 */
};
#define DBG_FLOW	2
#define DBG_CHECK	4
#define DBG_FENCE	8
#define DBG_TIME	0x10
#define DBG_SIDEBAND	0x20
#define DBG_BUF		1

/* one interrupt source: a role bit of a device */
struct scl_irq {
	u32 dev;		/* DEVS: none */
	u32 irq;
	u32 vsync, done, tags, port_ev[PORTS];
	u64 pts;		/* of the last frame start or end */
	bool requested;
	struct mhal_irq q;
	u32 last;		/* the last CheckIrq answer */
};

struct scl_dev {
	u32 id;
	u32 dbg;
	bool cmdq;		/* the device runs its tasks through a CMDQ */
	u32 cmdq_size;
	u32 irq_mode;
	bool created;
	u32 users;
	void *sys;		/* mi_sys device */
	u32 roles;		/* the role bits: instance types */
	u32 ports;		/* NeedUseHWOutPortMask */
	void *cmdq_now;		/* the CMDQ of the last task */
	struct { bool on; u16 tag; } tags[8];	/* CMDQ tags the ISR saw with a frame start and end together */
	u8 depth;		/* setatom: the tasks a channel may have in flight */
	struct scl_chn *chns[CHNS];
	bool sram_need, sram_keep;
	u32 jpd_binds;		/* realtime binds from JPD */
	u32 sram[PORTS];	/* per HW scaler: the SRAM a realtime JPEG consumer needs */
	u32 autosync_seq;	/* HW_AUTOSYNC: the sequence of the port that feeds it */
	u32 autosync_port;
};

extern struct scl_dev devs[DEVS];
extern struct scl_irq irqs[SOURCES];
extern struct mutex api;
extern struct proc_dir_entry *scl_dir;
extern u32 chip, chip_rev, inits, hw_used;
extern int read_more, cmdq_size;
extern bool use_hw_reset;
extern unsigned int thread_priority;

static inline struct scl_chn *chn_of(u32 dev, u32 chn)
{
	return dev < DEVS && chn < CHNS ? devs[dev].chns[chn] : NULL;
}
u64 now_us(void);
u32 line_pixels(u32 stride, u32 fmt);
u32 stride_align(u32 fmt);

/* scl_main.c */
int scl_init(void);
struct mhal_frame *frame_alloc(void);
void frame_free(struct mhal_frame *f);
int scl_deinit(void);
int dev_create(u32 dev, u32 ports);
int dev_destroy(u32 dev);

/* scl_chn.c */
u32 sram_need(struct scl_port *p, u16 w);
int chn_create(u32 dev, u32 chn);
int chn_destroy(u32 dev, u32 chn);
int chn_set_param(u32 dev, u32 chn, u32 rot);
int chn_get_param(u32 dev, u32 chn, u32 *rot);
int chn_set_crop(u32 dev, u32 chn, struct u_rect *r);
int chn_get_crop(u32 dev, u32 chn, struct u_rect *r);
int chn_start(u32 dev, u32 chn);
int chn_stop(u32 dev, u32 chn);
int port_set(u32 dev, u32 chn, u32 port, struct u_out *o);
int port_get(u32 dev, u32 chn, u32 port, struct u_out *o);
int port_enable(u32 dev, u32 chn, u32 port);
int port_disable(u32 dev, u32 chn, u32 port);
int stretch(struct u_direct *src, struct u_rect *crop, struct u_direct *dst);
int stretch_vdec(u32 *src, struct u_rect *crop, u32 *dst, int (*done)(void *buf, u32 result));
int attach(struct scl_chn *c, u32 type);
int detach(struct scl_chn *c);
void sram_settle(u32 dev, u32 port);

/* scl_task.c */
extern const struct pass scl_pass;
irqreturn_t scl_isr(int irq, void *data);
int reset_pass(void *mdev, u32 pass, void *usr);

/* scl_proc.c */
extern struct dumps scl_dumps;
void proc_register(struct scl_dev *d);
int dump_thread_start(void);
void dump_thread_stop(void);
void dump_task_buf(struct scl_chn *c, u64 pa, u32 size, const char *name);
const char *fmt_name(u32 fmt);

/* the exported interface, the vendor's */
int MI_SCL_CreateDevice(u32 dev, u32 *attr);
int MI_SCL_DestroyDevice(u32 dev);
int MI_SCL_CreateChannel(u32 dev, u32 chn, u32 *attr);
int MI_SCL_DestroyChannel(u32 dev, u32 chn);
int MI_SCL_SetInputPortCrop(u32 dev, u32 chn, struct u_rect *r);
int MI_SCL_GetInputPortCrop(u32 dev, u32 chn, struct u_rect *r);
int MI_SCL_SetChnParam(u32 dev, u32 chn, u32 *rot);
int MI_SCL_GetChnParam(u32 dev, u32 chn, u32 *rot);
int MI_SCL_StartChannel(u32 dev, u32 chn);
int MI_SCL_StopChannel(u32 dev, u32 chn);
int MI_SCL_SetOutputPortParam(u32 dev, u32 chn, u32 port, struct u_out *o);
int MI_SCL_GetOutputPortParam(u32 dev, u32 chn, u32 port, struct u_out *o);
int MI_SCL_EnableOutputPort(u32 dev, u32 chn, u32 port);
int MI_SCL_DisableOutputPort(u32 dev, u32 chn, u32 port);
int MI_SCL_StretchBuf(struct u_direct *src, struct u_rect *crop, struct u_direct *dst, u32 filter);
int mi_scl_Init(void);
int mi_scl_DeInit(void);
int mi_scl_CreateDevice(u32 dev, u32 *attr);
int mi_scl_DestroyDevice(u32 dev);
int mi_scl_StretchBufByVdec(u32 *src, struct u_rect *crop, u32 *dst, int (*done)(void *buf, u32 result));

#endif
