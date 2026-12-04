// SPDX-License-Identifier: GPL-2.0
/*
 * The control endpoint. The controller answers some standard requests here (the address, GET_STATUS, the endpoint
 * halts, the USB-IF test modes); the rest goes to the gadget driver. A data stage then moves one packet per ep0
 * interrupt; the phase says which way.
 */
#include <linux/delay.h>
#include "udc.h"
#include "trace.h"

static inline void ep0_csr(u8 v)
{
	core_wr8(EP0_CSR, v);
}

/* a control transfer is over: ep0 waits for the next SETUP */
static void ep0_idle(struct udc *udc)
{
	udc->ep0 = EP0_SETUP;
	udc->ep0_hold = false;
}

/* the phase's next step for ep0's first request; true when the request is finished and given back */
bool ep0_start(struct udc_ep *ep, struct udc_req *req, u32 left)
{
	struct udc *udc = ep->udc;
	u8 csr = core_rd8(EP0_CSR);
	bool done = false;

	switch (udc->ep0) {
	case EP0_SETUP:		/* no transfer under way: the request waits */
		break;
	case EP0_STATUS:
		/* the function's answer to a no-data request; a held status stage is let go */
		if (udc->ep0_hold)
			ep0_csr(EP0_RX_SERVICED);
		ep0_idle(udc);
		ep_give_back(ep, req, 0);
		done = true;
		break;
	case EP0_IN:
		if (csr & EP0_TX_READY)
			break;
		done = fifo_write(ep, req, min_t(u32, left, ep->ep.maxpacket));
		if (done) {
			ep_give_back(ep, req, 0);
			ep0_csr(EP0_TX_READY | EP0_DATA_END);
			ep0_idle(udc);
		} else {
			ep0_csr(EP0_TX_READY);
		}
		break;
	case EP0_OUT:
		if (!(csr & EP0_RX_READY))
			break;
		{
			u16 got = core_rd16(EP0_COUNT);

			if (got > left) {	/* more than the request has room for: the transfer fails */
				pr_warn("udc: ep0: %u bytes came for a request with room for %u, stalled\n", got, left);
				ep_give_back(ep, req, -EOVERFLOW);
				ep0_csr(EP0_RX_SERVICED | EP0_SEND_STALL);
				ep0_idle(udc);
				done = true;
				break;
			}
			done = fifo_read(ep, req, got);
		}
		if (done) {
			ep_give_back(ep, req, 0);
			ep0_csr(EP0_RX_SERVICED | EP0_DATA_END);
			ep0_idle(udc);
		} else {
			ep0_csr(EP0_RX_SERVICED);
		}
		break;
	}
	ep->busy = 0;
	return done;
}

/*
 * GET_STATUS answered from the controller's own state: the device's, an interface's (none), an enabled endpoint's
 * halt. False for anything else, which goes on to the gadget driver.
 */
static bool ep0_get_status(struct udc *udc, const struct usb_ctrlrequest *r)
{
	u16 index = le16_to_cpu(r->wIndex);
	struct udc_ep *ep;
	u8 st;

	if (le16_to_cpu(r->wLength) != 2)
		return false;
	switch (r->bRequestType & USB_RECIP_MASK) {
	case USB_RECIP_DEVICE:
		st = udc->status;
		break;
	case USB_RECIP_INTERFACE:
		st = 0;
		break;
	case USB_RECIP_ENDPOINT:
		ep = udc_find_ep(udc, index & USB_ENDPOINT_NUMBER_MASK, index & USB_DIR_IN);
		if (!ep)
			return false;
		if (!ep->num)
			st = !!(core_rd8(EP0_CSR) & EP0_SEND_STALL);
		else if (ep_in(ep))
			st = !!(core_rd8(TX_CSR(ep->num)) & TX_SEND_STALL);
		else
			st = !!(core_rd8(RX_CSR(ep->num)) & RX_SEND_STALL);
		break;
	default:
		return false;
	}
	ep0_csr(EP0_RX_SERVICED);
	/* [I] whether the controller needs this pause before the FIFO write is not known */
	udelay(5);
	core_wr8(FIFO(0), st);
	core_wr8(FIFO(0), 0);
	ep0_csr(EP0_TX_READY | EP0_DATA_END);
	return true;
}

/* SET_FEATURE(TEST_MODE): the port sends the selected signal until the next power-up */
static void ep0_test_mode(u8 selector)
{
	/* the test packet of USB 2.0 §7.1.20, without its PID and CRC */
	static const u8 packet[53] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
		0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee,
		0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x7f, 0xbf, 0xdf, 0xef, 0xf7, 0xfb, 0xfd,
		0xfc, 0x7e, 0xbf, 0xdf, 0xef, 0xf7, 0xfb, 0xfd, 0x7e,
	};

	switch (selector) {
	case USB_TEST_J:
		pr_info("udc: test mode J\n");
		core_wr8(TEST_MODE, TM_J);
		break;
	case USB_TEST_K:
		pr_info("udc: test mode K\n");
		core_wr8(TEST_MODE, TM_K);
		break;
	case USB_TEST_SE0_NAK:
		pr_info("udc: test mode SE0 NAK\n");
		core_wr8(TEST_MODE, TM_SE0_NAK);
		break;
	case USB_TEST_PACKET:
		pr_info("udc: test mode packet\n");
		core_wr8(TEST_MODE, TM_PACKET);
		writesb(riu(BANK_CORE, FIFO(0)), packet, sizeof(packet));
		ep0_csr(EP0_TX_READY | EP0_DATA_END);
		break;
	default:
		pr_info("udc: test mode %u is not one this controller has\n", selector);
	}
}

