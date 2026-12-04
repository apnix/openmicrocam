// SPDX-License-Identifier: GPL-2.0
/*
 * The RTC of SigmaStar Mercury6 (SSC8836): a seconds counter in a domain of its own, which stays powered while the SoC
 * is off, reached through the PM bank 0x0034. A request bit names what is to cross, and a handshake carries it across
 * the domain's isolation. The time is the base the last set wrote plus the counter the set restarted, which on this
 * SoC advances twice a second (the stock system adds it as seconds, so its clock runs twice too fast). Two spare words
 * mark a set clock: 0xBABE and the low half of the base. The stock system checks the same marks, so a time either
 * system sets, the other reads.
 * Facts: the OpenMicroCam specification, kernel-drivers §2.4.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>

/* the bank's registers, 16 bits each, 4 bytes apart */
#define REQ		0x00	/* what crosses next */
#define  REQ_BASE_WR	BIT(1)
#define  REQ_BASE_RD	BIT(2)
#define  REQ_COUNT_RST	BIT(3)
#define  REQ_MARK_WR	BIT(5)
#define  REQ_CHECK_WR	BIT(6)
#define  REQ_MARK_RD	BIT(7)
#define  REQ_CHECK_RD	BIT(8)
#define COUNT_REQ	0x01
#define  COUNT_REQ_RD	BIT(0)
#define TO_RTC		0x04	/* the word to write, low half; the high half at 0x05 */
#define SET		0x06
#define  SET_PENDING	BIT(0)
#define FROM_RTC	0x09	/* the word read, low half; the high half at 0x0a */
#define COUNT_BUSY	0x0b
#define COUNT		0x0c	/* the latched counter, low half; the high half at 0x0d */
#define COUNT_LATCH	0x0e
#define CLOCKS		0x15
#define  CLOCKS_1KHZ	BIT(5)	/* the domain's own clock runs */
#define CROSS		0x30
#define CROSS_ACK	0x31
#define CROSS_END	0x32

#define MARK		0xbabe
#define COUNTS_PER_S	2	/* measured on the camera against the laptop's clock */
#define CLOCK_WAIT_US	2000	/* two periods of the domain's 1 kHz clock */
#define ACK_WAIT_US	10000	/* ten periods of it, for each edge of the acknowledge */

struct mercury6_rtc {
	void __iomem *base;
};

static u16 rd(struct mercury6_rtc *r, unsigned int reg)
{
	return readw(r->base + 4 * reg);
}

static void wr(struct mercury6_rtc *r, unsigned int reg, u16 val)
{
	writew(val, r->base + 4 * reg);
}

/*
 * Carry the raised request bits across the isolation: the domain's clock must run (without power it does not), then
 * the handshake is started, acknowledged, ended and the acknowledge drops.
 */
static int cross(struct mercury6_rtc *r)
{
	void __iomem *ack = r->base + 4 * CROSS_ACK;
	u16 v;

	if (readw_poll_timeout(r->base + 4 * CLOCKS, v, v & CLOCKS_1KHZ, 50, CLOCK_WAIT_US))
		return -ENODEV;
	wr(r, CROSS, 1);
	if (readw_poll_timeout(ack, v, v & 1, 20, ACK_WAIT_US))
		return -ETIMEDOUT;
	wr(r, CROSS_END, 1);
	return readw_poll_timeout(ack, v, !(v & 1), 20, ACK_WAIT_US);
}

/* raise a request bit, cross, drop it */
static int request(struct mercury6_rtc *r, unsigned int reg, u16 bit)
{
	u16 v = rd(r, reg);
	int ret;

	wr(r, reg, v | bit);
	ret = cross(r);
	wr(r, reg, v & ~bit);
	return ret;
}

static int put(struct mercury6_rtc *r, u16 bit, u32 val)
{
	wr(r, TO_RTC, val & 0xffff);
	wr(r, TO_RTC + 1, val >> 16);
	return request(r, REQ, bit);
}

