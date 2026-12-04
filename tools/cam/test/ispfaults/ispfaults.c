// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * ispfaults: the cases of the ISP module that no user call can bring about, for ispcalls (ispcompare.py). Its answer is
 * the parameter `result` (/sys/module/ispfaults/parameters/result); unload it after.
 *   event=1        a frame-end callback registered through the exported MI_ISP_CallBackTask_Register, as kernel code
 *                  does, for half a second, then unregistered: whether it ran before, and whether it ran in the half
 *                  second after (either module).
 *   skips=<chn>,<chn>
 *                  the frames each channel drops before its first output (ours alone: it reads ours's state, isp.h).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/delay.h>
#include "isp.h"

void __memzero(void *p, __kernel_size_t n)
{
	(memset)(p, 0, n);
}

static int event, skips[2] = { -1, -1 }, nskips;
static char result[160] = "nothing asked";
module_param(event, int, 0444);
module_param_array(skips, int, &nskips, 0444);
module_param_string(result, result, sizeof(result), 0444);

static atomic_t ends;

static void counted(u32 a, u32 b)
{
	atomic_inc(&ends);
}

static void events(void)
{
	int (*reg)(u32, struct u_callback *) = (void *)kallsyms_lookup_name("MI_ISP_CallBackTask_Register");
	int (*unreg)(u32, struct u_callback *) = (void *)kallsyms_lookup_name("MI_ISP_CallBackTask_Unregister");
	struct u_callback c = { .mode = 0, .irq = CB_FRAME_DONE, .fn = counted };
	int r, u, before;

	if (!reg || !unreg) {
		strcpy(result, "no MI_ISP_CallBackTask_Register");
		return;
	}
	r = reg(0, &c);
	msleep(500);
	u = unreg(0, &c);
	before = atomic_read(&ends);
	msleep(500);
	snprintf(result, sizeof(result), "register %08x unregister %08x frame ends %s, after %s", r, u,
		 before ? "counted" : "none", atomic_read(&ends) != before ? "counted" : "none");
}

static void skipped(void)
{
	struct isp_dev *d = (void *)kallsyms_lookup_name("microcam_isp:dev");
	char *e = result;
	int i;

	*e = 0;
	for (i = 0; d && i < nskips; i++)
		if (skips[i] >= 0 && skips[i] < CHNS && d->chn[skips[i]])
			e += sprintf(e, "%schn %d drops %d", i ? ", " : "", skips[i],
				     (int)(d->chn[skips[i]]->skip_until - (u32)d->chn[skips[i]]->frames));
}

static int __init ispfaults_init(void)
{
	if (event)
		events();
	if (nskips)
		skipped();
	return 0;
}

static void __exit ispfaults_exit(void)
{
}

module_init(ispfaults_init);
module_exit(ispfaults_exit);
MODULE_LICENSE("GPL");
