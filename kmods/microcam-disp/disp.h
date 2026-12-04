/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_disp: what its parts share — the vendor's mhal, mi_sys and mi_gfx calls it stands on, the user ABI, and the
 * module's state. The vendor's module: docs/firmware/components/mi_disp-mi_hdmi.md §4 («spec»); mhal's side:
 * mhal-disp.md §2.
 */
#ifndef MICROCAM_DISP_H
#define MICROCAM_DISP_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/proc_fs.h>
#include <linux/irqreturn.h>
#include <microcam_linux.h>

/* ---- mhal DISP (mhal-disp.md §2): 1 is success ---- */
struct mem_hooks {		/* where mhal takes its memory */
	int (*alloc)(const char *owner, u32 size, u64 *phy);
	int (*free)(u64 phy);
};
struct sync_info {		/* MI_DISP_SyncInfo_t = MHAL_DISP_SyncInfo_t, 0x28 */
	u8 synm, iop, intfb, rsv;
	u16 vstart, vact, vbb, vfb, hstart, hact, hbb, hfb, hmid, bvact, bvbb, bvfb, hpw, vpw;
	u8 idv, ihs, ivs, rsv2;
	u32 rate;
};
struct timing_info { u32 timing; struct sync_info *sync; };
struct win16 { u16 x, y, w, h; };
struct layer_attr { struct win16 win; u32 w, h, fmt; };		/* MI_DISP_VideoLayerAttr_t, mhal's the same */
struct port_attr { struct win16 win; u16 src_w, src_h; };		/* MI_DISP_InputPortAttr_t, mhal's the same */
struct frame_data {		/* MHAL_DISP_VideoFrameData_t, 0x38 */
	u32 fmt, compress, tile, rsv;
	u64 phy[3];
	u32 stride[3], rsv2;
};
struct reg_cfg { u32 kind; void *cmdq; };	/* RegAccessConfig (0 CPU, 1 CMDQ), RegWaitDoneConfig */
struct reg_flip { u8 on; void *cmdq; };
struct irq_flag { u32 flag, mask; };
struct dma_pair { void *src, *dst; };
struct dma_attr {		/* MHAL_DISP_DmaAttrConfig_t, 0x24 */
	u32 in_kind, in_fmt, in_compress;
	u16 in_w, in_h;
	u32 out_access, out_mode, out_fmt, out_compress;
	u16 out_w, out_h;
};
struct dma_buf {		/* MHAL_DISP_DmaBufferAttrConfig_t, 0x38 */
	u8 on, rsv[7];
	u64 phy[3];
	u32 stride[3];
	u16 ring_h, ring_start, frame;
	u8 rsv2[6];
};
enum { MHAL_OK = 1 };