/* SET_FEATURE / CLEAR_FEATURE(ENDPOINT_HALT) */
static bool ep0_halt_feature(struct udc *udc, const struct usb_ctrlrequest *r)
{
	u16 index = le16_to_cpu(r->wIndex);
	struct udc_ep *ep;
	int rc;

	if (r->bRequestType != USB_RECIP_ENDPOINT || le16_to_cpu(r->wValue) != USB_ENDPOINT_HALT || r->wLength)
		return false;
	ep = udc_find_ep(udc, index & 0x7f, index & USB_DIR_IN);
	rc = ep ? ep_halt_locked(ep, r->bRequest == USB_REQ_SET_FEATURE) : -EINVAL;
	/* a halt that was not set or cleared is the request's error */
	ep0_csr(rc ? EP0_RX_SERVICED | EP0_SEND_STALL : EP0_RX_SERVICED);
	return true;
}

/*
 * The standard requests the controller answers by itself; true when this one was. Each services the SETUP where the
 * hardware wants it: SET_ADDRESS after the new address is written.
 */
static bool ep0_answer(struct udc *udc, const struct usb_ctrlrequest *r)
{
	u16 value = le16_to_cpu(r->wValue);

	switch (r->bRequest) {
	case USB_REQ_SET_ADDRESS:
		if (r->bRequestType != USB_RECIP_DEVICE)
			return false;
		core_wr8(FADDR, value & 0x7f);	/* the controller takes it after the status stage */
		usb_gadget_set_state(&udc->gadget, USB_STATE_ADDRESS);
		ep0_csr(EP0_RX_SERVICED);
		return true;
	case USB_REQ_GET_STATUS:
		return ep0_get_status(udc, r);
	case USB_REQ_SET_FEATURE:
		if (r->bRequestType == USB_RECIP_DEVICE && value == USB_DEVICE_TEST_MODE) {
			ep0_csr(EP0_RX_SERVICED);
			ep0_test_mode(le16_to_cpu(r->wIndex) >> 8);
			return true;
		}
		return ep0_halt_feature(udc, r);
	case USB_REQ_CLEAR_FEATURE:
		return ep0_halt_feature(udc, r);
	}
	return false;
}

/*
 * A SETUP the controller answered here, or one for the gadget driver. The controller runs a no-data request's status
 * stage once the SETUP is serviced; SET_CONFIGURATION and SET_INTERFACE keep it unserviced until the function has
 * switched, which the function says by queueing its zero-length request. A request the driver refuses is stalled.
 */
static void ep0_setup(struct udc *udc)
{
	struct usb_ctrlrequest r;
	u8 got = core_rd8(EP0_COUNT);
	bool standard;
	int rc = -EOPNOTSUPP;

	if (got != sizeof(r)) {
		udc_trace(LT_EP0ERR, 0, udc->ep0, got, core_rd8(EP0_CSR), 0, 0);
		udc_trace_on = false;	/* the ring keeps what led here */
		pr_err("udc: ep0: a SETUP of %u bytes, stalled\n", got);
		ep0_csr(EP0_RX_SERVICED | EP0_SEND_STALL);
		return;
	}
	readsb(riu(BANK_CORE, FIFO(0)), &r, sizeof(r));
	udc_trace(LT_EP0SETUP, 0, udc->ep0, r.bRequestType | r.bRequest << 8 | le16_to_cpu(r.wValue) << 16,
		  le16_to_cpu(r.wIndex) | le16_to_cpu(r.wLength) << 16, 0, 0);
	ep0_idle(udc);
	standard = (r.bRequestType & USB_TYPE_MASK) == USB_TYPE_STANDARD;
	if (standard && ep0_answer(udc, &r))
		return;
	udc->ep0_hold = standard &&
		((r.bRequest == USB_REQ_SET_CONFIGURATION && r.bRequestType == USB_RECIP_DEVICE) ||
		 (r.bRequest == USB_REQ_SET_INTERFACE && r.bRequestType == USB_RECIP_INTERFACE));
	if (!udc->ep0_hold)
		ep0_csr(EP0_RX_SERVICED);
	if (!r.wLength)
		udc->ep0 = EP0_STATUS;
	else
		udc->ep0 = r.bRequestType & USB_DIR_IN ? EP0_IN : EP0_OUT;
	if (udc->driver && udc->driver->setup) {
		spin_unlock(&udc->lock);
		rc = udc->driver->setup(&udc->gadget, &r);
		spin_lock(&udc->lock);
	}
	if (rc >= 0)
		return;
	pr_info("udc: ep0: request %02x %02x refused (%d), stalled\n", r.bRequestType, r.bRequest, rc);
	ep0_csr(EP0_RX_SERVICED | EP0_SEND_STALL);
	ep0_idle(udc);
}

void ep0_irq(struct udc *udc)
{
	struct udc_ep *ep = &udc->ep[0];
	struct udc_req *req = ep_head(ep);
	u8 csr = core_rd8(EP0_CSR);

	udc_trace(LT_EP0, 0, udc->ep0, csr, core_rd8(EP0_COUNT), !req, (u32)req);
	if (csr & EP0_SENT_STALL) {
		ep_flush_queue(ep, -EPIPE);
		ep0_csr(0);
		ep0_idle(udc);
		ep->busy = 0;
		return;
	}
	if (csr & EP0_SETUP_END) {		/* the host ended the transfer early: its requests are cancelled */
		ep_flush_queue(ep, -ECONNRESET);
		ep0_csr(EP0_SETUP_END_SERVICED);
		ep0_idle(udc);
	}
	if (udc->ep0 == EP0_SETUP || udc->ep0 == EP0_STATUS) {
		if (csr & EP0_RX_READY)
			ep0_setup(udc);
	} else if ((req = ep_head(ep))) {
		ep->busy = 0;
		ep_start(ep, req);
	}
}
