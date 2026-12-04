/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_ldc: what its parts share — the vendor's mhal LDC and mi_sys calls it stands on, the user ABI, the state.
 * The vendor's module: docs/firmware/components/ldc-1-stack.md («spec»); the generator: gen/gen.h.
 */
#ifndef MICROCAM_LDC_H
#define MICROCAM_LDC_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/atomic.h>
#include <linux/wait.h>
#include <linux/proc_fs.h>
#include <linux/irqreturn.h>
#include <microcam_linux.h>
#include "gen/gen.h"

/* ---- mhal LDC (spec §8.1): 0 is done ---- */
struct mhal_cfg { u32 size; u16 ver, rsv; u32 out; };	/* GetDevConfig: size 0xC, version 1 */
struct mhal_frame {		/* the input picture of a block (spec §6.4) */
	u32 fmt, op_mode, kind, rsv;
	u64 y, uv, v;
	u32 stride, stride2, rsv1, runs;
	u32 fence;		/* 12F1.54: the frame's number */
	u8 first, rsv2[3];
};
struct mhal_block {		/* the block record's first 0x20 bytes, then its three table addresses */
	u8 rec[0x20];
	u64 cfg, delta, mask;
};
struct mhal_wdma {		/* where the block's output goes */
	u32 fmt, kind;
	u64 y, uv, v;
	u32 stride, stride2, rsv;
	u8 mirror, flip, rsv1[2];
	u32 w, h;
};
int MHAL_LDC_CreateDevice(u32 id, void **dev);
int MHAL_LDC_DestroyDevice(void *dev);
int MHAL_LDC_GetDevConfig(void *dev, u32 id, struct mhal_cfg *c);
int MHAL_LDC_CreateInstance(void *dev, void **inst);
int MHAL_LDC_DestroyInstance(void *inst);
int MHAL_LDC_SetFrmAttr(void *inst, struct mhal_frame *f, void *cmdq);
int MHAL_LDC_SetBlkAttr(void *inst, struct mhal_block *b, void *cmdq);
int MHAL_LDC_SetWDmaAttr(void *inst, struct mhal_wdma *w, void *cmdq);
int MHAL_LDC_SetBlkFence(void *inst, u32 block);
int MHAL_LDC_Trigger(void *inst, void *cmdq);
int MHAL_LDC_ReTrigger(void *inst);
int MHAL_LDC_IsrProc(void *dev);

/* ---- the CMDQ mi_sys hands a task (mhal-scl-jpe-cmdq.md §2.3) ---- */
struct cmdq {
	u8 rsv[0x14];
	int (*read_tag)(struct cmdq *q, u16 *v);
	u8 rsv1[0x38 - 0x18];
	int (*reset)(struct cmdq *q);
	int (*status)(struct cmdq *q, u32 *v);
};

/* ---- mi_sys (mi_sys-1-engine.md §2, §4; the same records as microcam_scl's) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg { dbg_print print; void *file; };
#define P(...) h.print(h, __VA_ARGS__)
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct chnport;
struct pass {
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	int (*in_meta)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_enqueue)(void *cmdq, u32 *task, u32 *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	void *out_meta, *out_enqueue, *out_barrier;
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	void *out_poll;
	int (*own_thread)(void *mdev, void *graph, void *usr);
	u8 (*reject_cmdq)(void *pass, u32 id, u32 *size, void *usr);
	void *barrier_bypass, *rsv;
	int (*in_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*out_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_in_after, *unbind_in;
	int (*unbind_in_after)(void *mdev, u32 *self, u32 *peer, void *usr);
	int (*bind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_out_after, *unbind_out;
	int (*unbind_out_after)(void *mdev, u32 *self, u32 *peer, void *usr);
	void *released;
	int (*in_ports)(void *mdev, u32 pass, void *usr);
	int (*out_ports)(void *mdev, u32 pass, void *usr);
	void *more[6];
	u32 tasks;
	u16 thread_ms, timeout_ms;
	int (*reset)(void *mdev, u32 pass, void *usr);
};
struct dev_info {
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
struct chnport { u32 mod, dev, chn, port; };
struct buf_info {		/* MI_SYS_BufInfo_t as this build lays it out */
	u64 pts;
	u32 side_lo, side_hi;
	u32 kind;
	u8 eos, rsv0[3];
	u32 seq;
	u8 drop, rsv1[3];
	u32 tile, fmt, compress, scan, field, layout;
	u16 w, h;
	void *va[3];
	u64 pa[3];
	u32 stride[3], size;
	u8 rsv2[0x7c - 0x70];
	u16 crop_x, crop_y, crop_w, crop_h;	/* the content window */
};
#define BUF_FRAME	1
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
	u8 want[8], same[8], rsv1[4];
	struct buf_conf conf[8];
};
#define T_CHN		0
#define T_VALID		1
#define T_COUNT		2
#define T_IN_BUF	3
#define T_IN_TAG	(0x4c / 4)
#define T_OUT_BUF(p)	(0xd + (p))
#define T_OUT_TAG	(0x54 / 4)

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
int mi_sys_SetOutputPortBufClearConf(void *h, u32 chn, u32 pass, u32 port, u8 on);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);
int mi_sys_MemcpyPa(u64 dst, u64 src, u32 len);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);

