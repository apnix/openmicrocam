// SPDX-License-Identifier: GPL-2.0
/*
 * udc-msb250x: the USB 2.0 device controller of the YIZHAN 4K camera (SigmaStar SSC8836 / Mercury6). This file: the
 * platform device, the PHY and controller start, the interrupt, the bus events and the usb_gadget operations.
 * The hardware: docs/firmware/components/usb-gadget.md §2.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include "udc.h"
#include "trace.h"

#define UDC_NAME	"msb250x_udc"

/* the hardware endpoints and their FIFOs; only ep5 has a receive FIFO of its own beside its transmit one */
static const struct {
	const char *name;
	u8 num;
	u16 limit, fifo;
	struct usb_ep_caps caps;
} ep_table[UDC_EPS] = {
	{ "ep0",    0,   64,   64, USB_EP_CAPS(USB_EP_CAPS_TYPE_CONTROL, USB_EP_CAPS_DIR_ALL) },
	{ "ep1",    1, 1024, 8192, USB_EP_CAPS(USB_EP_CAPS_TYPE_ALL, USB_EP_CAPS_DIR_ALL) },
	{ "ep2",    2, 1024, 1024, USB_EP_CAPS(USB_EP_CAPS_TYPE_ALL, USB_EP_CAPS_DIR_ALL) },
	{ "ep3",    3,   64,   64, USB_EP_CAPS(USB_EP_CAPS_TYPE_ALL, USB_EP_CAPS_DIR_ALL) },
	{ "ep4",    4,  512,  512, USB_EP_CAPS(USB_EP_CAPS_TYPE_ALL, USB_EP_CAPS_DIR_ALL) },
	{ "ep5in",  5,  512,  512, USB_EP_CAPS((USB_EP_CAPS_TYPE_BULK | USB_EP_CAPS_TYPE_INT), USB_EP_CAPS_DIR_IN) },
	{ "ep6",    6,   64,   64, USB_EP_CAPS(USB_EP_CAPS_TYPE_ALL, USB_EP_CAPS_DIR_ALL) },
	{ "ep5out", 5,  512,  512, USB_EP_CAPS((USB_EP_CAPS_TYPE_BULK | USB_EP_CAPS_TYPE_INT), USB_EP_CAPS_DIR_OUT) },
};

static struct udc the_udc;

/* the enabled endpoint on hardware endpoint num in that direction; ep0 for 0 */
struct udc_ep *udc_find_ep(struct udc *udc, u8 num, bool in)
{
	int i;

	if (!num)
		return &udc->ep[0];
	for (i = 1; i < UDC_EPS; i++)
		if (udc->ep[i].num == num && udc->ep[i].ep.desc && ep_in(&udc->ep[i]) == in)
			return &udc->ep[i];
	return NULL;
}

/* --- the PHY --- */

/* the PHY's register settings for device use, by byte: bits cleared, bits set */
static const struct { u8 reg, clear, set; } phy_settings[] = {
	{ 0x06, 0x60, 0x40 },	/* HS transmit current forced on */
	{ 0x03, 0x10, 0x28 },	/* the disconnect window */
	{ 0x07, 0x02, 0x00 },	/* the improved CDR off */
	{ 0x09, 0x00, 0x81 },	/* receive: dead-lock guard, inter-symbol interference */
	{ 0x15, 0x00, 0x20 },	/* the chirp source */
	{ 0x0b, 0x00, 0x80 },	/* the clock inverted for timing */
	{ 0x04, 0x00, 0x80 },	/* glitch guard */
	{ UTMI_EYE, 0x70, 0x30 },		/* TX swing 115 % */
	{ UTMI_CM_CURRENT, 0x38, 0x10 },	/* common-mode current 110 % */
};

/*
 * The port's MIU windows, the port given to this controller, the PHY out of register override, its clock calibrated,
 * then its settings. The host controller's start has run on the same PHY before (it shares port 1).
 */
