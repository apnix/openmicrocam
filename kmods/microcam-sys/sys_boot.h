/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_sys: the boot memory (sys_boot.c) — the media heaps and the reservations the boot made, the memory Linux was
 * given, a reservation given back.
 */
#ifndef MICROCAM_SYS_BOOT_H
#define MICROCAM_SYS_BOOT_H

#include <linux/types.h>

struct boot_area {
	const char *name;	/* NULL for a range of Linux's memory */
	u64 start;
	u64 size;
};

bool boot_heap(unsigned int i, struct boot_area *a);
bool boot_linux(unsigned int i, struct boot_area *a);
long boot_release(const char *name, bool heap);

#endif