u8 MHAL_DISP_InitPanelConfig(void *cfg, u8 n);
u8 MHAL_DISP_InitMmapConfig(u32 kind, u32 *info);
u8 MHAL_DISP_DeviceSetPqConfig(void *dev, void *pq);
u8 MHAL_DISP_DeviceCreateInstance(struct mem_hooks *mem, u32 id, void **ctx);
u8 MHAL_DISP_DeviceDestroyInstance(void *ctx);
u8 MHAL_DISP_DeviceEnable(void *ctx, u8 on);
u8 MHAL_DISP_DeviceSetBackGroundColor(void *ctx, u32 colour);
u8 MHAL_DISP_DeviceAddOutInterface(void *ctx, u32 mask);
u8 MHAL_DISP_DeviceSetOutputTiming(void *ctx, u32 mask, struct timing_info *t);
u8 MHAL_DISP_DeviceSetVgaParam(void *ctx, void *p);
u8 MHAL_DISP_DeviceSetHdmiParam(void *ctx, void *p);
u8 MHAL_DISP_DeviceSetLcdParam(void *ctx, void *p);
u8 MHAL_DISP_DeviceSetCvbsParam(void *ctx, u8 *on);
u8 MHAL_DISP_DeviceSetColorTempeture(void *ctx, void *p);
u8 MHAL_DISP_DeviceSetGammaParam(void *ctx, void *p);
u8 MHAL_DISP_VideoLayerCreateInstance(struct mem_hooks *mem, u32 id, void **ctx);
u8 MHAL_DISP_VideoLayerDestoryInstance(void *ctx);
u8 MHAL_DISP_VideoLayerEnable(void *ctx, u8 on);
u8 MHAL_DISP_VideoLayerBind(void *layer, void *dev);
u8 MHAL_DISP_VideoLayerUnBind(void *layer, void *dev);
u8 MHAL_DISP_VideoLayerSetAttr(void *ctx, struct layer_attr *a);
u8 MHAL_DISP_InputPortCreateInstance(struct mem_hooks *mem, void *layer, u32 id, void **ctx);
u8 MHAL_DISP_InputPortDestroyInstance(void *ctx);
u8 MHAL_DISP_InputPortEnable(void *ctx, u8 on);
u8 MHAL_DISP_InputPortSetAttr(void *ctx, struct port_attr *a);
u8 MHAL_DISP_InputPortSetCropAttr(void *ctx, struct win16 *crop);
u8 MHAL_DISP_InputPortFlip(void *ctx, struct frame_data *f);
u8 MHAL_DISP_InputPortRotate(void *ctx, u32 *mode);
u8 MHAL_DISP_InputPortSetImiAddr(void *ctx, u32 addr);
u8 MHAL_DISP_DmaCreateInstance(struct mem_hooks *mem, u32 id, void **ctx);
u8 MHAL_DISP_DmaDestoryInstance(void *ctx);
u8 MHAL_DISP_DmaBind(void *ctx, struct dma_pair *p);
u8 MHAL_DISP_DmaUnBind(void *ctx, struct dma_pair *p);
u8 MHAL_DISP_DmaSetAttr(void *ctx, struct dma_attr *a);
u8 MHAL_DISP_DmaSetBufferAttr(void *ctx, struct dma_buf *b);
u8 MHAL_DISP_GetDevIrq(void *ctx, u32 *irq);
u8 MHAL_DISP_EnableDevIrq(void *ctx, u32 irq, u8 on);
u8 MHAL_DISP_GetDevIrqFlag(void *ctx, struct irq_flag *f);
u8 MHAL_DISP_ClearDevInterrupt(void *ctx, struct irq_flag *f);
u8 MHAL_DISP_GetLcdIrq(void *ctx, u32 *irq);
u8 MHAL_DISP_EnableLcdIrq(void *ctx, u32 irq, u8 on);
u8 MHAL_DISP_GetLcdIrqFlag(void *ctx, struct irq_flag *f);
u8 MHAL_DISP_ClearLcdInterrupt(void *ctx, struct irq_flag *f);
u8 MHAL_DISP_GetDmaIrq(void *ctx, u32 *irq);
u8 MHAL_DISP_EnableDmaIrq(void *ctx, u32 irq, u8 on);
u8 MHAL_DISP_GetDmaIrqFlag(void *ctx, struct irq_flag *f);
u8 MHAL_DISP_ClearDmaInterrupt(void *ctx, struct irq_flag *f);
u8 MHAL_DISP_SetRegAccessConfig(void *ctx, struct reg_cfg *c);
u8 MHAL_DISP_SetRegFlipConfig(void *ctx, struct reg_flip *c);
u8 MHAL_DISP_SetRegWaitDoneConfig(void *ctx, struct reg_cfg *c);
/* mhal's panel block (panel-mipitx.md §2), for BT656 / BT1120 */
int MhalPnlCreateInstanceEx(void **inst, u32 link, u32 dev);
int MhalPnlSetUnifiedParamConfig(void *inst, void *cfg);
int MhalPnlDestroyInstance(void *inst);