static int phy_start(void)
{
	static const u8 miu_sel[] = { 0x70, 0xef, 0xef, 0xef };
	unsigned int i;
	u8 v;
	int rc;

	wr8(BANK_USBC, USBC_MIU_SEL0, miu_sel[0]);
	wr8(BANK_USBC, USBC_MIU_SEL1, miu_sel[1]);
	wr8(BANK_USBC, USBC_MIU_SEL2, miu_sel[2]);
	wr8(BANK_USBC, USBC_MIU_SEL3, miu_sel[3]);
	mod8(BANK_USBC, USBC_MIU_PARTITION, 0, 0x01);
	pr_info("udc: MIU windows %02x %02x %02x %02x\n", miu_sel[0], miu_sel[1], miu_sel[2], miu_sel[3]);
	wr16(BANK_UTMI, 0x08, 0x0c2f);
	mod8(BANK_USBC, USBC_OWNER, 0x03, 0x02);
	if (rd16(BANK_UTMI, UTMI_OVERRIDE) != 0x0001) {
		wr16(BANK_UTMI, UTMI_OVERRIDE, 0x0001);
		mdelay(3);
	}
	mod8(BANK_UTMI, UTMI_CAL, 0, UTMI_CAL_START);
	mdelay(10);
	mod8(BANK_UTMI, UTMI_CAL, UTMI_CAL_START, 0);
	rc = readb_poll_timeout(riu(BANK_UTMI, UTMI_CAL), v, v & UTMI_CAL_DONE, 0, 10000);
	if (rc) {
		pr_err("udc: the PHY's calibration did not end\n");
		return rc;
	}
	for (i = 0; i < ARRAY_SIZE(phy_settings); i++)
		mod8(BANK_UTMI, phy_settings[i].reg, phy_settings[i].clear, phy_settings[i].set);
	mod16(BANK_UTMI, UTMI_EYE, 0x0380, 0x0200);	/* de-emphasis current 105 % */
	return 0;
}

/* --- the controller --- */

static void set_pullup(bool on)
{
	core_mod8(POWER, POWER_SOFT_CONNECT, on ? POWER_SOFT_CONNECT : 0);
	pr_info("udc: pull-up %s\n", on ? "on" : "off");
}

/* every interrupt off and cleared, the device off the bus */
static void udc_quiet(struct udc *udc)
{
	core_wr8(INT_BUS_ENABLE, 0);
	core_wr8(INT_TX_ENABLE, 0);
	core_wr8(INT_RX_ENABLE, 0);
	core_wr8(INT_BUS, core_rd8(INT_BUS));
	core_wr8(INT_TX, core_rd8(INT_TX));
	core_wr8(INT_RX, core_rd8(INT_RX));
	set_pullup(false);
	udc->gadget.speed = USB_SPEED_UNKNOWN;
}

/* the port's reset bits: the controller out of reset, its registers reachable */
static void port_reset(void)
{
	mod8(BANK_USBC, USBC_RESET, 0, USBC_CORE_RESET | USBC_SUSPEND);
	mod8(BANK_USBC, USBC_RESET, USBC_CORE_RESET, USBC_CORE_REGS_ON);
}

/* the controller reset and set up as a device, off the bus, with ep0's interrupts on */
static void core_start(struct udc *udc)
{
	core_mod8(CFG0_LO, CFG0_CORE_RUN, 0);
	core_mod8(CFG0_LO, 0, CFG0_CORE_RUN);
	core_mod8(CFG0_HI, 0, DM_PULL_DOWN);
	core_wr8(FADDR, 0);
	core_mod8(CFG6_HI, 0, CFG6_WRITE_CLEARS_INT | CFG6_SHORT_MODE | CFG6_BUS_OP_FIX | CFG6_WRITE_FIFO_CTRL);
	core_mod8(POWER, POWER_SUSPEND | POWER_SOFT_CONNECT | POWER_HS_ENABLE,
		  udc->gadget.max_speed == USB_SPEED_HIGH ? POWER_HS_ENABLE : 0);
	core_wr8(DEVCTL, 0);
	core_wr8(INT_BUS, (u8)~(BUS_CONNECT | BUS_SOF));
	core_rd8(INT_BUS);
	core_wr8(INDEX, 0);
	core_wr8(EP0_FLUSH, 0x01);
	core_wr8(INT_TX_ENABLE, 0x01);
	core_wr8(INT_RX_ENABLE, 0x01);
	core_rd8(INT_TX_ENABLE);
}

