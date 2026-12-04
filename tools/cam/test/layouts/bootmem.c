/* bootmemcompare.py: the border's answer and what our built-in mercury6-bootmem reads of the device tree */
#include "klayout.h"
#include <linux/ioport.h>
#include <linux/of.h>
#include <microcam-sys/sys_boot.h>

KL(AREA_NAME, offsetof(struct boot_area, name));
KL(AREA_START, offsetof(struct boot_area, start));
KL(AREA_SIZE, offsetof(struct boot_area, size));
KL(AREA_BYTES, sizeof(struct boot_area));
KL(NODE_NAME, offsetof(struct device_node, name));
KL(NODE_BYTES, sizeof(struct device_node));
KL(RES_START, offsetof(struct resource, start));
KL(RES_END, offsetof(struct resource, end));
KL(PHYS_SIZE, sizeof(phys_addr_t));
KL(ENOENT, ENOENT);
KL(EINVAL, EINVAL);
