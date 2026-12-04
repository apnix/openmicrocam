// SPDX-License-Identifier: GPL-2.0
/*
 * The data endpoints: the usb_ep operations, and the engine that moves the first request of an endpoint's queue
 * through the controller — by DMA when it is big enough and a channel is free, by the CPU through the FIFO otherwise.
 */
#include <linux/delay.h>
#include <linux/slab.h>
#include "udc.h"
#include "trace.h"

/* --- bulk OUT NAK slots: while a slot serves an endpoint, the controller NAKs the host's OUT until we grant a packet --- */

static u8 nak_endpoint(u8 slot)
{
	return slot == 1 ? core_rd8(NAK0_EP) & 0xf : slot == 2 ? core_rd8(CFG0_HI) & 0xf : 0;
}

static u8 nak_claim(void)
{
	u8 slot;

	for (slot = 1; slot <= 2; slot++)
		if (!nak_endpoint(slot))
			return slot;
	return 0;
}

static void nak_enable(u8 slot, u8 num)
{
	if (slot == 1) {
		core_wr8(NAK0_EP, num);
		core_wr16(NAK0_CTRL, NAK0_ENABLE);
	} else if (slot == 2) {
		core_wr8(CFG0_HI, NAK1_ENABLE | num);
		/* [I] the first write has these bits 0 already; whether the controller needs the second is not
		 * known */
		core_mod8(CFG0_HI, NAK1_OK2RCV | NAK1_ALLOW_ACK, 0);
		core_mod16(NAK1_COUNT, 0x1fff, 0);
	}
}

void nak_release(u8 slot)
{
	if (slot == 1) {
		core_mod8(NAK0_EP, 0x0f, 0);
		core_wr16(NAK0_CTRL, 0);
	} else if (slot == 2) {
		core_wr8(CFG0_HI, core_rd8(CFG0_HI) & DM_PULL_DOWN);
		core_mod16(NAK1_COUNT, 0x1fff, 0);
	}
}

/* the received-packet window of the slot ends: slot 0 counts afresh from its next grant */
void nak_close(struct udc_ep *ep)
{
	u8 slot = ep->nak_slot;

	if (slot == 1) {
		core_wr16(NAK0_CTRL, NAK0_ENABLE);
	} else if (slot == 2) {
		core_mod16(NAK1_COUNT, 0xe000, 0);
		core_wr8(CFG0_HI, core_rd8(CFG0_HI));
	}
	udc_trace(LT_OK2RCV, nak_endpoint(slot), slot, 0, core_rd16(NAK0_CTRL), 0, 0);
}

/* the host may send one packet; slot 0's control word is written back first, its received count with it */
static void nak_allow_ack(u8 slot)
{
	if (slot == 1) {
		core_wr16(NAK0_CTRL, core_rd16(NAK0_CTRL));
		core_wr16(NAK0_CTRL, core_rd16(NAK0_CTRL) | NAK0_ALLOW_ACK);
	} else if (slot == 2) {
		core_wr8(CFG0_HI, core_rd8(CFG0_HI));
		core_wr8(CFG0_HI, core_rd8(CFG0_HI) | NAK1_ALLOW_ACK);
	}
}

/* --- the FIFO by the CPU --- */

/*
 * A packet that is not full ends a transfer, both ways; so does the request's end, unless an IN request's `zero` still
 * owes the empty packet. True when this packet was the request's last.
 */
bool fifo_write(struct udc_ep *ep, struct udc_req *req, u32 bytes)
{
	if (bytes)
		writesb(riu(BANK_CORE, FIFO(ep->num)), req->req.buf + req->req.actual, bytes);
	req->req.actual += bytes;
	return bytes != ep->ep.maxpacket || (req->req.actual == req->req.length && !req->zlp);
}

