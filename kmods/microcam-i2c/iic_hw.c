// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_i2c — the controller: pads, clock, the byte-by-byte path and the DMA engine of one port.
 * Every bound below (polls, tries, waits) is the stock driver's, so a slave that hangs or answers NAK
 * costs the caller the same time as before.
 */
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/dma-mapping.h>
#include "iic.h"
#include "iic_linux.h"

#define POLLS		0xffff		/* reads of a status bit before a step counts as lost */
#define BYTE_TRIES	5		/* a byte the slave did not take is sent again this often */
#define DMA_POLLS	0xfffff		/* DMA status reads, DMA_POLL_US apart: about 21 s */
#define DMA_POLL_US	20
#define PM_PADS		0x1F007E00	/* the PM pad bank: byte 0xac, bits 5 and 6 for pads 2 / 4 */

static const unsigned long src_hz[] = { 12000000, 54000000, 72000000 };

/* SCL high / low counts, the source clock, and the spin before a byte-path read. */
static const struct { u16 high, low; u8 src, spin; } speeds[] = {
	{ 0xeb, 0xed, 0, 0x20 },	/* 25 kHz */
	{ 0x73, 0x75, 0, 0x10 },	/* 50 kHz */
	{ 0x37, 0x39, 0, 8 },		/* 100 kHz */
	{ 0x19, 0x1b, 0, 4 },		/* 200 kHz */
	{ 0x57, 0x59, 1, 2 },		/* 300 kHz */
	{ 0x40, 0x42, 1, 1 },		/* 400 kHz */
	{ 0x2a, 0x2c, 1, 1 },
	{ 0x1e, 0x20, 1, 1 },
	{ 0x21, 0x23, 2, 1 },
	{ 0x15, 0x17, 2, 1 },
};

static void __iomem *reg(struct iic_port *p, unsigned int b)
{
	return p->regs + (b >> 1) * 4 + (b & 1);
}

static u8 rd(struct iic_port *p, unsigned int b)
{
	return readb(reg(p, b));
}

static void wr(struct iic_port *p, unsigned int b, u8 v)
{
	writeb(v, reg(p, b));
}

static void wr16(struct iic_port *p, unsigned int b, u16 v)
{
	writew(v, reg(p, b));
}

static void wr32(struct iic_port *p, unsigned int b, u32 v)
{
	wr16(p, b, v & 0xffff);
	wr16(p, b + 2, v >> 16);
}

static void bit(struct iic_port *p, unsigned int b, u8 mask, bool on)
{
	u8 v = rd(p, b);

	wr(p, b, on ? v | mask : v & ~mask);
}

/* A spin of the CPU, n * 50 turns; the stock driver's pacing between steps of a byte. */
static void spin(unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n * 50; i++)
		barrier();
}

static void byte_mask(void __iomem *bank, unsigned int b, u8 v, u8 mask)
{
	void __iomem *a = bank + (b >> 1) * 4 + (b & 1);

	writeb((readb(a) & ~mask) | (v & mask), a);
}

/* ---- pads ---- */

/* The chiptop byte and field of each port's pad select, and the modes each port has. */
static const struct { u8 byte, mask, shift, modes; } pad_field[IIC_PORTS] = {
	{ 0xde, 0x07, 0, 0x3f },
	{ 0xde, 0x30, 4, 0x0f },
	{ 0xdf, 0x07, 0, 0x3f },
	{ 0xe6, 0x07, 0, 0x3f },
	{ 0xe6, 0x70, 4, 0x3f },
	{ 0xe7, 0x0f, 0, 0x3f },
};

static int select_pads(struct iic_port *p)
{
	unsigned int mode = p->mode;

	if (mode >= 8 || !(pad_field[p->nr].modes & BIT(mode))) {
		dev_err(p->dev, "port %u has no pad mode %u\n", p->nr, mode);
		return -EINVAL;
	}
	if (iic_pads_taken(p->nr))
		return 0;
	if (p->nr == 2 && mode == 4) {
		void __iomem *pm = ioremap(PM_PADS, 0x200);

		if (!pm)
			return -ENOMEM;
		byte_mask(pm, 0xac, 0x60, 0x60);
		iounmap(pm);
	}
	byte_mask(p->chiptop, pad_field[p->nr].byte, mode << pad_field[p->nr].shift, pad_field[p->nr].mask);
	return 0;
}

