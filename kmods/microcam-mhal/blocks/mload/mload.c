/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * ISP Menuload (MLOAD) DMA engine driver for SigmaStar SSC8836 / Mercury6.
 * Copies lookup tables from non-cached DRAM buffers into ISP SRAMs via bank 130D.
 */
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <mhal/core.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <microcam_linux.h>

#include <mhal/isp_if.h>
#include "../isp/isp_abi.h"

#define MLOAD_RIU_SIZE		0x00400000UL
#define MLOAD_BANK		0x130dU
#define MLOAD_BUF_SIZE		sizeof(struct iq_mload_tables)
#define MLOAD_WDR_SIZE		sizeof(((struct iq_mload_tables *)0)->wdr_hw)
#define MLOAD_SRAM_SLOTS	18U
#define MLOAD_SHD_SLOTS		IQ_ML_COUNT
#define MLOAD_POOL_MAX		8U
#define MLOAD_REUSE_LIMIT	2U
#define MLOAD_HANDLE_MAX	32U
#define MLOAD_COMBIE_RING	60U
#define MLOAD_READ_BUF_SIZE	4096U

#define MLOAD_DOM_SCL		BIT(0)
#define MLOAD_DOM_ISP		BIT(1)
#define MLOAD_DOM_UT		BIT(7)


struct mload_table_spec {
	u8 sram_id;
	u8 entry_bytes;
	u16 size_bytes;
	u32 buf_offset;
};

/* Each table of the frame buffer by the IQ's table id: its SRAM, entry size, size and place. */
#define TABLE(sram, entry, name) \
	{ sram, entry, sizeof(((struct iq_mload_tables *)0)->name), offsetof(struct iq_mload_tables, name) }
static const struct mload_table_spec sram_layout[MLOAD_SHD_SLOTS] = {
	[IQ_ML_FPN]		= TABLE(0, 4, fpn),
	[IQ_ML_FPN_P1]		= TABLE(1, 4, fpn_p1),
	[IQ_ML_ALSC]		= TABLE(2, 8, alsc),
	[IQ_ML_GAMMA_YUV]	= TABLE(3, 8, gamma_yuv),
	[IQ_ML_GAMMA_16_TO_16]	= TABLE(4, 8, gamma_16_to_16),
	[IQ_ML_SDC]		= TABLE(6, 4, sdc),
	[IQ_ML_WDR_NONLINEAR]	= TABLE(9, 4, wdr_nonlinear),
	[IQ_ML_WDR_LINEAR]	= TABLE(10, 4, wdr_linear),
	[IQ_ML_WDR_HW]		= TABLE(11, 4, wdr_hw),
	[IQ_ML_WDR_CURVE]	= TABLE(12, 2, wdr_curve),
	[IQ_ML_WDR_CURVE_PREV]	= TABLE(13, 2, wdr_curve_prev),
	[IQ_ML_WDR_ALPHA]	= TABLE(14, 4, wdr_alpha),
	[IQ_ML_WDR_SAT]		= TABLE(15, 4, wdr_sat),
	[IQ_ML_GAMMA_RGB]	= TABLE(17, 8, gamma_rgb),
};
#undef TABLE

struct mload_frame_buf {
	bool no_wait;
	bool in_use;
	bool via_ops;
	void *va;
	u64 provider_addr;
	u32 miu_addr;
	u8 dirty[MLOAD_SRAM_SLOTS];
};

struct isp_mload {
	struct mutex lock;
	const struct isp_mload_writer *writer;
	/* Frame buffers: the one being filled, then the pool and its counts. */
	struct mload_frame_buf *current_buf;
	u32 working_idx;
	struct mload_frame_buf *pool[MLOAD_POOL_MAX];
	u32 allocated_cnt;
	u32 available_cnt;	/* buffers freed and kept for reuse */
	u32 max_allocated;
	u32 error_flags;	/* 1: allocation failed, 2: pool full */
	u32 owner;
};

struct combie_entry {
	u32 handle_val;
	u32 shadow_val;
	u32 flags;
	s32 dirty_ids[MLOAD_SHD_SLOTS + 1];
};

