/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The VPE scaler (SCL) of microcam-mhal: shared state and the interfaces between its files.
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §3, mhal-core.md §3.2, §5, §7.
 */
#ifndef MHAL_SCL_H
#define MHAL_SCL_H

#include <linux/cdev.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/interrupt.h>

#include <mhal/clocks.h>
#include <mhal/cmdq_if.h>
#include <mhal/core.h>
#include <mhal/params.h>

/* A register as the CMDQ and the inquire buffer name it: bank << 8 | byte offset (reg16 * 2). */
#define R(bank, reg)		(((u32)(bank) << 8) | ((u32)(reg) << 1))

#define TOP		0x1210	/* top: reset, routing, pipe bits, IRQ groups */
#define HK		0x1211	/* encoder handshakes, CSC of the write side */
#define RDMA(n)		(0x1212 + (n))
#define CROP(p)		(0x1214 + (p))
#define HVSP(p)		(0x121a + (p))
#define WDMA(p)		(0x1220 + (p))
#define ROT		0x1226
#define SEMA		0x1003
#define CLKGEN		0x1038
#define MAILBOX		0x1a29

#define SCL_OUT_PORTS	6	/* write ports 0..5 */
#define SCL_PORTS	8	/* + 6 input (RDMA / rotate in), 7 rotate out */
#define SCL_PORT_IN	6
#define SCL_PORT_ROT	7
#define SCL_MI_PORTS	12	/* the caller's port numbers 0..11 */
#define SCL_MAX_INST	50
#define SCL_TOPS	4
#define SCL_MAX_CLKS	16

/* Pipe (input) types: what feeds the scaler. */
enum scl_pipe {
	PIPE_ISP = 0,		/* ISP realtime */
	PIPE_RDMA0 = 1,		/* frame from DRAM, read DMA 0 */
	PIPE_VIF = 2,		/* VIF realtime / pattern generator */
	PIPE_RDMA1 = 3,		/* frame from DRAM, read DMA 1 */
	PIPE_ROT = 4,		/* rotate DMA */
	PIPE_SPECIAL5 = 5,
	PIPE_SPECIAL6 = 6,
};

struct scl_list {			/* a list sent at once: a frame's (up to 0x32) or a filter table's */
	u32 n;
	u32 max;
	struct cq_reg_masked c[322];
};
#define SCL_LIST(max_)	{ .max = (max_) }

/* ---- register access (scl_reg.c) ---- */
u16 riu_r16(u32 addr);
void riu_w16(u32 addr, u16 val, u16 mask);
void riu_w32(u32 addr, u32 val);
void reg_w16(u32 addr, u16 val, u16 mask);	/* the inquire buffer while queueing, else the RIU */
void reg_w32(u32 addr, u32 val);
void reg_set_queueing(bool on);
bool reg_queueing(void);
void reg_queue_send(struct cq_iface *q);
void reg_queue_drop(void);
u32 reg_queue_len(void);
const struct cq_reg_masked *reg_queue_entries(void);
void flist_add(struct scl_list *l, u32 addr, u16 val, u16 mask);
void flist_send(struct scl_list *l, struct cq_iface *q);

/* ---- module, sysfs, OS glue (scl_module.c, scl_os.c) ---- */
struct scl_words {		/* a text split into words (DrvSclOsSplitString) */
	u32 n;
	char **word;
};
void DrvSclOsSplitString(char *text, struct scl_words *out);
struct scl_clk_state {
	struct clk *clk;
	u32 nr_rates;
	u32 rates[SCL_MAX_CLKS];
	u32 rate;		/* the rate last set */
	u32 idx;		/* its parent, the one the stop leaves selected */
	bool on;		/* the scaler holds the clock running */
};
extern struct scl_clk_state scl_clk;
extern u32 scl_irq_ids[SCL_TOPS];
extern struct device_node *scl_np;

void scl_sysfs_create(struct device *dev);
int scl_clk_init(void);
void scl_clk_set_rate(u32 rate);
void scl_clk_set_index(u32 idx);
void scl_clk_hold(u32 idx, bool on);
void scl_clk_release(void);
u32 scl_default_rate(void);

/* mi_scl's allocator callbacks (MHalVpeSclInit) */
struct scl_alloc_ops {
	int (*alloc)(const char *name, u32 size, u64 *phys, u32 flags);
	int (*free)(u64 phys);
	void *(*map)(u64 phys, u32 size, int cached);
	void (*unmap)(void *va, u32 size);
	void (*flush)(void *va, u32 size);
};
extern struct scl_alloc_ops scl_ops;
extern bool scl_ops_kept;

/* ---- the scaler's start, stop, SRAM, interrupt masks, colour matrices (scl_hw.c) ---- */
extern u16 scl_csc_now[2][9];
extern u8 scl_sram_ids[12];
const u8 *scl_filter_table(u8 id);
void scl_lpf_init(void);
void scl_hw_irq_init(void);
void scl_hw_irq_exit(void);
void scl_hw_init(void);
void scl_hw_deinit(void);

/* ---- hardware data (scl_tables.c) ---- */
#define SCL_FILTER_BYTES	0x140	/* 64 phases x 5 bytes */
#define SCL_LPF_BYTES		20
extern const u8 scl_filter_up[SCL_FILTER_BYTES];		/* table 0x01: ratio 0.5-0.8 */
extern u8 scl_filter_lpf[SCL_FILTER_BYTES];		/* table 0x11: 1:1 with low-pass */
extern const u8 scl_filter_down[SCL_FILTER_BYTES];	/* table 0x00: ratio 1.18-1.67 */
extern const u8 scl_filter_down_strong[SCL_FILTER_BYTES];	/* table 0x10: ratio above 1.67 */
extern const u8 scl_lpf_levels[SCL_LPF_BYTES];
extern const u16 scl_csc_presets[2][2][9];

/* scl_os.c */
struct file;
u32 DrvSclOsGetSystemTimeStamp(void);
void DrvSclOsDelayTask(u32 ms);
int DrvSclOsAttachInterrupt(u32 irq, irq_handler_t isr, u32 unused, const char *name);
int DrvSclOsDetachInterrupt(u32 irq);
int DrvSclOsEnableInterrupt(u32 irq);
int DrvSclOsDisableInterrupt(u32 irq);
int DrvSclOsStrcmp(const char *a, const char *b);
void *DrvSclOsMemalloc(u32 size, u32 flags);
void DrvSclOsMemFree(void *p);
void *DrvSclOsMemset(void *p, int c, u32 n);
char *DrvSclOsStrcat(char *dst, const char *src);
int DrvSclOsStrToL(const char *s, int base, long *out);
struct file *DrvSclFsOpenFile(const char *path, int flags, umode_t mode);
void DrvSclFsCloseFile(struct file *f);
ssize_t DrvSclFsReadFile(struct file *f, char *buf, size_t n);
ssize_t DrvSclFsWriteFile(struct file *f, const char *buf, size_t n);
u32 DrvSclFsGetSize(struct file *f);
void *DrvSclOsDirectMemAlloc(const char *name, u32 size, u32 *miu);
int DrvSclOsDirectMemFree(const char *name, u32 size, void *va, u32 miu);
void DrvSclModuleSetClk(u32 rate);
u32 DrvSclModuleGetClk(void);

#endif /* MHAL_SCL_H */
