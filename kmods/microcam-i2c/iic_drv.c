// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_i2c — the driver: one I2C adapter per DT port (compatible "sstar,i2c"), the transfer, and the
 * SigmaStar interface other kernel code calls (CamI2c*, MDrv_HW*), which the stock kernel exported.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "iic.h"
#include "iic_linux.h"

struct iic_port *iic_port_table[IIC_PORTS];

/*
 * The messages in order; one without data is skipped. A failed message stops the transfer with a
 * stop condition. A stop ends the transfer unless its last message with data carries flag 0x2.
 */
static int iic_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct iic_port *p = i2c_get_adapdata(adap);
	bool stop = true;
	int i, err;

	mutex_lock(&p->lock);
	iic_hw_reset_pulse(p, 1);
	for (i = 0; i < num; i++) {
		struct i2c_msg *m = &msgs[i];

		if (!m->len || !m->buf)
			continue;
		stop = !(m->flags & 0x2);
		err = iic_hw_msg(p, m);
		if (err) {
			iic_hw_stop(p);
			mutex_unlock(&p->lock);
			return err;
		}
	}
	if (stop)
		iic_hw_stop(p);
	mutex_unlock(&p->lock);
	return num;
}

static u32 iic_functionality(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm iic_algo = {
	.IIC_XFER = iic_xfer,
	.functionality = iic_functionality,
};

static void __iomem *window(struct platform_device *pdev, unsigned int i)
{
	struct resource *r = platform_get_resource(pdev, IORESOURCE_MEM, i);

	return r ? devm_ioremap(&pdev->dev, r->start, resource_size(r)) : NULL;
}

static int iic_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	u32 nr = 0, mode = 0, speed = 5, dma = (u32)-1;
	struct iic_port *p;
	int err;

	p = devm_kzalloc(&pdev->dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->regs = window(pdev, 0);
	p->chiptop = window(pdev, 1);
	if (!p->regs || !p->chiptop || !platform_get_resource(pdev, IORESOURCE_MEM, 2))
		return -ENOENT;
	of_property_read_u32(np, "i2c-group", &nr);
	of_property_read_u32(np, "i2c-padmux", &mode);
	of_property_read_u32(np, "i2c-speed", &speed);
	of_property_read_u32(np, "i2c-en-dma", &dma);
	if (nr >= IIC_PORTS || speed > 9 || iic_port_table[nr]) {
		dev_err(&pdev->dev, "port %u, speed %u: not usable\n", nr, speed);
		return -EINVAL;
	}
	p->dev = &pdev->dev;
	p->nr = nr;
	p->mode = mode;
	p->speed = speed;
	p->dma = dma == (u32)-1 ? nr != 0 : dma != 0;
	mutex_init(&p->lock);
	err = iic_hw_setup(p);
	if (err)
		return err;

	p->adap.owner = THIS_MODULE;
	p->adap.class = I2C_CLASS_DEPRECATED;
	p->adap.algo = &iic_algo;
	p->adap.dev.parent = &pdev->dev;
	p->adap.dev.of_node = np;
	p->adap.nr = nr;
	snprintf(p->adap.name, sizeof(p->adap.name), "Sstar I2C adapter %u", nr);
	i2c_set_adapdata(&p->adap, p);
	platform_set_drvdata(pdev, p);
	iic_port_table[nr] = p;
	err = i2c_add_numbered_adapter(&p->adap);
	if (err) {
		dev_err(&pdev->dev, "adapter %u not added: %d\n", nr, err);
		iic_port_table[nr] = NULL;
		iic_hw_release(p);
	}
	return err;
}

static IIC_REMOVE_RET iic_remove(struct platform_device *pdev)
{
	struct iic_port *p = platform_get_drvdata(pdev);

	i2c_del_adapter(&p->adap);
	iic_port_table[p->nr] = NULL;
	iic_hw_release(p);
	return IIC_REMOVE_OK;
}

static int iic_suspend(struct device *dev)
{
	struct iic_port *p = dev_get_drvdata(dev);

	i2c_lock_bus(&p->adap, I2C_LOCK_ROOT_ADAPTER);
	iic_hw_release(p);
	i2c_unlock_bus(&p->adap, I2C_LOCK_ROOT_ADAPTER);
	return 0;
}

static int iic_resume(struct device *dev)
{
	struct iic_port *p = dev_get_drvdata(dev);
	int err;

	i2c_lock_bus(&p->adap, I2C_LOCK_ROOT_ADAPTER);
	err = iic_hw_setup(p);
	i2c_unlock_bus(&p->adap, I2C_LOCK_ROOT_ADAPTER);
	return err;
}

static SIMPLE_DEV_PM_OPS(iic_pm, iic_suspend, iic_resume);

static const struct of_device_id iic_of_match[] = {
	{ .compatible = "sstar,i2c" },
	{ }
};
MODULE_DEVICE_TABLE(of, iic_of_match);

static struct platform_driver iic_driver = {
	.probe = iic_probe,
	.remove = iic_remove,
	.driver = {
		.name = "microcam-i2c",
		.of_match_table = iic_of_match,
		.pm = &iic_pm,
	},
};
module_platform_driver(iic_driver);

/* ---- the SigmaStar interface ---- */

/* The transfer under the name the stock kernel exported it by. */
int ms_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	return iic_xfer(adap, msgs, num);
}
EXPORT_SYMBOL(ms_i2c_xfer);