static void __iomem *mload_riu;
static struct isp_mload *mload_handles[MLOAD_HANDLE_MAX];
static struct isp_mem_ops mload_alloc_ops;
static bool mload_has_ops;
static u32 mload_direct_seq;

static u32 mload_domain_mask = MLOAD_DOM_SCL | MLOAD_DOM_ISP;
static bool mload_combie_recording = true;
static struct combie_entry combie_ring[MLOAD_COMBIE_RING];
static u32 combie_ring_head;

static struct isp_mload *mload_ut_handle;
static struct iq_mload_shadow *mload_ut_shadow;
static u8 *mload_read_buf;
static u32 mload_read_len;

static struct cdev mload_cdev;
static dev_t mload_devt;
static struct class *mload_class;
static struct device *mload_device;

/* ---- Layout lookup ---- */

static const struct mload_table_spec *spec_by_sram(u32 sram_id)
{
	unsigned int i;

	for (i = 0; i < MLOAD_SHD_SLOTS; i++) {
		if (sram_layout[i].sram_id == sram_id)
			return &sram_layout[i];
	}
	return NULL;
}

/* ---- Register I/O ---- */

void MloadWarperInit(void)
{
	if (!mload_riu)
		mload_riu = ioremap(MHAL_RIU_PHYS_BASE, MLOAD_RIU_SIZE);
}
EXPORT_SYMBOL(MloadWarperInit);

static void mload_unmap_riu(void)
{
	if (mload_riu) {
		iounmap(mload_riu);
		mload_riu = NULL;
	}
}

void MloadRegW(const struct isp_mload_writer *writer, u32 bank, u32 reg,
	       u16 value, u16 mask)
{
	if (writer) {
		writer->write_mask((void *)writer,
				   (bank << 8) + (reg << 1), value, mask);
		return;
	}
	if (mload_riu) {
		void __iomem *addr = mload_riu + (bank << 9) + (reg << 2);
		u16 cur = readw(addr);

		writew((cur & ~mask) | (value & mask), addr);
	}
}
EXPORT_SYMBOL(MloadRegW);

static u16 mload_reg_rd(u32 bank, u32 reg)
{
	if (!mload_riu)
		return 0;
	return readw(mload_riu + (bank << 9) + (reg << 2));
}

/* ---- DMA buffer allocation ---- */

static int mload_buf_alloc(u32 owner, struct mload_frame_buf *fb)
{
	if (mload_has_ops) {
		u64 addr = 0;
		void *va;

		if (mload_alloc_ops.alloc(owner, "ISP_MLOAD",
					  MLOAD_BUF_SIZE, &addr) != 0)
			return -ENOMEM;
		va = mload_alloc_ops.map(addr, MLOAD_BUF_SIZE, 0);
		if (!va) {
			mload_alloc_ops.free(owner, addr);
			return -ENOMEM;
		}
		fb->via_ops = true;
		fb->va = va;
		fb->provider_addr = addr;
		fb->miu_addr = (u32)addr;
		return 0;
	} else {
		char tag[16];
		void *va = NULL;
		u32 pa, miu;

		snprintf(tag, sizeof(tag), "MloadMem%.6u",
			 mload_direct_seq++ % 1000000U);
		if (mhal_dmem_alloc(tag, MLOAD_BUF_SIZE, &va, &pa, &miu) != 0 || !va)
			return -ENOMEM;
		fb->via_ops = false;
		fb->va = va;
		fb->provider_addr = pa;
		fb->miu_addr = miu;
		return 0;
	}
}

static void mload_buf_free(u32 owner, struct mload_frame_buf *fb)
{
	if (!fb->va)
		return;
	if (fb->via_ops && mload_has_ops) {
		mload_alloc_ops.unmap(fb->va);
		mload_alloc_ops.free(owner, fb->provider_addr);
	} else if (!fb->via_ops) {
		mhal_dmem_free(fb->va);
	}
	fb->va = NULL;
	fb->provider_addr = 0;
	fb->miu_addr = 0;
}

