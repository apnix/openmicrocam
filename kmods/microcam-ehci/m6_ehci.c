/*
 * The Mercury6 (SSC8836) side of ehci-hcd: the two UHC ports' platform drivers, the UTMI PHY's
 * start, and the recovery after the controller's SOF / RXACTIVE lock-up. Included into ehci-hcd.c.
 * The hardware: docs/firmware/components/kernel-drivers.md §4.2. GPL-2.0.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/gpio.h>
#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>

#include "m6_phy.c"

/*
 * The IRQ and the monitor share these slots. The device mutex serializes
 * monitor recovery with platform probe, remove and sleep callbacks.
 */
struct m6_recovery {
	struct usb_hcd *hcd;
	int vbus_pin;
	bool pending;
};

static struct m6_recovery m6_recovery[ARRAY_SIZE(m6_ports)];
static DEFINE_SPINLOCK(m6_recovery_lock);
static struct task_struct *m6_monitor_task;

static struct m6_recovery *m6_recovery_of(struct usb_hcd *hcd)
{
	return &m6_recovery[hcd->port_index - 1];
}

static void m6_recovery_arm(struct usb_hcd *hcd)
{
	struct m6_recovery *slot = m6_recovery_of(hcd);
	int pin = Get_USB_VBUS_Pin(hcd->self.controller->of_node);
	unsigned long flags;

	spin_lock_irqsave(&m6_recovery_lock, flags);
	slot->hcd = hcd;
	slot->vbus_pin = pin;
	slot->pending = false;
	spin_unlock_irqrestore(&m6_recovery_lock, flags);
}

static void m6_recovery_disarm(struct usb_hcd *hcd)
{
	struct m6_recovery *slot = m6_recovery_of(hcd);
	unsigned long flags;
	int pin = -1;

	spin_lock_irqsave(&m6_recovery_lock, flags);
	if (slot->hcd == hcd) {
		if (slot->pending)
			pin = slot->vbus_pin;
		slot->hcd = NULL;
		slot->pending = false;
	}
	spin_unlock_irqrestore(&m6_recovery_lock, flags);
	if (gpio_is_valid(pin) && !gpio_cansleep(pin))
		gpio_direction_output(pin, 1);
}

static struct hc_driver __read_mostly m6_ehci_hc_driver;

/* --- the platform drivers --- */

/* Each driver matches one compatible, and its one table entry carries the port. */
static const struct m6_port *m6_port_of(struct platform_device *pdev)
{
	return pdev->dev.driver->of_match_table->data;
}

static bool m6_dpdm_swap(struct platform_device *pdev)
{
	u32 swap = 0;

	of_property_read_u32(pdev->dev.of_node, "dpdm_swap", &swap);
	return swap & 1;
}

static int m6_ehci_probe(struct platform_device *pdev)
{
	const struct m6_port *p = m6_port_of(pdev);
	struct usb_hcd *hcd;
	bool swap;
	int irq, rc;

	if (usb_disabled())
		return -ENODEV;
	swap = m6_dpdm_swap(pdev);
	pr_info("ehci-hcd: port %u: PHY start%s\n", p->n, swap ? ", D+/D- swapped" : "");
	rc = m6_phy_start(p, swap);
	if (rc)
		return rc;
	if (!pdev->dev.dma_mask)
		pdev->dev.dma_mask = &pdev->dev.coherent_dma_mask;
	if (dma_set_mask(&pdev->dev, DMA_BIT_MASK(64)) ||
	    dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64))) {
		pr_err("ehci-hcd: %s: no 64-bit DMA mask\n", pdev->name);
		return -EOPNOTSUPP;
	}
	irq = irq_of_parse_and_map(pdev->dev.of_node, 0);
	if (irq <= 0) {
		pr_err("ehci-hcd: %s: no interrupt\n", pdev->name);
		return -ENODEV;
	}

	/* the serial "mstar" and the fields from port_index on are what the camera's usbcore reads */
	hcd = usb_create_hcd(&m6_ehci_hc_driver, &pdev->dev, "mstar");
	if (!hcd)
		return -ENOMEM;
	hcd->regs = (void __iomem *)p->uhc;
	hcd->rsrc_start = p->uhc;
	hcd->rsrc_len = 0x1fc;
	hcd->has_tt = 1;
	hcd_to_ehci(hcd)->caps = hcd->regs;
	hcd->port_index = p->n;
	hcd->utmi_base = p->utmi;
	hcd->usbc_base = p->usbc;
	hcd->ehc_base = p->uhc;
	hcd->bc_base = p->bc;
	spin_lock_init(&hcd->lock_usbreset);
	usb_bc_enable(hcd, false);

	m6_recovery_arm(hcd);
	rc = usb_add_hcd(hcd, irq, 0);
	if (rc) {
		m6_recovery_disarm(hcd);
		platform_set_drvdata(pdev, NULL);
		usb_put_hcd(hcd);
	}
	return rc;
}

