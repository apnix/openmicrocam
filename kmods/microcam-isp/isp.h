/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_isp: what its parts share — the vendor's mhal and mi_sys calls it stands on, the user ABI, and the module's
 * state. The vendor's module: docs/firmware/components/mi-capture.md §1, §4 («spec»); mhal's side:
 * isp-2-ispmid-mload-ispscl.md §3 («mhal»); mi_sys's: mi_sys-1-engine.md («engine»).
 */
#ifndef MICROCAM_ISP_H
#define MICROCAM_ISP_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/semaphore.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/proc_fs.h>
#include <linux/irqreturn.h>
#include <microcam_linux.h>

/* ---- mhal ISP (mhal §3.1): every call answers 1 for done, 0 for refused; the API calls their own status ---- */
struct mhal_mem {		/* what an instance takes its memory through */
	int (*alloc)(u32 dev, const char *name, u32 size, u64 *pa);
	int (*free)(u32 dev, u64 pa);
	void *(*map)(u64 pa, u32 size, u8 cached);
	void (*unmap)(void *va);
	void (*flush)(void *va, u32 size);
};
struct mhal_id { u32 dev, chn; };
struct mhal_early {		/* MHalVpeIspSnrEarlyInitParam's block: the channel attribute's IQ version data */
	u32 rev, size;
	u8 data[0x40];
};
struct mhal_in {		/* the input of an instance (mhal §3.2) */
	u32 bind;		/* not read by mhal */
	u32 fmt, bits;		/* mhal pixel code and precision */
	u32 rsv;
	u32 w, h;
	u32 input;		/* IN_YUV, IN_BAYER, IN_REALTIME */
	u32 hdr, nr3d, fbc;
	u32 wdma;		/* the VIF channel + 1 of a realtime input */
	u32 sensor;		/* the sensor index + 1 */
	u8 not_scl, rsv1[3];	/* output port 0 does not feed SCL in realtime */
	u32 pass, field;	/* not read by mhal */
	u32 rot;		/* the rotation code, MHalVpeIspRotationConfig's */
	u32 imi;
};
enum { IN_YUV = 1, IN_BAYER = 2, IN_REALTIME = 3 };
#define MHAL_FMT_NONE	0x37	/* no input format yet */
#define MHAL_BAYER	0x2a	/* + the Bayer order */
#define MHAL_BITS_BAD	5
struct mhal_dma {		/* one DMA output of a Process call: ISP output port 1 or 2 */
	u8 on, rsv[3];
	u32 fmt;
	u64 pa[3];
	u32 pitch[3], rsv1;
	u64 meta;
	u8 crop_on, rsv2;
	u16 x, y, w, h;
	u8 rsv3[6];
};
struct mhal_desc {		/* the Process descriptor (mhal §3.2) */
	u64 pa[3];		/* the input planes of a frame-mode input */
	u32 pitch[3], rsv;
	u64 meta;
	u8 rsv1[0x48];
	struct mhal_dma dma[2];
};

int MHalVpeIspInit(void);
int MHalVpeIspDeInit(void);
int MHalVpeIspGetIrqNum(u32 dev, u32 *irq);
int MHalVpeIspEnableIrq(u32 ctx, u32 mode, u32 on);
u32 MHalVpeIspCheckIrq(u32 ctx, u32 mode);
int MHalVpeIspClearIrq(u32 ctx, u32 mode);
int MHalVpeCreateIspInstance(struct mhal_mem *mem, struct mhal_id *id, void **inst);
int MHalVpeDestroyIspInstance(void *inst);
int MHalVpeIspSnrEarlyInitParam(void *inst, struct mhal_early *p);
int MHalVpeIspRotationConfig(void *inst, u32 *rot);
int MHalVpeIspInputConfig(void *inst, struct mhal_in *in);
int MHalVpeIspConfigAckTie1(void *inst, u8 not_scl);
int MHalVpeIspNextFramePTS(void *inst, void *cmdq, u64 *pts);
int MHalVpeIspProcess(void *inst, void *cmdq, struct mhal_desc *d);
int MHalVpeIspInputClose(void *inst);
int MHalIspApiSet(u32 dev, u32 chn, u32 id, u32 len, void *data);
int MHalIspApiGet(u32 dev, u32 chn, u32 id, u32 len, void *data);