static int get(struct mercury6_rtc *r, u16 bit, u32 *val)
{
	int ret = request(r, REQ, bit);

	*val = rd(r, FROM_RTC) | rd(r, FROM_RTC + 1) << 16;
	return ret;
}

/* the running counter: asked for across the isolation, then latched on this side until no update is under way */
static int get_count(struct mercury6_rtc *r, u32 *count)
{
	u16 req = rd(r, COUNT_REQ);
	int i, ret;

	wr(r, COUNT_REQ, req | COUNT_REQ_RD);
	ret = cross(r);
	for (i = 0; !ret; i++) {
		wr(r, COUNT_LATCH, rd(r, COUNT_LATCH) | 1);
		usleep_range(5000, 6000);
		if (!(rd(r, COUNT_BUSY) & 1))
			break;
		if (i == 4)
			ret = -EBUSY;
	}
	*count = rd(r, COUNT) | rd(r, COUNT + 1) << 16;
	wr(r, COUNT_REQ, req & ~COUNT_REQ_RD);
	return ret;
}

static int mercury6_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct mercury6_rtc *r = dev_get_drvdata(dev);
	u32 base, check, mark, count;
	int ret;

	ret = get(r, REQ_BASE_RD, &base) ?: get(r, REQ_CHECK_RD, &check) ?: get(r, REQ_MARK_RD, &mark);
	if (ret)
		return ret;
	if ((mark & 0xffff) != MARK || (check & 0xffff) != (base & 0xffff))
		return -EINVAL;		/* never set */
	ret = get_count(r, &count);
	if (ret)
		return ret;
	rtc_time64_to_tm(min_t(u64, (u64)base + count / COUNTS_PER_S, U32_MAX), tm);
	return 0;
}

/*
 * The base goes over and the counter restarts with the base still requested (the sequence the device is known to
 * answer); the marks follow, so a set cut short reads as never set.
 */
static int mercury6_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct mercury6_rtc *r = dev_get_drvdata(dev);
	time64_t t = rtc_tm_to_time64(tm);
	u16 req;
	int ret;

	if (t > U32_MAX)
		return -ERANGE;
	wr(r, TO_RTC, t & 0xffff);
	wr(r, TO_RTC + 1, t >> 16);
	req = rd(r, REQ);
	wr(r, REQ, req | REQ_BASE_WR);
	ret = cross(r);
	if (!ret) {
		wr(r, REQ, req | REQ_BASE_WR | REQ_COUNT_RST);
		ret = cross(r);
	}
	wr(r, REQ, req);
	if (ret)
		return ret;
	wr(r, SET, rd(r, SET) & ~SET_PENDING);
	return put(r, REQ_CHECK_WR, t & 0xffff) ?: put(r, REQ_MARK_WR, MARK);
}

static const struct rtc_class_ops mercury6_rtc_ops = {
	.read_time = mercury6_rtc_read_time,
	.set_time = mercury6_rtc_set_time,
};

static int mercury6_rtc_probe(struct platform_device *pdev)
{
	struct mercury6_rtc *r;
	struct rtc_device *rtc;

	r = devm_kzalloc(&pdev->dev, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	r->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(r->base))
		return PTR_ERR(r->base);
	platform_set_drvdata(pdev, r);

	rtc = devm_rtc_allocate_device(&pdev->dev);
	if (IS_ERR(rtc))
		return PTR_ERR(rtc);
	rtc->ops = &mercury6_rtc_ops;
	rtc->range_max = U32_MAX;
	return devm_rtc_register_device(rtc);
}

static const struct of_device_id mercury6_rtc_of_match[] = {
	{ .compatible = "sstar,mercury6-rtc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mercury6_rtc_of_match);

static struct platform_driver mercury6_rtc_driver = {
	.probe = mercury6_rtc_probe,
	.driver = {
		.name = "mercury6-rtc",
		.of_match_table = mercury6_rtc_of_match,
	},
};
module_platform_driver(mercury6_rtc_driver);

MODULE_DESCRIPTION("SigmaStar Mercury6 RTC");
MODULE_LICENSE("GPL");