static int m6_ehci_remove(struct platform_device *pdev)
{
	struct usb_hcd *hcd = platform_get_drvdata(pdev);

	if (hcd) {
		m6_recovery_disarm(hcd);
		usb_remove_hcd(hcd);
		platform_set_drvdata(pdev, NULL);
		usb_put_hcd(hcd);
	}
	return 0;
}

static int m6_ehci_suspend(struct platform_device *pdev, pm_message_t state)
{
	struct usb_hcd *hcd = platform_get_drvdata(pdev);

	return hcd ? ehci_suspend(hcd, false) : 0;
}

static int m6_ehci_resume(struct platform_device *pdev)
{
	struct usb_hcd *hcd = platform_get_drvdata(pdev);
	int rc;

	if (!hcd)
		return 0;
	rc = m6_phy_start(m6_port_of(pdev), m6_dpdm_swap(pdev));
	if (rc)
		return rc;
	usb_bc_enable(hcd, false);
	ehci_resume(hcd, false);
	return 0;
}

/* --- recovery after the SOF / RXACTIVE lock-up --- */

static void m6_ehci_notify_rxactive(struct usb_hcd *hcd)
{
	struct m6_recovery *slot;
	unsigned long flags;

	if (!hcd->port_index || hcd->port_index > ARRAY_SIZE(m6_recovery))
		return;
	slot = m6_recovery_of(hcd);
	spin_lock_irqsave(&m6_recovery_lock, flags);
	if (slot->hcd == hcd && !slot->pending) {
		int pin = slot->vbus_pin;

		if (gpio_is_valid(pin) && !gpio_cansleep(pin))
			gpio_direction_output(pin, 0);
		slot->pending = true;
	}
	spin_unlock_irqrestore(&m6_recovery_lock, flags);
}

static void m6_recover(struct m6_recovery *slot)
{
	struct device *dev = NULL;
	struct platform_device *pdev;
	struct usb_hcd *hcd;
	unsigned long flags;
	int pin, rc;

	spin_lock_irqsave(&m6_recovery_lock, flags);
	if (slot->pending)
		dev = get_device(slot->hcd->self.controller);
	spin_unlock_irqrestore(&m6_recovery_lock, flags);
	if (!dev)
		return;

	if (!device_trylock(dev))
		goto put;
#ifdef CONFIG_PM_SLEEP
	if (dev->power.is_suspended)
		goto unlock;
#endif
	pdev = to_platform_device(dev);
	hcd = platform_get_drvdata(pdev);
	spin_lock_irqsave(&m6_recovery_lock, flags);
	if (!slot->pending || slot->hcd != hcd) {
		spin_unlock_irqrestore(&m6_recovery_lock, flags);
		goto unlock;
	}
	pin = slot->vbus_pin;
	slot->pending = false;
	slot->hcd = NULL;
	spin_unlock_irqrestore(&m6_recovery_lock, flags);

	if (gpio_is_valid(pin)) {
		if (gpio_cansleep(pin)) {
			gpio_direction_output(pin, 0);
			msleep(100);
		}
		gpio_direction_output(pin, 1);
	}
	dev_warn(dev, "SOF / RXACTIVE lock-up, restarting the HCD\n");
	m6_ehci_remove(pdev);
	rc = m6_ehci_probe(pdev);
	if (rc)
		dev_err(dev, "HCD restart failed: %d\n", rc);

unlock:
	device_unlock(dev);
put:
	put_device(dev);
}

static int m6_monitor(void *unused)
{
	while (!kthread_should_stop()) {
		int i;

		for (i = 0; i < ARRAY_SIZE(m6_recovery); i++)
			m6_recover(&m6_recovery[i]);
		msleep(100);
	}
	return 0;
}

