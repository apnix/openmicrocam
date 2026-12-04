// SPDX-License-Identifier: GPL-2.0
/*
 * The device port's PHY on a kernel without our EHCI (Linux 7.3): Mercury6's first USB port, the camera's only
 * connector, is brought up the way ehci-hcd's probe of that port brings it up, and left so. The USB device controller
 * driver, loaded next, takes the port from there for the device side, as it does after ehci-hcd under the vendor's
 * kernel (docs/firmware/components/kernel-drivers.md §4.2.3, usb-gadget.md §2.3). The board wires D+ and D- straight
 * (dpdm_swap 0 in its DT).
 */
#include <linux/module.h>

#include "m6_phy.c"

static int __init m6_usbphy_init(void)
{
	return m6_phy_start(&m6_ports[0], false);
}
module_init(m6_usbphy_init);

MODULE_DESCRIPTION("Mercury6 USB port 1 PHY start");
MODULE_LICENSE("GPL");
