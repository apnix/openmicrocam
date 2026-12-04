/* mhal_emu.py and the testers: where a platform device keeps its DT node and a node its firmware handle, a platform
 * driver's name, match table and power methods, an open file's private data, the methods of a device file, of a /proc
 * file, of a device attribute and of a timer, an export table's entry, the interrupt state's count, a wait queue's size
 * and request_irq's own flag: what the testers call or read as the kernel would. */
#include "klayout.h"
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/interrupt.h>
#include <linux/preempt.h>
#include <linux/wait.h>
#include <microcam_linux.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
#include <linux/export.h>
#else
#include <../kernel/module/internal.h>	/* struct kernel_symbol, an entry of a module's export table */
#endif

KL(PDEV_DEV, offsetof(struct platform_device, dev));
KL(PDRV_NAME, offsetof(struct platform_driver, driver.name));
KL(PDRV_OF_MATCH, offsetof(struct platform_driver, driver.of_match_table));
KL(PDRV_SUSPEND, offsetof(struct platform_driver, suspend));
KL(PDRV_RESUME, offsetof(struct platform_driver, resume));
KL(OFID_COMPATIBLE, offsetof(struct of_device_id, compatible));
KL(DEV_OF_NODE, offsetof(struct device, of_node));
KL(DEV_PARENT, offsetof(struct device, parent));
KL(NODE_FWNODE, offsetof(struct device_node, fwnode));

KL(FILE_PRIVATE, offsetof(struct file, private_data));
KL(FOPS_READ, offsetof(struct file_operations, read));
KL(FOPS_WRITE, offsetof(struct file_operations, write));
KL(FOPS_IOCTL, offsetof(struct file_operations, unlocked_ioctl));
KL(FOPS_MMAP, offsetof(struct file_operations, mmap));
KL(FOPS_OPEN, offsetof(struct file_operations, open));
KL(FOPS_RELEASE, offsetof(struct file_operations, release));
KL(FOPS_POLL, offsetof(struct file_operations, poll));

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
KL(PROC_OPEN, offsetof(struct file_operations, open));
KL(PROC_READ, offsetof(struct file_operations, read));
KL(PROC_WRITE, offsetof(struct file_operations, write));
KL(PROC_RELEASE, offsetof(struct file_operations, release));
/* the timer's function is called with its data word */
KL(TIMER_DATA, offsetof(struct timer_list, data));
#else
KL(PROC_OPEN, offsetof(struct proc_ops, proc_open));
KL(PROC_READ, offsetof(struct proc_ops, proc_read));
KL(PROC_WRITE, offsetof(struct proc_ops, proc_write));
KL(PROC_RELEASE, offsetof(struct proc_ops, proc_release));
/* the timer's function is called with the timer */
KL(TIMER_DATA, -1);
#endif
KL(TIMER_FUNCTION, offsetof(struct timer_list, function));

KL(DEVATTR_SHOW, offsetof(struct device_attribute, show));
KL(DEVATTR_STORE, offsetof(struct device_attribute, store));

KL(KSYM_SIZE, sizeof(struct kernel_symbol));
KL(KSYM_VALUE, offsetof(struct kernel_symbol, value));
KL(KSYM_NAME, offsetof(struct kernel_symbol, name));

/* preempt_count's count of a hard interrupt */
KL(HARDIRQ_OFFSET, HARDIRQ_OFFSET);

/* a wait queue's head, inside a structure of mhal's own */
KL(WAITQ_SIZE, sizeof(wait_queue_head_t));

/* the flag 7.3's request_irq adds for every caller; 4.9 has none */
#ifdef IRQF_COND_ONESHOT
KL(IRQF_COND_ONESHOT, IRQF_COND_ONESHOT);
#else
KL(IRQF_COND_ONESHOT, 0);
#endif
