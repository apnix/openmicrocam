// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * How a sensor driver comes to SNR: the version handshake, the registration of a sensor, of the planes of an HDR
 * sensor and of a lens motor, and the pin, clock and receiver functions SNR hands each of them.
 * Specification: docs/firmware/components/mhal-csi-snr.md §2.1, §2.3, §3.11, §3.13.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/mutex.h>

#include "snr.h"

struct snr_pad_state snr_pad[SNR_PADS] = {
	{ .lock = __MUTEX_INITIALIZER(snr_pad[0].lock) },
	{ .lock = __MUTEX_INITIALIZER(snr_pad[1].lock) },
	{ .lock = __MUTEX_INITIALIZER(snr_pad[2].lock) },
	{ .lock = __MUTEX_INITIALIZER(snr_pad[3].lock) },
};

/* A probe starts with no sensor, lens motor or frame event on any pad: what came before it is forgotten. */
void snr_pads_reset(void)
{
	u32 pad;

	for (pad = 0; pad < SNR_PADS; pad++) {
		memset(&snr_pad[pad], 0, sizeof(snr_pad[pad]));
		mutex_init(&snr_pad[pad].lock);
	}
}

static struct snr_sensor snr_sensors[SNR_SLOTS][SNR_PADS];
static struct snr_vcm snr_vcms[SNR_PADS];

static struct snr_i2c_link snr_i2c_tables[SNR_SLOTS][SNR_PADS];
static struct snr_if_ops snr_if_tables[SNR_SLOTS][SNR_PADS];
static struct snr_i2c_link snr_vcm_i2c[SNR_PADS];
static void *snr_vcm_pins[SNR_PADS][2];

/* ---- the version handshake: a different major is refused, a different minor only noted ---- */

static int check_version(const char *what, u32 major, u32 minor, u32 our_major, u32 our_minor)
{
	if (major != our_major) {
		snr_err("%s version %u.%u, need %u.x\n", what, major, minor, our_major);
		return -1;
	}
	if (minor != our_minor)
		snr_err("%s version %u.%u, built for %u.%u\n", what, major, minor, our_major, our_minor);
	return 0;
}

int DrvSensorHandleVer(u32 major, u32 minor)
{
	return check_version("sensor handle", major, minor, 2, 2);
}
EXPORT_SYMBOL(DrvSensorHandleVer);

int DrvSensorIFVer(u32 major, u32 minor)
{
	return check_version("sensor interface", major, minor, 2, 1);
}
EXPORT_SYMBOL(DrvSensorIFVer);

int DrvSensorI2CVer(u32 major, u32 minor)
{
	return check_version("sensor i2c", major, minor, 1, 1);
}
EXPORT_SYMBOL(DrvSensorI2CVer);

/* ---- what the pins, clocks and receiver functions translate ---- */

/* CUS_MCLK_FREQ → kHz */
static const u32 mclk_khz[] = { 27000, 21600, 12000, 5400, 36000, 54000, 43200, 61700, 72000, 48000, 24000, 37125,
				37125 };

/* CUS_CSI_CLK + 1 → kHz (−1 switches the clock off) */
static const u32 csi_khz[] = { 0, 108000, 86000, 144000, 172000, 216000, 288000, 40000, 24000, 12000, 123000 };

static int pin_pwdn(u32 pad, u32 level)
{
	if (!snr_pad_ok(pad))
		return -1;
	return DrvVif_SensorPdwn(pad, level);
}

static int pin_reset(u32 pad, u32 level)
{
	if (!snr_pad_ok(pad))
		return -1;
	return DrvVif_SensorReset(pad, level);
}

static int clk_mclk(u32 pad, u32 on, u32 freq)
{
	if (!on)
		return DrvVif_SetMclk(pad, 0, 0);
	if (freq >= ARRAY_SIZE(mclk_khz)) {
		snr_err("pad %u: no MCLK rate %u\n", pad, freq);
		return -1;
	}
	return DrvVif_SetMclk(pad, on, mclk_khz[freq]);
}

static int clk_query_mclk(u32 pad, u32 freq)
{
	if (freq >= ARRAY_SIZE(mclk_khz)) {
		snr_err("pad %u: no MCLK rate %u\n", pad, freq);
		return -1;
	}
	return DrvVif_QueryMCLK(pad, mclk_khz[freq]);
}

static int clk_csi(u32 pad, u32 clk)
{
	u32 i = clk + 1;

	if (i >= ARRAY_SIZE(csi_khz)) {
		snr_err("pad %u: no CSI clock %d\n", pad, (int)clk);
		return -1;
	}
	return Drv_CSISetClk(pad, csi_khz[i]);
}

/* CUS_HDR_MODE → the receiver's HDR type; DCG (2) needs nothing of the receiver */
static int csi_hdr(u32 pad, u32 mode, u8 on)
{
	static const s8 type[] = { 0, 1, -1, 2, 3, 4, -2, 5 };

	if (mode >= ARRAY_SIZE(type) || type[mode] == -2) {
		snr_err("pad %u: no HDR mode %u\n", pad, mode);
		return -2;
	}
	if (type[mode] < 0)
		return 0;
	return Drv_CSISetHDRMode(pad, type[mode], on);
}

