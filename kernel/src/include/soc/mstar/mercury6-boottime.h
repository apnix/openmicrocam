/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Mercury6's boot time stamps (arch/arm/mach-mstar/mercury6-boottime.c): points of the boot marked with the time in
 * microseconds since the counter started, printed beside the boot loaders' own stamps.
 */
#ifndef __SOC_MSTAR_MERCURY6_BOOTTIME_H
#define __SOC_MSTAR_MERCURY6_BOOTTIME_H

#include <linux/types.h>

#ifdef CONFIG_MACH_MERCURY6
u32 boottime_now(void);
void recode_timestamp_ext(int line, const char *name, u32 us);
void recode_timestamp(int line, const char *name);
void recode_show(void);
#else
static inline u32 boottime_now(void) { return 0; }
static inline void recode_timestamp_ext(int line, const char *name, u32 us) { }
static inline void recode_timestamp(int line, const char *name) { }
static inline void recode_show(void) { }
#endif

#endif
