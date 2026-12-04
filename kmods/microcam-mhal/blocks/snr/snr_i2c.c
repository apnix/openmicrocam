// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * SNR's I2C: one transfer per register access on the bus of the sensor's pad, and the table of I2C functions a sensor
 * driver gets. Specification: docs/firmware/components/mhal-csi-snr.md §2.4.
 */
#include <linux/export.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "snr.h"

/* The I2C bus of each pad's sensor; the probe sets it from the device tree. */
u8 snr_bus_of_pad[SNR_PADS];

enum { FMT_A8D8, FMT_A16D8, FMT_A8D16, FMT_A16D16 };

static bool wide_reg(u32 fmt)
{
	return fmt == FMT_A16D8 || fmt == FMT_A16D16;
}

static bool wide_val(u32 fmt)
{
	return fmt == FMT_A8D16 || fmt == FMT_A16D16;
}

/* Puts the register address into p as the format has it (one or two bytes, high first); returns the count. */
static int put_reg(u8 *p, u32 reg, u32 fmt)
{
	if (!wide_reg(fmt)) {
		p[0] = reg;
		return 1;
	}
	p[0] = reg >> 8;
	p[1] = reg;
	return 2;
}

static int bus_xfer(u32 bus, struct i2c_msg *msgs, int n)
{
	struct i2c_adapter *adap = i2c_get_adapter(bus);
	int got;

	if (!adap)
		return -ENODEV;
	got = i2c_transfer(adap, msgs, n);
	i2c_put_adapter(adap);
	return got;
}

static int send(u32 bus, u32 slave, u8 *bytes, u16 len)
{
	struct i2c_msg msg = { .addr = slave >> 1, .flags = 0, .len = len, .buf = bytes };

	if (bus_xfer(bus, &msg, 1) < 0) {
		snr_err("no answer on i2c bus %u\n", bus);
		return -1;
	}
	return 0;
}

static int ask(u32 bus, u32 slave, u8 *reg, u16 reg_len, u8 *out, u16 out_len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = slave >> 1, .flags = 0, .len = reg_len, .buf = reg },
		{ .addr = slave >> 1, .flags = I2C_M_RD, .len = out_len, .buf = out },
	};

	if (bus_xfer(bus, msgs, 2) < 0) {
		snr_err("no answer on i2c bus %u\n", bus);
		return -1;
	}
	return 0;
}

int WriteRegisterPair(u32 bus, u32 slave, u32 reg, u32 val, u32 fmt)
{
	u8 b[4];
	int n;

	if (fmt > FMT_A16D16)
		return 0;
	n = put_reg(b, reg, fmt);
	if (wide_val(fmt))
		b[n++] = val >> 8;
	b[n++] = val;
	return send(bus & 0xff, slave, b, n);
}
EXPORT_SYMBOL(WriteRegisterPair);

int ReadRegisterPair(u32 bus, u32 slave, u32 reg, u16 *val, u32 fmt)
{
	u8 r[2], v[2];
	int n, len, rc;

	if (fmt > FMT_A16D16)
		return 0;
	n = put_reg(r, reg, fmt);
	len = wide_val(fmt) ? 2 : 1;
	rc = ask(bus & 0xff, slave, r, n, v, len);
	if (rc)
		return rc;
	*val = len == 2 ? (v[0] << 8 | v[1]) : v[0];
	return 0;
}
EXPORT_SYMBOL(ReadRegisterPair);

#define BURST_MAX 16

/* 8-bit values are the bytes of vals as they lie in memory; 16-bit ones go high byte first. */
static int i2c_burst_send(u32 bus, u32 slave, u32 reg, const u16 *vals, u32 n, u32 fmt)
{
	u8 b[2 + 2 * BURST_MAX];
	u32 i;
	int len;

	if (n > BURST_MAX)
		return -1;
	if (fmt > FMT_A16D16)
		return 0;
	len = put_reg(b, reg, fmt);
	if (wide_val(fmt)) {
		for (i = 0; i < n; i++) {
			b[len++] = vals[i] >> 8;
			b[len++] = vals[i];
		}
	} else {
		memcpy(b + len, vals, n);
		len += n;
	}
	return send(bus & 0xff, slave, b, len);
}

