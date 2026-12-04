/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_ldc: the user-space MI lens-correction library over /dev/mi_ldc for SigmaStar SSC8836 / Mercury6.
 * Specification: docs/firmware/components/ldc-1-stack.md §2.4 (the ioctls), §3 (this library), §4.1–§4.2 (the
 * channel attribute and parameter); mi-user-abi.md §2–§4 (the descriptor, the call, the answer).
 *
 * Each call packs its device, channel and structure into the ioctl's payload and sends it in the MI wrapper
 * (mi_dev.h). What the library adds to that, as the vendor's does:
 * - it counts the devices it created; a DestroyDevice that leaves none closes /dev/mi_ldc, whatever the kernel
 *   answered — the close is what takes the module's state down (stack §2.2) — and answers the kernel's failure, else
 *   the close's result (the vendor's answers the close's result only);
 * - CreateDevice sends only the device id, not the attribute;
 * - DestroyChannel answers 0xA017201F for any failure, and says the failure on stdout when the module's MI debug
 *   level is above 0;
 * - GetChnParam reads the channel attribute and gives back the parameter's part of it.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define LDC_W(nr, sz)	_IOC(_IOC_WRITE, 'i', (nr), (sz))
#define LDC_WR(nr, sz)	_IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

#define ATTR_SIZE	0x54	/* MI_LDC_ChnAttr_t */
#define PARAM_SIZE	0x48	/* MI_LDC_ChnParam_t */
#define PORT_SIZE	0x08	/* MI_LDC_OutputPortAttr_t */
#define LUT_SIZE	0xa0	/* MI_LDC_LutTaskAttr_t */
#define E_FAILED	((int32_t)0xA017201F)

struct dev_msg { uint32_t dev; };
struct chn_msg { uint32_t dev, chn; };
struct attr_msg { uint32_t dev, chn; uint8_t attr[ATTR_SIZE]; };
struct param_msg { uint32_t dev, chn; uint8_t param[PARAM_SIZE]; };
struct port_msg { uint32_t dev, chn; uint8_t port[PORT_SIZE]; };
struct lut_msg { uint32_t dev, chn; uint8_t task[LUT_SIZE]; };

_Static_assert(sizeof(struct attr_msg) == 0x5c, "attr_msg size");
_Static_assert(sizeof(struct param_msg) == 0x50, "param_msg size");
_Static_assert(sizeof(struct lut_msg) == 0xa8, "lut_msg size");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_ldc";

int _MI_PRINT_GetDebugLevel(const char *module);

static struct mi_dev ldc = MI_DEV("ldc");
static uint16_t devices;	/* created and not destroyed, in this process */

PUB int32_t MI_LDC_CreateDevice(uint32_t dev, void *attr)
{
	struct dev_msg m = { .dev = dev };
	int32_t rc;

	(void)attr;
	rc = mi_dev_call(&ldc, __func__, LDC_W(0x0, sizeof(m)), &m);
	if (rc == 0)
		devices++;
	return rc;
}

PUB int32_t MI_LDC_DestroyDevice(uint32_t dev)
{
	struct dev_msg m = { .dev = dev };
	int32_t rc, closed;

	rc = mi_dev_call(&ldc, __func__, LDC_W(0x1, sizeof(m)), &m);
	if (rc == 0)
		devices--;
	if (devices)
		return rc;
	closed = mi_dev_close(&ldc);
	return rc ? rc : closed;
}

PUB int32_t MI_LDC_CreateChannel(uint32_t dev, uint32_t chn, const void *attr)
{
	struct attr_msg m = { .dev = dev, .chn = chn };

	memcpy(m.attr, attr, ATTR_SIZE);
	return mi_dev_call(&ldc, __func__, LDC_W(0x2, sizeof(m)), &m);
}

PUB int32_t MI_LDC_DestroyChannel(uint32_t dev, uint32_t chn)
{
	struct chn_msg m = { .dev = dev, .chn = chn };
	int32_t rc = mi_dev_call(&ldc, __func__, LDC_W(0x3, sizeof(m)), &m);

	if (rc == 0)
		return 0;
	if (_MI_PRINT_GetDebugLevel("ldc") > 0)
		printf("mi_ldc: DestroyChannel of device %u channel %u failed (%d)\n", dev, chn, rc);
	return E_FAILED;
}

PUB int32_t MI_LDC_GetOutputPortAttr(uint32_t dev, uint32_t chn, void *port)
{
	struct port_msg m = { .dev = dev, .chn = chn };
	int32_t rc;

	rc = mi_dev_call(&ldc, __func__, LDC_WR(0x4, sizeof(m)), &m);
	if (rc == 0)
		memcpy(port, m.port, PORT_SIZE);
	return rc;
}

PUB int32_t MI_LDC_SetOutputPortAttr(uint32_t dev, uint32_t chn, const void *port)
{
	struct port_msg m = { .dev = dev, .chn = chn };

	memcpy(m.port, port, PORT_SIZE);
	return mi_dev_call(&ldc, __func__, LDC_W(0x5, sizeof(m)), &m);
}

PUB int32_t MI_LDC_StartChannel(uint32_t dev, uint32_t chn)
{
	struct chn_msg m = { .dev = dev, .chn = chn };

	return mi_dev_call(&ldc, __func__, LDC_W(0x6, sizeof(m)), &m);
}

PUB int32_t MI_LDC_StopChannel(uint32_t dev, uint32_t chn)
{
	struct chn_msg m = { .dev = dev, .chn = chn };

	return mi_dev_call(&ldc, __func__, LDC_W(0x7, sizeof(m)), &m);
}

PUB int32_t MI_LDC_SetChnParam(uint32_t dev, uint32_t chn, const void *param)
{
	struct param_msg m = { .dev = dev, .chn = chn };

	memcpy(m.param, param, PARAM_SIZE);
	return mi_dev_call(&ldc, __func__, LDC_W(0x8, sizeof(m)), &m);
}

/* the parameter's part of the attribute: the two flags, the matrix and the focal lengths (stack §3) */
PUB int32_t MI_LDC_GetChnParam(uint32_t dev, uint32_t chn, void *param)
{
	struct attr_msg m = { .dev = dev, .chn = chn };
	uint8_t *p = param;
	int32_t rc;

	rc = mi_dev_call(&ldc, __func__, LDC_WR(0xa, sizeof(m)), &m);
	if (rc == 0) {
		memcpy(p, m.attr + 0x04, 2);
		memcpy(p + 0x04, m.attr + 0x08, 0x24);
		memcpy(p + 0x28, m.attr + 0x30, 8);
	}
	return rc;
}

PUB int32_t MI_LDC_DoLutDirectTask(uint32_t dev, uint32_t chn, const void *task)
{
	struct lut_msg m = { .dev = dev, .chn = chn };

	memcpy(m.task, task, LUT_SIZE);
	return mi_dev_call(&ldc, __func__, LDC_W(0x9, sizeof(m)), &m);
}