/* the interrupt bits CheckIrq answers (spec §4.5) */
#define IRQ_IDLE	0x1
#define IRQ_TAG		0x2
#define IRQ_START	0x4

/* the sensor and VIF calls of a sensor switch (spec §4.11) */
int MHal_SNR_SwitchSensor(u32 pad, u32 sensor);
int MHal_SNR_GetSwitchSensorId(u32 pad, u32 *sensor);
int MHal_VIF_InputMask(u32 dev, u32 on);

/* ---- the CMDQ interface mi_sys hands a task (mhal-scl-jpe-cmdq.md §2.3) ---- */
struct cmdq {
	u8 rsv[0xc];
	u32 (*room)(struct cmdq *q, u32 cmds);
	u8 rsv1[4];
	int (*read_tag)(struct cmdq *q, u16 *v);
};
#define CMDQ_ROOM	0x975	/* the free entries a frame needs */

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
	u32 kind;		/* BUF_FRAME, or BUF_PARTS: a frame in parts */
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
/* a BUF_PARTS buffer: up to four parts of 0x38 bytes from +0x28, the count in the byte at +0x20 */
struct buf_part {
	u32 fmt, compress;
	u32 side_lo, side_hi;
	u16 w, h;
	u8 rsv[0xc];
	u64 pa[2];
	u16 stride, stride1;
	u32 size;
};
#define BUF_FRAME	1
#define BUF_PARTS	3
#define PARTS_MAX	4
#define PARTS_COUNT(b)	(((u8 *)(b))[0x20])
#define PART(b, i)	((struct buf_part *)((u8 *)(b) + 0x28 + 0x38 * (i)))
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
#define T_VALID		1	/* input: 1 when it carries a frame; output: the number of buffers */
#define T_COUNT		2	/* both: the done count it waits for, without a CMDQ */
#define T_IN_BUF	3	/* input: struct buf_info * */
#define T_IN_TAG	(0x4c / 4)	/* input: u16, the CMDQ tag */
#define T_OUT_BUF(p)	(0xd + (p))	/* output: the port's struct buf_info *, or 0 */
#define T_OUT_TAG	(0x54 / 4)	/* output: u16 */
#define T_OUT_SKIP	0x56		/* output: byte offset of the ports' flags, the buffer is not delivered */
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
int mi_sys_UnBindChnPort(struct chnport *src, struct chnport *dst);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_GetCurPts(u64 *pts);
int mi_sys_RecodeTimeStamp(u32 line, const char *name);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *pa);
int mi_sys_MMA_Free(u64 pa);
int mi_sys_Mmap(u64 pa, u32 size, void **uva, u8 cached);
int mi_sys_Munmap(void *uva, u32 size);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_MemcpyPa(u64 dst, u64 src, u32 len);
u64 mi_sys_Miu2Cpu_BusAddr(u64 miu);
int mi_sys_SetMiuProtect(u8 idx, u8 kind, const char *clients, u32 start, u32 end, u8 on);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);

/* ---- the user ABI (spec §4.3, §5.5; mi-user-abi.md §4) ---- */
#define E(x) ((int)(0xA0078000u | (x)))
#define E_PARAM		E(0x03)
#define E_NOMEM		E(0x04)
#define E_NULL		E(0x06)
#define E_REFUSED	E(0x08)
#define E_BUF		E(0x0C)
#define E_NOTREADY	E(0x10)
#define E_KERNEL_MODE	E(0x12)

#define MOD_VIF		6
#define MOD_ISP		0x21
#define MOD_SCL		0x22
#define MOD_NONE	0x24
#define CHNS		0x20
#define PORTS		3
#define INSTS		8		/* mhal instances of a channel: one per bit of the sensor mask's low byte */
#define TAG_SLOTS	8

