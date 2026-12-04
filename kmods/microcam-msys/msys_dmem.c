// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_msys — DMEM: named buffers, physically contiguous and seen by the CPU uncached, that drivers and user
 * space ask for by name. A name asked for again gets the buffer it already has. The list is newest first. "Fixed"
 * names are only remembered (the stock kernel's list has no reader either).
 */
#include <linux/module.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include "msys.h"

/* CMA may be busy moving pages out of the way: an allocation that fails is tried again after a pause that grows from
 * DMEM_PAUSE_MS to DMEM_PAUSE_MAX_MS, until it has waited DMEM_WAIT_MS */
#define DMEM_PAUSE_MS		20u
#define DMEM_PAUSE_MAX_MS	1000u
#define DMEM_WAIT_MS		15000

struct dmem {
	struct list_head node;
	struct msys_dmem_rec rec;
};

struct fixed_name {
	struct list_head node;
	char name[MSYS_NAME_LEN];
};

static DEFINE_MUTEX(dmem_lock);
static LIST_HEAD(dmems);
static LIST_HEAD(fixed);

void msys_dmem_init(void)
{
	dma_set_mask_and_coherent(msys_pdev, DMA_BIT_MASK(32));
}

/* names compare on at most 31 characters of the one asked for */
static bool same_name(const char *have, const char *asked)
{
	return !strncmp(have, asked, strnlen(asked, MSYS_NAME_LEN - 1));
}

static struct dmem *by_name(const char *name)
{
	struct dmem *m;

	list_for_each_entry(m, &dmems, node)
		if (same_name(m->rec.name, name))
			return m;
	return NULL;
}

static void dmem_free(struct dmem *m)
{
	dma_free_coherent(msys_pdev, PAGE_ALIGN(m->rec.length), (void *)(uintptr_t)m->rec.kaddr, m->rec.phys);
	list_del(&m->node);
	kfree(m);
}

static struct dmem *by_whole_name(const char *name)
{
	struct dmem *m;

	list_for_each_entry(m, &dmems, node)
		if (!strcmp(m->rec.name, name))
			return m;
	return NULL;
}

/* a name already in the list: its record into R */
static bool dmem_known(struct msys_dmem_rec *r)
{
	struct dmem *m;

	mutex_lock(&dmem_lock);
	m = by_whole_name(r->name);
	if (m)
		*r = m->rec;
	mutex_unlock(&dmem_lock);
	return m;
}

/*
 * The list's lock is not held while the buffer is allocated, so a release can free memory meanwhile; a caller that
 * got the same name in that time keeps it, and this buffer goes back.
 */
int msys_request_dmem(struct msys_dmem_rec *r)
{
	unsigned int waited = 0, pause = DMEM_PAUSE_MS;
	struct dmem *m, *had;
	dma_addr_t pa;
	void *va;

	if (!r->name[0] || strnlen(r->name, MSYS_NAME_LEN) >= MSYS_NAME_LEN) {
		pr_err("msys: a DMEM buffer needs a name of 1 to 31 characters\n");
		return -EINVAL;
	}
	if (dmem_known(r))
		return 0;
	m = kmalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	while (!(va = dma_alloc_coherent(msys_pdev, PAGE_ALIGN(r->length), &pa, GFP_KERNEL))) {
		if (waited >= DMEM_WAIT_MS) {
			pr_err("msys: DMEM %s, %u bytes: no memory after %u ms\n", r->name, r->length, waited);
			kfree(m);
			return -ENOMEM;
		}
		msleep(pause);
		waited += pause;
		pause = min(2 * pause, DMEM_PAUSE_MAX_MS);
	}
	r->kaddr = (uintptr_t)va;
	r->phys = pa;
	m->rec = *r;
	mutex_lock(&dmem_lock);
	had = by_whole_name(r->name);
	if (had)
		*r = had->rec;
	else
		list_add(&m->node, &dmems);
	mutex_unlock(&dmem_lock);
	if (had) {
		dma_free_coherent(msys_pdev, PAGE_ALIGN(m->rec.length), va, pa);
		kfree(m);
		return 0;
	}
	pr_info("msys: DMEM %s, %u bytes at %#llx\n", r->name, r->length, r->phys);
	return 0;
}
EXPORT_SYMBOL(msys_request_dmem);

/* by name, else by the physical address; a buffer not found is not an error */
int msys_release_dmem(struct msys_dmem_rec *r)
{
	struct dmem *m = NULL, *it;

	mutex_lock(&dmem_lock);
	if (r->name[0])
		m = by_name(r->name);
	if (!m && r->phys) {
		list_for_each_entry(it, &dmems, node) {
			if (it->rec.phys == r->phys) {
				m = it;
				break;
			}
		}
	}
	if (m)
		dmem_free(m);
	else
		pr_warn("msys: DMEM %s at %#llx is not allocated\n", r->name, r->phys);
	mutex_unlock(&dmem_lock);
	return 0;
}
EXPORT_SYMBOL(msys_release_dmem);

/* found: the buffer's record; not found: -1 and the name cleared */
int msys_find_dmem_by_name(const char *name, struct msys_dmem_rec *r)
{
	struct dmem *m = NULL;
	int ret = -1;

	mutex_lock(&dmem_lock);
	if (name && *name)
		m = by_name(name);
	else
		pr_err("msys: a DMEM name is needed\n");
	if (m) {
		*r = m->rec;
		ret = 0;
	} else {
		memset(r->name, 0, sizeof(r->name));
	}
	mutex_unlock(&dmem_lock);
	return ret;
}

/* the buffer that holds the physical address */
int msys_find_dmem_by_phys(u64 phys, struct msys_dmem_rec *r)
{
	struct dmem *m;
	int ret = -EINVAL;

	mutex_lock(&dmem_lock);
	list_for_each_entry(m, &dmems, node) {
		if (phys && phys >= m->rec.phys && phys < m->rec.phys + m->rec.length) {
			*r = m->rec;
			ret = 0;
			break;
		}
	}
	mutex_unlock(&dmem_lock);
	return ret;
}
EXPORT_SYMBOL(msys_find_dmem_by_phys);

int msys_fix_dmem(const char *name)
{
	struct fixed_name *f;
	int ret = 0;

	if (!name || !*name)
		return 0;
	mutex_lock(&dmem_lock);
	list_for_each_entry(f, &fixed, node)
		if (same_name(f->name, name))
			goto out;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f) {
		ret = -ENOMEM;
		goto out;
	}
	strscpy(f->name, name, MSYS_NAME_LEN);
	list_add(&f->node, &fixed);
out:
	mutex_unlock(&dmem_lock);
	return ret;
}
EXPORT_SYMBOL(msys_fix_dmem);

int msys_unfix_dmem(const char *name)
{
	struct fixed_name *f;

	if (!name || !*name)
		return 0;
	mutex_lock(&dmem_lock);
	list_for_each_entry(f, &fixed, node) {
		if (same_name(f->name, name)) {
			list_del(&f->node);
			kfree(f);
			break;
		}
	}
	mutex_unlock(&dmem_lock);
	return 0;
}
EXPORT_SYMBOL(msys_unfix_dmem);

/* the file dmem: one line a buffer, then the total */
ssize_t msys_dmem_list(char *buf)
{
	struct dmem *m;
	u32 total = 0;
	int n = 0, i = 0;

	mutex_lock(&dmem_lock);
	list_for_each_entry(m, &dmems, node) {
		n += scnprintf(buf + n, PAGE_SIZE - n, "%04d : 0x%08X@%08X [%s]\n", i++, m->rec.length,
			       (u32)m->rec.phys, m->rec.name);
		total += m->rec.length;
	}
	mutex_unlock(&dmem_lock);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\nTOTAL: 0x%08X\n\n", total);
	return n;
}