static void fill_pins(struct snr_if_ops *t)
{
	t->pwdn = pin_pwdn;
	t->reset = pin_reset;
	t->mclk = clk_mclk;
	t->query_mclk = clk_query_mclk;
	t->query_lanes = Drv_CSIQueryLaneNum;
	t->io_pad = DrvVif_SetIOPad;
	t->csi_clk = clk_csi;
	t->csi_lanes = Drv_CSISetLane;
	t->csi_long_packet = Drv_CSISetLongPacket;
	t->csi_skip = Drv_CSISetClkDataSkip;
	t->hdr_mode = csi_hdr;
	t->yuv_swap = Drv_CSISetYUVOrderSwap;
	t->skip_frame = snr_skip_frames;
}

/*
 * Prepares the handle of (slot, pad), lets the driver's init function fill it and hands the driver its I2C table.
 * The driver sees its pad, its private data and both tables' places, the I2C table still empty.
 */
static void bring_up(u32 slot, u32 pad, snr_drv_init_fn init_fn, void *drv_data)
{
	struct snr_sensor *s = &snr_sensors[slot][pad];
	struct snr_pad_state *p = &snr_pad[pad];

	memset(s, 0, sizeof(*s));
	memset(&snr_i2c_tables[slot][pad], 0, sizeof(snr_i2c_tables[slot][pad]));
	s->pad = pad;
	s->drv_data = drv_data;
	s->i2c = &snr_i2c_tables[slot][pad].ops;
	s->pins = &snr_if_tables[slot][pad];
	fill_pins(s->pins);
	init_fn(s);
	p->sensor[slot] = s;
	p->planes = 0;
	snr_i2c_attach(pad, &snr_i2c_tables[slot][pad]);
}

int DrvRegisterSensorDriverEx(u32 pad, snr_drv_init_fn init_fn, void *drv_data)
{
	if (!snr_pad_ok(pad) || snr_pad[pad].sensor[0]) {
		snr_err("pad %u: sensor not registered\n", pad);
		return -1;
	}
	bring_up(0, pad, init_fn, drv_data);
	return 0;
}
EXPORT_SYMBOL(DrvRegisterSensorDriverEx);

int DrvRegisterSensorDriver(u32 pad, snr_drv_init_fn init_fn)
{
	return DrvRegisterSensorDriverEx(pad, init_fn, NULL);
}
EXPORT_SYMBOL(DrvRegisterSensorDriver);

int DrvRegisterPlaneDriverEx(u32 pad, u32 plane, snr_drv_init_fn init_fn, void *drv_data)
{
	if (!snr_pad_ok(pad) || plane >= SNR_PLANES || snr_pad[pad].sensor[1 + plane]) {
		snr_err("pad %u plane %u: sensor not registered\n", pad, plane);
		return -1;
	}
	bring_up(1 + plane, pad, init_fn, drv_data);
	return 0;
}
EXPORT_SYMBOL(DrvRegisterPlaneDriverEx);

int DrvRegisterPlaneDriver(u32 pad, u32 plane, snr_drv_init_fn init_fn)
{
	return DrvRegisterPlaneDriverEx(pad, plane, init_fn, NULL);
}
EXPORT_SYMBOL(DrvRegisterPlaneDriver);

int DrvRegisterSensorI2CSlaveID(u32 pad, u32 slave)
{
	if (!snr_pad_ok(pad))
		return -1;
	if (!slave)
		return 0;
	if (!snr_pad[pad].sensor[0])
		return -2;
	snr_pad[pad].sensor[0]->i2c_cfg.slave = slave;
	return 0;
}
EXPORT_SYMBOL(DrvRegisterSensorI2CSlaveID);

int DrvRegisterPlaneI2CSlaveID(u32 pad, u32 plane, u32 slave)
{
	if (!snr_pad_ok(pad) || plane >= SNR_PLANES)
		return -1;
	if (!slave)
		return 0;
	if (!snr_pad[pad].sensor[1 + plane])
		return -1;
	snr_pad[pad].sensor[1 + plane]->i2c_cfg.slave = slave;
	return 0;
}
EXPORT_SYMBOL(DrvRegisterPlaneI2CSlaveID);

int DrvSensorRelease(u32 pad)
{
	struct snr_pad_state *p;
	u32 slot;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for (slot = 0; slot < SNR_SLOTS; slot++) {
		if (p->sensor[slot])
			p->sensor[slot]->i2c = NULL;
		p->sensor[slot] = NULL;
	}
	p->planes = 0;
	return 0;
}
EXPORT_SYMBOL(DrvSensorRelease);

int DrvRegisterVcmDriver(u32 pad, snr_vcm_init_fn init_fn)
{
	struct snr_vcm *v;

	if (!snr_pad_ok(pad) || snr_pad[pad].vcm) {
		snr_err("pad %u: lens motor not registered\n", pad);
		return -1;
	}
	v = &snr_vcms[pad];
	memset(v, 0, sizeof(*v));
	memset(&snr_vcm_i2c[pad], 0, sizeof(snr_vcm_i2c[pad]));
	v->i2c = &snr_vcm_i2c[pad].ops;
	v->pins = snr_vcm_pins[pad];
	init_fn(v);
	snr_pad[pad].vcm = v;
	snr_i2c_attach(pad, &snr_vcm_i2c[pad]);
	return 0;
}
EXPORT_SYMBOL(DrvRegisterVcmDriver);

int DrvReleaseVcmDriver(u32 pad)
{
	return 0;
}
EXPORT_SYMBOL(DrvReleaseVcmDriver);