bool fifo_read(struct udc_ep *ep, struct udc_req *req, u32 bytes)
{
	if (bytes)
		readsb(riu(BANK_CORE, FIFO(ep->num)), req->req.buf + req->req.actual, bytes);
	req->req.actual += bytes;
	return bytes != ep->ep.maxpacket || req->req.actual == req->req.length;
}

/* --- the engine --- */

static bool in_start(struct udc_ep *ep, struct udc_req *req, u32 left)
{
	const struct usb_endpoint_descriptor *desc = ep->ep.desc;
	u8 csr = core_rd8(TX_CSR(ep->num));
	u32 packet = ep->ep.maxpacket;

	if (!usb_endpoint_xfer_bulk(desc)) {
		packet *= usb_endpoint_maxp_mult(desc);		/* one service interval's worth */
		left = min(left, packet);
	}
	/* never into the FIFO under a halt: the controller drops the waiting packet when it answers STALL; the
	 * cleared halt starts the request */
	if (csr & (TX_PKT_READY | TX_SEND_STALL))
		return false;
	udc_trace(LT_RH, ep_addr(ep), 10, left, csr, ep->busy, (u32)req);
	if (ep->udc->dma && !dma_start(ep, req, left))
		return false;
	if (fifo_write(ep, req, min(left, packet)))
		req->in_fifo = 1;
	core_wr8(TX_CSR(ep->num), core_rd8(TX_CSR(ep->num)) | TX_PKT_READY);
	return false;
}

/*
 * A bulk OUT is granted one packet at a time: a window of several packets ran beside ep0 and shifted the SETUP read
 * of a control request by two bytes.
 */
static bool out_start(struct udc_ep *ep, struct udc_req *req, u32 left)
{
	u8 n = ep->num;
	u8 csr = core_rd8(RX_CSR(n));
	bool done = false;

	if (usb_endpoint_xfer_bulk(ep->ep.desc) && !(csr & RX_PKT_READY)) {
		if (ep->short_rx)
			udelay(125);	/* [I] whether the controller needs this pause is not known */
		udc_trace(LT_RH, ep_addr(ep), 20, left, csr, ep->busy, (u32)req);
		nak_allow_ack(ep->nak_slot);
		ep->short_rx = 0;
	}
	if (csr & RX_PKT_READY) {
		left = min_t(u32, left, core_rd16(RX_COUNT(n)));
		udc_trace(LT_RH, ep_addr(ep), 22, left, csr, ep->busy, (u32)req);
		if (!ep->udc->dma || dma_start(ep, req, left)) {
			done = fifo_read(ep, req, left);
			if (done)
				ep_give_back(ep, req, 0);
			core_wr8(RX_CSR(n), core_rd8(RX_CSR(n)) & ~RX_PKT_READY);
		}
	}
	return done;
}

/*
 * Moves the request on if the endpoint is idle. Returns the request while it stays queued, NULL when it was finished
 * at once and given back.
 */
struct udc_req *ep_start(struct udc_ep *ep, struct udc_req *req)
{
	u32 left = req->req.length - req->req.actual;
	bool done;

	if (dma_channel_of(ep->udc, req)) {
		udc_trace(LT_RH, ep_addr(ep), 1, 0, 0, ep->busy, (u32)req);
		return req;
	}
	if (req->in_fifo)
		return req;
	if (ep->busy) {
		udc_trace(LT_RH, ep_addr(ep), 2, 0, 0, ep->busy, (u32)req);
		return req;
	}
	ep->busy = 1;
	if (core_rd8(INT_BUS) & BUS_RESET)
		return req;
	if (!ep->num)
		done = ep0_start(ep, req, left);
	else if (ep_in(ep))
		done = in_start(ep, req, left);
	else
		done = out_start(ep, req, left);
	return done ? NULL : req;
}

/*
 * Starts the endpoint's next request. A request an OUT endpoint finishes at once (a packet already waiting, read by
 * the CPU) leaves the endpoint idle: the next one is started in its place, a bounded number of times.
 */