static void mload_buf_reset(struct mload_frame_buf *fb)
{
	fb->no_wait = false;
	fb->in_use = true;
	memset(fb->dirty, 0, sizeof(fb->dirty));
	if (fb->va)
		memset(fb->va, 0, MLOAD_BUF_SIZE);
}

/* ---- Hardware programming ---- */

static int mload_hw_apply(const struct isp_mload_writer *writer,
			  struct mload_frame_buf *fb)
{
	unsigned int id;
	bool queued = false;

	if (!fb)
		return -1;

	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0200, 0x0200);
	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0000, 0x8000);
	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0000, 0x8000);
	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0000, 0x8000);
	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x8000, 0x8000);
	MloadRegW(writer, MLOAD_BANK, 0x0b, fb->no_wait ? 0x0000 : 0x1000, 0x1000);
	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0000, 0x6000);

	for (id = 0; id < MLOAD_SRAM_SLOTS; id++) {
		const struct mload_table_spec *sp;
		u32 miu;
		u16 wcode;
		unsigned int pad;

		if (!fb->dirty[id] || id <= 1U)
			continue;

		fb->dirty[id] = 0;
		sp = spec_by_sram(id);
		if (!sp || !sp->entry_bytes)
			return -1;

		if (sp->entry_bytes == 2U)
			wcode = 0;
		else if (sp->entry_bytes == 4U)
			wcode = 1;
		else
			wcode = 2;

		MloadRegW(writer, MLOAD_BANK, 0x0b, wcode, 0x0003);
		MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0100, 0x0100);
		MloadRegW(writer, MLOAD_BANK, 0x00, (u16)id, 0x001f);

		miu = fb->miu_addr + sp->buf_offset;
		MloadRegW(writer, MLOAD_BANK, 0x03, (u16)((miu >> 4) & 0xffffU), 0xffff);
		MloadRegW(writer, MLOAD_BANK, 0x04, (u16)((miu >> 20) & 0xffffU), 0xffff);
		MloadRegW(writer, MLOAD_BANK, 0x01,
			  (u16)(sp->size_bytes / sp->entry_bytes - 1U), 0xffff);
		MloadRegW(writer, MLOAD_BANK, 0x02, 0x0000, 0xffff);
		MloadRegW(writer, MLOAD_BANK, 0x09, 0x0001, 0x0001);
		for (pad = 0; pad < 32U; pad++)
			MloadRegW(writer, MLOAD_BANK, 0x09, 0x0000, 0x0001);
		queued = true;
	}

	if (!queued)
		return -1;

	MloadRegW(writer, MLOAD_BANK, 0x0b, 0x0200, 0x0200);
	MloadRegW(writer, MLOAD_BANK, 0x09, 0x0002, 0x0002);
	return 0;
}

static int mload_hw_read_entry(u32 width, u32 sram_id, u16 idx, u16 out[3])
{
	if (!spec_by_sram(sram_id))
		return -1;

	MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0000, 0x0200);
	MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0000, 0x0100);
	MloadRegW(NULL, MLOAD_BANK, 0x00, (u16)((sram_id & 0x1fU) << 8), 0x1f00);
	if (width == 2U)
		MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0000, 0x0003);
	else if (width == 4U)
		MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0001, 0x0003);
	else if (width == 6U || width == 8U)
		MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0002, 0x0003);

	MloadRegW(NULL, MLOAD_BANK, 0x05, idx, 0xffff);
	MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0200, 0x0200);
	MloadRegW(NULL, MLOAD_BANK, 0x09, 0x0004, 0x0004);
	MloadRegW(NULL, MLOAD_BANK, 0x09, 0x0004, 0x0004);
	out[0] = mload_reg_rd(MLOAD_BANK, 0x06);
	out[1] = mload_reg_rd(MLOAD_BANK, 0x07);
	out[2] = mload_reg_rd(MLOAD_BANK, 0x08);
	MloadRegW(NULL, MLOAD_BANK, 0x0b, 0x0100, 0x0100);
	return 0;
}

static int mload_stage_table(struct mload_frame_buf *fb, u32 sram_id,
			     const void *src)
{
	const struct mload_table_spec *sp;

	if (!fb || !fb->va || !src)
		return -1;
	sp = spec_by_sram(sram_id);
	if (!sp)
		return -1;
	memcpy((u8 *)fb->va + sp->buf_offset, src, sp->size_bytes);
	fb->dirty[sram_id] = 1;
	return 0;
}