/* pixel formats (MI_SYS_PixelFormat_e) */
enum { F_YUYV = 0, F_SP422 = 0xa, F_NV12 = 0xb, F_UYVY = 0xe, F_YVYU = 0xf, F_VYUY = 0x10,
       F_BAYER = 0x14, F_BAYER_END = 0x50 };
#define BAYER_ORDERS	12		/* a Bayer format: F_BAYER + 12 × precision + order */
static inline bool is_bayer(u32 fmt) { return fmt - F_BAYER < F_BAYER_END - F_BAYER; }
#define COMPRESS_FBC	4

struct u_rect { u16 x, y, w, h; };
struct u_param {		/* MI_ISP_ChnParam_t */
	u32 hdr, nr3d;
	u8 mirror, flip, rsv[2];
	u32 rot;
};
struct u_out {			/* MI_ISP_OutPortParam_t */
	struct u_rect crop;
	u32 fmt;
};
struct u_attr {			/* MI_ISP_ChannelAttr_t, 0x50 bytes */
	u32 sensors;		/* the sensor bind mask */
	u32 iq_rev, iq_size;
	u8 iq[0x40];
	u32 last;
};
struct u_zoom { u32 from, to, rsv; };	/* MI_ISP_ZoomAttr_t of StartPortZoom */
struct zoom_entry {		/* one entry of a loaded zoom table, 10 bytes */
	u16 x, y, w, h;
	u8 sensor, rsv;
} __packed;
struct u_callback {		/* MI_ISP_CallBackParam_t: a function run at an interrupt, and its two words */
	u32 mode, irq;
	void (*fn)(u32 a, u32 b);
	u32 rsv;
	u32 a, b;
};
struct callback {
	struct u_callback cb;
	struct list_head link;
};
enum { CB_FRAME_START = 0, CB_FRAME_DONE = 1 };

/* ---- state ---- */

struct fps { u32 n; u64 since, last; u8 whole, hundredths; };

struct isp_port {
	bool on;
	bool crop_on;		/* SetOutputPortParam's crop had a size */
	struct u_out set;	/* as SetOutputPortParam stored it; each frame writes its own back */
	u32 stride;		/* of the last buffer, port 1 and 2 */
	struct chnport5 peer;	/* the bound consumer; mod MOD_NONE when none */
	struct bind_attr bind;
	u64 got, missed, frames;
	struct fps rate;
	u8 fps_min;		/* fpsth: a rate below this is logged */
	u16 fps_min_hundredths;
	u64 last_pts, pts_max, pts_min;	/* ptsth: a gap outside them is logged */
	bool protect;		/* protectport: an MIU write window on the port's buffers */
	char clients[0x40];	/* … and the MIU clients it lets write */
	u32 guarded;		/* the start of the window on now, 0 for none */
	u16 dumped_w, dumped_h;	/* dumptaskfile: the size last dumped */
};

