/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Internal declarations for the CMDQ command-queue block of microcam-mhal
 * on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §2.
 */
#ifndef MHAL_CMDQ_PRIV_H
#define MHAL_CMDQ_PRIV_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <mhal/cmdq_if.h>

#define CQ_ENGINE_COUNT		8U
#define CQ_SCRIPT_LIMIT		32U
#define CQ_HISTORY_DEPTH	10U
#define CQ_DEFAULT_CLK_MHZ	432U
#define CQ_BUF_WAIT_TRIES	151U
#define CQ_EARLY_WAIT_LIMIT	10000U

#define CQ_EARLY_DONE		0x9090U
#define CQ_EARLY_BUSY		0xBC5DU

#define CQ_TYPE_HW		0U
#define CQ_TYPE_SCRIPT		1U

#define CQ_MODE_DIRECT		1U
#define CQ_MODE_RING		4U

#define CQ_OP_NULL		0x00U
#define CQ_OP_WRITE		0x10U
#define CQ_OP_WAIT		0x20U
#define CQ_OP_POLL_EQ		0x30U
#define CQ_OP_POLL_NEQ		0xB0U

#define CQ_ERR_POLL_NEQ		0x0100U
#define CQ_ERR_POLL_EQ		0x0200U
#define CQ_ERR_WAIT		0x0400U
#define CQ_ERR_WRITE		0x1000U
#define CQ_ERR_MASK_ALL		0x1700U

#define CQ_SEEK_END		0xFFFFFFFFU

/* RIU bridge banks enabling masked writes for the two register segments. */
#define CQ_BRIDGE_BANK_A	0x1001U
#define CQ_BRIDGE_BANK_B	0x1201U
#define CQ_BRIDGE_MASK_REG	0x17U

/* Platform cache and MIU direct-memory helpers (kernel built-ins). */
struct cq_mono_time {
	u32 sec;
	u32 nsec;
};

/* ---- External ABI structures ---- */

struct cq_mmap_info {
	u8 gid;
	u8 layer;
	u8 miu_no;
	u8 cma_hid;
	u32 miu_addr;
	void *virt_addr;
	u32 size;
	u32 align;
	u32 mem_type;
};

struct cq_buf_req {
	u32 size;
	u16 align;
};

struct cq_script_req {
	char name[32];
	u16 size;
	u16 align;
};

/* ---- Internal state structures ---- */

struct cq_kick_record {
	u32 start_miu;
	u32 end_miu;
	u32 cmd_cnt;
	struct cq_mono_time at;
};

struct cq_cmd_stats {
	u32 cnt_null;
	u32 cnt_write;
	u32 cnt_wait;
	u32 cnt_polleq;
	u32 cnt_pollneq;
	u32 cnt_invalid;
};

struct cq_engine {
	u32 id;
	u16 bank;
	u8 active;
	u8 force_riu;
	u8 mode;
	u8 kicked;
	u8 irq_registered;
	u32 irq_num;
	u32 clk_mhz;
	char irq_name[16];

	u32 buf_miu;
	u8 *buf_va;
	u32 buf_size;
	u32 start_miu;
	u32 end_miu;
	u32 write_miu;
	u32 fire_miu;
	u32 prev_fire_miu;
	u32 capacity;
	u32 pending_cmds;

	cq_err_isr_fn err_cb;
	struct mutex lock;

	struct cq_kick_record hist[CQ_HISTORY_DEPTH];
	u32 hist_head;
	struct cq_cmd_stats stats;
};

struct cq_pool_chunk {
	struct list_head node;
	u32 miu_addr;
	u8 *virt_addr;
	u32 size;
	s32 owner_id;	/* -1 when free */
};

/* Hash table node for MemScript sequence-keyed command offsets. */
struct cq_map_entry {
	u64 key;
	u32 offset;
	struct cq_map_entry *next;
};

struct cq_map {
	struct cq_map_entry **buckets;
	u32 cap;
	u32 count;
};

/*
 * A MemScript: cur_pos is where the next command goes; used_cmds grows only while appending, which a command placed at a
 * new key starts and one placed over a recorded key ends.
 */
struct cq_script_slot {
	u8 in_use;
	u8 partial_lookup;
	u8 appending;
	u16 partial_seq;
	u32 phys_addr;
	u32 miu_addr;
	u8 *virt_addr;
	u32 size;
	u32 cur_pos;
	u32 used_cmds;
	struct mutex lock;
	struct cq_map key_map;
	struct cq_iface ifc;
};

/* ---- Shared internal state (owned by cmdq_ring.c / cmdq_hw.c) ---- */

extern struct cq_engine cq_engines[CQ_ENGINE_COUNT];
extern struct cq_iface cq_hw_ifaces[CQ_ENGINE_COUNT];
extern u32 cq_early_mask;
extern u32 cq_dbg_level;

