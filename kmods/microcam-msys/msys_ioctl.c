// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_msys — the ioctls of /dev/msys: magic 'S', no direction bits, numbers and records as the stock kernel's.
 * A record whose tag is not 'MS' fails with -EFAULT, one with major 0 or of another size with -EINVAL.
 */
#include <linux/module.h>
#include <linux/ioctl.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include "msys.h"
#include "msys_linux.h"

MICROCAM_MEMZERO

enum {
	FIND_DMEM_BY_NAME = 0x530F, REQUEST_DMEM, RELEASE_DMEM, FLUSH_CACHE, PHYS_TO_MIU, MIU_TO_PHYS, GET_RIU_MAP,
	FIX_DMEM, UNFIX_DMEM, USER_TO_PHYSICAL = 0x5319, GET_UDID = 0x5332, READ_PM_TSENSOR = 0x5378,
};

#define RIU_PHYS	0x1F000000
#define RIU_LEN		0x00400000
#define DRAM_MIU_OFFSET	0x20000000	/* MIU address = physical address - this */

/* read a record and check its tag and size: 0, or the error the ioctl returns */
static int rec_in(void *rec, unsigned long arg, u32 len, const char *what)
{
	u32 tag, size;

	if (copy_from_user(rec, (void __user *)arg, len))
		return -EFAULT;
	tag = *(u32 *)rec;
	size = *(u32 *)(rec + len - 4);
	if ((tag & 0xFFFF0000) != MSYS_TAG) {
		pr_err("msys: %s: the record has no version tag\n", what);
		return -EFAULT;
	}
	if (!(tag & 0xFF00) || size != len) {
		pr_err("msys: %s: record version %#x, size %u; expected major 1, size %u\n", what, tag & 0xFFFF, size,
		       len);
		return -EINVAL;
	}
	return 0;
}

static int rec_out(unsigned long arg, const void *rec, u32 len)
{
	return copy_to_user((void __user *)arg, rec, len) ? -EFAULT : 0;
}

static int dmem_call(unsigned int cmd, unsigned long arg)
{
	struct msys_dmem_rec r;
	int ret = rec_in(&r, arg, sizeof(r), "DMEM");

	if (ret)
		return ret;
	switch (cmd) {
	case FIND_DMEM_BY_NAME:
		msys_find_dmem_by_name(r.name, &r);
		return rec_out(arg, &r, sizeof(r));
	case REQUEST_DMEM:
		ret = msys_request_dmem(&r);
		return ret ? ret : rec_out(arg, &r, sizeof(r));
	case RELEASE_DMEM:
		return msys_release_dmem(&r);
	case FIX_DMEM:
		return msys_fix_dmem(r.name);
	default:
		return msys_unfix_dmem(r.name);
	}
}

static int addr_call(unsigned int cmd, unsigned long arg)
{
	struct msys_addr_rec r;
	int ret = rec_in(&r, arg, sizeof(r), "address");

	if (ret)
		return ret;
	r.addr = cmd == PHYS_TO_MIU ? r.addr - DRAM_MIU_OFFSET : r.addr + DRAM_MIU_OFFSET;
	return rec_out(arg, &r, sizeof(r));
}

static int window_call(unsigned long arg)
{
	struct msys_window_rec r;
	int ret = rec_in(&r, arg, sizeof(r), "register window");

	if (ret)
		return ret;
	r.addr = RIU_PHYS;
	r.len = RIU_LEN;
	return rec_out(arg, &r, sizeof(r));
}

static int id_call(unsigned long arg)
{
	struct msys_id_rec r;
	int ret = rec_in(&r, arg, sizeof(r), "unique id");

	if (ret)
		return ret;
	msys_read_uuid(&r.id);
	return rec_out(arg, &r, sizeof(r));
}

static int flush_call(unsigned long arg)
{
	struct msys_empty_rec r;
	int ret = rec_in(&r, arg, sizeof(r), "cache flush");

	if (ret)
		return ret;
	msys_flush_all();
	return 0;
}

/* a user address in, the physical address of its page out (the page stays held) */
static int user_page_call(unsigned long arg)
{
	struct page *page;
	u32 addr, pa = 0;
	int ret = 0;

	if (get_user(addr, (u32 __user *)arg))
		return -EFAULT;
	if (msys_user_page(addr, &page) < 1) {
		pr_err("msys: user address %#x has no page\n", addr);
		ret = -EINVAL;
	} else {
		pa = page_to_phys(page);
	}
	if (put_user(pa, (u32 __user *)arg))
		return -EFAULT;
	return ret;
}

long msys_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	int ret;

	if (_IOC_TYPE(cmd) != 'S')
		return -ENOTTY;
	/* none of ours has direction bits; one that has them is still refused as -EFAULT when its user range is not */
	if (_IOC_DIR(cmd) != _IOC_NONE) {
		if (!access_ok((void __user *)arg, _IOC_SIZE(cmd)))
			return -EFAULT;
		pr_err("msys: ioctl %#x is not known\n", cmd);
		return -ENOTTY;
	}
	switch (cmd) {
	case FIND_DMEM_BY_NAME:
		dmem_call(cmd, arg);
		return 0;
	case REQUEST_DMEM:
	case RELEASE_DMEM:
	case FIX_DMEM:
	case UNFIX_DMEM:
		ret = dmem_call(cmd, arg);
		break;
	case FLUSH_CACHE:
		ret = flush_call(arg);
		break;
	case PHYS_TO_MIU:
	case MIU_TO_PHYS:
		ret = addr_call(cmd, arg);
		break;
	case GET_RIU_MAP:
		ret = window_call(arg);
		break;
	case USER_TO_PHYSICAL:
		return user_page_call(arg);
	case GET_UDID:
		ret = id_call(arg);
		break;
	case READ_PM_TSENSOR:
		return put_user(msys_temperature(), (u32 __user *)arg) ? -EFAULT : 0;
	default:
		pr_err("msys: ioctl %#x is not known\n", cmd);
		return -ENOTTY;
	}
	if (ret)
		pr_err("msys: ioctl %#x: %d\n", cmd, ret);
	return ret;
}