void ep_kick(struct udc_ep *ep)
{
	struct udc_req *req;
	int rounds = 15;

	while (rounds-- && (req = ep_head(ep))) {
		if (ep_start(ep, req) || !ep->num)
			return;
		udc_trace(LT_RH, ep_addr(ep), 3, 0, 0, ep->busy, (u32)req);
		ep->busy = 0;
	}
}

/*
 * usb_ep_queue returns before any completion runs (the gadget API): a request finished inside it waits on `done`.
 * They complete in the order they finished, before any request finished later.
 */
static void complete_done(struct udc *udc)
{
	struct udc_req *req;

	while ((req = list_first_entry_or_null(&udc->done, struct udc_req, queue))) {
		list_del_init(&req->queue);
		spin_unlock(&udc->lock);
		usb_gadget_giveback_request(&req->ep->ep, &req->req);
		spin_lock(&udc->lock);
	}
}

void ep_done_task(unsigned long data)
{
	struct udc *udc = (struct udc *)data;
	unsigned long flags;

	spin_lock_irqsave(&udc->lock, flags);
	complete_done(udc);
	spin_unlock_irqrestore(&udc->lock, flags);
}

/*
 * The one way a request leaves its queue: its DMA transfer stopped, its buffer unmapped, its status set, its
 * completion called. The endpoint is busy while the completion runs, so a request queued from it waits; a stopped
 * transfer leaves the endpoint idle.
 */
void ep_give_back(struct udc_ep *ep, struct udc_req *req, int status)
{
	struct udc *udc = ep->udc;
	unsigned int busy = ep->busy;
	bool stopped = dma_stop(udc, req);

	udc_trace(LT_DONE, ep_addr(ep), stopped, status, req->req.actual, req->req.length, (u32)req);
	list_del_init(&req->queue);
	if (ep->num && udc->dma)
		dma_unmap(udc, &req->req, ep_in(ep));
	req->req.status = status;
	if (udc->in_queue) {
		req->ep = ep;
		list_add_tail(&req->queue, &udc->done);
		tasklet_schedule(&udc->done_task);
		if (stopped)
			ep->busy = 0;
		return;
	}
	complete_done(udc);
	ep->busy = 1;
	spin_unlock(&udc->lock);
	usb_gadget_giveback_request(&ep->ep, &req->req);
	spin_lock(&udc->lock);
	ep->busy = stopped ? 0 : busy;
}

void ep_flush_queue(struct udc_ep *ep, int status)
{
	struct udc_req *req;

	while ((req = ep_head(ep)))
		ep_give_back(ep, req, status);
}

/*
 * A packet waits in an OUT endpoint's FIFO for its first request. It ends the transfer running on DMA channel ch, or
 * the request takes it now; after it the endpoint is idle, so the next packet is granted, unless a DMA transfer now
 * runs for the first request.
 */
static void out_packet(struct udc_ep *ep, struct udc_req *req, int ch)
{
	u16 count = core_rd16(RX_COUNT(ep->num));
	u16 mp = ep->ep.maxpacket;

	/* a bulk OUT's NAK window closes on a short packet and on the last one the request has room for */
	if (usb_endpoint_xfer_bulk(ep->ep.desc) && (count < mp || req->req.length - req->req.actual <= mp)) {
		nak_close(ep);
		if (count < mp)
			ep->short_rx = 1;
	}
	if (ch) {
		dma_done(ep->udc, ch);
		return;
	}
	ep->busy = 0;
	ep_start(ep, req);
	if (!dma_channel_of(ep->udc, ep_head(ep)))
		ep->busy = 0;
}

