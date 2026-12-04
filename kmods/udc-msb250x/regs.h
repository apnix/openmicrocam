/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The registers of Mercury6's (SSC8836) USB device port: the controller core (MUSB-style, with its own DMA channels
 * and bulk-OUT NAK slots), the port's UTMI PHY and its USBC bank. The hardware: docs/firmware/components/usb-gadget.md
 * §2.2-2.4.
 *
 * Each bank is a run of 16-bit registers, one to every 32-bit word of the static RIU mapping. A register is named here
 * by its byte number in the bank: the even byte is the low half of a word, the odd byte its high half.
 */
#ifndef UDC_REGS_H
#define UDC_REGS_H

#include <linux/io.h>
#include <linux/types.h>

#define RIU_BANK(b)		(0xFD000000UL + ((unsigned long)(b) << 9))
#define BANK_UTMI		RIU_BANK(0x1421)	/* the PHY */
#define BANK_USBC		RIU_BANK(0x1423)	/* the port: resets, owner, MIU windows */
#define BANK_CORE		RIU_BANK(0x1425)	/* the controller */

static inline void __iomem *riu(unsigned long bank, unsigned int byte)
{
	return (void __iomem *)(bank + ((byte & ~1u) << 1) + (byte & 1u));
}

static inline u8 rd8(unsigned long bank, unsigned int byte)
{
	return readb(riu(bank, byte));
}

static inline void wr8(unsigned long bank, unsigned int byte, u8 v)
{
	writeb(v, riu(bank, byte));
}

static inline u16 rd16(unsigned long bank, unsigned int byte)
{
	return readw(riu(bank, byte));
}

static inline void wr16(unsigned long bank, unsigned int byte, u16 v)
{
	writew(v, riu(bank, byte));
}

static inline void mod8(unsigned long bank, unsigned int byte, u8 clear, u8 set)
{
	wr8(bank, byte, (rd8(bank, byte) & ~clear) | set);
}

static inline void mod16(unsigned long bank, unsigned int byte, u16 clear, u16 set)
{
	wr16(bank, byte, (rd16(bank, byte) & ~clear) | set);
}

#define core_rd8(r)		rd8(BANK_CORE, r)
#define core_wr8(r, v)		wr8(BANK_CORE, r, v)
#define core_rd16(r)		rd16(BANK_CORE, r)
#define core_wr16(r, v)		wr16(BANK_CORE, r, v)
#define core_mod8(r, c, s)	mod8(BANK_CORE, r, c, s)
#define core_mod16(r, c, s)	mod16(BANK_CORE, r, c, s)

/* a 32-bit value in two 16-bit registers, low half first */
static inline void core_wr32(unsigned int byte, u32 v)
{
	core_wr16(byte, v & 0xffff);
	core_wr16(byte + 2, v >> 16);
}

static inline u32 core_rd32(unsigned int byte)
{
	return core_rd16(byte) | (u32)core_rd16(byte + 2) << 16;
}

/* --- the controller: common registers --- */
#define FADDR			0x00
#define POWER			0x01
#define  POWER_SUSPEND		0x02
#define  POWER_HS_MODE		0x10	/* the bus reset ended at high speed */
#define  POWER_HS_ENABLE	0x20
#define  POWER_SOFT_CONNECT	0x40	/* the D+ pull-up */
#define  POWER_ISO_UPDATE	0x80
#define INT_TX			0x02	/* bit n: endpoint n's IN side (bit 0: ep0) */
#define INT_RX			0x04	/* bit n: endpoint n's OUT side */
#define INT_TX_ENABLE		0x06
#define INT_RX_ENABLE		0x08
#define INT_BUS			0x0a
#define  BUS_SUSPEND		0x01
#define  BUS_RESUME		0x02
#define  BUS_RESET		0x04
#define  BUS_SOF		0x08
#define  BUS_CONNECT		0x10
#define INT_BUS_ENABLE		0x0b
#define FRAME			0x0c	/* 16-bit */
#define INDEX			0x0e
#define TEST_MODE		0x0f
#define  TM_SE0_NAK		0x01
#define  TM_J			0x02
#define  TM_K			0x04
#define  TM_PACKET		0x08
#define EP0_FLUSH		0x13	/* through INDEX 0 */
#define FIFO(n)			(0x20 + 4 * (n))
#define DEVCTL			0x60
#define CFG0_LO			0x80
#define  CFG0_CORE_RUN		0x01	/* 0 holds the core in reset */
#define CFG0_HI			0x81	/* NAK slot 1: endpoint in bits 3:0, its control in 6:4; bit 7 the D- pull-down */
#define  NAK1_ENABLE		0x10
#define  NAK1_ALLOW_ACK		0x20
#define  NAK1_OK2RCV		0x40
#define  DM_PULL_DOWN		0x80
#define NAK1_COUNT		0x82	/* 16-bit: the slot's packet count in bits 12:0 */
#define NAK0_EP			0x86	/* NAK slot 0: endpoint in bits 3:0 */
#define NAK0_CTRL		0x8a	/* 16-bit: count in bits 12:0, control above; reads back the packets received */
#define  NAK0_ENABLE		0x2000
#define  NAK0_ALLOW_ACK		0x4000
#define  NAK0_OK2RCV		0x8000
#define CFG6_HI			0x8d
#define  CFG6_WRITE_CLEARS_INT	0x08
#define  CFG6_SHORT_MODE	0x20
#define  CFG6_BUS_OP_FIX	0x40
#define  CFG6_WRITE_FIFO_CTRL	0x80
#define CFG7_HI			0x8f
#define  CFG7_DMA_WRITE_DONE	0x80	/* the last DMA write reached memory */

