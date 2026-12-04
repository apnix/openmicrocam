// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Part "w5": the one table of firmware instance indexes, shared by the encoder and the decoder (§3.2 step 4, §5.2). */
#include "w5_priv.h"

static struct {
	bool used;
	enum codec_side kind;
	void *owner;
} slot[W5_INSTANCES];

int w5_inst_get(enum codec_side kind, void *owner)
{
	unsigned long flags;
	int i;

	w5_lock(&flags);
	for (i = 0; i < W5_INSTANCES && slot[i].used; i++)
		;
	if (i < W5_INSTANCES) {
		slot[i].used = true;
		slot[i].kind = kind;
		slot[i].owner = owner;
		codec_mem_count++;	/* a taken slot counts in dev_info's mem_cnt */
	}
	w5_unlock(flags);
	return i < W5_INSTANCES ? i : -W5_NO_RESOURCE;
}

void w5_inst_put(int idx)
{
	unsigned long flags;

	if (idx < 0 || idx >= W5_INSTANCES)
		return;
	w5_lock(&flags);
	slot[idx].used = false;
	slot[idx].owner = NULL;
	codec_mem_count--;
	w5_unlock(flags);
}

void *w5_inst_owner(int idx, enum codec_side *kind)
{
	if (idx < 0 || idx >= W5_INSTANCES || !slot[idx].used)
		return NULL;
	if (kind)
		*kind = slot[idx].kind;
	return slot[idx].owner;
}
