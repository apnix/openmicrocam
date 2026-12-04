// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_i2c — the I2C master of the SigmaStar Mercury6 (SSC8836), six ports. Shared definitions of
 * the controller (iic_hw.c), the driver (iic_drv.c) and the border with Linux (iic_linux.h).
 * The hardware and the stock driver it replaces: docs/firmware/components/kernel-platform.md §8.
 */
#ifndef MICROCAM_IIC_H
#define MICROCAM_IIC_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/io.h>
#include <linux/i2c.h>

#define IIC_PORTS	6
#define IIC_DMA_SIZE	4096	/* one coherent buffer per port */

/*
 * A port's register window, byte addresses: byte b sits at (b >> 1) * 4 + (b & 1) of the window,
 * a 16-bit pair at (b >> 1) * 4.
 */
enum {
	IIC_CTL = 0x00,		/* 0: hold in reset, 1: DMA owns the bus, 2: (cleared), 3, 5, 6: (set) */
	IIC_GO_START = 0x02,	/* 0: issue a start condition */
	IIC_GO_STOP = 0x03,	/* 0: issue a stop condition */
	IIC_TX = 0x04,		/* the byte to shift out */
	IIC_TX_NAK = 0x05,	/* 0: the receiver answered NAK */
	IIC_RX = 0x06,		/* the byte shifted in */
	IIC_GO_RX = 0x07,	/* 0: shift one byte in, 1: answer it with NAK */
	IIC_EVENT = 0x08,	/* 0: a step finished; write 1 to clear */
	IIC_STATE = 0x0a,	/* bus state machine, 0 = idle */
	IIC_CNT_STOP = 0x10,	/* six 16-bit timing counts, in source clock cycles */
	IIC_CNT_HIGH = 0x12,
	IIC_CNT_LOW = 0x14,
	IIC_CNT_SDA = 0x16,
	IIC_CNT_START = 0x18,
	IIC_CNT_LATCH = 0x1a,
	IIC_DMA_ON = 0x20,	/* 0: DMA engine on */
	IIC_DMA_CTL = 0x40,	/* 1: engine reset, 2: done interrupt, 3: memory port reset, 4: (config) */
	IIC_DMA_MIU = 0x42,	/* 32-bit memory address of the buffer, as the MIU sees it */
	IIC_DMA_MODE = 0x46,	/* 5: no stop at the end, 6: read, 7: (config) */
	IIC_DMA_DONE = 0x48,	/* 0: transfer finished; write 1 to clear */
	IIC_DMA_CMD = 0x4a,	/* up to 7 command bytes sent before the data */
	IIC_DMA_CMD_LEN = 0x52,
	IIC_DMA_LEN = 0x54,	/* 32-bit data length */
	IIC_DMA_COUNT = 0x58,	/* 32-bit bytes moved */
	IIC_DMA_SLAVE = 0x5c,	/* 16-bit, 7-bit address in the low byte; high byte 2: 10-bit (config) */
	IIC_DMA_GO = 0x5e,	/* 0: start the transfer */
	IIC_DMA_MIU_SEL = 0x60,
};

struct iic_port {
	unsigned int nr;		/* the port, DT i2c-group */
	unsigned int mode;		/* pad mode, DT i2c-padmux */
	unsigned int speed;		/* DT i2c-speed, index into the speed table */
	bool dma;			/* transfers go through the DMA engine */
	void __iomem *regs;		/* the port's window */
	void __iomem *chiptop;		/* the pad select bank */
	struct device *dev;
	struct mutex lock;		/* one transfer at a time */
	u8 *buf;			/* DMA buffer */
	dma_addr_t buf_bus;
	unsigned int byte_spin;		/* spin before a byte-path read, by speed */
	unsigned int dma_spin;		/* spin between polls of the DMA engine, by speed */
	struct i2c_adapter adap;
};

extern struct iic_port *iic_port_table[IIC_PORTS];

/* The SigmaStar interface the stock kernel exported (iic_drv.c). mhal's handle: the port it asked for, the
 * adapter it got. A slave of the MDrv_* calls: the port in bits 8-10, the address shifted left by one below. */
struct cam_i2c_handle {
	int port;
	struct i2c_adapter *adap;
};

int ms_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num);
int CamI2cOpen(struct cam_i2c_handle *h, int port);
int CamI2cClose(struct cam_i2c_handle *h);
int CamI2cTransfer(struct cam_i2c_handle *h, struct i2c_msg *msgs, int num);
int MDrv_HWI2C_WriteBytes(u16 slave, u8 cmd_len, u8 *cmd, u32 len, u8 *data);
int MDrv_HWI2C_ReadBytes(u16 slave, u8 cmd_len, u8 *cmd, u32 len, u8 *data);
void MDrv_HW_IIC_Init(void *bank, void *chiptop, int port, void *clkgen, int mode, int speed, int dma);

/* iic_hw.c */
int iic_hw_setup(struct iic_port *p);
void iic_hw_release(struct iic_port *p);
void iic_hw_reset_pulse(struct iic_port *p, unsigned int us);
bool iic_hw_stop(struct iic_port *p);
int iic_hw_msg(struct iic_port *p, struct i2c_msg *m);
bool iic_hw_write(struct iic_port *p, u8 addr8, u8 cmd_len, const u8 *cmd, u32 len, const u8 *data);
bool iic_hw_read(struct iic_port *p, u8 addr8, u32 len, u8 *data);

#endif
