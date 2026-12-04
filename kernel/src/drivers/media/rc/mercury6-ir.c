// SPDX-License-Identifier: GPL-2.0
/*
 * The infrared receiver of SigmaStar Mercury6 (SSC8836), PM bank 0x003D, on the pad PM_IRIN. It measures the pulses
 * of an NEC remote against bounds set in ticks of its divided clock and puts each frame's four bytes into a FIFO; a
 * repeat code sets a flag instead. The frames go to rc-core as NEC scancodes, so a press of the camera's remote gives
 * EV_MSC/MSC_SCAN with the command byte and EV_KEY with the keymap's key, and a held key repeats, as on the stock
 * system (/dev/input/event0, «mstar ir»).
 * Facts: the OpenMicroCam specification, kernel-drivers §3.2, kernel-platform §5.1, §6.2.
 */
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <media/rc-core.h>
#include <media/rc-map.h>

/* the bank's registers, 16 bits each, 4 bytes apart */
#define CTRL		0x40
#define  CTRL_RAW	0x01b3	/* the decoder on, its bytes into the FIFO as they come (the stock's word) */
#define BOUNDS		0x41	/* pairs of words, upper then lower bound, in ticks, one pair per pulse below */
#define TIMEOUT_LO	0x4f	/* a frame's end: ticks without a pulse, low half */
#define FORMAT		0x50
#define  FORMAT_NEC	0x9f30	/* a customer code byte and 32 code bits */
#define FIFO_CTRL	0x51
#define  FIFO_DEPTH	0x0f00
#define  FIFO_CLEAR	BIT(15)
#define CUSTOMER	0x52	/* the customer code the stock expects: bytes 0x00, 0xff */
#define  CUSTOMER_NEC	0xff00
#define GLITCH		0x53	/* pulses shorter than this many ticks are dropped; bits 13:12 the decoder mode */
#define  GLITCH_RAW	0x2804
#define DATA		0x54	/* the clock divider less 1; bits 15:8 the FIFO's oldest byte */
#define STATUS		0x56
#define  STATUS_REPEAT	BIT(8)
#define  STATUS_EMPTY	BIT(9)
#define POP		0x58
#define  POP_NEXT	BIT(0)	/* drop the oldest byte */
#define  POP_WAKE_KEY	BIT(5)	/* the stock sets it with the decoder; its use is not known */

#define CLOCK_RATE	12000000
#define TICK_US		1		/* the clock divided by 12: a tick of 1 µs */
#define FRAME_TIMEOUT_US 140000
#define FRAME_GAP	msecs_to_jiffies(100)	/* more than a frame's length: a frame's bytes never sit this far apart */

/* NEC's pulses in the order of their bound registers, with the tolerance below and above, in percent */
static const struct {
	u16 us;
	u8 below, above;
} pulses[] = {
	{ 9000, 20, 20 },	/* the leader's burst */
	{ 4500, 20, 20 },	/* the space after it before a frame */
	{ 2500, 20, 20 },	/* the space after it before a repeat */
	{ 560, 30, 35 },	/* every bit's burst */
	{ 1120, 20, 20 },	/* a 0: burst and space */
	{ 2240, 20, 20 },	/* a 1: burst and space */
};

/* the microscope's remote (kernel-drivers §3.2.2): NEC address 0x00, the stock's keys for its codes */
static struct rc_map_table remote_keys[] = {
	{ 0x45, KEY_POWER },	{ 0x46, KEY_UP },	{ 0x47, KEY_0 },
	{ 0x44, KEY_LEFT },	{ 0x40, KEY_HOME },	{ 0x43, KEY_RIGHT },
	{ 0x07, KEY_1 },	{ 0x15, KEY_DOWN },	{ 0x09, KEY_2 },
	{ 0x16, KEY_3 },	{ 0x19, KEY_4 },	{ 0x0d, KEY_5 },
	{ 0x0c, KEY_6 },	{ 0x18, KEY_7 },	{ 0x5e, KEY_8 },
	{ 0x08, KEY_9 },	{ 0x1c, KEY_C },	{ 0x5a, KEY_F1 },
	{ 0x42, KEY_F2 },	{ 0x52, KEY_F3 },	{ 0x4a, KEY_F4 },
};

/* the stock map's name, on the border with whoever loads keymaps */
#define MAP_NAME	"rc-mstar-dtv"

static struct rc_map_list remote_map = {
	.map = {
		.scan = remote_keys,
		.size = ARRAY_SIZE(remote_keys),
		.rc_proto = RC_PROTO_NEC,
		.name = MAP_NAME,
	},
};

struct mercury6_ir {
	void __iomem *base;
	struct rc_dev *rc;
	u8 frame[4];
	unsigned int got;		/* bytes of the frame so far */
	unsigned long last;		/* when the last byte came */
	bool down;			/* a frame came and its key may be held */
};

static u16 rd(struct mercury6_ir *ir, unsigned int reg)
{
	return readw(ir->base + 4 * reg);
}

static void wr(struct mercury6_ir *ir, unsigned int reg, u16 val)
{
	writew(val, ir->base + 4 * reg);
}

static void set_bits(struct mercury6_ir *ir, unsigned int reg, u16 bits)
{
	wr(ir, reg, rd(ir, reg) | bits);
}

