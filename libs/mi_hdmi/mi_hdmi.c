/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_hdmi: user-space MI HDMI transmitter library over /dev/mi_hdmi.
 *
 * Thin wrapper over /dev/mi_hdmi plus the user-space hot-plug poll thread and EDID parser
 * (edid.c). Specification: docs/firmware/components/mi_disp-mi_hdmi.md §3 and mi-user-abi.md §2-§4.
 *
 * All 16 public entry points keep the MI_HDMI ABI, ioctl numbers, payload sizes and error codes. Where ours
 * differs from the vendor's: every pointer argument is checked, GetSinkInfo
 * asks about the device it is given, and DeInit ends the hot-plug thread before it returns.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"
#include "edid.h"

#define PUB __attribute__((visibility("default")))

#define HDMI_OPEN_FAIL 0x1F
#define HOTPLUG_POLL_MS 500u

/* Event types passed to MI_HDMI_EventCallBack. */
enum {
	HDMI_EVT_HOTPLUG = 0,
	HDMI_EVT_NO_PLUG = 1,
};

/* /dev/mi_hdmi ioctl numbers (type 'i'). */
enum {
	NR_INIT           = 0x00,
	NR_DEINIT         = 0x01,
	NR_OPEN           = 0x02,
	NR_CLOSE          = 0x03,
	NR_SET_ATTR       = 0x04,
	NR_GET_ATTR       = 0x05,
	NR_START          = 0x06,
	NR_STOP           = 0x07,
	NR_SET_AVMUTE     = 0x08,
	NR_FORCE_EDID     = 0x09,
	NR_SET_INFOFRAME  = 0x0a,
	NR_GET_INFOFRAME  = 0x0b,
	NR_SET_ANALOG_DRV = 0x0c,
	NR_SUPPORT_TIMING = 0x0d,
};

/* Payload sizes (bytes) inside /dev/mi_hdmi ioctls. */
enum {
	SZ_ATTR       = 0x30,
	SZ_INFOFRAME  = 0x28,
	SZ_ANALOG_DRV = 11,
};

typedef int32_t (*hdmi_event_cb)(uint32_t dev, uint32_t event, void *event_param, void *user_arg);

struct hdmi_init_param {
	hdmi_event_cb callback;
	void *user_arg;
};

/* Imported from libcam_os_wrapper.so and libmi_sys.so (resolved dynamically). */
extern void CamOsMsSleep(uint32_t ms);
extern int32_t _MI_PRINT_GetDebugLevel(const char *mod);

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_hdmi";

static struct mi_dev hdmi_dev = MI_DEV("hdmi");

/* The hot-plug poll thread: one per process, started by Init and ended by DeInit, which waits for it. */
struct poller {
	pthread_t tid;
	volatile uint8_t stop;
	uint8_t orphan;                 /* DeInit was called by the thread itself: it frees its own record */
	void *user_arg;
};
static pthread_mutex_t poll_lock = PTHREAD_MUTEX_INITIALIZER;
static struct poller *poller;           /* the running one, under poll_lock */
static hdmi_event_cb volatile registered_cb;

PUB int32_t MI_HDMI_GetAttr(uint32_t dev, void *attr);

/* ---- Raw no-payload ioctls (Init / DeInit use _IO with arg 0) ---- */

static int32_t hdmi_call_empty(const char *fn, unsigned nr)
{
	unsigned long cmd = _IO('i', nr);
	int32_t rc = ioctl(mi_dev_fd(&hdmi_dev), cmd, 0);

	if (rc == -1)
		printf("[%s] ioctl 0x%08lx: %s\n", fn, cmd, strerror(errno));
	return rc;
}

static int32_t hdmi_call_dev(const char *fn, unsigned nr, uint32_t dev)
{
	uint32_t msg = dev;
	return mi_dev_call(&hdmi_dev, fn, _IOC(_IOC_WRITE, 'i', nr, sizeof(msg)), &msg);
}

/* ---- Hot-plug monitor thread ---- */