/* ---- mi_sys (mi_sys-1-engine.md §1–§4; mi_sys-2-interfaces.md §6, §10) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct pass {			/* the pass callback table, 0x98 bytes (mi_sys-1-engine.md §2.3) */
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	void *in_meta;
	int (*in_enqueue)(void *cmdq, u32 *task, void *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	void *out_meta;
	int (*out_enqueue)(void *cmdq, u32 *task, void *usr);
	int (*out_barrier)(void *cmdq, u32 *task, void *usr);
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_poll)(void *cmdq, u8 *conf, void *unused, void *usr);
	int (*own_thread)(void *mdev, void *graph, void *usr);
	u8 (*reject_cmdq)(void *pass, u32 id, u32 *size, void *usr);
	int (*barrier_bypass)(u32 word, u32 id, void *usr);
	void *rsv;
	int (*in_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*out_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_in_after;
	int (*unbind_in)(void *mdev, u32 *self, u32 *peer, void *usr);	/* four arguments, unlike the bind */
	void *unbind_in_after;
	int (*bind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_out_after;
	int (*unbind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *unbind_out_after;
	void *more[9];
	u32 tasks;		/* in flight at once */
	u16 rsv2, timeout_ms;
	void *reset;
};
struct dev_info {		/* the registration record, 0x298 bytes (mi_sys-1-engine.md §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *inter_in, *inter_out;
	int (*sram)(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
	u8 (*sram_preempt)(void);
	u8 (*sram_move)(void);
	struct pass pass[4];
};
struct ext_conf { u16 stride_align, luma_align, chroma_align; u8 flag, rsv; };
struct cmdq {			/* the CMDQ interface mi_sys hands a task (mhal-scl-jpe-cmdq.md §6) */
	u8 rsv[0x14];
	int (*read_dummy)(struct cmdq *q, u16 *v);
	u8 rsv2[0x28];
	int (*kick)(struct cmdq *q);
	u8 rsv3[4];
	int (*check_busy)(struct cmdq *q, u8 *busy);
};

/* MI_SYS_BufInfo_t as this build lays it out (mi_venc.md §7.4) */
struct buf_info {
	u64 pts;
	u64 sideband;
	u32 kind;		/* 1 FRAME, 2 META */
	u32 eos, seq, drop;
	union {
		struct {
			u32 tile, fmt, compress, scan, field, layout;
			u16 w, h;
			void *va[3];
			u64 phy[3];
			u32 stride[3], size;
			u16 ring_start, ring_h;
			u32 isp_kind, gradient;
			struct win16 crop;
		} f;
		struct { void *meta; } m;
	};
};
/* a META buffer's record, the fields DISP reads (spec §4.10.1) */
struct meta_frame {
	u32 rsv0, fmt;
	u8 rsv1[0x10];
	u64 phy[2];
	u32 stride[2], size[2];
	u16 w, h;
	u8 rsv2[8];
	struct win16 crop;
};

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_SetInputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *ext);
int mi_sys_SetInputPortSidebandMsg(void *h, u32 chn, u32 pass, u32 port, u64 msg);
int mi_sys_GetChnBufInfo(void *h, u32 chn, u32 pass, void *info);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_RecodeTimeStamp(u32 line, const char *name);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *phy);
int mi_sys_MMA_Free(u64 phy);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
u8 *MI_SYSCFG_GetPanelInfo(u32 link, u32 id);
int MI_SYSCFG_GetMmapInfo(const char *name, u32 **item);
void *MI_SYSCFG_GetPqTbl(u32 *size);

/* ---- mi_gfx (gfx-ge.md §3.8; microcam_gfx exports the same) ---- */
struct gfx_surface { u64 addr; u32 fmt, w, h, stride; };
struct gfx_rect { s32 x, y; u32 w, h; };
struct gfx_opt {
	struct gfx_rect clip;
	u8 keys[0x28];
	u32 src_op, dst_op, mirror, rotate, flags, src_const, dst_const;
};
int MI_GFX_BitBlit(u32 dev, struct gfx_surface *src, struct gfx_rect *sr, struct gfx_surface *dst,
		   struct gfx_rect *dr, struct gfx_opt *o, u16 *tag);