static void frame_done(struct mercury6_ir *ir)
{
	enum rc_proto proto;
	u32 scancode = ir_nec_bytes_to_scancode(ir->frame[0], ir->frame[1], ir->frame[2], ir->frame[3], &proto);

	rc_keydown(ir->rc, proto, scancode, 0);
	ir->down = true;
}

static irqreturn_t mercury6_ir_irq(int irq, void *data)
{
	struct mercury6_ir *ir = data;
	u16 status = rd(ir, STATUS);

	if (status & STATUS_REPEAT) {
		if (ir->down)
			rc_repeat(ir->rc);
	} else {
		if (ir->got && time_after(jiffies, ir->last + FRAME_GAP))
			ir->got = 0;
		for (; !(status & STATUS_EMPTY); status = rd(ir, STATUS)) {
			ir->frame[ir->got++] = rd(ir, DATA) >> 8;
			set_bits(ir, POP, POP_NEXT);
			ir->last = jiffies;
			if (ir->got == ARRAY_SIZE(ir->frame)) {
				frame_done(ir);
				ir->got = 0;
			}
		}
	}
	set_bits(ir, FIFO_CTRL, FIFO_CLEAR);
	return IRQ_HANDLED;
}

static u16 ticks(unsigned int us, int percent)
{
	return us * (100 + percent) / 100 / TICK_US;
}

static void mercury6_ir_setup(struct mercury6_ir *ir)
{
	unsigned int i, timeout = FRAME_TIMEOUT_US / TICK_US;

	for (i = 0; i < ARRAY_SIZE(pulses); i++) {
		wr(ir, BOUNDS + 2 * i, ticks(pulses[i].us, pulses[i].above));
		wr(ir, BOUNDS + 2 * i + 1, ticks(pulses[i].us, -pulses[i].below));
	}
	wr(ir, TIMEOUT_LO, timeout & 0xffff);
	wr(ir, FORMAT, FORMAT_NEC | (timeout >> 16 & 0xf));
	wr(ir, DATA, CLOCK_RATE / 1000000 * TICK_US - 1);
	wr(ir, CUSTOMER, CUSTOMER_NEC);
	wr(ir, GLITCH, GLITCH_RAW);
	wr(ir, FIFO_CTRL, FIFO_DEPTH);
	set_bits(ir, POP, POP_WAKE_KEY);
	wr(ir, CTRL, CTRL_RAW);
	set_bits(ir, FIFO_CTRL, FIFO_CLEAR);
}

static void clock_off(void *clk)
{
	clk_disable_unprepare(clk);
}

static int mercury6_ir_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mercury6_ir *ir;
	struct clk *clk;
	int irq, ret;

	ir = devm_kzalloc(dev, sizeof(*ir), GFP_KERNEL);
	if (!ir)
		return -ENOMEM;
	ir->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ir->base))
		return PTR_ERR(ir->base);
	platform_set_drvdata(pdev, ir);
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	clk = devm_clk_get(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "no clock\n");
	ret = clk_set_rate(clk, CLOCK_RATE);
	if (ret)
		return dev_err_probe(dev, ret, "clock not at %u Hz\n", CLOCK_RATE);
	ret = clk_prepare_enable(clk);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, clock_off, clk);
	if (ret)
		return ret;

	ir->rc = devm_rc_allocate_device(dev, RC_DRIVER_SCANCODE);
	if (!ir->rc)
		return -ENOMEM;
	/* named as the stock device names itself to its readers */
	ir->rc->device_name = "mstar ir";
	ir->rc->input_phys = "/dev/ir";
	ir->rc->input_id.bustype = BUS_I2C;
	ir->rc->input_id.vendor = 0x3697;
	ir->rc->input_id.product = 1;
	ir->rc->input_id.version = 1;
	ir->rc->driver_name = KBUILD_MODNAME;
	ir->rc->map_name = MAP_NAME;
	ir->rc->allowed_protocols = RC_PROTO_BIT_NEC | RC_PROTO_BIT_NECX | RC_PROTO_BIT_NEC32;
	ir->rc->dev.parent = dev;
	ret = devm_rc_register_device(dev, ir->rc);
	if (ret)
		return ret;

	mercury6_ir_setup(ir);
	return devm_request_irq(dev, irq, mercury6_ir_irq, 0, dev_name(dev), ir);
}

static void mercury6_ir_remove(struct platform_device *pdev)
{
	wr(platform_get_drvdata(pdev), CTRL, 0);
}

static const struct of_device_id mercury6_ir_of_match[] = {
	{ .compatible = "sstar,mercury6-ir" },
	{ }
};
MODULE_DEVICE_TABLE(of, mercury6_ir_of_match);

static struct platform_driver mercury6_ir_driver = {
	.probe = mercury6_ir_probe,
	.remove = mercury6_ir_remove,
	.driver = {
		.name = "mercury6-ir",
		.of_match_table = mercury6_ir_of_match,
	},
};

static int __init mercury6_ir_init(void)
{
	int ret = rc_map_register(&remote_map);

	if (ret)
		return ret;
	ret = platform_driver_register(&mercury6_ir_driver);
	if (ret)
		rc_map_unregister(&remote_map);
	return ret;
}
module_init(mercury6_ir_init);

static void __exit mercury6_ir_exit(void)
{
	platform_driver_unregister(&mercury6_ir_driver);
	rc_map_unregister(&remote_map);
}
module_exit(mercury6_ir_exit);

MODULE_DESCRIPTION("SigmaStar Mercury6 infrared receiver");
MODULE_LICENSE("GPL");