struct isp_chn {
	bool started;
	u32 id;
	struct u_attr attr;
	struct u_param set;	/* SetChnParam's */
	struct u_param now;	/* the frame's */
	void *inst[INSTS];
	u32 insts;
	struct mhal_in in;	/* the instances' input as last given to mhal */
	bool not_scl;		/* MHalVpeIspConfigAckTie1's flag as last given */
	bool reconfig;		/* the next enqueue gives mhal the input again */
	u32 skip_until;		/* frames below this number are dropped */
	struct u_rect crop;	/* the input area of the frame */
	struct u_rect user_crop;	/* SetInputPortCrop's; each frame writes its area back */
	bool user_crop_on;
	u32 in_fmt;
	struct chnport5 src;	/* the bound input */
	struct bind_attr src_bind;
	struct isp_port ports[PORTS];
	atomic_t in_flight;
	/* figures */
	u64 frames;		/* the done output tasks: the frame number */
	u64 n_pre, n_enq, n_barrier, n_in_check, n_out_check, n_deq, n_drop;
	u32 n_idle, n_enq_no_out;
	u64 process_max;	/* the longest Process loop, us */
	u32 dbg;		/* debuglv of the channel */
	bool clear_q;		/* clearbindq: its input tasks are refused */
	bool fill_in;		/* clearbuf: a frame-mode input is filled with 0xaa */
	bool clear_out;
	bool send_one;		/* sendoneframe */
	u16 dump_left;		/* dumptaskfile */
	char dump_path[0x21];
	bool dump_changed_only;
	u32 dump_port;		/* DUMP_ALL or a port */
	/* the zoom table (spec §4.8) and the sensor switch it brings (§4.11) */
	u64 zoom_pa;
	struct zoom_entry *zoom;
	u32 zoom_n;
	u32 zoom_cur;		/* the entry of this frame */
	u32 zoom_next;		/* … of the next */
	u32 zoom_state;		/* ZOOM_IDLE, ZOOM_RUN, ZOOM_SWITCH, ZOOM_STOPPED */
	bool zoom_begin;	/* the first frame of a run */
	struct u_zoom zoom_set;
	u32 zoom_dir;		/* ZOOM_UP, ZOOM_DOWN, ZOOM_HOLD */
	u16 switch_at;		/* the output tag the sensor switch waits for */
	struct u_rect window;	/* the entry's window, into the outputs' sideband */
};
#define DUMP_ALL	0xff
enum { ZOOM_IDLE = 0, ZOOM_RUN = 1, ZOOM_SWITCH = 2, ZOOM_STOPPED = 3 };
enum { ZOOM_UP = 1, ZOOM_DOWN = 2, ZOOM_HOLD = 3 };
#define DBG_BUF		1
#define DBG_FLOW	2
#define DBG_CHECK	4
#define DBG_FENCE	8
#define DBG_TIME	0x10
#define DBG_SIDEBAND	0x20
#define DBG_DUMP	0x80

/* the IQ API's per-channel bounce buffers, one each way (spec §4.6) */
#define IQ_BOUNCE	0x14000
struct iq_way {
	struct semaphore lock;
	void *buf;
};

struct isp_dev {
	bool created;
	void *sys;		/* mi_sys device */
	u32 dbg;		/* debuglv of the device */
	u32 sensors;		/* CreateDevice's stitch mask */
	u32 chns;		/* created */
	bool realtime;		/* a VIF realtime bind holds the input */
	u32 irq;
	bool irq_on;
	u32 starts, dones, tags;	/* interrupts seen */
	u32 last;		/* the last CheckIrq answer */
	u64 pts;		/* of the last frame end */
	void *cmdq_now;		/* the CMDQ of the last task */
	struct { bool on; u16 tag; } tag[TAG_SLOTS];	/* CMDQ tags the ISR read at a frame end */
	u8 depth;		/* setatom: the tasks a channel may have in flight */
	u32 passes;		/* the pass numbers given to multi-instance channels */
	wait_queue_head_t done;	/* the frame end, without a CMDQ */
	struct isp_chn *chn[CHNS];
	struct iq_way iq_set[CHNS], iq_get[CHNS];
	struct list_head cb[2];	/* the in-kernel callbacks of a frame start and end */
	spinlock_t cb_lock[2];
};

extern struct isp_dev dev;
extern struct rw_semaphore chn_locks[CHNS];
extern struct mutex api;
extern struct proc_dir_entry *isp_dir;
extern u32 chip, chip_rev, inits;
extern int drop_frames, max_chns;
extern bool use_hw_reset;

/* the channel a call names, created */
static inline struct isp_chn *chn_of(u32 chn)
{
	return chn < CHNS ? dev.chn[chn] : NULL;
}
u64 now_us(void);
u32 rotation_code(struct u_param *p);

/* isp_main.c */
int isp_init(void);
int isp_deinit(void);
int dev_create(u32 id, u32 sensors);
int dev_destroy(u32 id);
int mem_alloc(u32 owner, const char *name, u32 size, u64 *pa);
int mem_free(u32 owner, u64 pa);

