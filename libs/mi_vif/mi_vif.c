/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_vif: user-space MI video-input library over /dev/mi_vif, a drop-in for libmi_vif.so
 * on SigmaStar SSC8836 / Mercury6.
 *
 * Each exported function packs its arguments into the /dev/mi_vif ioctl payload and calls the
 * kernel through the 16-byte MI wrapper (mi_dev.h). Specification: docs/firmware/components/mi-capture.md
 * §3.3, §3.16 and mi-user-abi.md §2–§4, §10.
 *
 * ABI details kept for existing callers:
 * - Get* and Query calls copy outputs back to the caller only when the ioctl returns 0, after a zeroed payload.
 * - CreateDevGroup and CreateDevGroupExt count the groups this process made; the destroy that takes the count to 0
 *   closes /dev/mi_vif.
 * - CallBackTask_Register / CallBackTask_UnRegister do not open the device or issue an ioctl; they
 *   log a notice.
 * - Failed ioctls print to stdout (mi_dev.h).
 *
 * Where ours differs:
 * - DestroyDevGroup answers the kernel's answer. It counts down and closes only when a group this process made
 *   is gone (the vendor's closed whenever its 16-bit count was 0, answering close()'s result and wrapping below 0).
 * - The count is kept under a lock and starts at 0 in a child after fork(), which opens its own descriptor.
 * - A call given a NULL pointer answers MI_ERR_VIF_NULL_PTR before anything is sent.
 * - GetDevStatus sends a zeroed payload, as the other getters do.
 * - CallBackTask_Register / UnRegister answer MI_ERR_VIF_NOT_SUPPORT: no event will come.
 * - A closed descriptor's slot leaves the descriptor table whatever the order of the closes (mi_dev.h).
 */
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define VIF_NULL_PTR    ((int32_t)0xA0062006) /* MI_ERR_VIF_NULL_PTR */
#define VIF_NOT_SUPPORT ((int32_t)0xA0062008) /* MI_ERR_VIF_NOT_SUPPORT */

#define VIF_W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define VIF_WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

/* /dev/mi_vif ioctl numbers (type 'i'). */
enum {
	VIF_NR_CREATE_GROUP     = 0x00,
	VIF_NR_CREATE_GROUP_EXT = 0x01,
	VIF_NR_DESTROY_GROUP    = 0x02,
	VIF_NR_GET_GROUP_ATTR   = 0x03,
	VIF_NR_SET_DEV_ATTR     = 0x04,
	VIF_NR_GET_DEV_ATTR     = 0x05,
	VIF_NR_ENABLE_DEV       = 0x06,
	VIF_NR_DISABLE_DEV      = 0x07,
	VIF_NR_GET_DEV_STATUS   = 0x08,
	VIF_NR_SET_PORT_ATTR    = 0x09,
	VIF_NR_GET_PORT_ATTR    = 0x0a,
	VIF_NR_ENABLE_PORT      = 0x0b,
	VIF_NR_DISABLE_PORT     = 0x0c,
	VIF_NR_QUERY            = 0x0d,
};

/* Byte sizes of caller structs carried in ioctl payloads. */
enum {
	VIF_SZ_GROUP_ATTR = 0x1c, /* MI_VIF_GroupAttr_t */
	VIF_SZ_GROUP_EXT  = 0x14, /* MI_VIF_GroupExtAttr_t */
	VIF_SZ_DEV_ATTR   = 0x14, /* MI_VIF_DevAttr_t */
	VIF_SZ_DEV_STATUS = 0x14, /* MI_VIF_DevStatus_t */
	VIF_SZ_PORT_ATTR  = 0x14, /* MI_VIF_OutputPortAttr_t */
	VIF_SZ_PORT_STAT  = 0x1c, /* MI_VIF_DevPortStat_t */
};

/* Wire payloads for /dev/mi_vif ioctls. */
struct vif_group_msg {
	uint32_t grp;
	uint8_t attr[VIF_SZ_GROUP_ATTR];
};

struct vif_group_ext_msg {
	uint32_t grp;
	uint8_t attr[VIF_SZ_GROUP_ATTR];
	uint8_t ext[VIF_SZ_GROUP_EXT];
};

struct vif_dev_msg {
	uint32_t dev;
	uint8_t body[VIF_SZ_DEV_ATTR];
};

