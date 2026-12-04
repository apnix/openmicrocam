// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Early init (a sensor started before Linux and handed over) is off on this camera: nothing turns it on, so every
 * early-init question SNR answers says so. And the fixed-point logarithms SNR exports to sensor drivers.
 * Specification: docs/firmware/components/mhal-csi-snr.md §3.12, §3.14.
 */
#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <microcam_linux.h>

#include "snr.h"

/* ---- early init: off ---- */

int rtk_sensor_early_init_check_ready(void)
{
	return -1;
}
EXPORT_SYMBOL(rtk_sensor_early_init_check_ready);

int DrvEarlyInitGetStatus(void)
{
	return -1;
}
EXPORT_SYMBOL(DrvEarlyInitGetStatus);

int DrvSensorEarlyInitSync(u32 pad)
{
	return 0;
}
EXPORT_SYMBOL(DrvSensorEarlyInitSync);

/* ---- log2 and log10 in fixed point, 24 fraction bits ---- */

#define FRAC_BITS	24
#define ONE_Q31		(1ULL << 31)
#define LOG10_2_Q32	1292913986ULL	/* log10(2) · 2^32 */

/*
 * The whole part is the place of the top set bit. The mantissa m, x scaled into [1, 2), gives the fraction one bit at
 * a time: log2(m²) = 2·log2(m), so a square at 2 or more means the next bit is 1, and halving it keeps it in [1, 2).
 */
u32 EXT_log_2(u32 x)
{
	u32 whole, frac = 0, i;
	u64 m;

	if (!x) {
		WARN_ON(1);
		return 0;
	}
	whole = fls(x) - 1;
	m = (u64)x << (31 - whole);
	for (i = 0; i < FRAC_BITS; i++) {
		m = (m * m) >> 31;
		frac <<= 1;
		if (m >= 2 * ONE_Q31) {
			m >>= 1;
			frac |= 1;
		}
	}
	return (whole << FRAC_BITS) | frac;
}
EXPORT_SYMBOL(EXT_log_2);

#ifndef MC_KERNEL_INTLOG10
u32 intlog10(u32 x)
{
	return ((u64)EXT_log_2(x) * LOG10_2_Q32) >> 32;
}
EXPORT_SYMBOL(intlog10);
#endif

/* Prints 10·log10(i)·(20/3) for i = 1 … 4999. */
void snr_self_test(void)
{
	u32 i;

	for (i = 1; i < 5000; i++)
		pr_info("snr: log %u: %u\n", i, (u32)div_u64((u64)intlog10(i) * 200 >> FRAC_BITS, 3));
}
