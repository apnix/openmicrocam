/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * msys's DMEM as other modules call it: named buffers, physically contiguous and seen by the CPU uncached. The record's
 * layout is the stock kernel's; the stock kernel exports the two calls on 4.9, microcam_msys on 7.3.
 */
#ifndef MICROCAM_MSYS_SHARED_H
#define MICROCAM_MSYS_SHARED_H

#include <linux/types.h>

#define MSYS_NAME_LEN		32

struct msys_dmem_rec {			/* a DMEM buffer, as the callers see it */
	u32 tag;
	char name[MSYS_NAME_LEN];
	u32 length;
	u64 phys;
	u64 kaddr;			/* the kernel's uncached view */
	u32 reserved;
	u32 size;
} __packed;

int msys_request_dmem(struct msys_dmem_rec *r);
int msys_release_dmem(struct msys_dmem_rec *r);

#endif
