// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — the memory interface unit of Mercury6: its protection ranges, its client names, the MMU that
 * maps the device window (MIU 0x6000_0000 and up) onto DRAM pages, the arbiter and the bandwidth counter.
 *
 * The exported calls keep the names, arguments, return values and data the stock kernel gave its modules (mi_sys
 * imports them); everything else here is ours.
 */
#ifndef MICROCAM_MIU_H
#define MICROCAM_MIU_H

#include <linux/types.h>
#include <microcam_miu.h>

/* --- The interface the stock kernel exported (its addresses 64-bit, whatever the kernel's phys_addr_t) --- */

/* What the last protection hit was; filled by the protect interrupt. */
struct miu_hit {
	u8 hit;
	u8 group;		/* the client's group (client id >> 4) */
	u8 member;		/* its member in the group (client id & 15) */
	u8 block;		/* the protection block that was hit */
	u32 address;		/* MIU address of the 32-byte unit that was hit */
};

/* sys's handler of an MMU fault: status bits, the page entry, the client, write or read. */
typedef void (*miu_mmu_notify_fn)(unsigned int status, unsigned short entry, unsigned short client,
				  unsigned char is_write);

extern u8 u8_MiuWhiteListNum, u8_MmuWhiteListNum;

int MDrv_MIU_Init(void);
u16 *MDrv_MIU_GetDefaultClientID_KernelProtect(void);
u16 *MDrv_MIU_GetClientID_KernelProtect(u8 miu);
u16 *MDrv_MMU_GetClientID_KernelProtect(u8 miu);
u64 MDrv_MIU_GetMmuBaseAddr(void);
u8 MDrv_MIU_Get_IDEnables_Value(u8 miu, u8 block, u8 slot);
int MDrv_MIU_Protect(u8 block, u16 *clients, u64 start, u64 end, u8 on);
int MDrv_MIU_Protect_Add_Ext_Feature(u8 space, u16 *clients, u8 block, u8 on, u8 keep_clients, u8 invert);
int MDrv_MIU_SetAccessFromVpaOnly(u8 block, u64 start, u64 end, u8 on);
int MDrv_MIU_ClientIdToName(u16 client, char *name);
int clientId_KernelProtectToName(u16 client, char *name);
void MDrv_MIU_GetProtectInfo(u8 miu, struct miu_hit *hit);
unsigned int MDrv_MIU_ProtectDramSize(void);
int MDrv_MIU_Slits(int on);
int MDrv_MMU_SetPageSize(u8 mode);
int MDrv_MMU_SetRegion(u16 region, u16 spare_region);
int MDrv_MMU_Map(u16 virt_page, u16 phys_page);
u16 MDrv_MMU_MapQuery(u16 virt_page);
int MDrv_MMU_UnMap(u16 virt_page);
int MDrv_MMU_Enable(u8 on);
int MDrv_MMU_Reset(void);
void MDrv_MMU_CallbackFunc(miu_mmu_notify_fn fn);
int msys_miu_client_switch(int tv_tool);

/* Ours, for msys's file bw_set_bist: start (on) or stop the MIU's self-test; percent 0–98, else -EINVAL. */
int miu_set_bist(int on, unsigned int percent);

/* --- Inside the module --- */

/* A register of the MIU banks, named by bank and 16-bit index as the specification writes them (1012.6F). */
#define MIU_REG(bank, idx)	((bank) << 8 | (idx))
#define BANK_ATOP		0x1010
#define BANK_ARB		0x1011
#define BANK_DIG		0x1012
#define BANK_MMU		0x1013
#define BANK_MIUPLL		0x1031
#define PROTECT_CTRL		MIU_REG(BANK_DIG, 0x6C)
#define PWR_IRQ_MASK		0x0800		/* masks the PWR interrupt (the OpenIPC i6c kernel source names it so) */

u16 miu_rd(u32 reg);
void miu_wr(u32 reg, u16 v);
u8 miu_rd8(u32 reg, int hi);
void miu_wr8(u32 reg, int hi, u8 v);
void miu_bits8(u32 reg, int hi, u8 mask, u8 val);
void miu_bits(u32 reg, u16 mask, u16 val);

/* The two protection units: the plain one checks MIU addresses, the other the device window's. */
enum { UNIT_MIU, UNIT_WINDOW, UNIT_COUNT };
#define PROTECT_SLOTS		16		/* client ids a unit can name, shared by its blocks */
#define WINDOW_BLOCK0		16		/* block numbers 16–19 are the window unit's 0–3 */

struct protect_unit {
	u16 slot[PROTECT_SLOTS];		/* the client id in each slot; 0 = free */
	u16 uses[8];				/* per block: the slots it names, one bit each */
};
extern struct protect_unit miu_units[UNIT_COUNT];

void miu_protect_read_back(void);
bool miu_hit_report(struct miu_hit *hit);
u8 miu_mmu_page_mode(void);
bool miu_mmu_region_is(u16 region);
bool miu_mmu_has_spare(void);
void miu_mmu_fault(void);

#define MIU_TV_TOOL		0x0800		/* 1012.7F: the TV tool reaches the test port, not the self-test */
#define MIU_NAME_FMT		"%-13s"		/* the files print client names in a column this wide */

struct device_attribute;
extern struct device_attribute *const miu_arb_files[], *const miu_bw_files[];
void miu_arb_load_policy(void);
int miu_sysfs_add(void);
const char *miu_bw_name(unsigned int id);
const char *miu_field(const char *s, int n);
void miu_bw_suspend(void);
void miu_bw_resume(void);

#endif