int ReadRegisterBurst(u32 bus, u32 slave, u32 reg, u8 *buf, u32 n, u32 fmt)
{
	u8 r[2];
	int len;

	if (fmt != FMT_A8D8 && fmt != FMT_A16D8)
		return 0;
	len = put_reg(r, reg, fmt);
	return ask(bus & 0xff, slave, r, len, buf, n);
}
EXPORT_SYMBOL(ReadRegisterBurst);

/* ---- the table a driver calls: every function uses the bus the table was attached to ---- */

static u32 bus_of(struct snr_i2c_ops *ops)
{
	return container_of(ops, struct snr_i2c_link, ops)->bus;
}

static int ops_nop(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg)
{
	return 0;
}

static int ops_write(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, u32 reg, u32 val)
{
	return WriteRegisterPair(bus_of(ops), cfg->slave, reg & 0xffff, val & 0xffff, cfg->fmt);
}

static int ops_read(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, u32 reg, u16 *val)
{
	return ReadRegisterPair(bus_of(ops), cfg->slave, reg & 0xffff, val, cfg->fmt);
}

static int ops_write_list(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, const struct snr_reg_pair *list, int n)
{
	int i, rc;

	for (i = 0; i < n; i++) {
		rc = ops_write(ops, cfg, list[i].reg, list[i].val);
		if (rc)
			return rc;
	}
	return 0;
}

static int ops_read_list(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, struct snr_reg_pair *list, int n)
{
	int i, rc;

	for (i = 0; i < n; i++) {
		rc = ops_read(ops, cfg, list[i].reg, &list[i].val);
		if (rc)
			return rc;
	}
	return 0;
}

static int ops_write_burst(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, const struct snr_reg_burst *b, int n)
{
	return i2c_burst_send(bus_of(ops), cfg->slave, b->reg, b->vals, n, cfg->fmt);
}

static int ops_read_burst(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, const struct snr_reg_burst *b, int n)
{
	return ReadRegisterBurst(bus_of(ops), cfg->slave, b->reg, (u8 *)b->vals, n, cfg->fmt);
}

/* A request is an access of 16-bit slave, register and value, as a driver's I2C table makes it. */
static u32 req_format(const struct snr_i2c_req *req)
{
	return (req->reg_bytes == 1 ? 0 : 1) + (req->val_bytes == 1 ? 0 : 2);
}

int DrvSensorI2cRead(u32 pad, struct snr_i2c_req *req)
{
	u16 val = 0;
	int rc;

	if (!snr_pad_ok(pad) || snr_bus_of_pad[pad] > 3)
		return -1;
	rc = ReadRegisterPair(snr_bus_of_pad[pad], req->slave & 0xffff, req->reg & 0xffff, &val, req_format(req));
	req->val = val;
	return rc;
}
EXPORT_SYMBOL(DrvSensorI2cRead);

int DrvSensorI2cWrite(u32 pad, struct snr_i2c_req *req)
{
	if (!snr_pad_ok(pad) || snr_bus_of_pad[pad] > 3)
		return -1;
	return WriteRegisterPair(snr_bus_of_pad[pad], req->slave & 0xffff, req->reg & 0xffff, req->val & 0xffff,
				 req_format(req));
}
EXPORT_SYMBOL(DrvSensorI2cWrite);

/* A pad with no bus gets a table with no functions. */
void snr_i2c_attach(u32 pad, struct snr_i2c_link *t)
{
	struct snr_i2c_ops *ops = &t->ops;

	if (snr_bus_of_pad[pad] > 3) {
		ops->open = NULL;
		ops->close = NULL;
		ops->write = NULL;
		ops->read = NULL;
		ops->write_list = NULL;
		ops->write_burst = NULL;
		ops->read_burst = NULL;
		ops->read_list = NULL;
		return;
	}
	t->bus = snr_bus_of_pad[pad];
	ops->pad = pad;
	ops->open = ops_nop;
	ops->close = ops_nop;
	ops->write = ops_write;
	ops->read = ops_read;
	ops->write_list = ops_write_list;
	ops->write_burst = ops_write_burst;
	ops->read_burst = ops_read_burst;
	ops->read_list = ops_read_list;
}