/* --- the interrupt --- */

static void bus_reset(struct udc *udc, u8 power)
{
	pr_info("udc: bus reset\n");
	/* while the reset runs: TX swing 105 %, de-emphasis 105 % */
	wr8(BANK_UTMI, UTMI_EYE, 0x10);
	wr8(BANK_UTMI, UTMI_EYE + 1, 0x02);
	if (udc->driver && udc->driver->disconnect && udc->gadget.state >= USB_STATE_DEFAULT) {
		spin_unlock(&udc->lock);
		udc->driver->disconnect(&udc->gadget);
		spin_lock(&udc->lock);
	}
	core_wr8(FADDR, 0);
	udc->ep0 = EP0_SETUP;
	if (power & POWER_HS_MODE) {
		udc->gadget.speed = USB_SPEED_HIGH;
		pr_info("udc: high speed\n");
		wr16(BANK_UTMI, UTMI_EYE, 0x0230);	/* swing 115 %, de-emphasis 105 % */
	} else {
		udc->gadget.speed = USB_SPEED_FULL;
		pr_info("udc: full speed\n");
		wr16(BANK_UTMI, UTMI_EYE, 0x0030);	/* swing 115 %, no de-emphasis */
	}
	nak_release(1);
	nak_release(2);
	usb_gadget_set_state(&udc->gadget, USB_STATE_DEFAULT);
}

static void bus_irq(struct udc *udc)
{
	u8 st = core_rd8(INT_BUS);
	u8 power;

	core_wr8(INT_BUS, st);
	power = core_rd8(POWER);
	if (st & BUS_RESET)
		bus_reset(udc, power);
	if ((st & BUS_RESUME)) {
		pr_info("udc: resume\n");
		if (udc->gadget.speed != USB_SPEED_UNKNOWN && udc->driver && udc->driver->resume) {
			spin_unlock(&udc->lock);
			udc->driver->resume(&udc->gadget);
			spin_lock(&udc->lock);
		}
	}
	if ((st & BUS_SUSPEND)) {
		pr_info("udc: suspend\n");
		if (udc->gadget.speed != USB_SPEED_UNKNOWN && udc->driver && udc->driver->suspend) {
			spin_unlock(&udc->lock);
			udc->driver->suspend(&udc->gadget);
			spin_lock(&udc->lock);
			udc->ep0 = EP0_SETUP;
			usb_gadget_set_state(&udc->gadget, USB_STATE_SUSPENDED);
		}
	}
}

/* a TX bit goes to the IN endpoint of that number, an RX bit to the OUT one */
static void ep_irqs(struct udc *udc)
{
	u8 rx = core_rd8(INT_RX);
	u8 tx = core_rd8(INT_TX);
	struct udc_ep *ep;
	u8 n;

	core_wr8(INT_RX, rx);
	core_wr8(INT_TX, tx);
	if (tx & BIT(0))
		ep0_irq(udc);
	for (n = 1; n < 7; n++) {
		if ((tx & BIT(n)) && (ep = udc_find_ep(udc, n, true)))
			ep_irq(ep);
		if ((rx & BIT(n)) && (ep = udc_find_ep(udc, n, false)))
			ep_irq(ep);
	}
}

static irqreturn_t udc_irq(int irq, void *data)
{
	struct udc *udc = data;
	unsigned long flags;
	u8 dma;
	int ch;

	spin_lock_irqsave(&udc->lock, flags);
	dma = core_rd8(DMA_INT);
	core_wr8(DMA_INT, dma);
	for (ch = 1; ch <= DMA_CHANNELS; ch++)
		if (dma & BIT(ch - 1))
			dma_done(udc, ch);
	bus_irq(udc);
	ep_irqs(udc);
	spin_unlock_irqrestore(&udc->lock, flags);
	return IRQ_HANDLED;
}

/* --- the usb_gadget operations --- */

