/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * An SCL instance: what mi_scl configured for its pipe and ports, and the frame it hands in.
 * Specification: mhal-scl-jpe-cmdq.md §3.2, §3.3, §3.5–§3.10.
 */
#ifndef MHAL_SCL_INST_H
#define MHAL_SCL_INST_H

#include "scl.h"

/* The caller's frame descriptor per port (§3.9), 0x68 bytes. */
struct scl_frame_desc {
	u64 addr[3];			/* Y, C, V */
	u32 stride[3];
	u32 unused24;
	u64 ring_end[3];		/* the handshake ring in the buffer: where it ends, */
	u64 ring_start[3];		/* where it starts */
	u16 ring_h;
	u16 slot;
	u16 start_line;
	u16 pad5e;
	u8 en;
	u8 pad61[7];
} __packed;

/* Write modes of a port (§3.7). */
enum scl_wmode { WM_FRAME, WM_DUAL, WM_RING, WM_IMI, WM_EMI, WM_REMI, WM_LOW };

struct scl_rect {
	u8 en;
	u16 x, y, w, h;
};

struct scl_port {
	bool en;			/* in the attach's port mask */
	struct scl_rect crop;
	u32 size_mode;
	u16 w, h;			/* output size */
	u16 req_w, req_h;		/* size requested for DMA buffer layout */
	u8 fmt;				/* scaler pixel format 0..14 */
	s8 req_fmt;			/* the one last asked for, -1 when it was not a scaler format */
	u32 wmode;
	u16 matchv;
	u8 mirror, flip;
	struct scl_frame_desc buf;
	bool had_buf;			/* a frame has come for this port: its buffers go out with every frame */
	bool hk_named;			/* a handshake frame came for this port: its frame index shows hk_slot */
	u8 hk_slot;			/* the slot the last handshake frame named */
	u8 slots;			/* the ring slots handshake frames named: each gets the address */
};

struct scl_inst {
	bool used;
	bool attached;
	u16 max_w, max_h;
	u32 input, dev;
	u8 pipe;			/* the pipe it is bound to (ISP until an attach binds it) */
	bool frame_in;
	u32 out_mask;
	struct scl_rect in_crop;	/* MI port 11 */
	u16 src_w, src_h;		/* the size the pipe feeds in */
	struct scl_port port[SCL_PORTS];
	u32 rot;
	u32 frames;
	struct cq_iface *cmdq;
	u8 ptgen;			/* the pattern generator a debug command set: PTG_* */
};

/* the pattern generator of an instance; without a command only input 5 has it, on, static, by itself */
enum { PTG_SET = 1, PTG_ON = 2, PTG_DYNAMIC = 4, PTG_SELF = 8, PTG_USED = 16 /* it was on once */ };

/* the debug flags of the sysfs file func, in its order */
enum scl_func {
	F_RESET, F_JPE2SC, F_VEN2SC, F_ISPACK, F_VIFACK, F_CROPSYNC, F_DDAEN, F_DDAHMUL, F_DDAHDIV,
	F_DDAVMUL, F_DDAVDIV, F_DMAREQ, F_DMATH, F_HVSPSCDEN, F_COUNT
};
extern u8 scl_func[F_COUNT];

extern struct scl_inst scl_insts[SCL_MAX_INST];
void scl_irq_reset(void);
void hw_frames_reset(void);
void scl_insts_reset(void);

/* scl_frame.c: what a configuration or a frame writes */
enum { LOCK_JPE = 1, LOCK_JPD = 2, LOCK_VENC = 3 };
void scl_lock_set(int l, u16 owner, bool take);
int hw_frame(struct scl_inst *in, struct cq_iface *q);
void hw_wait_done(struct scl_inst *in, struct cq_iface *q);
u16 hw_armed_ports(u8 pipe);
int hw_size_check(struct scl_inst *in, u32 p, u16 w, u16 h);
int hw_frame_check(struct scl_inst *in);
u8 hw_default_format(struct scl_inst *in, u32 p);
void hw_reset(struct scl_inst *in);
void hw_close(struct scl_inst *in, bool reset);

