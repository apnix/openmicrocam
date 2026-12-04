/* mmacompare.py: what sys's memory part reads of the kernel under it */
#include "klayout.h"
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/seq_file.h>
#include <microcam-sys/sys_boot.h>

KL(AREA_NAME, offsetof(struct boot_area, name));
KL(AREA_START, offsetof(struct boot_area, start));
KL(AREA_SIZE, offsetof(struct boot_area, size));
KL(PAGE_BYTES, sizeof(struct page));
KL(VMALLOC_HI, VMALLOC_END);
KL(TASK_TOP, TASK_SIZE);
KL(TASK_MM, offsetof(struct task_struct, mm));
#ifndef CONFIG_THREAD_INFO_IN_TASK
KL(TI_TASK, offsetof(struct thread_info, task));
#endif
KL(SEQ_PRIVATE, offsetof(struct seq_file, private));
KL(FILE_PRIV, offsetof(struct file, private_data));
KL(FOPS_MMAP, offsetof(struct file_operations, mmap));
KL(VMA_START, offsetof(struct vm_area_struct, vm_start));
KL(VMA_END, offsetof(struct vm_area_struct, vm_end));
KL(VMA_PROT, offsetof(struct vm_area_struct, vm_page_prot));
