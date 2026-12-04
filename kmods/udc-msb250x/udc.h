/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The USB device controller of Mercury6 (SSC8836): one controller, seven hardware endpoints, eight usb_eps — hardware
 * endpoint 5 has its own receive and transmit FIFOs and is offered as ep5in and ep5out.
 *
 * One request at a time runs on an endpoint: the head of its queue. The endpoint is `busy` while that request waits for
 * the controller (a packet in the FIFO, a DMA transfer, a granted receive), while it is halted, and while a completion
 * runs; the endpoint's interrupt, its DMA interrupt or the cleared halt makes it idle and starts the next request.
 */
#ifndef UDC_H
#define UDC_H

#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/usb/gadget.h>
#include "kernel.h"
#include "regs.h"

#define UDC_EPS		8	/* ep0..ep6 and ep5out */

struct udc;

struct udc_ep {
	struct usb_ep ep;
	struct udc *udc;
	struct list_head queue;
	u8 num;			/* the hardware endpoint */
	u16 fifo;		/* its FIFO bytes */
	u8 nak_slot;		/* a bulk OUT's NAK slot, 1 or 2; 0 none */
	unsigned busy:1;
	unsigned short_rx:1;	/* the last packet received was short: the next grant waits a microframe */
};

struct udc_req {
	struct usb_request req;
	struct list_head queue;
	unsigned in_fifo:1;	/* an IN request's last packet is in the FIFO; its TX interrupt gives it back */
	unsigned zlp:1;		/* `zero` on data that ends with a full packet: an empty packet ends the transfer */
	struct udc_ep *ep;	/* while on udc->done: its endpoint */
};

/* what ep0 waits for: a SETUP, the packets of a data stage, the function's zero-length request of a no-data one */
enum ep0_phase { EP0_SETUP, EP0_IN, EP0_OUT, EP0_STATUS };

struct udc {
	spinlock_t lock;
	struct usb_gadget gadget;
	struct usb_gadget_driver *driver;
	struct udc_ep ep[UDC_EPS];
	int irq;
	bool dma;		/* the requests are mapped and big transfers use the DMA channels */
	u16 status;		/* GET_STATUS(device) */
	enum ep0_phase ep0;
	bool ep0_hold;		/* the SETUP is left unserviced, so the controller holds its status stage */
	struct udc_req *dma_req[DMA_CHANNELS + 1];	/* the request each channel was programmed for */
	struct udc_ep *dma_ep[DMA_CHANNELS + 1];
	bool in_queue;		/* usb_ep_queue runs: a request it finishes waits on `done` for its completion */
	struct list_head done;
	struct tasklet_struct done_task;
};

static inline struct udc_ep *to_ep(struct usb_ep *ep)
{
	return container_of(ep, struct udc_ep, ep);
}

static inline struct udc_req *to_req(struct usb_request *req)
{
	return container_of(req, struct udc_req, req);
}

static inline bool ep_in(const struct udc_ep *ep)
{
	return ep->ep.desc && usb_endpoint_dir_in(ep->ep.desc);
}

static inline struct udc_req *ep_head(struct udc_ep *ep)
{
	return list_first_entry_or_null(&ep->queue, struct udc_req, queue);
}

/* the endpoint's USB address as the trace records it (0x80 | n for IN), 0 for ep0 */
static inline u8 ep_addr(const struct udc_ep *ep)
{
	return ep->ep.desc ? ep->ep.desc->bEndpointAddress : 0;
}

/* core.c */
struct udc_ep *udc_find_ep(struct udc *udc, u8 num, bool in);

/* ep.c */
extern const struct usb_ep_ops udc_ep_ops;
struct udc_req *ep_start(struct udc_ep *ep, struct udc_req *req);
void ep_kick(struct udc_ep *ep);
void ep_give_back(struct udc_ep *ep, struct udc_req *req, int status);
void ep_flush_queue(struct udc_ep *ep, int status);
void ep_done_task(unsigned long data);
int ep_halt_locked(struct udc_ep *ep, int value);
void ep_irq(struct udc_ep *ep);
bool fifo_write(struct udc_ep *ep, struct udc_req *req, u32 bytes);
bool fifo_read(struct udc_ep *ep, struct udc_req *req, u32 bytes);
void nak_release(u8 slot);
void nak_close(struct udc_ep *ep);

/* ep0.c */
void ep0_irq(struct udc *udc);
bool ep0_start(struct udc_ep *ep, struct udc_req *req, u32 left);

/* dma.c */
int dma_channel_of(struct udc *udc, struct udc_req *req);
int dma_start(struct udc_ep *ep, struct udc_req *req, u32 bytes);
bool dma_stop(struct udc *udc, struct udc_req *req);
void dma_free_ep(struct udc *udc, struct udc_ep *ep);
void dma_done(struct udc *udc, int ch);
int dma_map(struct udc *udc, struct usb_request *req, bool in);
void dma_unmap(struct udc *udc, struct usb_request *req, bool in);

#endif