/* the endpoint's TX (IN) or RX (OUT) interrupt */
void ep_irq(struct udc_ep *ep)
{
	struct udc *udc = ep->udc;
	struct udc_req *req = ep_head(ep);
	int ch = dma_channel_of(udc, req);
	u8 n = ep->num;

	udc_trace(LT_EP_IRQ, ep_addr(ep), ch,
		  ep_in(ep) ? core_rd8(TX_CSR(n)) | core_rd8(TX_CSR2(n)) << 8 : core_rd8(RX_CSR(n)) | core_rd8(RX_CSR2(n)) << 8,
		  ep_in(ep) ? 0 : core_rd16(RX_COUNT(n)), ep->busy | core_rd16(NAK0_CTRL) << 16, (u32)req);
	if (ep_in(ep)) {
		u8 csr = core_rd8(TX_CSR(n));

		if (csr & TX_INCOMPLETE)
			printk(KERN_DEBUG "udc: %s: an isochronous packet was not sent\n", ep->ep.name);
		if (csr & TX_SENT_STALL) {
			core_wr8(TX_CSR(n), csr & ~TX_SENT_STALL);
			return;
		}
		if (!ch) {
			ep->busy = 0;
			/* TxPktRdy 0 too: a STALL's interrupt handled after the CLEAR_FEATURE that loaded the waiting
			 * request finds that request's packet still in the FIFO */
			if (req && req->in_fifo && !(csr & TX_PKT_READY))
				ep_give_back(ep, req, 0);
		}
	} else {
		u8 csr = core_rd8(RX_CSR(n));

		if (csr & RX_SENT_STALL) {
			core_wr8(RX_CSR(n), csr & ~RX_SENT_STALL);
			return;
		}
		if (req && (csr & RX_PKT_READY))
			out_packet(ep, req, ch);
	}
	ep_kick(ep);
}

/* --- the usb_ep operations --- */

static int udc_ep_enable(struct usb_ep *_ep, const struct usb_endpoint_descriptor *desc)
{
	struct udc_ep *ep = to_ep(_ep);
	struct udc *udc = ep->udc;
	unsigned long flags;
	u8 n = ep->num;
	bool iso;
	u16 maxp;

	if (!n || !desc || desc->bDescriptorType != USB_DT_ENDPOINT) {
		pr_err("udc: %s: not an endpoint this driver enables\n", _ep->name);
		return -EINVAL;
	}
	if (!udc->driver || udc->gadget.speed == USB_SPEED_UNKNOWN) {
		pr_err("udc: %s: enabled with no host\n", _ep->name);
		return -ESHUTDOWN;
	}
	iso = usb_endpoint_xfer_isoc(desc);
	maxp = usb_endpoint_maxp(desc);		/* the multiplier's bits too on 4.9, without them on 7.3 */
	spin_lock_irqsave(&udc->lock, flags);
	_ep->maxpacket = maxp & 0x7ff;
	_ep->mult = usb_endpoint_maxp_mult(desc);
	ep->nak_slot = 0;
	if (usb_endpoint_dir_in(desc)) {
		core_wr16(TX_MAXP(n), maxp);
		core_wr8(TX_CSR(n), TX_FLUSH | TX_CLEAR_TOGGLE);
		core_wr8(TX_CSR2(n), TX2_MODE_TX | (iso ? TX2_ISO : 0));
		core_mod8(INT_TX_ENABLE, 0, BIT(n));
	} else {
		if (usb_endpoint_xfer_bulk(desc)) {
			ep->nak_slot = nak_claim();
			nak_enable(ep->nak_slot, n);
		}
		core_wr16(RX_MAXP(n), maxp);
		core_wr8(RX_CSR(n), RX_FLUSH | RX_CLEAR_TOGGLE);
		core_wr8(RX_CSR2(n), iso ? RX2_ISO : 0);
		core_mod8(INT_RX_ENABLE, 0, BIT(n));
	}
	if (iso && !(core_rd8(POWER) & POWER_ISO_UPDATE))
		core_wr8(POWER, core_rd8(POWER) | POWER_ISO_UPDATE);
	ep->busy = 0;
	ep->short_rx = 0;
	pr_info("udc: %s: %s %s, %u-byte packets, %u-byte FIFO\n", _ep->name,
		usb_endpoint_xfer_bulk(desc) ? "bulk" : iso ? "isochronous" : "interrupt",
		usb_endpoint_dir_in(desc) ? "IN" : "OUT", _ep->maxpacket, ep->fifo);
	spin_unlock_irqrestore(&udc->lock, flags);
	return 0;
}