static int mload_stage_shadow(struct mload_frame_buf *fb, struct iq_mload_shadow *shadow, u32 flags)
{
	int rc = -1;
	unsigned int i;

	if (!(flags & 1U))
		return -1;

	for (i = 0; i < MLOAD_SHD_SLOTS; i++) {
		const struct mload_table_spec *sp = &sram_layout[i];

		if (!(flags & 0x80U) && !shadow->dirty[i])
			continue;
		shadow->dirty[i] = 0;
		if (mload_stage_table(fb, sp->sram_id, (u8 *)&shadow->table + sp->buf_offset) == 0)
			rc = 0;
	}

	if (rc == 0)
		fb->no_wait = (flags & 0x40U) != 0;
	return rc;
}

static int mload_ut_fill_shadow(struct iq_mload_shadow *shadow, u8 pattern)
{
	unsigned int i, b;

	if (!shadow)
		return -1;
	for (i = 0; i < MLOAD_SHD_SLOTS; i++) {
		const struct mload_table_spec *sp = &sram_layout[i];
		u8 *dst = (u8 *)&shadow->table + sp->buf_offset;

		for (b = 0; b < sp->size_bytes; b++)
			dst[b] = pattern ? pattern : (u8)b;
		shadow->dirty[i] = 1;
	}
	return 0;
}

/* ---- Exported API ---- */

struct isp_mload *IspMLoadInit(u32 owner)
{
	unsigned int slot;
	struct isp_mload *h;

	for (slot = 0; slot < MLOAD_HANDLE_MAX; slot++) {
		if (!mload_handles[slot])
			break;
	}
	if (slot == MLOAD_HANDLE_MAX)
		return NULL;

	MloadWarperInit();
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return NULL;

	h->owner = owner;
	mutex_init(&h->lock);
	mload_handles[slot] = h;
	return h;
}
EXPORT_SYMBOL(IspMLoadInit);

void IspMLoadDeInit(struct isp_mload *mload)
{
	unsigned int slot;

	if (!mload)
		return;
	for (slot = 0; slot < MLOAD_HANDLE_MAX; slot++) {
		if (mload_handles[slot] == mload) {
			mload_handles[slot] = NULL;
			break;
		}
	}
	IspMLoadFreeFrame(mload, MLOAD_POOL_MAX);
	mutex_destroy(&mload->lock);
	kfree(mload);
}
EXPORT_SYMBOL(IspMLoadDeInit);

void IspMLoadReleaseModule(void)
{
	unsigned int slot;

	for (slot = 0; slot < MLOAD_HANDLE_MAX; slot++) {
		if (mload_handles[slot])
			IspMLoadDeInit(mload_handles[slot]);
	}
	memset(&mload_alloc_ops, 0, sizeof(mload_alloc_ops));
	mload_has_ops = false;
	mload_unmap_riu();
}
EXPORT_SYMBOL(IspMLoadReleaseModule);

/* A buffer freed earlier and kept for reuse: its slot, or -1. */
static int mload_reuse_slot(struct isp_mload *mload)
{
	unsigned int i;

	if (!mload->available_cnt)
		return -1;
	for (i = 0; i < MLOAD_POOL_MAX; i++) {
		if (mload->pool[i] && !mload->pool[i]->in_use) {
			mload->available_cnt--;
			return (int)i;
		}
	}
	return -1;
}

/* A new buffer in the first empty slot: its slot, or -1. */
static int mload_grow_slot(struct isp_mload *mload)
{
	struct mload_frame_buf *fb;
	unsigned int i;

	for (i = 0; i < MLOAD_POOL_MAX && mload->pool[i]; i++)
		;
	if (i == MLOAD_POOL_MAX)
		return -1;
	fb = kzalloc(sizeof(*fb), GFP_KERNEL);
	if (!fb)
		return -1;
	if (mload_buf_alloc(mload->owner, fb)) {
		kfree(fb);
		return -1;
	}
	mload->pool[i] = fb;
	mload->allocated_cnt++;
	mload->max_allocated = max(mload->max_allocated, mload->allocated_cnt);
	return (int)i;
}