int MI_GFX_WaitAllDone(u32 dev, u8 all, u16 tag);

/* ---- the user ABI (spec §4.7, §5) ---- */
#define BAD		0x1F			/* most failures: the bare number, not an MI code */
/* the flags every vendor module's interrupt carries (CamOsIrqRequest): a line shared with one of them takes only these */
#define IRQ_FLAGS	(IRQF_SHARED | IRQF_ONESHOT)
#define E_DISP(x)	((int)(0xA00F8000u | (x)))
#define MOD_DISP	0xF
#define MOD_WBC		0x23
#define DEVS		2
#define LAYERS		4
#define PORTS		16
#define DEV_CHNS	17			/* layer 0 / 2 ports 0–15, then layer 1 / 3 port 0 */
#define INTFS		15			/* MI_DISP_Interface_e */
#define T_USER		40			/* E_MI_DISP_OUTPUT_USER */
#define FMT_NV12	0xb
#define DUMP_PATH	128			/* a dump file's whole name, the vendor's buffer */
#define DUMP_NAME	"%s/dump_disp_layer%d_inport%d_size%u_%u_frame.yuv"

#define INTF_BT656	3
#define INTF_BT1120	4
#define MCU_INTFS	(BIT(13) | BIT(14))	/* MCU, MCU_NOFLM: paced by the LCD interrupt */

/* ---- state (spec §4.2) ---- */

struct layer;

struct port {
	struct mutex lock;
	void *inst;		/* mhal's, while the layer is enabled */
	u32 id;
	bool enabled;
	bool clearing;		/* ClearInputPortBuffer(all) or a disable: no frame until the slots are empty */
	bool cleared;		/* ClearInputPortBuffer without «all»: kept, read by nothing */
	bool first;		/* the next flip also turns the window on */
	bool crop_on;
	bool behind;		/* CHECK_PTS: the drift is subtracted */
	u64 last_flip;		/* µs */
	u64 drift, drifts;
	u32 sync;		/* 0 none, 1 CHECK_PTS, 2 FREE_RUN */
	u32 asked, status;	/* 1 pause, 2 resume, 3 step, 5 show, 6 hide */
	struct win16 crop, win;
	u16 src_w, src_h;
	struct layer *layer;
	void *source;		/* the bound producer's port */
	u32 *pending, *shown;	/* mi_sys task infos: flipped, and on screen */
	u32 refreshed;		/* the shown frame let go after 3 s without a successor */
	bool dump_next, hold;	/* procfs: dumpframe, stopgetbuff */
	u8 fps;
	char dump_dir[DUMP_PATH];
	u32 enqueued, released, dropped, steps;
	bool check_pts;
	u64 pts;
	u32 pts_n;
	u32 recv_n, recv_w, recv_h, content_w, content_h, recv_stride, recv_fmt;
	u32 fps_count;
	unsigned long fps_since;
};

struct disp_dev {
	struct mutex lock;
	void *ctx;		/* mhal's */
	void *sys;		/* the mi_sys device */
	bool created, enabled, irq_on, lcd_on;
	u8 id;
	u32 irq, lcd_irq, vsyncs;
	char irq_name[16], lcd_name[20];
	wait_queue_head_t vsync_q;
	u32 bg;
	u32 intfs;		/* every interface ever set: never cleared */
	u64 prev_vsync, last_vsync;	/* µs */
	u32 samples, sum;	/* the CHECK_PTS vsync monitor */
	u32 period;		/* µs */
	u32 timing;
	struct sync_info sync;
	u16 temp[6];
	u32 gamma[4];		/* as the caller gave it: its pointers are its own */
	u32 gain[INTFS], sharp[INTFS];
	u32 csc[INTFS][5];	/* matrix, luma, contrast, hue, saturation */
	struct list_head layers;
	u32 fired, barrier, barrier_vsync;
};