/* --- the controller: endpoint n's registers --- */
#define EP_BLOCK(n)		(0x100 + 0x10 * (n))
#define TX_MAXP(n)		(EP_BLOCK(n) + 0x0)	/* 16-bit wMaxPacketSize */
#define TX_CSR(n)		(EP_BLOCK(n) + 0x2)
#define  TX_PKT_READY		0x01
#define  TX_FIFO_NOT_EMPTY	0x02
#define  TX_FLUSH		0x08
#define  TX_SEND_STALL		0x10
#define  TX_SENT_STALL		0x20
#define  TX_CLEAR_TOGGLE	0x40
#define  TX_INCOMPLETE		0x80
#define TX_CSR2(n)		(EP_BLOCK(n) + 0x3)
#define  TX2_DMA_REQ_MODE	0x04
#define  TX2_DMA_REQ_ENABLE	0x10
#define  TX2_MODE_TX		0x20
#define  TX2_ISO		0x40
#define  TX2_AUTO_SET		0x80
#define  TX2_DMA_MULTI		(TX2_DMA_REQ_MODE | TX2_DMA_REQ_ENABLE | TX2_AUTO_SET)
#define RX_MAXP(n)		(EP_BLOCK(n) + 0x4)
#define RX_CSR(n)		(EP_BLOCK(n) + 0x6)
#define  RX_PKT_READY		0x01
#define  RX_FLUSH		0x10
#define  RX_SEND_STALL		0x20
#define  RX_SENT_STALL		0x40
#define  RX_CLEAR_TOGGLE	0x80
#define RX_CSR2(n)		(EP_BLOCK(n) + 0x7)
#define  RX2_DMA_REQ_MODE	0x08
#define  RX2_NO_NYET		0x10
#define  RX2_DMA_REQ_ENABLE	0x20
#define  RX2_ISO		0x40
#define  RX2_AUTO_CLEAR		0x80
#define  RX2_DMA_MULTI		(RX2_DMA_REQ_MODE | RX2_DMA_REQ_ENABLE | RX2_AUTO_CLEAR)
#define RX_COUNT(n)		(EP_BLOCK(n) + 0x8)	/* 16-bit */

/* ep0's own view of the same block */
#define EP0_CSR			TX_CSR(0)
#define  EP0_RX_READY		0x01
#define  EP0_TX_READY		0x02
#define  EP0_SENT_STALL		0x04
#define  EP0_DATA_END		0x08
#define  EP0_SETUP_END		0x10
#define  EP0_SEND_STALL		0x20
#define  EP0_RX_SERVICED	0x40
#define  EP0_SETUP_END_SERVICED	0x80
#define EP0_COUNT		RX_COUNT(0)

/* --- the controller's DMA channels 1..3 --- */
#define DMA_CHANNELS		3
#define DMA_INT			0x200	/* bit c-1: channel c finished */
#define DMA_CTRL(c)		(0x204 + 0x10 * ((c) - 1))	/* 16-bit */
#define  DMA_RUN		0x0001
#define  DMA_TO_HOST		0x0002	/* the channel reads memory into an IN FIFO */
#define  DMA_MULTI		0x0004	/* many packets, the endpoint's DMA request lines pace it */
#define  DMA_IRQ		0x0008
#define  DMA_EP_SHIFT		4	/* bits 7:4 the endpoint */
#define  DMA_BUS_ERROR		0x0100
#define  DMA_BURST		0x0600
#define DMA_ADDR(c)		(0x208 + 0x10 * ((c) - 1))	/* 32-bit, MIU address */
#define DMA_COUNT(c)		(0x20c + 0x10 * ((c) - 1))	/* 32-bit, bytes left */

/* --- the port (USBC bank) --- */
#define USBC_RESET		0x00
#define  USBC_CORE_RESET	0x04
#define  USBC_SUSPEND		0x08
#define  USBC_CORE_REGS_ON	0x40
#define USBC_OWNER		0x02	/* bits 1:0: 01 the host controller, 10 this one */
#define USBC_MIU_SEL0		0x14
#define USBC_MIU_SEL1		0x16
#define USBC_MIU_SEL2		0x17
#define USBC_MIU_SEL3		0x18
#define USBC_MIU_PARTITION	0x19

/* --- the PHY (UTMI bank) --- */
#define UTMI_OVERRIDE		0x00	/* 16-bit */
#define UTMI_CAL		0x3c
#define  UTMI_CAL_START		0x01
#define  UTMI_CAL_DONE		0x02
#define UTMI_EYE		0x2c	/* 16-bit: TX swing in bits 6:4, de-emphasis current in 9:7 */
#define UTMI_CM_CURRENT		0x2e	/* bits 5:3 */

/* bus addresses: the 4.9 kernel's DMA API gives physical ones, the controller reads the MIU */
#define MIU_BASE		0x20000000u

#endif