/* what the debug surface shows of a port (scl_frame.c) */
struct scl_size_view {
	u16 crop_x, crop_y, crop_w, crop_h;
	u16 dda_w, dda_h;
	u8 htbl, vtbl;
};
void scl_port_sizes(struct scl_inst *in, u32 p, struct scl_size_view *v);
void scl_port_addrs(const struct scl_inst *in, u32 p, u64 *y, u64 *c);
u32 scl_port_bpp(const struct scl_inst *in, u32 p);

/* scl_irq.c */
bool scl_irq_type_open(u8 type);

/* scl_sysfs.c: the statistics */
void scl_stats_open(int type, u32 mode);
void scl_stats_irq(int type, bool vsync, bool done);
void scl_stats_frame(u8 pipe, u32 cnt, bool timed);
void scl_stats_frame_accepted(u8 pipe);
void scl_stats_inst(struct scl_inst *in, bool frames);
void scl_stats_reset_count(struct scl_inst *in);
void scl_stats_clear(void);
ssize_t scl_hvsp_store(const char *b, size_t n);

/* scl_api.c */
struct scl_alloc_ops;
int MHalVpeSclInit(const struct scl_alloc_ops *ops, u32 unused);
int MHalVpeSclDeInit(void);

/* scl_inst.c */
struct attach_cfg;
struct cq_iface;
struct crop_cfg;
struct dma_cfg;
struct mirror_cfg;
struct size_cfg;
struct sw_msg;
int MHalVpeCreateSclInstance(struct scl_inst **out);
int MHalVpeDestroySclInstance(struct scl_inst *in);
int MHalVpeSclInstanceAttach(struct scl_inst *in, const struct attach_cfg *cfg);
int MHalVpeSclInstanceDetach(struct scl_inst *in);
int MHalVpeSclReset(struct scl_inst *in);
int MHalVpeSclSendSwMessage(struct scl_inst *in, const struct sw_msg *m);
int MHalVpeSclReceiveSwMessage(struct scl_inst *in, struct sw_msg *m);
int MHalVpeSclGetQpHistogram(struct scl_inst *in, u32 mi_port, u32 *out);
int MHalVpeSclDbgLevel(const u32 *level);
int MHalVpeSclPreCropConfig(struct scl_inst *in, const struct crop_cfg *c);
int MHalVpeSclPortSizeConfig(struct scl_inst *in, const struct size_cfg *c);
int MHalVpeSclDmaPortConfig(struct scl_inst *in, const struct dma_cfg *c);
int MHalVpeSclPortMirrorFlipConfig(struct scl_inst *in, const struct mirror_cfg *c);
int MHalVpeSclRotationConfig(struct scl_inst *in, const u32 *rot);
int MHalVpeSclProcess(struct scl_inst *in, struct cq_iface *q, const struct scl_frame_desc *bufs);
int MHalVpeSclSetWaitDone(struct scl_inst *in, struct cq_iface *q, u32 type);

/* scl_irq.c */
struct irq_cfg;
int MHalVpeSclGetIrqNum(u32 *irq, const struct irq_cfg *c);
int MHalVpeSclEnableIrq(const struct irq_cfg *c);
u32 MHalVpeSclCheckIrq(const struct irq_cfg *c);
int MHalVpeSclClearIrq(void);
int MHalVpeSclGetActiveBuf(struct scl_frame_desc *bufs);

/* scl_sysfs.c */
int DrvSclDebugProcShow(char *b);
int DrvSclDebugStatisticShow(char *b);
void DrvSclDebugSetDbgInst(u8 inst);
int DrvSclDebugSetMsgDbgLevel(const char *name, u32 value);
void DrvSclDebugSetPatgenEx(const char *cmd);

#endif /* MHAL_SCL_INST_H */
