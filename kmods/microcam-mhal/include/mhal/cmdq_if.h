/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The CMDQ service table of microcam-mhal (YIZHAN 4K microscope camera, SigmaStar SSC8836 / Mercury6):
 * the one description of the 0x98-byte table the CMDQ block hands out and every consumer block calls
 * (DISP, DIVP, RGN, SCL, LDC, JPE, ...), with the command records its multi-write slots take.
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §2.3.
 */
#ifndef MHAL_CMDQ_IF_H
#define MHAL_CMDQ_IF_H

#include <linux/types.h>

struct cq_reg_pair {
	u32 addr;
	u32 value;
};

struct cq_reg_masked {
	u32 addr;
	u16 value;
	u16 mask;
};

struct cq_script_reg_masked {
	u16 seq;
	u16 pad;
	u32 addr;
	u16 value;
	u16 mask;
};

typedef void (*cq_err_isr_fn)(s32 id);

/*
 * 0x98-byte service dispatch table handed out by GetSysCmdqService,
 * GetSysCmdqServiceBufferDirectMode, and CreateMemoryScriptCmdq.
 */
struct cq_iface {
	void *rsv[3];						/* 0x00..0x08 */
	s32 (*check_avail)(struct cq_iface *ifc, u32 ncmds);	/* 0x0c */
	s32 (*write_dummy)(struct cq_iface *ifc, u16 val);	/* 0x10 */
	s32 (*read_dummy)(struct cq_iface *ifc, u16 *out);	/* 0x14 */
	s32 (*write_mask)(struct cq_iface *ifc, u32 addr,
			  u16 val, u16 mask);			/* 0x18 */
	u32 (*write_mask_multi)(struct cq_iface *ifc,
				struct cq_reg_masked *items,
				u16 count);			/* 0x1c */
	u32 (*script_mask_multi)(struct cq_iface *ifc,
				 struct cq_script_reg_masked *items,
				 u16 count);			/* 0x20 */
	s32 (*write_reg)(struct cq_iface *ifc, u32 addr,
			 u16 val);				/* 0x24 */
	u32 (*write_multi)(struct cq_iface *ifc,
			   struct cq_reg_pair *items,
			   u16 count);				/* 0x28 */
	s32 (*poll_bits)(struct cq_iface *ifc, u32 addr,
			 u16 val, u16 mask, u8 eq);		/* 0x2c */
	s32 (*add_wait)(struct cq_iface *ifc, u32 event);	/* 0x30 */
	s32 (*abort_buf)(struct cq_iface *ifc);			/* 0x34 */
	s32 (*reset_eng)(struct cq_iface *ifc);			/* 0x38 */
	s32 (*read_status)(struct cq_iface *ifc, u32 *out);	/* 0x3c */
	s32 (*kick_off)(struct cq_iface *ifc);			/* 0x40 */
	s32 (*clear_trigger)(struct cq_iface *ifc);		/* 0x44 */
	s32 (*is_idle)(struct cq_iface *ifc, u8 *out);		/* 0x48 */
	void *ctx;						/* 0x4c */
	s32 (*kick_by_tag)(struct cq_iface *ifc, u16 tag);	/* 0x50 */
	s32 (*cmd_delay)(struct cq_iface *ifc, u32 ns);		/* 0x54 */
	u32 (*cur_cmd_cnt)(struct cq_iface *ifc);		/* 0x58 */
	s32 (*poll_by_time)(struct cq_iface *ifc, u32 addr,
			    u16 val, u16 mask, u8 eq, u32 ns);	/* 0x5c */
	s32 (*app_dummy_addr)(struct cq_iface *ifc);		/* 0x60 */
	s32 (*set_weight)(struct cq_iface *ifc, u32 weight);	/* 0x64 */
	s32 (*kick_script)(struct cq_iface *hw_ifc,
			   struct cq_iface *ms_ifc);		/* 0x68 */
	u32 (*get_cur_pos)(struct cq_iface *ifc);		/* 0x6c */
	s32 (*script_abort)(struct cq_iface *ifc);		/* 0x70 */
	s32 (*seek_pos)(struct cq_iface *ifc, u32 pos);		/* 0x74 */
	s32 (*get_used_size)(struct cq_iface *ifc);		/* 0x78 */
	s32 (*script_wait)(struct cq_iface *ifc, u16 seq,
			   u32 event);				/* 0x7c */
	s32 (*script_poll)(struct cq_iface *ifc, u32 addr,
			   u16 val, u16 seq, u16 mask, u8 eq);	/* 0x80 */
	s32 (*write_seq)(struct cq_iface *ifc, u32 addr,
			 u16 seq, u16 val);			/* 0x84 */
	s32 (*write_seq_mask)(struct cq_iface *ifc, u32 addr,
			      u16 seq, u16 val, u16 mask);	/* 0x88 */
	u32 type;						/* 0x8c */
	s32 (*reg_isr_cb)(struct cq_iface *ifc,
			  cq_err_isr_fn cb);			/* 0x90 */
	s32 (*del_isr_cb)(struct cq_iface *ifc);		/* 0x94 */
};

#endif