struct vif_port_msg {
	uint32_t dev;
	uint32_t port;
	uint8_t attr[VIF_SZ_PORT_ATTR];
};

struct vif_query_msg {
	uint32_t dev;
	uint32_t port;
	uint8_t stat[VIF_SZ_PORT_STAT];
};

_Static_assert(sizeof(struct vif_group_msg) == 0x20, "vif_group_msg size");
_Static_assert(offsetof(struct vif_group_msg, attr) == 0x04, "vif_group_msg attr offset");
_Static_assert(sizeof(struct vif_group_ext_msg) == 0x34, "vif_group_ext_msg size");
_Static_assert(offsetof(struct vif_group_ext_msg, ext) == 0x20, "vif_group_ext_msg ext offset");
_Static_assert(sizeof(struct vif_dev_msg) == 0x18, "vif_dev_msg size");
_Static_assert(VIF_SZ_DEV_STATUS == VIF_SZ_DEV_ATTR, "dev status and attr share size");
_Static_assert(sizeof(struct vif_port_msg) == 0x1c, "vif_port_msg size");
_Static_assert(offsetof(struct vif_port_msg, attr) == 0x08, "vif_port_msg attr offset");
_Static_assert(sizeof(struct vif_query_msg) == 0x24, "vif_query_msg size");
_Static_assert(offsetof(struct vif_query_msg, stat) == 0x08, "vif_query_msg stat offset");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_vif";

static struct mi_dev vif_dev = MI_DEV("vif");

/* The groups this process made: its count, the process it is for, and the lock of the calls that change it. */
static pthread_mutex_t vif_group_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t vif_group_count;
static pid_t vif_group_pid;

static void vif_group_own(void)
{
	if (vif_group_pid != getpid()) {
		vif_group_pid = getpid();
		vif_group_count = 0;
	}
}

/* ---- Internal dispatch helpers ---- */

static int32_t send_word1(const char *fn, unsigned nr, uint32_t a)
{
	return mi_dev_call(&vif_dev, fn, VIF_W(nr, sizeof(a)), &a);
}

static int32_t send_words2(const char *fn, unsigned nr, uint32_t a, uint32_t b)
{
	uint32_t msg[2] = { a, b };

	return mi_dev_call(&vif_dev, fn, VIF_W(nr, sizeof(msg)), msg);
}

/* ---- Device groups ---- */

PUB int32_t MI_VIF_CreateDevGroup(uint32_t grp, const void *attr)
{
	struct vif_group_msg msg = { .grp = grp };
	int32_t rc;

	if (!attr)
		return VIF_NULL_PTR;
	memcpy(msg.attr, attr, sizeof(msg.attr));
	pthread_mutex_lock(&vif_group_lock);
	vif_group_own();
	rc = mi_dev_call(&vif_dev, __func__, VIF_W(VIF_NR_CREATE_GROUP, sizeof(msg)), &msg);
	if (rc == 0)
		vif_group_count++;
	pthread_mutex_unlock(&vif_group_lock);
	return rc;
}

PUB int32_t MI_VIF_CreateDevGroupExt(uint32_t grp, const void *attr, const void *ext)
{
	struct vif_group_ext_msg msg = { .grp = grp };
	int32_t rc;

	if (!attr || !ext)
		return VIF_NULL_PTR;
	memcpy(msg.attr, attr, sizeof(msg.attr));
	memcpy(msg.ext, ext, sizeof(msg.ext));
	pthread_mutex_lock(&vif_group_lock);
	vif_group_own();
	rc = mi_dev_call(&vif_dev, __func__, VIF_W(VIF_NR_CREATE_GROUP_EXT, sizeof(msg)), &msg);
	if (rc == 0)
		vif_group_count++;
	pthread_mutex_unlock(&vif_group_lock);
	return rc;
}

PUB int32_t MI_VIF_DestroyDevGroup(uint32_t grp)
{
	int32_t rc;

	pthread_mutex_lock(&vif_group_lock);
	vif_group_own();
	rc = send_word1(__func__, VIF_NR_DESTROY_GROUP, grp);
	if (rc == 0 && vif_group_count > 0 && --vif_group_count == 0)
		mi_dev_close(&vif_dev);
	pthread_mutex_unlock(&vif_group_lock);
	return rc;
}

