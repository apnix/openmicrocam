// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — protection ranges and client names.
 *
 * A protection block is an address range with a list of clients: the hardware stops (and reports) every access
 * to the range by a client the list does not name. Each unit has 16 client slots that all its blocks share; a
 * block names its clients by a mask over the slots. The plain unit (bank 0x1012, its fifth block in 0x1011) checks
 * MIU addresses; the window unit (bank 0x1013) checks the device window the MMU maps.
 */
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "miu.h"

#define PROTECT_PAGE		0x2000		/* the hardware's range unit, 8 KiB */
#define HIT_UNIT		0x20		/* a hit address counts 32-byte units */
#define BUS_DRAM		0x20000000	/* the CPU's bus address of MIU 0 */
#define VPA_ONLY_FLAGS		MIU_REG(BANK_DIG, 0x59)

struct protect_block {
	u32 enable;		/* byte register: its write-check and read-check bits */
	u8 enable_hi;
	u8 write_bits;		/* what a plain protect sets */
	u8 rw_bits;		/* read and write */
	u8 invert_hi;
	u32 invert;
	u8 invert_bit;
	u32 first, last;	/* the range, in 8 KiB pages */
	u32 clients_on;		/* the slot mask */
	u32 high;		/* the address bits above 4 GiB of the 8 KiB page numbers */
	u8 high_shift, high_step;
	u16 vpa_flag;		/* «only through the window» check, plain unit only */
};

struct unit_regs {
	u8 bank;		/* low byte of the bank number; the slots' byte register comes next */
	u8 slots;		/* byte index of slot 0 */
	u32 status, addr_lo, addr_hi;
	u8 blocks;
	const struct protect_block *block;
};

#define MB(bank, en, hi, w, rw, inv, ihi, ib, f, l, on, h, hs, vpa) { MIU_REG(bank, en), hi, w, rw, ihi, \
	MIU_REG(bank, inv), ib, MIU_REG(BANK_DIG, f), MIU_REG(BANK_DIG, l), \
	MIU_REG(bank, on), MIU_REG(BANK_DIG, h), hs, 2, vpa }

static const struct protect_block plain_blocks[] = {
	MB(BANK_DIG, 0x69, 0, 0x01, 0x11, 0x69, 1, 0x01, 0x60, 0x61, 0x10, 0x68, 0, 1 << 11),
	MB(BANK_DIG, 0x69, 0, 0x02, 0x22, 0x69, 1, 0x02, 0x62, 0x63, 0x11, 0x68, 4, 1 << 12),
	MB(BANK_DIG, 0x69, 0, 0x04, 0x44, 0x69, 1, 0x04, 0x64, 0x65, 0x12, 0x68, 8, 1 << 13),
	MB(BANK_DIG, 0x69, 0, 0x08, 0x88, 0x69, 1, 0x08, 0x66, 0x67, 0x13, 0x68, 12, 1 << 14),
	MB(BANK_ARB, 0x6F, 0, 0x01, 0x03, 0x6F, 0, 0x04, 0x39, 0x49, 0x6E, 0x59, 0, 1 << 15),
};

#define WB(n) { MIU_REG(BANK_MMU, 0x6A), 0, 0x11 << (n), 0x11 << (n), 1, MIU_REG(BANK_MMU, 0x6A), 1 << (n), \
	MIU_REG(BANK_MMU, 0x60 + 2 * (n)), MIU_REG(BANK_MMU, 0x61 + 2 * (n)), MIU_REG(BANK_MMU, 0x6B + (n)), \
	MIU_REG(BANK_MMU, 0x68 + (n) / 2), ((n) & 1) * 8, 4, 0 }

static const struct protect_block window_blocks[] = { WB(0), WB(1), WB(2), WB(3) };

