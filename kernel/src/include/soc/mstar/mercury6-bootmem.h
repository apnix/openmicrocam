/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Mercury6's boot memory (arch/arm/mach-mstar/mercury6-bootmem.c): the reservations the device tree makes at boot —
 * the media heaps the SoC's MIU MMU serves, the boot logo — and the memory it gives Linux.
 */
#ifndef __SOC_MSTAR_MERCURY6_BOOTMEM_H
#define __SOC_MSTAR_MERCURY6_BOOTMEM_H

#include <linux/types.h>

struct mc_bootmem_area {
	const char *name;	/* the node's name: the vendor's heap or reservation name */
	phys_addr_t start;
	phys_addr_t size;	/* 0 once given back to Linux */
	bool heap;		/* a media heap ("sstar,mma-heap") */
	bool nomap;		/* out of Linux's linear map: it cannot be given back */
};

const struct mc_bootmem_area *mc_bootmem_area(unsigned int i);
int mc_bootmem_linux(unsigned int i, phys_addr_t *start, phys_addr_t *size);
long mc_bootmem_release(const char *name);

#endif
