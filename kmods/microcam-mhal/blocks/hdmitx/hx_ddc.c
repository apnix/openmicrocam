// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter DDC: the sink's I²C bus, bit-banged on two GPIOs (the
 * camera's wiring) or through a kernel I²C adapter, and the EDID block read
 * with the E-DDC segment pointer.
 * Specification: docs/firmware/components/mhal-hdmitx.md §6.1, §6.2.
 */
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/i2c.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>

#include "hdmitx.h"

#define DDC_EDID	0xA0	/* 8-bit address of the EDID */
#define DDC_SEGMENT	0x60	/* 8-bit address of the E-DDC segment pointer */
#define DDC_TRIES	3
#define DDC_RETRY_US	100

#define CPU_MHZ		1000U

/* Half-bit delay in busy-loop turns; the power-on value lasts until the first tuning. */
u32 hx_ddc_delay = 1200;
u8 hx_ddc_bus;			/* from the device tree at module init */
struct mhal_line hx_ddc_scl, hx_ddc_sda;
static u32 ddc_adapter_nr;

void hx_ddc_set_adapter(u32 nr)
{
	ddc_adapter_nr = nr;
}

/* ---- the bit-banged bus ---- */

static void ddc_wait(void)
{
	volatile u32 n = hx_ddc_delay;

	while (n)
		n--;
}

static void scl(int v)
{
	mhal_line_out(&hx_ddc_scl, v);
	ddc_wait();
}

static void sda(int v)
{
	mhal_line_out(&hx_ddc_sda, v);
	ddc_wait();
}

static void sda_release(void)
{
	mhal_line_in(&hx_ddc_sda);
	ddc_wait();
}

static int sda_level(void)
{
	mhal_line_in(&hx_ddc_sda);
	return mhal_line_level(&hx_ddc_sda) ? 1 : 0;
}

/* Take both lines as outputs, low first, then leave the bus idle (both high). */
void hx_ddc_idle(void)
{
	mhal_line_take(&hx_ddc_sda);
	mhal_line_out(&hx_ddc_sda, 0);
	mhal_line_take(&hx_ddc_scl);
	mhal_line_out(&hx_ddc_scl, 0);
	mhal_line_out(&hx_ddc_sda, 1);
	mhal_line_out(&hx_ddc_scl, 1);
}

static void bus_start(void)
{
	sda(1);
	scl(1);
	sda(0);
	scl(0);
}

static void bus_stop(void)
{
	scl(0);
	sda(0);
	scl(1);
	sda(1);
}

/* Shift a byte out MSB first; true when the sink pulls the ninth bit low. */
static bool bus_put(u8 b)
{
	unsigned long flags;
	bool ack;
	int i;

	local_irq_save(flags);
	for (i = 7; i >= 0; i--) {
		if (b & BIT(i))
			i == 0 ? sda_release() : sda(1);
		else
			sda(0);
		scl(1);
		scl(0);
	}
	sda_release();
	scl(1);
	ack = !sda_level();
	scl(0);
	local_irq_restore(flags);
	return ack;
}

/* Shift a byte in; the master acknowledges it unless it is the last. */
static u8 bus_get(bool last)
{
	unsigned long flags;
	u8 b = 0;
	int i;

	local_irq_save(flags);
	sda_release();
	for (i = 0; i < 8; i++) {
		scl(1);
		b = (b << 1) | sda_level();
		scl(0);
	}
	if (last)
		sda(1);
	else
		sda(0);
	scl(1);
	scl(0);
	local_irq_restore(flags);
	return b;
}

/* Address a device, retrying a NAK; the bus is stopped after each refusal. */
static bool bus_address(u8 addr)
{
	int n;

	for (n = 0; n < DDC_TRIES; n++) {
		bus_start();
		if (bus_put(addr))
			return true;
		bus_stop();
		udelay(DDC_RETRY_US);
	}
	return false;
}

static bool sw_read(u8 addr, u8 offset, u8 *buf, u32 len)
{
	int n;
	u32 i;

	for (n = 0; n < DDC_TRIES; n++) {
		if (!bus_address(addr & ~1))
			continue;
		bus_put(offset);
		bus_start();
		bus_put(addr | 1);
		for (i = 0; i < len; i++)
			buf[i] = bus_get(i + 1 == len);
		bus_stop();
		return true;
	}
	return false;
}