/* ---- clock ---- */

/*
 * Every clock of the port's node goes to its first parent; then, with a rate, each is turned on and the
 * first one, the mux, is set to the rate; without a rate, each is turned off.
 */
static int port_clocks(struct iic_port *p, unsigned long hz)
{
	struct device_node *np = p->dev->of_node;
	int n = of_clk_get_parent_count(np), i, err = 0;

	if (n < 0) {
		dev_err(p->dev, "no clocks: %d\n", n);
		return n;
	}
	for (i = 0; i < n; i++) {
		struct clk *c = of_clk_get(np, i);

		if (IS_ERR(c)) {
			dev_err(p->dev, "clock %d: %ld\n", i, PTR_ERR(c));
			err = -ENOENT;
			continue;
		}
		clk_set_parent(c, clk_hw_get_parent_by_index(__clk_get_hw(c), 0)->clk);
		if (!hz) {
			clk_disable_unprepare(c);
		} else {
			clk_prepare_enable(c);
			if (i == 0)
				clk_set_rate(c, hz);
		}
		clk_put(c);
	}
	return err;
}

static int set_speed(struct iic_port *p)
{
	int err = port_clocks(p, src_hz[speeds[p->speed].src]);

	if (err)
		return err;
	wr16(p, IIC_CNT_STOP, 0x26);
	wr16(p, IIC_CNT_HIGH, speeds[p->speed].high);
	wr16(p, IIC_CNT_LOW, speeds[p->speed].low);
	wr16(p, IIC_CNT_SDA, 5);
	wr16(p, IIC_CNT_START, 0x26);
	wr16(p, IIC_CNT_LATCH, 5);
	p->byte_spin = speeds[p->speed].spin;
	p->dma_spin = p->speed < 2 ? 3 : p->speed == 2 ? 2 : 1;
	return 0;
}

/* ---- the engine ---- */

void iic_hw_reset_pulse(struct iic_port *p, unsigned int us)
{
	bit(p, IIC_CTL, BIT(0), true);
	if (us)
		udelay(us);
	bit(p, IIC_CTL, BIT(0), false);
	if (us)
		udelay(us);
}

/* The DMA engine reset and its done bit cleared, before its setup and before each transfer. */
static void dma_rearm(struct iic_port *p)
{
	bit(p, IIC_DMA_CTL, BIT(1), true);
	bit(p, IIC_DMA_CTL, BIT(1), false);
	bit(p, IIC_DMA_CTL, BIT(3), true);
	bit(p, IIC_DMA_CTL, BIT(3), false);
	bit(p, IIC_DMA_DONE, BIT(0), true);
}

/* The engine as the stock driver leaves it after its setup: master on, both DMA resets held. */
static void engine_on(struct iic_port *p)
{
	bit(p, IIC_EVENT, BIT(0), true);
	iic_hw_reset_pulse(p, 0);
	bit(p, IIC_CTL, BIT(2), false);
	bit(p, IIC_CTL, BIT(3) | BIT(5) | BIT(6), true);
	bit(p, IIC_DMA_CTL, BIT(3) | BIT(1), true);
}

/* The DMA engine pointed at the port's buffer, its mode bits cleared, and given the bus when the port uses it. */
static void dma_setup(struct iic_port *p)
{
	dma_rearm(p);
	wr32(p, IIC_DMA_MIU, mc_dma_to_miu(p->buf_bus));
	bit(p, IIC_DMA_MIU_SEL, 0xb0, true);
	bit(p, IIC_DMA_CTL, BIT(2) | BIT(4), false);
	bit(p, IIC_DMA_MODE, BIT(7), false);
	bit(p, IIC_DMA_SLAVE + 1, BIT(2), false);
	bit(p, IIC_DMA_ON, BIT(0), p->dma);
	bit(p, IIC_CTL, BIT(1), p->dma);
}

