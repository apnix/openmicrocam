/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The log mask, time, the process lock switch, the platform constants and the isproot / sclen attributes. */
#include <linux/ktime.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/mutex.h>
#include "mid.h"

/* The time-stamp record kept when mask bit 6 asks for it instead of printing. */
static struct {
	u16 used;
	char text[0x200];
} stamps;

void isp_mid_set_log_mask(u32 bits, u32 on)
{
	if (on)
		isp_log_mask |= bits;
	else
		isp_log_mask &= ~bits;
}

u32 isp_mid_log_mask(void)
{
	return isp_log_mask;
}

void isp_mid_log_time(const char *tag)
{
	u32 us;

	if (!(isp_log_mask & 0x44))
		return;
	us = div_u64(ktime_get_raw_ns(), NSEC_PER_USEC);
	if (isp_log_mask & 0x40)
		stamps.used += snprintf(stamps.text + stamps.used, sizeof(stamps.text) - stamps.used, "%lu us %s\n", (unsigned long)us, tag);
	else
		printk("%lu us %s\n", (unsigned long)us, tag);
}

/* unit: 0 seconds, 1 milliseconds, 2 microseconds, 3 nanoseconds; anything else 0. */
u64 isp_mid_time_now(u32 unit)
{
	static const u32 per_sec[] = { 1, 1000, 1000000, 1000000000 };
	u64 ns = ktime_get_raw_ns();

	if (unit >= ARRAY_SIZE(per_sec))
		return 0;
	return div_u64(ns, NSEC_PER_SEC / per_sec[unit]);
}

void isp_mid_set_scaler_ttl(u32 on)
{
	isp_mid_scaler_ttl = on;
}

/* The process lock is taken here only while the debug switch asks for it. */
void isp_mid_lock(void)
{
	if (isp_mid_lock_on)
		mutex_lock(&g_tIspMidHandler.process_lock.lock);
}

void isp_mid_unlock(void)
{
	if (isp_mid_lock_on)
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
}

void *isp_mid_riu_base(void)
{
	return (void *)0xfd000000;
}

u32 isp_mid_miu_boundary(void)
{
	return 0x80000000;
}

char *isp_mid_iq_directory(void)
{
	return isp_root_path;
}

/* isproot: the directory the IQ files are read from; the first line of the write. */
ssize_t isp_mid_store_iq_directory(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	u32 i;

	for (i = 0; i < sizeof(isp_root_path) - 1 && buf[i] && buf[i] != '\n' && buf[i] != '\r'; i++)
		isp_root_path[i] = buf[i];
	isp_root_path[i] = 0;
	mid_log(1, "isp: IQ files from %s\n", isp_root_path);
	return count;
}

ssize_t isp_mid_show_iq_directory(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "%s", isp_root_path);
}

ssize_t isp_mid_store_scaler_enable(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	mhal_param_ispsclttl = simple_strtoul(buf, NULL, 10) != 0;
	isp_mid_set_scaler_ttl(mhal_param_ispsclttl);
	mid_log(1, "isp: SCL to TTL %u\n", mhal_param_ispsclttl);
	return count;
}

ssize_t isp_mid_show_scaler_enable(struct device *dev, struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "ispsclttl = %d\n", mhal_param_ispsclttl);
}
