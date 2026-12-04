// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * sclfaults: two cases of microcam_scl that no caller can bring about, for sclcalls (sclcompare.py, on ours alone; it
 * reads ours's own symbols and state layout, scl.h).
 *   reset=<dev>,<chn>  mi_sys's ResetDevPass on a device of three channels, types 0, 0 and 1, each on the instance of
 *                      the named idle channel: the module logs «scl: dev 9 reset, type <t>» for each reset it makes.
 *   fail=<dev>,<chn>   the named channel's mhal instance is taken away while loaded, so that mhal refuses its next
 *                      Process (its NULL check); unloading gives it back. Load it only between frames of that channel.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/slab.h>
#include "scl.h"

void __memzero(void *p, __kernel_size_t n)
{
	(memset)(p, 0, n);
}

static int reset[2] = { -1, -1 }, fail[2] = { -1, -1 }, n_reset, n_fail;
module_param_array(reset, int, &n_reset, 0444);
module_param_array(fail, int, &n_fail, 0444);

static struct scl_chn *taken;
static void *taken_inst;

static struct scl_chn *chn(struct scl_dev *devs, int *a)
{
	return a[0] >= 0 && a[0] < DEVS && a[1] >= 0 && a[1] < CHNS ? devs[a[0]].chns[a[1]] : NULL;
}

static int __init sclfaults_init(void)
{
	struct scl_dev *devs = (void *)kallsyms_lookup_name("microcam_scl:devs");
	int (*pass)(void *, u32, void *) = (void *)kallsyms_lookup_name("microcam_scl:reset_pass");
	struct scl_chn *c;

	if (!devs || !pass)
		return -ENOENT;
	if (n_reset == 2) {
		static const u32 types[] = { T_ISP, T_ISP, T_FRAME };
		struct scl_dev *d = kzalloc(sizeof(*d), GFP_KERNEL);
		struct scl_chn *f = kcalloc(ARRAY_SIZE(types), sizeof(*f), GFP_KERNEL);
		u32 i;

		c = chn(devs, reset);
		if (!d || !f || !c) {
			kfree(d);
			kfree(f);
			return -EINVAL;
		}
		d->id = 9;
		for (i = 0; i < ARRAY_SIZE(types); i++) {
			f[i].inst = c->inst;
			f[i].type = types[i];
			d->chns[i] = &f[i];
		}
		pass(NULL, 0, d);
		kfree(f);
		kfree(d);
	}
	if (n_fail == 2) {
		c = chn(devs, fail);
		if (!c)
			return -EINVAL;
		down_write(&c->lock);
		taken_inst = c->inst;
		c->inst = NULL;
		up_write(&c->lock);
		taken = c;
	}
	return 0;
}

static void __exit sclfaults_exit(void)
{
	if (!taken)
		return;
	down_write(&taken->lock);
	taken->inst = taken_inst;
	up_write(&taken->lock);
}

module_init(sclfaults_init);
module_exit(sclfaults_exit);
MODULE_LICENSE("GPL");
