// SPDX-License-Identifier: GPL-2.0
/*
 * The controller's three DMA channels. A channel is lent to one request for one transfer and remembers that request:
 * its interrupt completes the request it moved, whatever the endpoint's queue holds by then, and a request taken off
 * the queue is first stopped on its channel. Called under udc->lock.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include "udc.h"
#include "trace.h"

#define DMA_MIN_BYTES	512	/* a shorter transfer goes through the FIFO by the CPU */

int dma_channel_of(struct udc *udc, struct udc_req *req)
{
	int ch;

	for (ch = 1; req && ch <= DMA_CHANNELS; ch++)
		if (udc->dma_req[ch] == req)
			return ch;
	return 0;
}

static void dma_release(struct udc *udc, int ch)
{
	core_wr16(DMA_CTRL(ch), 0);
	udc->dma_req[ch] = NULL;
	udc->dma_ep[ch] = NULL;
	if (core_rd16(DMA_CTRL(ch)) >> DMA_EP_SHIFT & 0xf)
		pr_err("udc: DMA channel %d keeps its endpoint after release\n", ch);
}

/* the endpoint's DMA request lines, set for a many-packet transfer, back off */
static void ep_dma_lines_off(struct udc_ep *ep)
{
	if (ep_in(ep))
		core_mod8(TX_CSR2(ep->num), TX2_DMA_MULTI, 0);
	else
		core_mod8(RX_CSR2(ep->num), RX2_DMA_MULTI, 0);
}

bool dma_stop(struct udc *udc, struct udc_req *req)
{
	int ch = dma_channel_of(udc, req);
	struct udc_ep *ep;
	int us;

	if (!ch)
		return false;
	ep = udc->dma_ep[ch];
	core_wr16(DMA_CTRL(ch), 0);
	for (us = 0; us < 1000 && (core_rd16(DMA_CTRL(ch)) & DMA_RUN); us++)
		udelay(1);
	if (core_rd16(DMA_CTRL(ch)) & DMA_RUN)
		pr_warn("udc: DMA channel %d still runs 1 ms after its stop\n", ch);
	core_wr8(DMA_INT, BIT(ch - 1));		/* its interrupt, if one is pending, is dropped */
	if (ep->ep.desc) {
		ep_dma_lines_off(ep);
		printk(KERN_DEBUG "udc: %s: DMA channel %d stopped, %u of %u bytes moved\n", ep->ep.name, ch,
		       req->req.actual, req->req.length);
	}
	udc->dma_req[ch] = NULL;
	udc->dma_ep[ch] = NULL;
	return true;
}

/* the channel the controller still has on this endpoint, if any, is taken back */
void dma_free_ep(struct udc *udc, struct udc_ep *ep)
{
	int ch;

	for (ch = 1; ch <= DMA_CHANNELS; ch++) {
		u16 ctrl = core_rd16(DMA_CTRL(ch));

		if ((ctrl >> DMA_EP_SHIFT & 0xf) == ep->num && !(ctrl & DMA_TO_HOST) == !ep_in(ep)) {
			dma_release(udc, ch);
			return;
		}
	}
}

/* 0 when the transfer runs (or already ran) on a channel; an error when the CPU is to move it */
int dma_start(struct udc_ep *ep, struct udc_req *req, u32 bytes)
{
	struct udc *udc = ep->udc;
	bool in = ep_in(ep);
	bool multi = usb_endpoint_xfer_bulk(ep->ep.desc) && bytes > ep->ep.maxpacket;
	u16 ctrl = DMA_RUN | DMA_IRQ | DMA_BURST | ep->num << DMA_EP_SHIFT | (in ? DMA_TO_HOST : 0) |
		   (multi ? DMA_MULTI : 0);
	u32 addr = req->req.dma + req->req.actual;
	int ch;

	if (dma_channel_of(udc, req)) {
		pr_warn_ratelimited("udc: %s: request %p is already on a DMA channel\n", ep->ep.name, &req->req);
		return 0;
	}
	if (bytes < DMA_MIN_BYTES)
		return -EINVAL;
	for (ch = 1; ch <= DMA_CHANNELS; ch++) {
		u16 c = core_rd16(DMA_CTRL(ch));

		if (!(c & DMA_RUN) && !(c >> DMA_EP_SHIFT & 0xf) && !udc->dma_req[ch])
			break;
	}
	if (ch > DMA_CHANNELS) {
		udc_trace(LT_DMASET, ep_addr(ep), 0, bytes, 0, ctrl, (u32)req);
		pr_warn_ratelimited("udc: %s: no free DMA channel\n", ep->ep.name);
		return -EBUSY;
	}
	udc_trace(LT_DMASET, ep_addr(ep), ch, bytes, addr, ctrl, (u32)req);
	udc->dma_req[ch] = req;
	udc->dma_ep[ch] = ep;
	if (in)
		core_mod8(TX_CSR2(ep->num), TX2_DMA_MULTI, multi ? TX2_DMA_MULTI : 0);
	else
		core_mod8(RX_CSR2(ep->num), RX2_DMA_MULTI, multi ? RX2_DMA_MULTI | RX2_NO_NYET : 0);
	core_wr32(DMA_ADDR(ch), addr);
	core_wr32(DMA_COUNT(ch), bytes);
	core_wr16(DMA_CTRL(ch), ctrl);
	return 0;
}