/* Make a clean buffer current; called with the lock held. */
static int mload_next_frame(struct isp_mload *mload)
{
	int slot = mload_reuse_slot(mload);

	if (slot < 0)
		slot = mload_grow_slot(mload);
	if (slot < 0) {
		mload->error_flags |= (mload->allocated_cnt < MLOAD_POOL_MAX) ? 1U : 2U;
		return -1;
	}
	mload->current_buf = mload->pool[slot];
	mload->working_idx = (u32)slot;
	mload_buf_reset(mload->current_buf);
	return slot;
}

int IspMLoadNextFrame(struct isp_mload *mload)
{
	int slot;

	if (!mload)
		return -1;
	mutex_lock(&mload->lock);
	slot = mload_next_frame(mload);
	mutex_unlock(&mload->lock);
	return slot;
}
EXPORT_SYMBOL(IspMLoadNextFrame);

int IspMLoadFreeFrame(struct isp_mload *mload, u32 slot)
{
	unsigned int i;

	if (!mload)
		return -1;

	mutex_lock(&mload->lock);
	if (slot == MLOAD_POOL_MAX) {
		for (i = 0; i < MLOAD_POOL_MAX; i++) {
			if (!mload->pool[i])
				continue;
			mload_buf_free(mload->owner, mload->pool[i]);
			kfree(mload->pool[i]);
			mload->pool[i] = NULL;
		}
		mload->allocated_cnt = 0;
		mload->available_cnt = 0;
		mload->working_idx = MLOAD_POOL_MAX;
		mload->current_buf = NULL;
		mutex_unlock(&mload->lock);
		return 0;
	}

	if (slot < MLOAD_POOL_MAX && mload->pool[slot] && mload->pool[slot]->in_use) {
		struct mload_frame_buf *fb = mload->pool[slot];

		if (mload->available_cnt < MLOAD_REUSE_LIMIT) {
			fb->in_use = false;
			mload->available_cnt++;
		} else {
			mload_buf_free(mload->owner, fb);
			kfree(fb);
			mload->pool[slot] = NULL;
			mload->allocated_cnt--;
		}
		if (mload->working_idx == slot)
			mload->current_buf = NULL;
		mutex_unlock(&mload->lock);
		return 0;
	}

	mutex_unlock(&mload->lock);
	return -1;
}
EXPORT_SYMBOL(IspMLoadFreeFrame);

int IspMLoadSetMemAllocator(const struct isp_mem_ops *ops)
{
	if (!ops || !ops->alloc || !ops->free || !ops->map ||
	    !ops->unmap || !ops->flush)
		return -1;
	if (mload_has_ops)
		return -1;
	mload_alloc_ops = *ops;
	mload_has_ops = true;
	return 0;
}
EXPORT_SYMBOL(IspMLoadSetMemAllocator);

const struct isp_mload_writer *IspMLoadChangeCmdqIF(
		struct isp_mload *mload,
		const struct isp_mload_writer *writer)
{
	const struct isp_mload_writer *prev;

	if (!mload)
		return NULL;
	mutex_lock(&mload->lock);
	prev = mload->writer;
	mload->writer = writer;
	mutex_unlock(&mload->lock);
	return prev;
}
EXPORT_SYMBOL(IspMLoadChangeCmdqIF);

int IspMLoadTableSet(struct isp_mload *mload, u32 sram_id, const void *data)
{
	int rc;

	if (!mload)
		return -1;
	mutex_lock(&mload->lock);
	if (mload->current_buf || mload_next_frame(mload) >= 0)
		rc = mload_stage_table(mload->current_buf, sram_id, data);
	else
		rc = -1;
	mutex_unlock(&mload->lock);
	return rc;
}
EXPORT_SYMBOL(IspMLoadTableSet);

