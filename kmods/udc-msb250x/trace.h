/* SPDX-License-Identifier: GPL-2.0 */
/* An event ring of the endpoint and DMA paths, written under udc->lock, read later through the platform device's sysfs file `microcam_trace`, each event with its time in
 * microseconds. Cheap enough to stay in.
 * `ep` is the endpoint's USB address (number | 0x80 for IN, 0 = ep0), shown as ep4in / ep2out; writing "f 84 02" records
 * only those endpoints (ep0 events always), "f" alone records all again. */
#ifndef UDC_TRACE_H
#define UDC_TRACE_H
#include <linux/types.h>
#include <linux/device.h>

enum microcam_tag {
    LT_DMA_IN = 1,  /* ep, ch | control<<8, a=DMA address reached, b=bytes left, c=its request, d=queue head */
    LT_DMA_OUT,     /* ep, ch, a=bytes moved, b=actual, c=length, d=last | bad<<8 | 1<<16 */
    LT_EP_IRQ,      /* ep, channel of the head, a=CSR | CSR2<<8, b=RX count, c=busy | NAK slot 1 control<<16, d=head */
    LT_RH,          /* ep, step (1 on DMA, 2 busy, 3 next, 10 IN, 20 OUT granted, 22 OUT read), a=bytes, b=CSR, c=busy, d=req */
    LT_DONE,        /* ep, DMA stopped, a=status, b=actual, c=length, d=req */
    LT_DMASET,      /* ep, ch (0 = none free), a=bytes, b=start, c=control, d=req */
    LT_OK2RCV,      /* the NAK slot's endpoint, slot, a=0, b=slot 1 control read back */
    LT_DMA_NOOWNER, /* endpoint address from the control word, ch, a=control */
    LT_QUEUE,       /* ep, 0, a=length, b=queue was empty, c=busy, d=req */
    LT_EP0,         /* 0, phase, a=CSR, b=count, c=queue empty, d=head */
    LT_EP0SETUP,    /* 0, phase, a=bRequestType | bRequest<<8 | wValue<<16, b=wIndex | wLength<<16 */
    LT_EP0ERR,      /* 0, phase, a=count, b=CSR; stops the ring */
    LT_HALT,        /* ep, value, a=CSR before, b=result (0, -EAGAIN = a transfer under way), c=busy after */
};

void __udc_trace(u8 tag, u8 ep, u16 x, u32 a, u32 b, u32 c, u32 d);
extern bool udc_trace_on;   /* write "off"/"on" to the sysfs file; off skips even the argument reads */
#define udc_trace(...) do { if (udc_trace_on) __udc_trace(__VA_ARGS__); } while (0)
int udc_trace_add(struct device *dev);
void udc_trace_remove(struct device *dev);
#endif
