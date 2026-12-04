/* fbdevemucompare.py: the framebuffer and its operations, the class and its power hooks, a file, a mapping, a work. */
#include "klayout.h"
#include <linux/fb.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/mm_types.h>
#include <linux/workqueue.h>
#include <linux/version.h>

KL(FB_INFO_SIZE, sizeof(struct fb_info));
KL(FB_NODE_OFF, offsetof(struct fb_info, node));
KL(FB_VAR_OFF, offsetof(struct fb_info, var));
KL(FB_FIX_OFF, offsetof(struct fb_info, fix));
KL(FB_SMEM_LEN_OFF, offsetof(struct fb_info, fix.smem_len));
KL(FB_VISUAL_OFF, offsetof(struct fb_info, fix.visual));
KL(FB_FBOPS_OFF, offsetof(struct fb_info, fbops));
KL(FB_SCREEN_BASE_OFF, offsetof(struct fb_info, screen_base));
KL(FB_PSEUDO_PAL_OFF, offsetof(struct fb_info, pseudo_palette));
KL(FB_PAR_OFF, offsetof(struct fb_info, par));

KL(FBOPS_OPEN, offsetof(struct fb_ops, fb_open));
KL(FBOPS_RELEASE, offsetof(struct fb_ops, fb_release));
KL(FBOPS_CHECK_VAR, offsetof(struct fb_ops, fb_check_var));
KL(FBOPS_SET_PAR, offsetof(struct fb_ops, fb_set_par));
KL(FBOPS_SETCOLREG, offsetof(struct fb_ops, fb_setcolreg));
KL(FBOPS_BLANK, offsetof(struct fb_ops, fb_blank));
KL(FBOPS_PAN_DISPLAY, offsetof(struct fb_ops, fb_pan_display));
KL(FBOPS_IOCTL, offsetof(struct fb_ops, fb_ioctl));
KL(FBOPS_MMAP, offsetof(struct fb_ops, fb_mmap));
KL(FBOPS_DESTROY, offsetof(struct fb_ops, fb_destroy));

KL(CLASS_SIZE, sizeof(struct class));
KL(CLASS_PM_OFF, offsetof(struct class, pm));
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
KL(CLASS_SUSPEND_OFF, offsetof(struct class, suspend));
KL(CLASS_RESUME_OFF, offsetof(struct class, resume));
#endif
KL(PM_SUSPEND_OFF, offsetof(struct dev_pm_ops, suspend));
KL(PM_RESUME_OFF, offsetof(struct dev_pm_ops, resume));

KL(VMA_START_OFF, offsetof(struct vm_area_struct, vm_start));
KL(VMA_END_OFF, offsetof(struct vm_area_struct, vm_end));
KL(VMA_PROT_OFF, offsetof(struct vm_area_struct, vm_page_prot));
KL(VMA_PGOFF_OFF, offsetof(struct vm_area_struct, vm_pgoff));
KL(FILE_FOP_OFF, offsetof(struct file, f_op));
KL(FILE_POS_OFF, offsetof(struct file, f_pos));
KL(FOP_LLSEEK_OFF, offsetof(struct file_operations, llseek));
KL(WORK_FUNC_OFF, offsetof(struct work_struct, func));

#include <asm/pgtable.h>
KL(PTE_MT_MASK, L_PTE_MT_MASK);
KL(PTE_MT_UNCACHED, L_PTE_MT_UNCACHED);