void *IspMLoadTableGet(struct isp_mload *mload, u32 sram_id)
{
	const struct mload_table_spec *sp;

	if (!mload || !mload->current_buf || !mload->current_buf->va)
		return NULL;
	sp = spec_by_sram(sram_id);
	if (!sp)
		return NULL;
	return (u8 *)mload->current_buf->va + sp->buf_offset;
}
EXPORT_SYMBOL(IspMLoadTableGet);

int IspMLoadApply(struct isp_mload *mload)
{
	int rc;

	if (!(mload_domain_mask & MLOAD_DOM_ISP) || !mload)
		return -1;
	mutex_lock(&mload->lock);
	rc = mload_hw_apply(mload->writer, mload->current_buf);
	mutex_unlock(&mload->lock);
	return rc;
}
EXPORT_SYMBOL(IspMLoadApply);

int SclMLoadApply(struct isp_mload *mload)
{
	return -1;
}
EXPORT_SYMBOL(SclMLoadApply);

u32 IspMLoadGetWdrSize(void)
{
	return MLOAD_WDR_SIZE;
}
EXPORT_SYMBOL(IspMLoadGetWdrSize);

u32 IspMLoadGetMaxShdId(void)
{
	return MLOAD_SHD_SLOTS - 1U;
}
EXPORT_SYMBOL(IspMLoadGetMaxShdId);

u32 IspMLoadGetSize(u32 sram_id)
{
	const struct mload_table_spec *sp = spec_by_sram(sram_id);

	return sp ? sp->size_bytes : 0;
}
EXPORT_SYMBOL(IspMLoadGetSize);

int IspMLoadConvertIDs(u32 shadow_id)
{
	if (shadow_id >= MLOAD_SHD_SLOTS)
		return -1;
	return sram_layout[shadow_id].sram_id;
}
EXPORT_SYMBOL(IspMLoadConvertIDs);

void *IspMLoadConvertBuffAddr(u32 sram_id, void *base)
{
	const struct mload_table_spec *sp;

	if (!base)
		return NULL;
	sp = spec_by_sram(sram_id);
	if (!sp)
		return NULL;
	return (u8 *)base + sp->buf_offset;
}
EXPORT_SYMBOL(IspMLoadConvertBuffAddr);

static void combie_log_record(struct isp_mload *mload, const struct iq_mload_shadow *shadow,
			      u32 flags)
{
	struct combie_entry *ent;
	unsigned int i, n = 0;

	if (!mload_combie_recording)
		return;

	ent = &combie_ring[combie_ring_head];
	combie_ring_head = (combie_ring_head + 1U) % MLOAD_COMBIE_RING;

	ent->handle_val = (u32)(uintptr_t)mload;
	ent->shadow_val = (u32)(uintptr_t)shadow;
	ent->flags = flags;
	if (shadow) {
		for (i = 0; i < MLOAD_SHD_SLOTS; i++) {
			if (shadow->dirty[i] == 1U)
				ent->dirty_ids[n++] = (s32)i;
		}
	}
	ent->dirty_ids[n] = -1;
}

int IspMloadCombieSet(struct isp_mload *mload, void *shadow,
		      const struct isp_mload_writer *writer, u32 flags)
{
	int rc = -1;

	if ((mload_domain_mask & MLOAD_DOM_UT) && mload_ut_handle &&
	    mload_ut_handle != mload)
		return -1;

	combie_log_record(mload, shadow, flags);

	if (!(mload_domain_mask & (MLOAD_DOM_UT | MLOAD_DOM_ISP)))
		return -1;
	if (!mload || !shadow)
		return -1;

	/* Stage the dirty tables and load them through the caller's writer. */
	mutex_lock(&mload->lock);
	if ((mload->current_buf || mload_next_frame(mload) >= 0) &&
	    mload_stage_shadow(mload->current_buf, shadow, flags) == 0)
		rc = mload_hw_apply(writer, mload->current_buf);
	mutex_unlock(&mload->lock);
	return rc;
}
EXPORT_SYMBOL(IspMloadCombieSet);

/* ---- Character device and sysfs ---- */