static void *hotplug_worker(void *arg)
{
	struct poller *p = arg;
	uint8_t attr[SZ_ATTR];
	uint8_t prev_connect = 0;

	memset(attr, 0, sizeof(attr));
	MI_HDMI_GetAttr(0, attr);
	prev_connect = attr[0];

	while (!p->stop) {
		memset(attr, 0, sizeof(attr));
		if (MI_HDMI_GetAttr(0, attr) == 0) {
			uint8_t cur = attr[0];

			if (cur != prev_connect) {
				hdmi_event_cb cb = registered_cb;
				uint32_t evt = (cur == 1u) ? HDMI_EVT_HOTPLUG : HDMI_EVT_NO_PLUG;

				prev_connect = cur;
				if (cb != NULL && !p->stop)
					cb(0, evt, NULL, p->user_arg);
			}
		}
		CamOsMsSleep(HOTPLUG_POLL_MS);
	}
	if (p->orphan)
		free(p);
	return NULL;
}

static void start_hotplug_if_needed(const struct hdmi_init_param *param)
{
	struct poller *p;

	pthread_mutex_lock(&poll_lock);
	if (poller) {
		pthread_mutex_unlock(&poll_lock);
		if (_MI_PRINT_GetDebugLevel("hdmi") >= 5)
			printf("[MI INFO]:hdmi: hot-plug thread already running\n");
		return;
	}
	if (param->callback != NULL)
		registered_cb = param->callback;

	p = calloc(1, sizeof(*p));
	if (p) {
		p->user_arg = param->user_arg;
		if (pthread_create(&p->tid, NULL, hotplug_worker, p) == 0)
			poller = p;
		else
			free(p);
	}
	pthread_mutex_unlock(&poll_lock);
}

/* The thread told to stop and waited for, so that a new Init meets no old thread and its callback. */
static void stop_hotplug(void)
{
	struct poller *p;

	pthread_mutex_lock(&poll_lock);
	p = poller;
	poller = NULL;
	registered_cb = NULL;
	pthread_mutex_unlock(&poll_lock);
	if (!p)
		return;
	p->stop = 1;
	if (pthread_equal(p->tid, pthread_self())) {
		p->orphan = 1;                  /* called from its own callback: it ends after the callback returns */
		pthread_detach(p->tid);
		return;
	}
	pthread_join(p->tid, NULL);
	free(p);
}

/* ---- Lifecycle ---- */

PUB int32_t MI_HDMI_Init(const struct hdmi_init_param *param)
{
	if (param == NULL)
		return HDMI_ERR_PARAM;

	int32_t rc = hdmi_call_empty(__func__, NR_INIT);

	if (rc == 0)
		start_hotplug_if_needed(param);
	return rc;
}

PUB int32_t MI_HDMI_DeInit(void)
{
	stop_hotplug();
	return hdmi_call_empty(__func__, NR_DEINIT);
}

PUB int32_t MI_HDMI_InitDev(const struct hdmi_init_param *param)
{
	int32_t rc;

	if (param == NULL)
		return HDMI_ERR_PARAM;
	if (mi_dev_fd(&hdmi_dev) < 0)
		return HDMI_OPEN_FAIL;
	rc = hdmi_call_empty(__func__, NR_INIT);
	if (rc == 0)
		start_hotplug_if_needed(param);
	return rc;
}

PUB int32_t MI_HDMI_DeInitDev(void)
{
	stop_hotplug();
	(void)hdmi_call_empty(__func__, NR_DEINIT);
	return mi_dev_close(&hdmi_dev);
}

/* ---- Device operations ---- */

PUB int32_t MI_HDMI_Open(uint32_t dev)
{
	return hdmi_call_dev(__func__, NR_OPEN, dev);
}

PUB int32_t MI_HDMI_Close(uint32_t dev)
{
	return hdmi_call_dev(__func__, NR_CLOSE, dev);
}

PUB int32_t MI_HDMI_SetAttr(uint32_t dev, const void *attr)
{
	uint8_t msg[4 + SZ_ATTR];

	if (attr == NULL)
		return HDMI_ERR_PARAM;
	memcpy(msg, &dev, 4);
	memcpy(msg + 4, attr, SZ_ATTR);
	return mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_WRITE, 'i', NR_SET_ATTR, sizeof(msg)), msg);
}

PUB int32_t MI_HDMI_GetAttr(uint32_t dev, void *attr)
{
	uint8_t msg[4 + SZ_ATTR];
	int32_t rc;

	if (attr == NULL)
		return HDMI_ERR_PARAM;

	memset(msg, 0, sizeof(msg));
	memcpy(msg, &dev, 4);
	rc = mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_GET_ATTR, sizeof(msg)), msg);
	if (rc == 0)
		memcpy(attr, msg + 4, SZ_ATTR);
	return rc;
}