static int __init m6_ehci_monitor_start(void)
{
	m6_monitor_task = kthread_run(m6_monitor, NULL, "ehci_monitor");
	if (IS_ERR(m6_monitor_task)) {
		pr_err("ehci-hcd: no monitor thread\n");
		return PTR_ERR(m6_monitor_task);
	}
	return 0;
}

static void m6_ehci_monitor_stop(void)
{
	kthread_stop(m6_monitor_task);
}

static const struct of_device_id m6_of_port1[] = {
	{ .compatible = "Sstar-ehci-1", .data = &m6_ports[0] }, { }
};
static const struct of_device_id m6_of_port2[] = {
	{ .compatible = "Sstar-ehci-2", .data = &m6_ports[1] }, { }
};

#define M6_DRIVER(drv, match) {			\
	.probe = m6_ehci_probe,				\
	.remove = m6_ehci_remove,			\
	.suspend = m6_ehci_suspend,			\
	.resume = m6_ehci_resume,			\
	.driver = { .name = drv, .of_match_table = match },	\
}

static struct platform_driver m6_drivers[] = {
	M6_DRIVER("Sstar-ehci-1", m6_of_port1),
	M6_DRIVER("Sstar-ehci-2", m6_of_port2),
};

/* The layouts the camera's usbcore.ko reads, and the offsets ehcicompare.py reads in both modules. */
static void __maybe_unused m6_ehci_abi_checks(void)
{
	BUILD_BUG_ON(sizeof(struct usb_hcd) != 0x1d8);
	BUILD_BUG_ON(offsetof(struct usb_hcd, port_index) != 0x170);
	BUILD_BUG_ON(offsetof(struct usb_hcd, utmi_base) != 0x174);
	BUILD_BUG_ON(offsetof(struct usb_hcd, ehc_base) != 0x178);
	BUILD_BUG_ON(offsetof(struct usb_hcd, usbc_base) != 0x17c);
	BUILD_BUG_ON(offsetof(struct usb_hcd, bc_base) != 0x180);
	BUILD_BUG_ON(offsetof(struct usb_hcd, ms_flag) != 0x1a0);
	BUILD_BUG_ON(offsetof(struct usb_hcd, root_port_devnum) != 0x1a4);
	BUILD_BUG_ON(offsetof(struct usb_hcd, enum_port_flag) != 0x1a8);
	BUILD_BUG_ON(offsetof(struct usb_hcd, lock_usbreset) != 0x1c0);
	BUILD_BUG_ON(offsetof(struct usb_hcd, hcd_priv) != 0x1d8);
	BUILD_BUG_ON(offsetof(struct ehci_hcd, caps) != 0xac);
	BUILD_BUG_ON(offsetof(struct ehci_hcd, regs) != 0xb0);
	BUILD_BUG_ON(offsetof(struct ehci_regs, port_status) != 0x20);
	BUILD_BUG_ON(offsetof(struct ehci_regs, hcmisc) != 0x24);
	BUILD_BUG_ON(offsetof(struct ehci_regs, bmcs) != 0x30);
	BUILD_BUG_ON(sizeof(struct ehci_qtd) != 0x80);
	BUILD_BUG_ON(sizeof(struct ehci_qh_hw) != 0x80);
	BUILD_BUG_ON(sizeof(struct ehci_itd) != 0x100);
	BUILD_BUG_ON(sizeof(struct ehci_sitd) != 0x60);
	BUILD_BUG_ON(offsetof(struct usb_device, speed) != 0x20);
	BUILD_BUG_ON(offsetof(struct usb_device, portnum) != 0x2ce);
}

int m6_ehci_register_drivers(void)
{
	int i, rc;

	m6_ehci_abi_checks();
	for (i = 0; i < ARRAY_SIZE(m6_drivers); i++) {
		rc = platform_driver_register(&m6_drivers[i]);
		if (rc) {
			while (i)
				platform_driver_unregister(&m6_drivers[--i]);
			return rc;
		}
	}
	return 0;
}

void m6_ehci_unregister_drivers(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(m6_drivers); i++)
		platform_driver_unregister(&m6_drivers[i]);
}