static int udc_ep_disable(struct usb_ep *_ep)
{
	struct udc_ep *ep = to_ep(_ep);
	struct udc *udc = ep->udc;
	unsigned long flags;
	u8 n = ep->num;

	if (!_ep->desc) {
		pr_info("udc: %s: not enabled\n", _ep->name);
		return -EINVAL;
	}
	spin_lock_irqsave(&udc->lock, flags);
	ep->busy = 1;
	dma_stop(udc, ep_head(ep));
	dma_free_ep(udc, ep);
	if (ep_in(ep)) {
		core_mod8(INT_TX_ENABLE, BIT(n), 0);
	} else {
		if (usb_endpoint_xfer_bulk(_ep->desc)) {
			nak_release(ep->nak_slot);
			ep->nak_slot = 0;
		}
		core_mod8(INT_RX_ENABLE, BIT(n), 0);
	}
	ep_flush_queue(ep, -ESHUTDOWN);
	_ep->desc = NULL;
	spin_unlock_irqrestore(&udc->lock, flags);
	printk(KERN_DEBUG "udc: %s: disabled\n", _ep->name);
	return 0;
}

static struct usb_request *udc_alloc_request(struct usb_ep *_ep, gfp_t gfp)
{
	struct udc_req *req = kzalloc(sizeof(*req), gfp);

	if (!req)
		return NULL;
	INIT_LIST_HEAD(&req->queue);
	return &req->req;
}

static void udc_free_request(struct usb_ep *_ep, struct usb_request *_req)
{
	struct udc_req *req = to_req(_req);

	WARN_ON(!list_empty(&req->queue));
	kfree(req);
}

/* why the request cannot be queued, 0 when it can */
static int queue_refusal(struct udc_ep *ep, struct udc_req *req)
{
	struct udc *udc = ep->udc;

	if (!udc->driver || udc->gadget.speed == USB_SPEED_UNKNOWN)
		return -ESHUTDOWN;
	if (ep->num && !ep->ep.desc) {
		pr_err("udc: %s: queue on a disabled endpoint\n", ep->ep.name);
		return -EINVAL;
	}
	if (!req->req.complete || (req->req.length && !req->req.buf) || !list_empty(&req->queue)) {
		pr_err("udc: %s: a request with no completion, no buffer or already queued\n", ep->ep.name);
		return -EINVAL;
	}
	return 0;
}

/* the request joins the endpoint's queue and starts when it is the first; a data endpoint's is mapped for DMA first */
static int udc_queue(struct usb_ep *_ep, struct usb_request *_req, gfp_t gfp)
{
	struct udc_ep *ep = to_ep(_ep);
	struct udc_req *req = to_req(_req);
	struct udc *udc = ep->udc;
	unsigned long flags;
	int rc;

	spin_lock_irqsave(&udc->lock, flags);
	rc = queue_refusal(ep, req);
	if (!rc && ep->num && udc->dma) {
		rc = dma_map(udc, _req, ep_in(ep));
		if (rc)
			pr_err("udc: %s: the request's buffer was not mapped for DMA (%d)\n", _ep->name, rc);
	}
	if (!rc) {
		_req->status = -EINPROGRESS;
		_req->actual = 0;
		req->in_fifo = 0;
		/* on ep0 only an IN stage reads it */
		req->zlp = _req->zero && _req->length && !(_req->length % _ep->maxpacket) &&
			   (!ep->num || (ep_in(ep) && !usb_endpoint_xfer_isoc(_ep->desc)));
		udc_trace(LT_QUEUE, ep_addr(ep), 0, _req->length, list_empty(&ep->queue), ep->busy, (u32)req);
		list_add_tail(&req->queue, &ep->queue);
		if (ep_head(ep) == req) {
			udc->in_queue = true;
			ep_kick(ep);
			udc->in_queue = false;
		}
	}
	spin_unlock_irqrestore(&udc->lock, flags);
	return rc;
}

