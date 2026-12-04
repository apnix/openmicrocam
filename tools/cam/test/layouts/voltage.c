/* voltcompare.py: the platform device's node, a node's name, a phandle's arguments. */
#include "klayout.h"
#include <linux/of.h>
#include <linux/platform_device.h>

KL(PDEV_DEV, offsetof(struct platform_device, dev));
KL(DEV_OF_NODE, offsetof(struct device, of_node));
KL(NODE_NAME, offsetof(struct device_node, name));
KL(NODE_BYTES, sizeof(struct device_node));
KL(PHARGS_NP, offsetof(struct of_phandle_args, np));
KL(PHARGS_COUNT, offsetof(struct of_phandle_args, args_count));
KL(PHARGS_ARGS, offsetof(struct of_phandle_args, args));