PUB int32_t MI_VIF_GetDevGroupAttr(uint32_t grp, void *attr)
{
	struct vif_group_msg msg = { .grp = grp };
	int32_t rc;

	if (!attr)
		return VIF_NULL_PTR;
	rc = mi_dev_call(&vif_dev, __func__, VIF_WR(VIF_NR_GET_GROUP_ATTR, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(attr, msg.attr, sizeof(msg.attr));
	return rc;
}

/* ---- Devices ---- */

PUB int32_t MI_VIF_SetDevAttr(uint32_t dev, const void *attr)
{
	struct vif_dev_msg msg = { .dev = dev };

	if (!attr)
		return VIF_NULL_PTR;
	memcpy(msg.body, attr, sizeof(msg.body));
	return mi_dev_call(&vif_dev, __func__, VIF_W(VIF_NR_SET_DEV_ATTR, sizeof(msg)), &msg);
}

PUB int32_t MI_VIF_GetDevAttr(uint32_t dev, void *attr)
{
	struct vif_dev_msg msg = { .dev = dev };
	int32_t rc;

	if (!attr)
		return VIF_NULL_PTR;
	rc = mi_dev_call(&vif_dev, __func__, VIF_WR(VIF_NR_GET_DEV_ATTR, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(attr, msg.body, sizeof(msg.body));
	return rc;
}

PUB int32_t MI_VIF_EnableDev(uint32_t dev)
{
	return send_word1(__func__, VIF_NR_ENABLE_DEV, dev);
}

PUB int32_t MI_VIF_DisableDev(uint32_t dev)
{
	return send_word1(__func__, VIF_NR_DISABLE_DEV, dev);
}

PUB int32_t MI_VIF_GetDevStatus(uint32_t dev, void *status)
{
	struct vif_dev_msg msg = { .dev = dev };
	int32_t rc;

	if (!status)
		return VIF_NULL_PTR;
	rc = mi_dev_call(&vif_dev, __func__, VIF_WR(VIF_NR_GET_DEV_STATUS, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(status, msg.body, sizeof(msg.body));
	return rc;
}

/* ---- Output ports ---- */

PUB int32_t MI_VIF_SetOutputPortAttr(uint32_t dev, uint32_t port, const void *attr)
{
	struct vif_port_msg msg = { .dev = dev, .port = port };

	if (!attr)
		return VIF_NULL_PTR;
	memcpy(msg.attr, attr, sizeof(msg.attr));
	return mi_dev_call(&vif_dev, __func__, VIF_W(VIF_NR_SET_PORT_ATTR, sizeof(msg)), &msg);
}

PUB int32_t MI_VIF_GetOutputPortAttr(uint32_t dev, uint32_t port, void *attr)
{
	struct vif_port_msg msg = { .dev = dev, .port = port };
	int32_t rc;

	if (!attr)
		return VIF_NULL_PTR;
	rc = mi_dev_call(&vif_dev, __func__, VIF_WR(VIF_NR_GET_PORT_ATTR, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(attr, msg.attr, sizeof(msg.attr));
	return rc;
}

PUB int32_t MI_VIF_EnableOutputPort(uint32_t dev, uint32_t port)
{
	return send_words2(__func__, VIF_NR_ENABLE_PORT, dev, port);
}

PUB int32_t MI_VIF_DisableOutputPort(uint32_t dev, uint32_t port)
{
	return send_words2(__func__, VIF_NR_DISABLE_PORT, dev, port);
}

PUB int32_t MI_VIF_Query(uint32_t dev, uint32_t port, void *stat)
{
	struct vif_query_msg msg = { .dev = dev, .port = port };
	int32_t rc;

	if (!stat)
		return VIF_NULL_PTR;
	rc = mi_dev_call(&vif_dev, __func__, VIF_WR(VIF_NR_QUERY, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(stat, msg.stat, sizeof(msg.stat));
	return rc;
}

/* ---- Kernel-only IRQ callbacks ---- */

PUB int32_t MI_VIF_CallBackTask_Register(uint32_t dev, const void *param)
{
	(void)dev;
	(void)param;
	printf("[%s] kernel mode only\n", __func__);
	return VIF_NOT_SUPPORT;
}

PUB int32_t MI_VIF_CallBackTask_UnRegister(uint32_t dev, const void *param)
{
	(void)dev;
	(void)param;
	printf("[%s] kernel mode only\n", __func__);
	return VIF_NOT_SUPPORT;
}