static const struct unit_regs units[UNIT_COUNT] = {
	[UNIT_MIU] = { 0x12, 0x2E, MIU_REG(BANK_DIG, 0x6F), MIU_REG(BANK_DIG, 0x6D), MIU_REG(BANK_DIG, 0x6E),
		       5, plain_blocks },
	[UNIT_WINDOW] = { 0x13, 0xEE, MIU_REG(BANK_MMU, 0x6F), MIU_REG(BANK_MMU, 0x75), MIU_REG(BANK_MMU, 0x76),
			  4, window_blocks },
};

struct protect_unit miu_units[UNIT_COUNT];
u8 u8_MiuWhiteListNum, u8_MmuWhiteListNum;

/* The clients the kernel's own memory is kept for: CPU writes and the DMA engines Linux drives. */
static u16 kernel_clients[PROTECT_SLOTS] = {
	0x70, 0x0F, 0x12, 0x11, 0x10, 0x17, 0x18, 0x13, 0x14, 0x04, 0x07, 0x02, 0x03, 0x16,
};

/* The names protection messages give, by client id (group × 16 + member; 0x70–0x73 the CPU's way). */
static const char *const client_names[0x40] = {
	"NONE", "GE_RW", "BDMA_RW", "MOVDMA0_RW", "AESDMA_RW", "CMDQ0_R", "CMDQ1_R", "URDMA_RW",
	"CSI_TX_R", "JPE_R", "JPE_W", "JPD_RW", "BACH_RW", "BACH1_RW", "IVE_RW", "MCU51_RW",
	"USB30_RW", "USB20_RW", "USB20_H_RW", "SD30_RW", "SDIO30_RW", "DUMMY_G1C5", "SATA_RW", "EMAC_RW",
	"EMAC1_RW", "LDCFeye_RW", "GOP", "GOP1_R", "GOP2_R", "GOP3_R", "GOP4_R", "GOP5_R",
	"VCODEC_R", "VCODEC_W", "ISP_ROT_R", "MOT0_W", "MOT0_R", "ISP_MLOAD_STA", "DISP3_R", "DUMMY_G2C7",
	"RDMA_DIP_RW", "SC0_FRAME_R", "SC0_FRAME_W", "SC1_FRAME_W", "SC2_FRAME_W", "SC3_FRAME_RW", "SC4_FRAME_RW",
	"SC5_FRAME_RW", "DUMMY_G3C0", "ISP_DMA_W", "ISP_DMA_R", "3DNR0_W", "3DNR0_R", "DUMMY_G3C5", "PQ_VIP_DISP_W",
	"DISP_CVBS_W", "ISP_DMAG_RW", "GOP_DISP0_R", "GOP_DISP1_R", "GOP_DISP2_R", "MOPROT0_Y_R", "MOPROT0_C_R",
	"MOPROT1_Y_R", "MOPROT1_C_R",
};
static const char *const cpu_way_names[4] = { "CPU_W", "DLA_HIWAY_R", "DLA_HIWAY_W", "CPU_R" };

static const char *client_name(u16 id)
{
	if (id < ARRAY_SIZE(client_names))
		return client_names[id];
	if (id >= 0x70 && id < 0x74)
		return cpu_way_names[id - 0x70];
	return NULL;
}

int MDrv_MIU_ClientIdToName(u16 client, char *name)
{
	const char *s = client_name(client);

	if (!name || !s) {
		pr_err("miu: no name for client %#x\n", client);
		return -1;
	}
	strcpy(name, s);
	return 0;
}

int clientId_KernelProtectToName(u16 client, char *name)
{
	return MDrv_MIU_ClientIdToName(client, name);
}

/* --- The client slots --- */

static void write_slots(int u)
{
	const struct unit_regs *r = &units[u];
	int i;

	for (i = 0; i < PROTECT_SLOTS; i++) {
		unsigned int byte = r->slots + i;
		u32 reg = MIU_REG(0x1000 | r->bank, byte >> 1);
		u16 id = miu_units[u].slot[i];

		/* bit 7 is not the slot's; an id the slot cannot hold leaves it 0, as the stock kernel */
		miu_wr8(reg, byte & 1, (miu_rd8(reg, byte & 1) & 0x80) | (id < 0x80 ? id : 0));
	}
}