static int udc_get_frame(struct usb_gadget *g)
{
	return core_rd16(FRAME);
}

static int udc_set_selfpowered(struct usb_gadget *g, int on)
{
	struct udc *udc = container_of(g, struct udc, gadget);

	if (on)
		udc->status |= BIT(USB_DEVICE_SELF_POWERED);
	else
		udc->status &= ~BIT(USB_DEVICE_SELF_POWERED);
	return 0;
}

static int udc_pullup(struct usb_gadget *g, int on)
{
	if (!(core_rd8(POWER) & POWER_SOFT_CONNECT) != !on)
		set_pullup(on);
	return 0;
}

static int udc_start(struct usb_gadget *g, struct usb_gadget_driver *driver)
{
	struct udc *udc = container_of(g, struct udc, gadget);

	udc->driver = driver;
	port_reset();
	core_start(udc);
	mdelay(1);
	pr_info("udc: started\n");
	return 0;
}

static int udc_stop(struct usb_gadget *g)
{
	struct udc *udc = container_of(g, struct udc, gadget);
	int i;

	for (i = 0; i < UDC_EPS; i++)
		udc->ep[i].ep.desc = NULL;
	udc->driver = NULL;
	port_reset();
	return 0;
}

static bool ep_fits(struct udc_ep *ep, struct usb_endpoint_descriptor *desc, int maxp, int mult)
{
	const struct usb_ep_caps *caps = &ep->ep.caps;
	bool type;

	switch (usb_endpoint_type(desc)) {
	case USB_ENDPOINT_XFER_ISOC:
		type = caps->type_iso;
		break;
	case USB_ENDPOINT_XFER_BULK:
		type = caps->type_bulk;
		break;
	case USB_ENDPOINT_XFER_INT:
		type = caps->type_int;
		break;
	default:
		type = caps->type_control;
	}
	return type && (usb_endpoint_dir_in(desc) ? caps->dir_in : caps->dir_out) && !ep->ep.claimed &&
	       maxp <= ep->ep.maxpacket_limit && maxp * mult <= ep->fifo;
}

/*
 * The endpoint for a function's descriptor: the one with the smallest packet limit that fits, the later among equals
 * (the order the gadgets were built against). ep5in and ep5out come only when no endpoint with a FIFO of its own fits:
 * their FIFOs overlap, a packet received on ep5out overwrites the one waiting on ep5in, so the pair serves only a
 * function that never has a packet waiting both ways (bulk-only mass storage), never a network.
 */
static struct usb_ep *udc_match_ep(struct usb_gadget *g, struct usb_endpoint_descriptor *desc,
				   struct usb_ss_ep_comp_descriptor *comp)
{
	struct udc *udc = container_of(g, struct udc, gadget);
	int maxp = usb_endpoint_maxp(desc) & 0x7ff;
	int mult = usb_endpoint_maxp_mult(desc);
	struct udc_ep *best = NULL;
	int pass, i;

	if (!maxp)
		maxp = usb_endpoint_xfer_isoc(desc) ? 1024 : usb_endpoint_xfer_bulk(desc) ? 512 : 64;
	for (pass = 0; pass < 2 && !best; pass++) {
		for (i = 1; i < UDC_EPS; i++) {
			struct udc_ep *ep = &udc->ep[i];
			bool half = ep->ep.caps.dir_in != ep->ep.caps.dir_out;

			if (half != (pass == 1) || !ep_fits(ep, desc, maxp, mult))
				continue;
			if (!best || best->ep.maxpacket_limit >= ep->ep.maxpacket_limit)
				best = ep;
		}
	}
	if (!best) {
		pr_err("udc: no endpoint for %d x %d bytes\n", mult, maxp);
		return NULL;
	}
	printk(KERN_DEBUG "udc: %s for %d x %d bytes\n", best->ep.name, mult, maxp);
	return &best->ep;
}

static const struct usb_gadget_ops udc_gadget_ops = {
	.get_frame		= udc_get_frame,
	.set_selfpowered	= udc_set_selfpowered,
	.pullup			= udc_pullup,
	.udc_start		= udc_start,
	.udc_stop		= udc_stop,
	.match_ep		= udc_match_ep,
};

