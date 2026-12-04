/* triallog.py: the width of a physical address in the trial kernel (__set_fixmap's argument). */
#include "klayout.h"
#include <linux/types.h>

KL(PHYS_SIZE, sizeof(phys_addr_t));