/* Find the block's clients a slot each and its mask over them; false when the slots run out. Writes nothing. */
static bool take_slots(int u, int b, const u16 *clients)
{
	struct protect_unit *pu = &miu_units[u];
	int i, s;

	pu->uses[b] = 0;
	for (i = 0; i < PROTECT_SLOTS; i++) {
		int free = -1;

		if (!clients[i])
			continue;
		for (s = 0; s < PROTECT_SLOTS; s++) {
			if (pu->slot[s] == clients[i])
				break;
			if (!pu->slot[s] && free < 0)
				free = s;
		}
		if (s == PROTECT_SLOTS) {
			if (free < 0)
				return false;
			s = free;
			pu->slot[s] = clients[i];
		}
		pu->uses[b] |= 1 << s;
	}
	return true;
}

/* The block names no client; a slot no block names any more is freed. */
static void drop_slots(int u, int b)
{
	struct protect_unit *pu = &miu_units[u];
	u16 used = 0;
	int i;

	pu->uses[b] = 0;
	miu_wr(units[u].block[b].clients_on, 0);
	for (i = 0; i < units[u].blocks; i++)
		used |= pu->uses[i];
	for (i = 0; i < PROTECT_SLOTS; i++)
		if (!(used & 1 << i))
			pu->slot[i] = 0;
	write_slots(u);
}

/* The slots and masks as the boot loader or an earlier kernel left them. */
void miu_protect_read_back(void)
{
	int u, b, i;

	for (u = 0; u < UNIT_COUNT; u++) {
		const struct unit_regs *r = &units[u];

		for (b = 0; b < r->blocks; b++)
			miu_units[u].uses[b] = miu_rd(r->block[b].clients_on);
		for (i = 0; i < PROTECT_SLOTS; i++) {
			unsigned int byte = r->slots + i;

			miu_units[u].slot[i] = miu_rd8(MIU_REG(0x1000 | r->bank, byte >> 1), byte & 1) & 0x7F;
		}
	}
}

int MDrv_MIU_Init(void)
{
	miu_protect_read_back();
	u8_MiuWhiteListNum = PROTECT_SLOTS;
	u8_MmuWhiteListNum = PROTECT_SLOTS;
	return 1;
}

u16 *MDrv_MIU_GetDefaultClientID_KernelProtect(void)
{
	return kernel_clients;
}

u16 *MDrv_MIU_GetClientID_KernelProtect(u8 miu)
{
	return miu_units[UNIT_MIU].slot;
}

u16 *MDrv_MMU_GetClientID_KernelProtect(u8 miu)
{
	return miu_units[UNIT_WINDOW].slot;
}

u8 MDrv_MIU_Get_IDEnables_Value(u8 miu, u8 block, u8 slot)
{
	int u = block >= WINDOW_BLOCK0 ? UNIT_WINDOW : UNIT_MIU;
	int b = u == UNIT_WINDOW ? block - WINDOW_BLOCK0 : block;

	if (b >= units[u].blocks || slot >= PROTECT_SLOTS)
		return 0;
	return miu_units[u].uses[b] >> slot & 1;
}

unsigned int MDrv_MIU_ProtectDramSize(void)
{
	unsigned int code = miu_rd8(MIU_REG(BANK_DIG, 0x69), 1) >> 4;

	if (!code) {
		pr_err("miu: the DRAM size is not set, taking 1 GiB\n");
		return 0x40000000;
	}
	return 1u << (20 + code);
}

/* --- Programming a block --- */

/* The CPU's bus address to the MIU's; an address below DRAM (or the last one) is taken as an MIU address. */
static u32 to_miu(u32 bus)
{
	return bus - BUS_DRAM <= 0xDFFFFFFEu ? bus - BUS_DRAM : bus;
}