PUB int32_t MI_HDMI_Start(uint32_t dev)
{
	return hdmi_call_dev(__func__, NR_START, dev);
}

PUB int32_t MI_HDMI_Stop(uint32_t dev)
{
	return hdmi_call_dev(__func__, NR_STOP, dev);
}

PUB int32_t MI_HDMI_SetAvMute(uint32_t dev, uint8_t mute)
{
	uint32_t msg[2] = { dev, (uint32_t)mute };
	return mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_WRITE, 'i', NR_SET_AVMUTE, sizeof(msg)), msg);
}

PUB int32_t MI_HDMI_ForceGetEdid(uint32_t dev, struct hdmi_edid_blob *edid)
{
	struct {
		uint32_t dev;
		struct hdmi_edid_blob edid;
	} msg;
	int32_t rc;

	if (edid == NULL)
		return HDMI_ERR_PARAM;

	memset(&msg, 0, sizeof(msg));
	msg.dev = dev;
	rc = mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_FORCE_EDID, sizeof(msg)), &msg);
	if (rc != 0)
		return HDMI_ERR_EDID_DATA;

	memcpy(edid, &msg.edid, sizeof(*edid));
	return 0;
}

PUB int32_t MI_HDMI_SetInfoFrame(uint32_t dev, const void *frame)
{
	uint8_t msg[4 + SZ_INFOFRAME];

	if (frame == NULL)
		return HDMI_ERR_PARAM;
	memcpy(msg, &dev, 4);
	memcpy(msg + 4, frame, SZ_INFOFRAME);
	return mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_WRITE, 'i', NR_SET_INFOFRAME, sizeof(msg)), msg);
}

PUB int32_t MI_HDMI_GetInfoFrame(uint32_t dev, uint32_t type, void *frame)
{
	uint8_t msg[8 + SZ_INFOFRAME];
	int32_t rc;

	if (frame == NULL)
		return HDMI_ERR_PARAM;

	memset(msg, 0, sizeof(msg));
	memcpy(msg, &dev, 4);
	memcpy(msg + 4, &type, 4);
	rc = mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_GET_INFOFRAME, sizeof(msg)), msg);
	if (rc == 0)
		memcpy(frame, msg + 8, SZ_INFOFRAME);
	return rc;
}

PUB int32_t MI_HDMI_SetAnalogDrvCurrent(uint32_t dev, const void *drv)
{
	uint8_t msg[16];

	if (drv == NULL)
		return HDMI_ERR_PARAM;
	memset(msg, 0, sizeof(msg));
	memcpy(msg, &dev, 4);
	memcpy(msg + 4, drv, SZ_ANALOG_DRV);
	return mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_WRITE, 'i', NR_SET_ANALOG_DRV, sizeof(msg)), msg);
}

/* Internal helper called by edid.c during the driver capability pass. */
int32_t hdmi_query_timing_support(uint32_t timing, uint8_t *supported)
{
	struct {
		uint32_t reserved;
		uint32_t timing;
		uint8_t supported;
		uint8_t pad[3];
	} msg;
	int32_t rc;

	memset(&msg, 0, sizeof(msg));
	msg.timing = timing;
	rc = mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_SUPPORT_TIMING, sizeof(msg)), &msg);
	if (rc == 0)
		*supported = msg.supported;
	return rc;
}

PUB int32_t MI_HDMI_GetSinkInfo(uint32_t dev, struct hdmi_sink_info *sink)
{
	uint8_t attr[SZ_ATTR];
	struct {
		uint32_t dev;
		struct hdmi_edid_blob edid;
	} msg;
	int32_t rc;

	if (sink == NULL)
		return HDMI_ERR_PARAM;

	memset(sink, 0, sizeof(*sink));
	memset(attr, 0, sizeof(attr));
	if (MI_HDMI_GetAttr(dev, attr) == 0)
		sink->connected = attr[0];
	if (sink->connected == 0)
		return 0;

	memset(&msg, 0, sizeof(msg));
	msg.dev = dev;
	rc = mi_dev_call(&hdmi_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_FORCE_EDID, sizeof(msg)), &msg);
	if (rc != 0)
		return HDMI_ERR_EDID_PARSE;

	if (msg.edid.valid == 0 || msg.edid.length == 0)
		return 0;

	return hdmi_parse_edid(msg.edid.data, sink);
}