int iic_hw_setup(struct iic_port *p)
{
	int err;

	p->buf = dma_alloc_coherent(p->dev, IIC_DMA_SIZE, &p->buf_bus, GFP_KERNEL);
	if (!p->buf)
		return -ENOMEM;
	err = select_pads(p);
	if (!err)
		err = set_speed(p);
	if (err) {
		dma_free_coherent(p->dev, IIC_DMA_SIZE, p->buf, p->buf_bus);
		return err;
	}
	dma_setup(p);
	engine_on(p);
	return 0;
}

void iic_hw_release(struct iic_port *p)
{
	port_clocks(p, 0);
	dma_free_coherent(p->dev, IIC_DMA_SIZE, p->buf, p->buf_bus);
}

/* ---- byte by byte ---- */

static bool event_seen(struct iic_port *p)
{
	unsigned int n;

	for (n = POLLS; n; n--)
		if (rd(p, IIC_EVENT) & 1)
			break;
	bit(p, IIC_EVENT, BIT(0), true);
	return n;
}

static bool start(struct iic_port *p)
{
	bit(p, IIC_GO_START, BIT(0), true);
	return event_seen(p);
}

bool iic_hw_stop(struct iic_port *p)
{
	unsigned int n;

	bit(p, IIC_GO_STOP, BIT(0), true);
	for (n = POLLS; n; n--)
		if (!(rd(p, IIC_STATE) & 0x1f) || (rd(p, IIC_EVENT) & 1))
			break;
	bit(p, IIC_EVENT, BIT(0), true);
	return n;
}

/*
 * After a byte the slave did not take: on an idle bus a new start; on a busy one a stop and an engine
 * reset, and the new start only when another try follows.
 */
static void recover(struct iic_port *p, bool again)
{
	bool busy = rd(p, IIC_STATE);

	if (busy) {
		iic_hw_stop(p);
		udelay(2);
		iic_hw_reset_pulse(p, 0);
		udelay(2);
	}
	if (again || !busy)
		start(p);
	udelay(2);
}

/* One byte out and its ACK awaited; a byte not taken is sent again, BYTE_TRIES times in all. */
static bool send(struct iic_port *p, u8 v)
{
	unsigned int left, n;

	for (left = BYTE_TRIES; left; recover(p, --left)) {
		bit(p, IIC_EVENT, BIT(0), true);
		wr(p, IIC_TX, v);
		for (n = POLLS; n; n--) {
			if (!(rd(p, IIC_EVENT) & 1))
				continue;
			bit(p, IIC_EVENT, BIT(0), true);
			if (!(rd(p, IIC_TX_NAK) & 1)) {
				spin(1);
				return true;
			}
		}
	}
	return false;
}

/* One byte in, answered with ACK, or with NAK when it is the last one. */
static bool receive(struct iic_port *p, u8 *v, bool last)
{
	unsigned int n;

	wr(p, IIC_GO_RX, last ? 3 : 1);
	for (n = POLLS; n; n--)
		if (rd(p, IIC_EVENT) & 1)
			break;
	bit(p, IIC_EVENT, BIT(0), true);
	if (!n)
		return false;
	*v = rd(p, IIC_RX);
	bit(p, IIC_EVENT, BIT(0), true);
	spin(1);
	return true;
}

/* ---- DMA ---- */

static bool dma_run(struct iic_port *p, bool read)
{
	unsigned int n;

	dma_rearm(p);
	bit(p, IIC_DMA_MODE, BIT(6), read);
	bit(p, IIC_DMA_GO, BIT(0), true);
	for (n = DMA_POLLS; n; n--) {
		udelay(DMA_POLL_US);
		spin(p->dma_spin);
		if (rd(p, IIC_DMA_DONE) & 1) {
			bit(p, IIC_DMA_DONE, BIT(0), true);
			return !(rd(p, IIC_TX_NAK) & 1);
		}
	}
	dev_err(p->dev, "DMA engine gave no end in %u polls\n", DMA_POLLS);
	return false;
}