/* ---- the kernel adapter ---- */

#define DDC_MSG_NOSTOP	0x0002	/* this platform's adapter: keep the bus for the next message */

static bool hw_xfer(struct i2c_msg *msgs, int n)
{
	struct i2c_adapter *ad = i2c_get_adapter(ddc_adapter_nr);
	int rc;

	if (!ad)
		return false;
	rc = i2c_transfer(ad, msgs, n);
	i2c_put_adapter(ad);
	return rc == n;
}

static bool hw_read(u8 addr, u8 offset, u8 *buf, u32 len)
{
	struct i2c_msg m[2] = {
		{ .addr = addr >> 1, .flags = 0, .len = 1, .buf = &offset },
		{ .addr = addr >> 1, .flags = I2C_M_RD, .len = len, .buf = buf },
	};

	return hw_xfer(m, 2);
}

/* ---- what the rest of the block uses ---- */

bool hx_ddc_read(u8 addr, u8 offset, u8 *buf, u32 len)
{
	switch (hx_ddc_bus) {
	case HX_DDC_GPIO:
		return sw_read(addr, offset, buf, len);
	case HX_DDC_ADAPTER:
		return hw_read(addr, offset, buf, len);
	default:
		return false;
	}
}

/* Point the E-DDC segment register; the next read must follow without a STOP. */
bool hx_ddc_segment(u8 seg)
{
	struct i2c_msg m = { .addr = DDC_SEGMENT >> 1, .flags = DDC_MSG_NOSTOP, .len = 1, .buf = &seg };
	bool ok, ack;

	if (hx_ddc_bus == HX_DDC_NONE)
		return false;
	if (hx_ddc_bus == HX_DDC_ADAPTER)
		return hw_xfer(&m, 1);
	ok = bus_address(DDC_SEGMENT);
	ack = bus_put(seg);
	return ok && ack;
}

bool hx_edid_block(u8 n, u8 *buf)
{
	if (n >= 2 && !hx_ddc_segment(n >> 1))
		return false;
	return hx_ddc_read(DDC_EDID, (n & 1) ? 128 : 0, buf, 128);
}

/*
 * Busy-loop turns for a bus clock of khz on this CPU: the measured loop
 * cost and the fixed overheads of a half bit, which grow at low clocks.
 * Clamped at 0 so clocks past the formula's ceiling never wrap u32.
 */
u32 hx_ddc_count_for(u32 khz)
{
	u32 adj = 10000U / CPU_MHZ;
	u32 overhead, base, boost = 0;

	if (khz < 50)
		overhead = 860;
	else if (khz < 75)
		overhead = 560;
	else if (khz < 100)
		overhead = 340;
	else
		overhead = 250;
	overhead += 150 + adj;
	if (khz / adj >= overhead)
		return 0;
	overhead -= khz / adj;
	if (khz <= 440) {
		u32 shift = (440U - khz) / 40U;

		if (shift < 32)
			boost = 1U << shift;
	}
	base = CPU_MHZ * 100U / khz + boost;
	return base > overhead ? base - overhead : 0;
}

u8 MHal_HDMITx_AdjustDDCFreq(u32 khz)
{
	if (!khz)
		return 0;
	hx_ddc_delay = hx_ddc_count_for(khz);
	return 1;
}
EXPORT_SYMBOL(MHal_HDMITx_AdjustDDCFreq);

u32 MHal_HDMITx_GetDDCDelayCount(void)
{
	return hx_ddc_delay;
}
EXPORT_SYMBOL(MHal_HDMITx_GetDDCDelayCount);

u8 i2cBurstReadBytes(u8 addr, u8 offset, u8 *buf, u16 len)
{
	return hx_ddc_read(addr, offset, buf, len);
}
EXPORT_SYMBOL(i2cBurstReadBytes);

u8 _MHal_HDMITx_EdidSetSegment(u8 seg)
{
	return hx_ddc_segment(seg);
}
EXPORT_SYMBOL(_MHal_HDMITx_EdidSetSegment);
