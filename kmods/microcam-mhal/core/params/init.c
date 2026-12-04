// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* INIT block module parameter (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

char *mhal_param_module_version = "OpenMicroCam mhal";
module_param_named(mhal_module_version, mhal_param_module_version, charp, 0444);