/* high_was: the block's high-bits register as it was before the call changed anything */
static void set_range(const struct protect_block *pb, u16 high_was, u32 first, u32 end)
{
	u16 keep = ~(((1 << 2 * pb->high_step) - 1) << pb->high_shift);
	u16 high = (high_was & keep) | (first >> 29) << pb->high_shift |
		   ((end - 1) >> 29) << (pb->high_shift + pb->high_step);

	miu_wr(pb->first, first / PROTECT_PAGE);
	miu_wr(pb->last, end / PROTECT_PAGE - 1);
	miu_wr(pb->high, high);
}

/* Done after every change of a unit: the hit log cleared, and on the plain unit the PWR interrupt masked. */
static void after_change(int u)
{
	miu_bits(units[u].status, 1, 1);
	miu_bits(units[u].status, 1, 0);
	if (u == UNIT_MIU)
		miu_bits(PROTECT_CTRL, PWR_IRQ_MASK, PWR_IRQ_MASK);
}

static bool range_ok(u32 first, u32 end)
{
	return !(first % PROTECT_PAGE) && !(end % PROTECT_PAGE) && first < end;
}

/* The unit and block a Protect call names, or false: the window's blocks (16–19) take a range in its region. */
static bool protect_target(u8 block, u32 first, u32 stop, int *u, int *b)
{
	unsigned int shift = 27 + miu_mmu_page_mode();
	u8 regions = MDrv_MIU_ProtectDramSize() >> shift;
	bool window = block >= WINDOW_BLOCK0;

	if (first == 0xFFFFFFFF || !range_ok(first, stop))
		return false;
	if (window ? !miu_mmu_has_spare() || !miu_mmu_region_is(first >> shift) :
		     miu_mmu_has_spare() && regions < first >> shift)
		return false;
	*u = window ? UNIT_WINDOW : UNIT_MIU;
	*b = window ? block - WINDOW_BLOCK0 : block;
	return *b < units[*u].blocks;
}

int MDrv_MIU_Protect(u8 block, u16 *clients, u64 start, u64 end, u8 on)
{
	u32 first = to_miu(start), stop = to_miu(end);
	const struct protect_block *pb;
	u16 high_was;
	int u, b;

	if (stop == 0xFFFFFFFF)
		stop = 0;
	if (block >= 2 * WINDOW_BLOCK0)
		return 0;
	if (!protect_target(block, first, stop, &u, &b)) {
		pr_err("miu: no protection of %#x-%#x by block %u\n", first, stop, block);
		return 0;
	}
	pb = &units[u].block[b];
	high_was = miu_rd(pb->high);

	miu_bits8(pb->enable, pb->enable_hi, pb->write_bits, 0);
	if (on) {
		if (!take_slots(u, b, clients))
			return 0;
		/* the block is off: the range, then its clients' slots, then the mask that names them */
		set_range(pb, high_was, first, stop);
		write_slots(u);
		miu_wr(pb->clients_on, miu_units[u].uses[b]);
		miu_bits8(pb->enable, pb->enable_hi, pb->write_bits, pb->write_bits);
	} else {
		drop_slots(u, b);
	}
	after_change(u);
	return 1;
}

int MDrv_MIU_SetAccessFromVpaOnly(u8 block, u64 start, u64 end, u8 on)
{
	u32 first = to_miu(start), stop = to_miu(end);
	const struct protect_block *pb;
	u16 high_was;

	if (block >= WINDOW_BLOCK0)
		return 0;
	if (!range_ok(first, stop)) {
		pr_err("miu: %#x-%#x is not a range for block %u\n", first, stop, block);
		return 0;
	}
	if (block >= ARRAY_SIZE(plain_blocks))
		return 0;
	pb = &plain_blocks[block];
	/*
	 * Block 4's high bits share their register with the flags; as the stock kernel, the range is written from
	 * the register as it was, so block 4's flag set here is cleared again.
	 */
	high_was = miu_rd(pb->high);

	miu_bits8(pb->enable, pb->enable_hi, pb->rw_bits, 0);
	miu_bits(VPA_ONLY_FLAGS, pb->vpa_flag, on ? pb->vpa_flag : 0);
	if (on) {
		set_range(pb, high_was, first, stop);
		miu_bits8(pb->enable, pb->enable_hi, pb->rw_bits, pb->rw_bits);
	}
	after_change(UNIT_MIU);
	return 1;
}