/* /proc/cmdq/dbglvl's bits: the engine's setup and every queued command, the write pointer's wrap, events */
#define CQ_DBG_SETUP	0x1U
#define CQ_DBG_WRAP	0x2U
#define CQ_DBG_EVENTS	0x4U
#define cq_dbg(bit, fmt, ...)						\
	do {								\
		if (cq_dbg_level & (bit))				\
			pr_info("mhal-cmdq: " fmt, ##__VA_ARGS__);	\
	} while (0)

/* ---- cmdq_hw.c ---- */

u16 cq_hw_bank(u32 id);
u16 cq_hw_rd16(u16 bank, u8 reg);
void cq_hw_wr16_pair(u16 bank, u8 reg, u16 val);
void cq_hw_wr32_pair(u16 bank, u8 even_reg, u32 val);
void cq_hw_rmw16_pair(u16 bank, u8 reg, u16 clear_bits, u16 set_bits);
void cq_hw_riu_wr16(u32 riu_byte_addr, u16 val);
void cq_hw_riu_rmw16(u32 riu_byte_addr, u16 val, u16 mask);

void cq_hw_global_setup(bool every_engine);
void cq_hw_soft_reset(u16 bank);
void cq_hw_program_ring(u16 bank, u32 start_miu, u32 end_miu, bool set_miu_sel);
void cq_hw_set_write_and_kick(u16 bank, u32 wr_miu);
u32 cq_hw_latch_read_ptr(u16 bank, u32 start_miu);
u32 cq_hw_read_clk_mhz(u32 id);
u32 cq_hw_read_irq(u32 id);
void cq_hw_enable_engine(u16 bank, u16 mode_bits);
int cq_hw_setup_engine(struct cq_engine *eng, u8 mode, bool first);
void cq_hw_teardown_engine(struct cq_engine *eng);
u32 cq_hw_decode_status(u16 bank, u16 raw_status);
void cq_hw_set_weight(u32 id, u32 weight);
void cq_hw_calc_timeout(u32 ns, u32 clk_mhz, u32 *base_out, u32 *amt_out);
void cq_hw_read_debug_cmd(u32 id, u16 words[4]);

u16 cq_trig_event_bits(u32 event_id);
const char *cq_trig_bit_name(int bit);

static inline void cq_encode_cmd(u8 *dst, u8 op, u32 riu_byte_addr,
				 u16 val, u16 mask_field)
{
	u32 lo = ((u32)val << 16) | (u32)mask_field;
	u32 hi = ((u32)op << 24) | ((riu_byte_addr >> 1) & 0x00FFFFFFU);

	*(u32 *)dst = lo;
	*(u32 *)(dst + 4) = hi;
}

static inline void cq_encode_null(u8 *dst)
{
	*(u32 *)dst = 0x0000FFFFU;
	*(u32 *)(dst + 4) = 0x00000000U;
}

static inline u32 cq_bank_reg_addr(u16 bank, u8 reg)
{
	return ((u32)bank << 8) | ((u32)reg << 1);
}

/* ---- cmdq_ring.c ---- */

bool cq_pool_is_ready(void);
s32 cq_ring_fire(struct cq_engine *eng, u8 status_reg, bool whole_flush);
void cq_ring_init_hw_iface(struct cq_iface *ifc);

/* ---- cmdq_script.c ---- */

s32 cq_script_write_inline(struct cq_iface *ifc, u32 addr,
			   u16 val, u16 mask, bool full_write);
s32 cq_script_poll_inline(struct cq_iface *ifc, u32 addr,
			  u16 val, u16 mask, u8 eq);
s32 cq_script_wait_inline(struct cq_iface *ifc, u32 event);
s32 cq_script_abort_buf(struct cq_iface *ifc);

/* ---- cmdq_proc.c ---- */

void cq_proc_setup(void);
void cq_proc_teardown(void);
void cq_proc_dump_cmd_printk(u32 lo, u32 hi);
void cq_proc_dump_crash(struct cq_engine *eng, u32 err_bits);
void cq_proc_dump_stuck_cmd(struct cq_engine *eng);

/* cmdq_ring.c */
struct cq_iface;
u32 MHAL_CMDQ_GetCmdqHWNumber(void);
s32 MHAL_CMDQ_GetFreeId(void);
s32 MHAL_CMDQ_GetSpecificId(s32 id);
void MHAL_CMDQ_ReleaseId(s32 id);
void MHAL_CMDQ_SetMemFlush(int (*flush)(void *va, u32 size));
s32 MHAL_CMDQ_InitCmdqMmapInfo(struct cq_mmap_info *info);
s32 MHAL_CMDQ_DeinitCmdqMmapInfo(void);
struct cq_iface *MHAL_CMDQ_GetSysCmdqService(s32 id, struct cq_buf_req *desc, u8 force_riu);
void MHAL_CMDQ_ReleaseSysCmdqService(s32 id);
struct cq_iface *MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode(s32 id, u8 unused_force_riu);
void MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode(s32 id);
s32 MHAL_CMDQ_HostControlSlave(struct cq_iface *host_ifc, void *slave_va, u32 slave_phys, u32 ncmds, s32 slave_id);
s32 MHAL_CMDQ_HostAddWaitSlaveIdle(struct cq_iface *host_ifc, s32 slave_id);
s32 MHAL_CMDQ_DirectModeEarlyRun(s32 id, struct cq_mmap_info *info);
s32 MHAL_CMDQ_DirectModeEarlyRunStop(s32 id);
u32 MHAL_CMDQ_GetEarlyRunStatus(s32 id);
s32 MHAL_CMDQ_DirectModeByteModeCmd(s32 id, u32 byte_sel, void *out_cmd);

/* cmdq_script.c */
struct cq_iface *MHAL_CMDQ_CreateMemoryScriptCmdq(struct cq_script_req *desc);
s32 MHAL_CMDQ_DestoryMemoryScriptCmdq(struct cq_iface *ifc);
s32 MHAL_CMDQ_GetMemCmdqBufAddr(struct cq_iface *ifc, u32 *phys_out);
s32 MHAL_CMDQ_DupMemScriptInfo(struct cq_iface *dst_ifc, struct cq_iface *src_ifc);
s32 MHAL_CMDQ_BeginPartialUpdate(struct cq_iface *ifc, u32 reg_addr, u16 seq, u8 lookup);
s32 MHAL_CMDQ_EndPartialUpdate(struct cq_iface *ifc);

#endif /* MHAL_CMDQ_PRIV_H */