int CamI2cOpen(struct cam_i2c_handle *h, int port)
{
	h->adap = i2c_get_adapter(port);
	return 0;
}
EXPORT_SYMBOL(CamI2cOpen);

int CamI2cClose(struct cam_i2c_handle *h)
{
	if (h->adap)
		i2c_put_adapter(h->adap);
	h->adap = NULL;
	return 0;
}
EXPORT_SYMBOL(CamI2cClose);

/* After CamI2cClose the handle has no adapter: the stock call still transferred, ours refuses. */
int CamI2cTransfer(struct cam_i2c_handle *h, struct i2c_msg *msgs, int num)
{
	if (!h->adap)
		return -ENODEV;
	return i2c_transfer(h->adap, msgs, num);
}
EXPORT_SYMBOL(CamI2cTransfer);

/* The port a slave of the MDrv_* calls names; those calls return 1 done, 0 not. */
static struct iic_port *port_of(u16 slave)
{
	return slave < IIC_PORTS << 8 ? iic_port_table[slave >> 8] : NULL;
}

int MDrv_HWI2C_WriteBytes(u16 slave, u8 cmd_len, u8 *cmd, u32 len, u8 *data)
{
	struct iic_port *p = port_of(slave);

	if (!cmd)
		cmd_len = 0;
	if (!p || !data || !len || (p->dma && !cmd))
		return 0;
	return iic_hw_write(p, slave & 0xff, cmd_len, cmd, len, data);
}
EXPORT_SYMBOL(MDrv_HWI2C_WriteBytes);

int MDrv_HWI2C_ReadBytes(u16 slave, u8 cmd_len, u8 *cmd, u32 len, u8 *data)
{
	struct iic_port *p = port_of(slave);

	if (!p || !data || !len || (p->dma && !cmd))
		return 0;
	return iic_hw_read(p, slave & 0xff, len, data);
}
EXPORT_SYMBOL(MDrv_HWI2C_ReadBytes);

/* The port set up again from outside: a probed port only, at its DT pads and the given speed. */
void MDrv_HW_IIC_Init(void *bank, void *chiptop, int port, void *clkgen, int mode, int speed, int dma)
{
	struct iic_port *p = port >= 0 && port < IIC_PORTS ? iic_port_table[port] : NULL;

	if (!p || mode != (int)p->mode || speed < 0 || speed > 9)
		return;
	mutex_lock(&p->lock);
	iic_hw_release(p);
	p->speed = speed;
	p->dma = dma == -1 ? port != 0 : dma != 0;
	iic_hw_setup(p);
	mutex_unlock(&p->lock);
}
EXPORT_SYMBOL(MDrv_HW_IIC_Init);

MODULE_DESCRIPTION("SigmaStar Mercury6 I2C master");
MODULE_LICENSE("Dual MIT/GPL");