/* a bulk OUT transfer that ended: its last write reaches memory before the buffer is read */
static void dma_wait_written(struct udc_ep *ep, int ch)
{
	int n = 100000;

	while (!(core_rd8(CFG7_HI) & CFG7_DMA_WRITE_DONE) && --n)
		;
	if (!n)
		pr_warn_ratelimited("udc: %s: DMA channel %d: the write-done flag never came\n", ep->ep.name, ch);
}

static void dma_sync_for_cpu(struct udc *udc, struct usb_request *req, u32 offset, u32 len)
{
	dma_addr_t addr = req->dma;

#if UDC_DMA_TRANSLATE
	addr += MIU_BASE;
#endif
	dma_sync_single_range_for_cpu(udc->gadget.dev.parent, addr, offset, len, DMA_FROM_DEVICE);
}

/* channel ch finished, or its endpoint saw the short packet that ends it */
void dma_done(struct udc *udc, int ch)
{
	u16 ctrl = core_rd16(DMA_CTRL(ch));
	u32 addr = core_rd32(DMA_ADDR(ch));
	u32 left = core_rd32(DMA_COUNT(ch));
	struct udc_req *req = udc->dma_req[ch];
	struct udc_ep *ep = udc->dma_ep[ch];
	bool multi = ctrl & DMA_MULTI;
	bool last = false, bad = false;
	u32 moved = 0;
	u8 n;

	dma_release(udc, ch);
	if (!req || !ep) {
		udc_trace(LT_DMA_NOOWNER, (ctrl >> DMA_EP_SHIFT & 0xf) | (ctrl & DMA_TO_HOST) << 6, ch, ctrl, addr, left, 0);
		pr_warn_ratelimited("udc: DMA channel %d ended with no request (control %04x)\n", ch, ctrl);
		return;
	}
	udc_trace(LT_DMA_IN, ep_addr(ep), ch | ctrl << 8, addr, left, (u32)req, (u32)ep_head(ep));
	if (!ep->ep.desc)
		return;
	if (req != ep_head(ep)) {
		pr_warn_ratelimited("udc: %s: DMA channel %d ended for a request no longer first in the queue\n",
				    ep->ep.name, ch);
		req = NULL;
	}
	if (req && (ctrl & DMA_BUS_ERROR)) {
		pr_err("udc: %s: DMA channel %d: bus error, the request ends\n", ep->ep.name, ch);
		ep_dma_lines_off(ep);
		ep_give_back(ep, req, -EIO);
		ep->busy = 0;
		ep_kick(ep);
		return;
	}
	if (req) {
		u32 at = req->req.dma + req->req.actual;
		u16 mp = ep->ep.maxpacket;

		n = ep->num;
		if (addr < at || addr - at > req->req.length - req->req.actual) {
			pr_err_ratelimited("udc: %s: DMA channel %d stopped at %08x, outside the request (%08x + %u of %u)\n",
					   ep->ep.name, ch, addr, (u32)req->req.dma, req->req.actual, req->req.length);
			bad = true;
		} else {
			moved = addr - at;
		}
		if (ep_in(ep)) {
			u8 csr = core_rd8(TX_CSR(n));

			core_mod8(TX_CSR2(n), TX2_DMA_MULTI, 0);
			if (!multi || moved % mp)	/* the controller sends a full packet by itself, the rest on our word */
				core_wr8(TX_CSR(n), csr | TX_PKT_READY);
		} else {
			u8 csr = core_rd8(RX_CSR(n));
			u8 csr2 = core_rd8(RX_CSR2(n));

			core_wr8(RX_CSR2(n), csr2 & ~RX2_DMA_MULTI);
			if (!left) {
				if (usb_endpoint_xfer_bulk(ep->ep.desc)) {
					if (multi)
						nak_close(ep);
					dma_wait_written(ep, ch);
				}
				if (!multi || !(csr2 & RX2_DMA_REQ_MODE))
					core_wr8(RX_CSR(n), csr & ~RX_PKT_READY);
			}
			if (moved)
				dma_sync_for_cpu(udc, &req->req, req->req.actual, moved);
		}
		req->req.actual += moved;
		last = (req->req.actual == req->req.length && !req->zlp) || (!multi && moved % mp);
		udc_trace(LT_DMA_OUT, ep_addr(ep), ch, moved, req->req.actual, req->req.length, last | bad << 8 | 1 << 16);
		if (bad)
			ep_give_back(ep, req, -EIO);
		else if (last)
			ep_give_back(ep, req, 0);
	}
	/* an isochronous IN waits for its packet to leave: its TX interrupt starts the next request */
	if (!ep_in(ep) || !usb_endpoint_xfer_isoc(ep->ep.desc)) {
		ep->busy = 0;
		ep_kick(ep);
	}
}

/*
 * Every request of a data endpoint is mapped when queued. The controller reads what the CPU wrote only once it is in
 * the DRAM: the cache is cleaned and the MIU's write pipe drained before an IN transfer.
 */
int dma_map(struct udc *udc, struct usb_request *req, bool in)
{
	int rc = usb_gadget_map_request(&udc->gadget, req, in);

	if (rc)
		return rc;
	if (in && req->length)
		flush_for_device(req->buf, req->length);
#if UDC_DMA_TRANSLATE
	req->dma -= MIU_BASE;
#endif
	return 0;
}

void dma_unmap(struct udc *udc, struct usb_request *req, bool in)
{
#if UDC_DMA_TRANSLATE
	req->dma += MIU_BASE;
#endif
	usb_gadget_unmap_request(&udc->gadget, req, in);
}
