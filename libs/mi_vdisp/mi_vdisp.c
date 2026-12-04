/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_vdisp: the user-space MI virtual-display library over /dev/mi_vdisp for SigmaStar SSC8836 / Mercury6.
 * Specification: docs/firmware/components/mi_vdisp-mi_shadow.md §2.2 (the ioctls), §2.3 (this library);
 * mi-user-abi.md §2–§4 (the descriptor, the call, the answer).
 *
 * Each call packs its device, channel or port and structure into the ioctl's payload and sends it in the MI wrapper
 * (mi_dev.h). As the vendor's library does:
 * - Init and Exit send their ioctl with no argument at all, not a wrapper;
 * - the Get calls give the attribute back only when the kernel answered 0;
 * - InitDev opens the device (0x1F, a bare number, when it cannot) and sends Init; DeInitDev sends Exit, closes the
 *   descriptor and answers the close's result.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define VD_W(nr, sz)	_IOC(_IOC_WRITE, 'i', (nr), (sz))
#define VD_WR(nr, sz)	_IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

#define OUT_SIZE	0x20	/* MI_VDISP_OutputPortAttr_t */
#define CHN_SIZE	0x14	/* MI_VDISP_InputChnAttr_t */

struct dev_msg { uint32_t dev; };
struct chn_msg { uint32_t dev, chn; };
struct out_msg { uint32_t dev, port; uint8_t attr[OUT_SIZE]; };
struct attr_msg { uint32_t dev, chn; uint8_t attr[CHN_SIZE]; };

_Static_assert(sizeof(struct out_msg) == 0x28, "out_msg size");
_Static_assert(sizeof(struct attr_msg) == 0x1c, "attr_msg size");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_vdisp";

static struct mi_dev vdisp = MI_DEV("vdisp");

/* Init and Exit: the command alone, argument 0 */
static int32_t bare(const char *fn, unsigned nr)
{
	int32_t rc = ioctl(mi_dev_fd(&vdisp), _IO('i', nr), 0);

	if (rc == -1)
		printf("[%s] ioctl 0x%08lx: %s\n", fn, (unsigned long)_IO('i', nr), strerror(errno));
	return rc;
}

PUB int32_t MI_VDISP_Init(void)
{
	return bare(__func__, 0x0);
}

PUB int32_t MI_VDISP_Exit(void)
{
	return bare(__func__, 0x1);
}

static int32_t on_dev(const char *fn, unsigned nr, uint32_t dev)
{
	struct dev_msg m = { dev };

	return mi_dev_call(&vdisp, fn, VD_W(nr, sizeof(m)), &m);
}

static int32_t on_chn(const char *fn, unsigned nr, uint32_t dev, uint32_t chn)
{
	struct chn_msg m = { dev, chn };

	return mi_dev_call(&vdisp, fn, VD_W(nr, sizeof(m)), &m);
}

PUB int32_t MI_VDISP_OpenDevice(uint32_t dev)
{
	return on_dev(__func__, 0x2, dev);
}

PUB int32_t MI_VDISP_CloseDevice(uint32_t dev)
{
	return on_dev(__func__, 0x3, dev);
}

PUB int32_t MI_VDISP_SetOutputPortAttr(uint32_t dev, uint32_t port, const void *attr)
{
	struct out_msg m = { dev, port, { 0 } };

	memcpy(m.attr, attr, OUT_SIZE);
	return mi_dev_call(&vdisp, __func__, VD_W(0x4, sizeof(m)), &m);
}

PUB int32_t MI_VDISP_GetOutputPortAttr(uint32_t dev, uint32_t port, void *attr)
{
	struct out_msg m = { dev, port, { 0 } };
	int32_t rc = mi_dev_call(&vdisp, __func__, VD_WR(0x5, sizeof(m)), &m);

	if (rc == 0)
		memcpy(attr, m.attr, OUT_SIZE);
	return rc;
}

PUB int32_t MI_VDISP_SetInputChannelAttr(uint32_t dev, uint32_t chn, const void *attr)
{
	struct attr_msg m = { dev, chn, { 0 } };

	memcpy(m.attr, attr, CHN_SIZE);
	return mi_dev_call(&vdisp, __func__, VD_W(0x6, sizeof(m)), &m);
}

PUB int32_t MI_VDISP_GetInputChannelAttr(uint32_t dev, uint32_t chn, void *attr)
{
	struct attr_msg m = { dev, chn, { 0 } };
	int32_t rc = mi_dev_call(&vdisp, __func__, VD_WR(0x7, sizeof(m)), &m);

	if (rc == 0)
		memcpy(attr, m.attr, CHN_SIZE);
	return rc;
}

PUB int32_t MI_VDISP_EnableInputChannel(uint32_t dev, uint32_t chn)
{
	return on_chn(__func__, 0x8, dev, chn);
}

PUB int32_t MI_VDISP_DisableInputChannel(uint32_t dev, uint32_t chn)
{
	return on_chn(__func__, 0x9, dev, chn);
}

PUB int32_t MI_VDISP_StartDev(uint32_t dev)
{
	return on_dev(__func__, 0xa, dev);
}

PUB int32_t MI_VDISP_StopDev(uint32_t dev)
{
	return on_dev(__func__, 0xb, dev);
}

PUB int32_t MI_VDISP_InitDev(void *param)
{
	(void)param;
	if (mi_dev_fd(&vdisp) < 0)
		return 0x1f;
	return bare(__func__, 0x0);
}

PUB int32_t MI_VDISP_DeInitDev(void)
{
	bare(__func__, 0x1);
	return mi_dev_close(&vdisp);
}
