/* i2ccompare.py: the device, the adapter and its algorithm, the resource. */
#include "klayout.h"
#include <linux/i2c.h>
#include <linux/platform_device.h>
#include <linux/version.h>

KL(PDEV_ID, offsetof(struct platform_device, id));
KL(PDEV_DEV, offsetof(struct platform_device, dev));
KL(DEV_OF_NODE, offsetof(struct device, of_node));
KL(ADAP_CLASS, offsetof(struct i2c_adapter, class));
KL(ADAP_ALGO, offsetof(struct i2c_adapter, algo));
KL(ADAP_LOCK_OPS, offsetof(struct i2c_adapter, lock_ops));
KL(ADAP_NR, offsetof(struct i2c_adapter, nr));
KL(ADAP_NAME, offsetof(struct i2c_adapter, name));
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
KL(ALGO_XFER, offsetof(struct i2c_algorithm, master_xfer));
#else
KL(ALGO_XFER, offsetof(struct i2c_algorithm, xfer));
#endif
KL(ALGO_FUNC, offsetof(struct i2c_algorithm, functionality));
KL(RES_START, offsetof(struct resource, start));
KL(RES_END, offsetof(struct resource, end));
KL(RES_FLAGS, offsetof(struct resource, flags));
KL(RES_SIZE, sizeof(struct resource));
KL(PHYS_SIZE, sizeof(resource_size_t));