/* space 0 the plain unit, 1 the window's (blocks 16–19); keep_clients leaves the block's client list as it is. */
int MDrv_MIU_Protect_Add_Ext_Feature(u8 space, u16 *clients, u8 block, u8 on, u8 keep_clients, u8 invert)
{
	const struct protect_block *pb;
	int u = space, b = space ? (u8)(block - WINDOW_BLOCK0) : block;

	if (space > 1 || b >= units[u].blocks)
		return 0;
	pb = &units[u].block[b];

	miu_bits8(pb->enable, pb->enable_hi, pb->rw_bits, 0);
	if (!on || !keep_clients)
		drop_slots(u, b);
	if (on)
		miu_bits8(pb->enable, pb->enable_hi, pb->rw_bits, pb->rw_bits);
	miu_bits8(pb->invert, pb->invert_hi, pb->invert_bit, invert ? pb->invert_bit : 0);
	return 1;
}

/* --- A hit --- */

static bool read_hit(int u, struct miu_hit *hit, const char *where)
{
	const struct unit_regs *r = &units[u];
	u16 st = miu_rd(r->status);
	u32 at = ((u32)miu_rd(r->addr_hi) << 16 | miu_rd(r->addr_lo)) * HIT_UNIT;
	u16 client = st >> 8 & 0x7F;
	char name[40] = "";

	if (!(st & 0x10))
		return false;
	hit->hit = 1;
	hit->block = st >> 5 & 7;
	hit->group = client >> 4;
	hit->member = client & 15;
	hit->address = at;
	MDrv_MIU_ClientIdToName(client, name);
	pr_err("MIU0 Block:%u Client:%s ID:%u-%u Hitted_Address(%s):0x%x<->0x%x\n", hit->block, name, hit->group,
	       hit->member, where, at, at + HIT_UNIT - 1);
	miu_bits(r->status, 1, 1);
	miu_bits(r->status, 1, 0);
	return true;
}

/* Fill hit from the window unit's log, then the plain one's (which wins); a VCODEC_R hit on the plain unit is
 * logged and cleared but not reported. */
bool miu_hit_report(struct miu_hit *hit)
{
	read_hit(UNIT_WINDOW, hit, "MMU");
	if (read_hit(UNIT_MIU, hit, "MIU") && (hit->group << 4 | hit->member) == 0x20)
		hit->hit = 0;
	return true;
}

void MDrv_MIU_GetProtectInfo(u8 miu, struct miu_hit *hit)
{
	if (hit)
		miu_hit_report(hit);
}

int MDrv_MIU_Info(struct miu_dram_info *info)
{
	u32 synth;
	u16 pll, cfg;

	if (!info)
		return -1;
	synth = (miu_rd(MIU_REG(BANK_ATOP, 0x19)) & 0xFF) << 16 | miu_rd(MIU_REG(BANK_ATOP, 0x18));
	pll = miu_rd(MIU_REG(BANK_MIUPLL, 0x03));
	cfg = miu_rd(MIU_REG(BANK_DIG, 0x01));
	info->size = MDrv_MIU_ProtectDramSize();
	info->dram_freq = synth ? 0xD8000000u / synth : 0;
	info->miupll_freq = (pll & 0xFF) * 24 / ((pll >> 8 & 7) + 2);
	info->type = cfg & 3;
	info->data_rate = 1 << (cfg >> 8 & 3);
	info->bus_width = 16 << (cfg >> 2 & 3);
	info->ssc = (miu_rd(MIU_REG(BANK_ATOP, 0x14)) & 0xC000) != 0x8000;
	return 0;
}
