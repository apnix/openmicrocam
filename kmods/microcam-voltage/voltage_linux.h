// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_voltage — the border with Linux: what differs between the stock 4.9.227 kernel and the current one (7.3)
 * is said here and nowhere else.
 */
#ifndef MICROCAM_VOLTAGE_LINUX_H
#define MICROCAM_VOLTAGE_LINUX_H

#include <linux/version.h>
#include <linux/device.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
/* a probe's error said, unless it only waits for a supplier */
#define dev_err_probe(dev, err, fmt, ...) \
	({ int e_ = (err); if (e_ != -EPROBE_DEFER) dev_err(dev, fmt, ##__VA_ARGS__); e_; })
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
#define VOLTAGE_REMOVE_RET	int
#define VOLTAGE_REMOVE_OK	0
#else
#define VOLTAGE_REMOVE_RET	void
#define VOLTAGE_REMOVE_OK
#endif

#endif