/* The frame of a transfer; false, with the slave and the length already set, for more than 7 command bytes. */
static bool dma_frame(struct iic_port *p, u8 addr7, bool stop, u8 cmd_len, const u8 *cmd, u32 len)
{
	unsigned int i;

	bit(p, IIC_DMA_MODE, BIT(5), !stop);
	wr16(p, IIC_DMA_SLAVE, addr7);
	wr32(p, IIC_DMA_LEN, len);
	if (cmd_len > 7)
		return false;
	for (i = 0; i < cmd_len; i++)
		wr(p, IIC_DMA_CMD + i, cmd[i]);
	wr(p, IIC_DMA_CMD_LEN, cmd_len);
	return true;
}

/*
 * The two transfers of the SigmaStar interface. addr8 is the slave address shifted left by one;
 * cmd_len command bytes go before the data of a write. A read sends no command: the stock driver's
 * read mode is fixed at "data only".
 */
bool iic_hw_write(struct iic_port *p, u8 addr8, u8 cmd_len, const u8 *cmd, u32 len, const u8 *data)
{
	unsigned int tries = BYTE_TRIES, i;
	bool ok;

	if (p->dma) {
		if (len > IIC_DMA_SIZE)
			return false;
		memcpy(p->buf, data, len);
		return dma_frame(p, addr8 >> 1, true, cmd_len, cmd, len) && dma_run(p, false);
	}
	do {
		start(p);
		udelay(5);
		ok = send(p, addr8 & 0xfe);
		for (i = 0; ok && i < cmd_len; i++)
			ok = send(p, cmd[i]);
		for (i = 0; ok && i < len; i++)
			ok = send(p, data[i]);
		iic_hw_stop(p);
		udelay(5);
	} while (!ok && --tries);
	iic_hw_reset_pulse(p, 0);
	return ok;
}

bool iic_hw_read(struct iic_port *p, u8 addr8, u32 len, u8 *data)
{
	unsigned int tries = BYTE_TRIES, i;
	bool ok;

	if (p->dma) {
		if (len > IIC_DMA_SIZE)
			return false;
		dma_frame(p, addr8 >> 1, true, 0, NULL, len);
		if (!dma_run(p, true)) {
			dev_err(p->dev, "DMA read from %#x failed\n", addr8 >> 1);
			return false;
		}
		memcpy(data, p->buf, len);
		return true;
	}
	do {
		spin(p->byte_spin);
		start(p);
		udelay(5);
		ok = send(p, addr8 | 1);
		for (i = 0; ok && i < len; i++)
			ok = receive(p, data + i, i == len - 1);
		iic_hw_stop(p);
		udelay(5);
	} while (!ok && --tries);
	iic_hw_reset_pulse(p, 0);
	return ok;
}

/* ---- the messages of an i2c transfer ---- */

/*
 * One message: 0, or -ETIMEDOUT for no start or a byte not taken. As the stock driver, on the byte path a
 * byte not received still counts as read.
 */
int iic_hw_msg(struct iic_port *p, struct i2c_msg *m)
{
	bool read = m->flags & I2C_M_RD, ok;
	u8 addr8 = (m->addr & 0x7f) << 1 | read;
	unsigned int i;

	if (p->dma) {
		ok = read ? iic_hw_read(p, addr8, m->len, m->buf) : iic_hw_write(p, addr8, 0, NULL, m->len, m->buf);
	} else {
		if (!start(p)) {
			dev_err(p->dev, "no start condition\n");
			return -ETIMEDOUT;
		}
		udelay(2);
		ok = send(p, addr8);
		if (ok && read) {
			udelay(1);
			for (i = 0; i < m->len; i++)
				receive(p, m->buf + i, i == m->len - 1);
		}
		for (i = 0; ok && !read && i < m->len; i++)
			ok = send(p, m->buf[i]);
	}
	if (ok)
		return 0;
	dev_err(p->dev, "%s %#x failed: %*ph\n", read ? "read from" : "write to", m->addr, min_t(int, m->len, 64), m->buf);
	return -ETIMEDOUT;
}
