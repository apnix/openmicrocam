/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The core voltage rails (microcam_voltage; the stock kernel's voltage-ctrl): a rail by its name ("cpu_power",
 * "core_power"), a demand by its demander (0 CPUFREQ, 1 TEMPERATURE, 2 VENC, 3 MIU, 4 IPUFREQ, 5 USER), in mV.
 */
#ifndef MICROCAM_VOLTAGE_H
#define MICROCAM_VOLTAGE_H

#include <linux/types.h>

int set_core_voltage(const char *name, int demander, int mv);
int get_core_voltage(const char *name, int *mv);
int core_voltage_available(const char *name, u32 **levels, int *n);
int core_voltage_pin(const char *name, int **pins, int *n);

#endif