/* --- the platform device --- */

static void eps_init(struct udc *udc)
{
	int i;

	INIT_LIST_HEAD(&udc->gadget.ep_list);
	for (i = 0; i < UDC_EPS; i++) {
		struct udc_ep *ep = &udc->ep[i];

		ep->ep.name = ep_table[i].name;
		ep->ep.ops = &udc_ep_ops;
		ep->ep.caps = ep_table[i].caps;
		ep->num = ep_table[i].num;
		ep->fifo = ep_table[i].fifo;
		ep->udc = udc;
		INIT_LIST_HEAD(&ep->queue);
		INIT_LIST_HEAD(&ep->ep.ep_list);
		usb_ep_set_maxpacket_limit(&ep->ep, ep_table[i].limit);
		if (i)
			list_add_tail(&ep->ep.ep_list, &udc->gadget.ep_list);
	}
	udc->gadget.ep0 = &udc->ep[0].ep;
}

static int udc_probe(struct platform_device *pdev)
{
	struct udc *udc = &the_udc;
	int rc;

	spin_lock_init(&udc->lock);
	udc->gadget.ops = &udc_gadget_ops;
	udc->gadget.max_speed = USB_SPEED_HIGH;
	udc->gadget.name = UDC_NAME;
	udc->gadget.dev.init_name = "gadget";
	udc->gadget.dev.parent = &pdev->dev;
	platform_set_drvdata(pdev, udc);
	udc_quiet(udc);
	eps_init(udc);
	INIT_LIST_HEAD(&udc->done);
	tasklet_init(&udc->done_task, ep_done_task, (unsigned long)udc);
	udc->irq = irq_of_parse_and_map(pdev->dev.of_node, 0);
	rc = request_irq(udc->irq, udc_irq, 0, UDC_NAME, udc);
	if (rc) {
		pr_err("udc: irq %d refused (%d)\n", udc->irq, rc);
		return rc;
	}
	pr_info("udc: %s, irq %d\n", pdev->name, udc->irq);
	udc->dma = !dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	rc = phy_start();
	if (rc)
		goto free_irq;
	udc_trace_add(&pdev->dev);
	rc = usb_add_gadget_udc(&pdev->dev, &udc->gadget);
	if (rc) {
		pr_err("udc: the gadget was not added (%d)\n", rc);
		udc_trace_remove(&pdev->dev);
		goto free_irq;
	}
	usb_gadget_set_state(&udc->gadget, USB_STATE_POWERED);
	pr_info("udc: ready\n");
	return 0;
free_irq:
	free_irq(udc->irq, udc);
	return rc;
}

static udc_remove_t udc_remove(struct platform_device *pdev)
{
	struct udc *udc = platform_get_drvdata(pdev);

	usb_del_gadget_udc(&udc->gadget);
	free_irq(udc->irq, udc);
	tasklet_kill(&udc->done_task);
	udc_trace_remove(&pdev->dev);
	pr_info("udc: removed\n");
	return UDC_REMOVED;
}

#ifdef CONFIG_PM
static int udc_suspend(struct platform_device *pdev, pm_message_t state)
{
	udc_quiet(platform_get_drvdata(pdev));
	core_wr8(POWER, 0);
	return 0;
}

static int udc_resume(struct platform_device *pdev)
{
	struct udc *udc = platform_get_drvdata(pdev);

	if (udc->driver) {
		core_start(udc);
		mdelay(1);
	}
	return 0;
}
#endif

static const struct of_device_id udc_of_match[] = {
	{ .compatible = "sstar,infinity-udc" },
	{ }
};

static struct platform_driver udc_driver = {
	.probe	= udc_probe,
	.remove	= udc_remove,
#ifdef CONFIG_PM
	.suspend = udc_suspend,
	.resume	= udc_resume,
#endif
	.driver	= {
		.name		= "soc:Sstar-udc",
		.of_match_table	= udc_of_match,
	},
};
module_platform_driver(udc_driver);

MODULE_DESCRIPTION("Mercury6 USB device controller");
MODULE_LICENSE("GPL");