/* isp_chn.c */
int chn_create(u32 d, u32 chn, struct u_attr *a);
int chn_destroy(u32 d, u32 chn);
int chn_set_crop(u32 d, u32 chn, struct u_rect *r);
int chn_get_crop(u32 d, u32 chn, struct u_rect *r);
int chn_set_param(u32 d, u32 chn, struct u_param *p);
int chn_get_param(u32 d, u32 chn, struct u_param *p);
int chn_start(u32 d, u32 chn);
int chn_stop(u32 d, u32 chn);
int port_set(u32 d, u32 chn, u32 port, struct u_out *o);
int port_get(u32 d, u32 chn, u32 port, struct u_out *o);
int port_enable(u32 d, u32 chn, u32 port);
int port_disable(u32 d, u32 chn, u32 port);
int skip_frames(u32 d, u32 chn, u32 n);
int zoom_load(u32 d, u32 chn, void __user *table, u32 n);
int zoom_start(u32 d, u32 chn, struct u_zoom *z);
int zoom_stop(u32 d, u32 chn);
int zoom_get(u32 d, u32 chn, struct u_zoom *z);
int callback_add(u32 d, struct u_callback *cb);
int callback_remove(u32 d, struct u_callback *cb);
void zoom_free(struct isp_chn *c);

/* isp_task.c */
extern const struct pass isp_pass;
irqreturn_t isp_isr(int irq, void *data);

/* isp_proc.c */
extern struct dumps isp_dumps;
void proc_register(void);
int dump_thread_start(void);
void dump_thread_stop(void);
void dump_task_buf(u64 pa, u32 size, const char *name);

/* the exported interface, the vendor's */
struct isp_api_hdr;
int MI_ISP_CreateDevice(u32 d, u32 *attr);
int MI_ISP_DestoryDevice(u32 d);
int MI_ISP_CreateChannel(u32 d, u32 chn, struct u_attr *a);
int MI_ISP_DestroyChannel(u32 d, u32 chn);
int MI_ISP_SetInputPortCrop(u32 d, u32 chn, struct u_rect *r);
int MI_ISP_GetInputPortCrop(u32 d, u32 chn, struct u_rect *r);
int MI_ISP_SetChnParam(u32 d, u32 chn, struct u_param *p);
int MI_ISP_GetChnParam(u32 d, u32 chn, struct u_param *p);
int MI_ISP_StartChannel(u32 d, u32 chn);
int MI_ISP_StopChannel(u32 d, u32 chn);
int MI_ISP_SetOutputPortParam(u32 d, u32 chn, u32 port, struct u_out *o);
int MI_ISP_GetOutputPortParam(u32 d, u32 chn, u32 port, struct u_out *o);
int MI_ISP_EnableOutputPort(u32 d, u32 chn, u32 port);
int MI_ISP_DisableOutputPort(u32 d, u32 chn, u32 port);
int MI_ISP_Alloc_IQDataBuf(u32 size, u32 *uva);
int MI_ISP_Free_IQDataBuf(u32 uva);
int MI_ISP_SetIQApiData(struct isp_api_hdr *h, void __user *data);
int MI_ISP_GetIQApiData(struct isp_api_hdr *h, void __user *data);
int MI_ISP_CallBackTask_Register(u32 d, struct u_callback *cb);
int MI_ISP_CallBackTask_Unregister(u32 d, struct u_callback *cb);
int MI_ISP_SkipFrame(u32 d, u32 chn, u32 n);
int MI_ISP_LoadPortZoomTable(u32 d, u32 chn, u32 *t);
int MI_ISP_StartPortZoom(u32 d, u32 chn, struct u_zoom *z);
int MI_ISP_StopPortZoom(u32 d, u32 chn);
int MI_ISP_GetPortCurZoomAttr(u32 d, u32 chn, struct u_zoom *z);
void MI_ISP_PASS_SetEnqueueMsg(u32 d, u32 chn, u32 on);

#endif