static int mload_fop_open(struct inode *inode, struct file *filp)
{
	if (mload_ut_handle)
		return 0;

	mload_ut_handle = IspMLoadInit(0);
	if (!mload_ut_handle)
		return 0;

	if (IspMLoadNextFrame(mload_ut_handle) < 0) {
		IspMLoadDeInit(mload_ut_handle);
		mload_ut_handle = NULL;
		return 0;
	}

	if (!mload_ut_shadow) {
		mload_ut_shadow = vzalloc(sizeof(*mload_ut_shadow));
		if (mload_ut_shadow) {
			mload_ut_fill_shadow(mload_ut_shadow, 0);
		}
	}
	return 0;
}

static int mload_fop_release(struct inode *inode, struct file *filp)
{
	mload_domain_mask &= ~MLOAD_DOM_UT;
	vfree(mload_ut_shadow);
	mload_ut_shadow = NULL;
	if (mload_ut_handle) {
		IspMLoadDeInit(mload_ut_handle);
		mload_ut_handle = NULL;
	}
	kfree(mload_read_buf);
	mload_read_buf = NULL;
	mload_read_len = 0;
	return 0;
}

static ssize_t mload_fop_read(struct file *filp, char __user *buf,
			      size_t count, loff_t *pos)
{
	return 0;
}

static long mload_fop_ioctl(struct file *filp, unsigned int cmd,
			    unsigned long arg)
{
	return 0;
}

static ssize_t mload_fop_write(struct file *filp, const char __user *buf,
			       size_t count, loff_t *pos)
{
	char *kbuf;
	char cmd[64] = { 0 };
	int p0 = 0, p1 = 0, p2 = 0, p3 = 0;

	if (!count)
		return 0;
	kbuf = vmalloc(count + 1);
	if (!kbuf)
		return 0;
	if (copy_from_user(kbuf, buf, count)) {
		vfree(kbuf);
		return 0;
	}
	kbuf[count] = '\0';
	sscanf(kbuf, "%63s %d %d %d %d", cmd, &p0, &p1, &p2, &p3);
	vfree(kbuf);

	mload_read_len = 0;
	if (!mload_read_buf)
		mload_read_buf = kzalloc(MLOAD_READ_BUF_SIZE, GFP_KERNEL);

	if (strcmp(cmd, "isp_read") == 0) {
		int i;

		for (i = 0; i < p1; i++) {
			u16 words[3] = { 0 };

			if (mload_hw_read_entry((u32)p0, (u32)p2, (u16)i, words) == 0 &&
			    mload_read_buf && mload_read_len + 6U <= MLOAD_READ_BUF_SIZE) {
				memcpy(mload_read_buf + mload_read_len, words, 6);
				mload_read_len += 6U;
			}
		}
	} else if (strcmp(cmd, "mload_scl_domain") == 0) {
		if (p0 == 0)
			mload_domain_mask &= ~MLOAD_DOM_SCL;
		else if (p0 == 1)
			mload_domain_mask |= MLOAD_DOM_SCL;
	} else if (strcmp(cmd, "mload_isp_domain") == 0) {
		if (p0 == 0)
			mload_domain_mask &= ~MLOAD_DOM_ISP;
		else if (p0 == 1)
			mload_domain_mask |= MLOAD_DOM_ISP;
	} else if (strcmp(cmd, "mload_ut_set") == 0) {
		u32 flags = (p0 == 0) ? 1U : 2U;

		mload_domain_mask |= MLOAD_DOM_UT;
		if (mload_ut_handle && mload_ut_shadow)
			IspMloadCombieSet(mload_ut_handle, mload_ut_shadow,
					  NULL, flags);
	} else if (strcmp(cmd, "mload_ut_init") == 0) {
		if (mload_ut_shadow)
			mload_ut_fill_shadow(mload_ut_shadow, (u8)p0);
	}

	return count;
}

static const struct file_operations mload_dev_fops = {
	.owner = THIS_MODULE,
	.open = mload_fop_open,
	.release = mload_fop_release,
	.read = mload_fop_read,
	.write = mload_fop_write,
	.unlocked_ioctl = mload_fop_ioctl,
};

static ssize_t sram_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	u32 n;

	if (!mload_read_buf || !mload_read_len)
		return 0;
	n = min_t(u32, mload_read_len, PAGE_SIZE);
	memcpy(buf, mload_read_buf, n);
	return n;
}