/* ---- the user ABI (spec §2.4, §4; mi-user-abi.md §4) ---- */
#define E(x)		((int)(0xA0172000u | (x)))
#define E_DEVID		E(0x01)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_NOMEM		E(0x0C)
#define E_BUSY		E(0x12)
#define E_FAILED	E(0x1F)
#define E_DEV		E(0x301)
#define E_CHN		E(0x304)
#define MOD_LDC		0x17
#define CHNS		16
#define VIEWS		100
#define F_NV12		0xb
#define LDC_ATTR_SIZE	0x54
#define LDC_PARAM_SIZE	0x48

enum { MODE_LDC = 1, MODE_LUT = 2, MODE_DIS = 4 };

/* the channel attribute as the ioctls carry it (spec §4.1) */
struct u_attr {
	u32 mode;
	u8 bypass, matrix_on, rsv[2];
	s32 matrix[9];
	u16 slices, rsv1;
	u32 focal_x, focal_y;
	u32 config, config_size;	/* a user pointer and its length */
	u32 info;			/* 0 displacement maps, 1 a sensor calibration */
	u32 map[4];			/* type 1: calibration pointer, size; type 0: x, y pointers, sizes */
};
struct u_param {
	u8 bypass, matrix_on, rsv[2];
	s32 matrix[9];
	u32 focal_x, focal_y;
	u32 config, config_size;
	u32 map[4];
};
struct u_port { u16 w, h; u32 fmt; };

/* ---- state ---- */

/* a buffer of the channel's private heap */
struct mem { u64 pa; u32 size; void *va; };

/* a set of tables, one per view, and when frames may use it (spec §5.4) */
struct slot {
	u32 state;		/* 0 free, 1 in use, 2 newest */
	u64 pts;
	u32 refs;
	u32 count;
	struct mem view[VIEWS];
};

struct ldc_chn {
	u32 id;
	u32 status;		/* 0 created, 1 started, 2 stopping */
	struct rw_semaphore lock;
	struct u_attr attr;	/* as given, the pointers dropped */
	struct mem config, calib, mapx, mapy;
	struct gen_views *views;	/* the configuration's views and their generators */
	struct gen *gen[GEN_VIEWS];
	bool dbin;		/* the configuration is a container of ready tables */
	struct slot slot[2];	/* A, B */
	struct mutex slot_lock;
	void *inst;		/* mhal instance */
	u16 in_w, in_h;
	u32 in_stride;
	u16 out_w, out_h;
	u32 out_fmt;
	atomic_t in_flight;
	u64 tasks;		/* input tasks taken: their number is the frame fence */
	u64 got, done, failed;
	bool eis_hard;
	u32 trace;
	u64 ignore_view, ignore_blk;	/* proc ignore: bits 0-55 views, 56-62 their group, 63 on */
	u16 dump_left;		/* writeoutfile */
	char dump_path[0x80];
	u16 loop;		/* loopbuf */
	u16 loop_seen;
	struct mem loop_frame;	/* the first input replayed by loopbuf */
	u8 *weights;		/* a stitch set's overlap weights (blend.c) */
	u16 weights_w, weights_h;
	u64 t_init, t_table, t_frame;	/* us */
};