static int udc_dequeue(struct usb_ep *_ep, struct usb_request *_req)
{
	struct udc_ep *ep = to_ep(_ep);
	struct udc_req *req = to_req(_req), *queued;
	struct udc *udc = ep->udc;
	unsigned long flags;
	int rc = -EINVAL;

	if (!udc->driver)
		return -ESHUTDOWN;
	spin_lock_irqsave(&udc->lock, flags);
	list_for_each_entry(queued, &ep->queue, queue)
		if (queued == req)
			rc = 0;
	if (!rc) {
		ep_give_back(ep, req, -ECONNRESET);
		if (_ep->desc)
			ep_kick(ep);	/* it may have been the one in flight */
	}
	spin_unlock_irqrestore(&udc->lock, flags);
	return rc;
}

/*
 * A halted endpoint is busy: nothing is started on it until the halt is cleared. An IN endpoint refuses the halt
 * while a request is queued or its FIFO holds a packet — the request's TX interrupt is still to come — and the
 * function tries again. Clearing a halt resets the data toggle, as CLEAR_FEATURE(ENDPOINT_HALT) requires, and starts
 * the request that waited.
 */
int ep_halt_locked(struct udc_ep *ep, int value)
{
	u8 n = ep->num;
	u8 before = 0;
	int rc = 0;

	if (n && !ep->ep.desc) {
		pr_err("udc: %s: halt on a disabled endpoint\n", ep->ep.name);
		return -EINVAL;
	}
	ep->busy = !!value;
	if (!n) {
		if (value)
			core_wr8(EP0_CSR, EP0_RX_SERVICED | EP0_SEND_STALL);
	} else if (!ep_in(ep)) {
		before = core_rd8(RX_CSR(n));
		if (value) {
			core_wr8(RX_CSR(n), before | RX_SEND_STALL);
		} else {
			core_wr8(RX_CSR(n), (before & ~(RX_SEND_STALL | RX_SENT_STALL)) | RX_CLEAR_TOGGLE);
			ep_kick(ep);	/* a bulk OUT gets its next packet only from a started request */
		}
	} else {
		before = core_rd8(TX_CSR(n));
		if (!value) {
			core_wr8(TX_CSR(n), (before & ~(TX_SEND_STALL | TX_SENT_STALL)) | TX_CLEAR_TOGGLE);
			ep_kick(ep);
		} else if ((before & TX_FIFO_NOT_EMPTY) || !list_empty(&ep->queue)) {
			pr_info("udc: %s: a transfer is under way, not halted\n", ep->ep.name);
			rc = -EAGAIN;
		} else {
			core_wr8(TX_CSR(n), before | TX_SEND_STALL);
		}
	}
	udc_trace(LT_HALT, ep_addr(ep), value, before, (u32)rc, ep->busy, 0);
	return rc;
}

/* functions halt and clear endpoints from their own threads */
static int udc_set_halt(struct usb_ep *_ep, int value)
{
	struct udc *udc = to_ep(_ep)->udc;
	unsigned long flags;
	int rc;

	spin_lock_irqsave(&udc->lock, flags);
	rc = ep_halt_locked(to_ep(_ep), value);
	spin_unlock_irqrestore(&udc->lock, flags);
	return rc;
}

const struct usb_ep_ops udc_ep_ops = {
	.enable		= udc_ep_enable,
	.disable	= udc_ep_disable,
	.alloc_request	= udc_alloc_request,
	.free_request	= udc_free_request,
	.queue		= udc_queue,
	.dequeue	= udc_dequeue,
	.set_halt	= udc_set_halt,
};