struct layer {
	struct mutex lock;
	u8 id, dev_id;
	bool created, enabled;
	u32 tolerance;		/* ms */
	struct list_head node;
	struct win16 win;
	u32 w, h, fmt;
	u32 rotate;		/* 0 none, 1 90°, 2 180°, 3 270° */
	struct port ports[PORTS];
	void *ctx;		/* mhal's */
	struct disp_dev *dev;	/* bound to */
};

struct rotate_buf { u64 base, next; u32 size; };

struct wbc {
	struct mutex lock;
	bool enabled, source_set, attr_set, changed, irq_on, unbound;
	void *dma, *sys;
	u32 irq, isrs;
	u32 src_w, src_h, src_kind, src_dev;
	u32 w, h, fmt;
	u32 *spare, *fired, *shown;
	u8 fps;
	bool dump_next;
	char dump_dir[0x80];
	u32 fps_count;
	unsigned long fps_since;
};

struct sram_req { bool need; u32 size; u8 keep, preempt, movable; };

extern struct disp_dev devs[DEVS];
extern struct layer layers[LAYERS];
extern struct wbc wbc;
extern struct sram_req sram_req;
extern u16 rotating;		/* layers with a rotate mode of 90° / 270° */
extern struct rotate_buf rot_bufs[LAYERS][PORTS];
extern struct mem_hooks mem_hooks;
extern bool tracing;
extern struct proc_dir_entry *disp_dir;

/* disp_dev.c */
int timing_size(u32 dev, u16 *w, u16 *h);
void reg_path(void *ctx, u32 kind);
int disp_enable_port(u32 l, u32 p);
int disp_disable_port(u32 l, u32 p);
int disp_rotate_mode(u32 l, u32 mode);
int disp_port_status(u32 l, u32 p, u32 status);
int disp_clear_port(u32 l, u32 p, u8 all);
int disp_zoom(u32 l, u32 p, struct win16 *crop);
int disp_get_vga(u32 d, u32 *p);
int disp_set_vga(u32 d, u32 *p);
int disp_get_hdmi(u32 d, u32 *p);
int disp_set_hdmi(u32 d, u32 *p);
int disp_get_lcd(u32 d, u32 *p);
int disp_set_lcd(u32 d, u32 *p);
int disp_set_temp(u32 d, u16 *t);
u32 port_chn(u32 l, u32 p);

/* disp_frames.c */
int frame_pre(void *cmdq, u32 *task, u8 *meta, void *usr);
int frame_enqueue(void *cmdq, u32 *task, void *out, void *usr);
int frame_barrier(void *cmdq, u32 *task, u32 zero, void *usr);
int frame_check(void *cmdq, u32 *task, u32 ms, void *usr);
int frame_bind(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
int frame_unbind(void *mdev, u32 *self, u32 *peer, void *usr);
irqreturn_t vsync_isr(int irq, void *dev);
irqreturn_t lcd_isr(int irq, void *dev);
void await_vsyncs(u32 dev);
int latch_port_off(u32 dev, u32 l, u32 p);
int latch_rotate_off(u32 dev, u32 l);
void dump_frame(struct buf_info *b, const char *path);
u64 now_us(void);

/* disp_wbc.c */
void wbc_register(u32 mod, u32 dev);
irqreturn_t wbc_isr(int irq, void *w);
int disp_attach(u32 src, u32 dst, u32 *mode);
int disp_detach(u32 src, u32 dst);
int disp_wbc_set_source(u32 id, u32 *src);
int disp_wbc_get_source(u32 id, u32 *src);
int disp_wbc_set_attr(u32 id, u32 *a);
int disp_wbc_get_attr(u32 id, u32 *a);
int disp_wbc_enable(u32 id);
int disp_wbc_disable(u32 id);
void wbc_down(void);

/* disp_panel.c */
void panel_table(void);
int panel_sync(u32 intf, u32 timing, struct sync_info *s);
int panels_drop(void);
int panel_add(u32 dev, u32 intf, u32 timing);

/* disp_proc.c */
extern struct dumps disp_dumps;
void proc_commands(void *sys);

#endif