struct ldc_dev {
	bool created;
	void *sys;		/* mi_sys device */
	void *hal;		/* mhal device */
	u32 irq;
	bool irq_on;
	u32 isr;		/* blocks the engine reported done */
	u32 since;		/* of them since mi_sys was last woken */
	u32 frame_blocks;	/* the blocks of a frame programmed directly: mi_sys is woken once they are done */
	u32 wakeups;
	u32 cmdq_len;
	void *cmdq;		/* the CMDQ of the last task, shown by the device's view */
	bool frame_done;
	wait_queue_head_t wait;
	struct ldc_chn *chns[CHNS];
};

extern struct ldc_dev dev0;
extern struct mutex api;
extern u32 cmdq_size;
extern unsigned int thread_priority;
extern struct proc_dir_entry *ldc_dir;

static inline struct ldc_chn *chn_of(u32 chn)
{
	return dev0.created && chn < CHNS ? dev0.chns[chn] : NULL;
}
u64 now_us(void);

/* ldc_main.c */
int dev_create(u32 dev);
int dev_destroy(u32 dev);

/* ldc_chn.c */
int chn_create(u32 dev, u32 chn, struct u_attr *a, bool user);
int chn_destroy(u32 dev, u32 chn);
int chn_start(u32 dev, u32 chn);
int chn_stop(u32 dev, u32 chn);
int chn_set_param(u32 dev, u32 chn, struct u_param *p, bool user);
int chn_get_attr(u32 dev, u32 chn, struct u_attr *a);
int port_set(u32 dev, u32 chn, struct u_port *p);
int port_get(u32 dev, u32 chn, struct u_port *p);
int views_install(struct ldc_chn *c, struct mem *tables, u32 n, bool newest_in_place);
struct slot *slot_newest(struct ldc_chn *c);
void slot_release(struct ldc_chn *c, struct slot *s);
int mem_alloc(struct ldc_chn *c, const char *name, u32 size, struct mem *m);
void mem_free(struct ldc_chn *c, struct mem *m);

/* ldc_task.c */
extern const struct pass ldc_pass;
irqreturn_t ldc_isr(int irq, void *data);

/* ldc_proc.c */
extern struct dumps ldc_dumps;
void proc_register(void);
void dump_output(struct ldc_chn *c, struct buf_info *b);

/* the exported interface, the vendor's */
int MI_LDC_IMPL_Init(void);
int MI_LDC_IMPL_DeInit(void);
int MI_LDC_IMPL_InitExternal(void);
int MI_LDC_IMPL_DeInitExternal(void);
int MI_LDC_IMPL_CreateDevice(u32 dev, void *attr);
int MI_LDC_IMPL_CreateDeviceExternal(u32 dev, void *attr);
int MI_LDC_IMPL_DestroyDevice(u32 dev);
int MI_LDC_IMPL_DestroyDeviceExternal(u32 dev);
int MI_LDC_IMPL_CreateChannel(u32 dev, u32 chn, struct u_attr *a);
int MI_LDC_IMPL_CreateChannelV3(u32 dev, u32 chn, struct u_attr *a);
int MI_LDC_IMPL_CreateChannelExternal(u32 dev, u32 chn, struct u_attr *a);
int MI_LDC_IMPL_DestroyChannel(u32 dev, u32 chn);
int MI_LDC_IMPL_DestroyChannelExternal(u32 dev, u32 chn);
int MI_LDC_IMPL_StartChannelExternal(u32 dev, u32 chn);
int MI_LDC_IMPL_StopChannelExternal(u32 dev, u32 chn);
int MI_LDC_IMPL_SetChnParam(u32 dev, u32 chn, struct u_param *p);
int MI_LDC_IMPL_GetChnAttr(u32 dev, u32 chn, struct u_attr *a);
int MI_LDC_IMPL_SetOutputPortAttr(u32 dev, u32 chn, struct u_port *p);
int MI_LDC_IMPL_GetOutputPortAttr(u32 dev, u32 chn, struct u_port *p);
int MI_LDC_IMPL_GetInputRect(u32 dev, u32 chn, u16 *rect);
int MI_LDC_IMPL_SetBatchViewConfig(u32 dev, u32 chn, struct mem *tables, u32 n);
int MI_LDC_IMPL_SetConfig(u32 dev, u32 chn, struct mem *table);

#endif
