/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The blocks' own DMA buffers: named buffers from msys's DMEM. mhal keeps the ones it holds, so that a buffer is
 * found again by its CPU address (to give it back) or by an MIU address inside it.
 */
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <microcam_linux.h>
#include <microcam_msys.h>
#include <mhal/core.h>

struct dmem_buf {
	struct list_head node;
	struct msys_dmem_rec rec;
	u32 miu;
};

static LIST_HEAD(held);
static DEFINE_MUTEX(held_lock);

/* A name is cut to the 14 characters msys's list shows for the stock's buffers; one mhal holds already is refused. */
int mhal_dmem_alloc(const char *name, u32 size, void **va, u32 *pa, u32 *miu)
{
	struct dmem_buf *b = kzalloc(sizeof(*b), GFP_KERNEL), *it;
	bool taken = false;

	*va = NULL;
	*pa = *miu = 0;
	if (!b)
		return -ENOMEM;
	strscpy(b->rec.name, name, 15);
	b->rec.length = size;
	mutex_lock(&held_lock);
	list_for_each_entry(it, &held, node)
		taken |= !strcmp(it->rec.name, b->rec.name);
	mutex_unlock(&held_lock);
	if (taken || msys_request_dmem(&b->rec)) {
		pr_warn("mhal: no DMEM %s (%u bytes)%s\n", b->rec.name, size, taken ? ": the name is held" : "");
		kfree(b);
		return -EINVAL;
	}
	b->miu = mc_dma_to_miu(b->rec.phys);
	mutex_lock(&held_lock);
	list_add_tail(&b->node, &held);
	mutex_unlock(&held_lock);
	*va = (void *)(uintptr_t)b->rec.kaddr;
	*miu = b->miu;
	*pa = b->miu + MHAL_MIU_CPU;
	return 0;
}

int mhal_dmem_free(void *va)
{
	struct dmem_buf *b, *found = NULL;

	mutex_lock(&held_lock);
	list_for_each_entry(b, &held, node) {
		if ((void *)(uintptr_t)b->rec.kaddr == va) {
			list_del(&b->node);
			found = b;
			break;
		}
	}
	mutex_unlock(&held_lock);
	if (!found)
		return -EINVAL;
	msys_release_dmem(&found->rec);
	kfree(found);
	return 0;
}

void *mhal_dmem_va(u32 miu)
{
	struct dmem_buf *b;
	void *va = NULL;

	mutex_lock(&held_lock);
	list_for_each_entry(b, &held, node) {
		if (miu >= b->miu && miu - b->miu < b->rec.length) {
			va = (void *)(uintptr_t)(b->rec.kaddr + (miu - b->miu));
			break;
		}
	}
	mutex_unlock(&held_lock);
	return va;
}