static ssize_t sram_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	return buf ? count : 0;
}

static ssize_t info_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	int pos = 0;
	unsigned int i;

	for (i = 0; i < MLOAD_HANDLE_MAX; i++) {
		const struct isp_mload *h = mload_handles[i];

		if (!h)
			continue;
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "\n[Mload] Index = %u, handle = %d"
				 "\nWorking = %u"
				 "\nAvailable = %u"
				 "\nAllocated = %u"
				 "\niDbgMaxAllocated = %u"
				 "\niDbgErrorFlag = 0x%x\n",
				 i, (int)(uintptr_t)h,
				 h->working_idx, h->available_cnt,
				 h->allocated_cnt, h->max_allocated,
				 h->error_flags);
	}
	return pos;
}

static ssize_t info_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	return buf ? count : 0;
}

static ssize_t combie_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	int pos = 0;
	unsigned int i, j;

	mload_combie_recording = false;
	pos += scnprintf(buf + pos, PAGE_SIZE - pos,
			 "\n[Mload]Combie...Work=%u", combie_ring_head);
	for (i = 0; i < MLOAD_COMBIE_RING && pos < PAGE_SIZE - 1; i++) {
		const struct combie_entry *ent = &combie_ring[i];

		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 "\n[%u],hnd=%X,Shd=%X,Types=0x%x",
				 i, ent->handle_val, ent->shadow_val, ent->flags);
		for (j = 0; j <= MLOAD_SHD_SLOTS && pos < PAGE_SIZE - 1; j++) {
			pos += scnprintf(buf + pos, PAGE_SIZE - pos,
					 "\n=%d", ent->dirty_ids[j]);
			if (ent->dirty_ids[j] == -1)
				break;
		}
	}
	return pos;
}

static ssize_t combie_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	return buf ? count : 0;
}

static DEVICE_ATTR(sram, 0644, sram_show, sram_store);
static DEVICE_ATTR(info, 0644, info_show, info_store);
static DEVICE_ATTR(combie, 0644, combie_show, combie_store);

/* The char device /dev/mload (class chardrv) and its three sysfs files. */
int mload_init(void)
{
	int rc;

	rc = alloc_chrdev_region(&mload_devt, 0, 1, "chr_arr_dev");
	if (rc)
		return rc;
	cdev_init(&mload_cdev, &mload_dev_fops);
	mload_cdev.owner = THIS_MODULE;
	rc = cdev_add(&mload_cdev, mload_devt, 1);
	if (rc)
		goto out_region;
	mload_class = class_create("chardrv");
	if (IS_ERR(mload_class)) {
		rc = PTR_ERR(mload_class);
		goto out_cdev;
	}
	mload_device = device_create(mload_class, NULL, mload_devt, NULL, "mload");
	if (IS_ERR_OR_NULL(mload_device)) {
		rc = mload_device ? PTR_ERR(mload_device) : -ENOMEM;
		goto out_class;
	}
	rc = device_create_file(mload_device, &dev_attr_sram);
	if (rc)
		goto out_device;
	rc = device_create_file(mload_device, &dev_attr_info);
	if (rc)
		goto out_sram;
	rc = device_create_file(mload_device, &dev_attr_combie);
	if (rc)
		goto out_info;
	return 0;

out_info:
	device_remove_file(mload_device, &dev_attr_info);
out_sram:
	device_remove_file(mload_device, &dev_attr_sram);
out_device:
	device_destroy(mload_class, mload_devt);
out_class:
	class_destroy(mload_class);
out_cdev:
	cdev_del(&mload_cdev);
out_region:
	unregister_chrdev_region(mload_devt, 1);
	return rc;
}

void mload_cleanup(void)
{
	IspMLoadReleaseModule();
	device_remove_file(mload_device, &dev_attr_combie);
	device_remove_file(mload_device, &dev_attr_info);
	device_remove_file(mload_device, &dev_attr_sram);
	device_destroy(mload_class, mload_devt);
	class_destroy(mload_class);
	cdev_del(&mload_cdev);
	unregister_chrdev_region(mload_devt, 1);
}
