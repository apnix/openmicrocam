/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_shadow: the user-space library over /dev/mi_shadow for SigmaStar SSC8836 / Mercury6 — a process registers an
 * MI device of its own, answers the device's events and moves buffers through its ports.
 * Specification: docs/firmware/components/mi_vdisp-mi_shadow.md §6.2 (the ioctls), §8 (this library);
 * mi-user-abi.md §2–§4 (the descriptor, the call, the answer).
 *
 * As the vendor's library does:
 * - one registration with callbacks per process: its callbacks and user data are kept here, and a thread waits for
 *   the device's events and answers each with its callback's result (a missing callback answers 0); the thread runs
 *   only when a callback was given;
 * - the thread answers only an event the call gave: a wait that ended without one (0x14) or failed is not passed to
 *   a callback;
 * - after a dump callback the library copies 0x8000 bytes of the caller's dump buffer into the kernel;
 * - a failed GetOutputPortBuf fills the caller's buffer information with 0x1A bytes, a failed GetInputPortBuf with
 *   0xF1; RegisterDev that fails gives the handle 0x12345687;
 * - DisableChannel and DisableInputPort ask again every 5 ms while the device is busy, up to 101 busy answers, then
 *   answer busy (the vendor's DisableInputPort asks without end); DisableOutputPort waits 5 ms once and answers busy;
 * - InitDev opens the device (0x1F when it cannot); DeInitDev closes it.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define SH_W(nr, sz)	_IOC(_IOC_WRITE, 'i', (nr), (sz))
#define SH_WR(nr, sz)	_IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

#define E_BUSY		((int32_t)0xA0142012)
#define E_FAILED	((int32_t)0xA014201F)
#define BAD_HANDLE	0x12345687
#define EV_EXIT		0x13
#define EVENTS		0x12
#define DUMP_SIZE	0x8000
#define INFO_SIZE	0x108	/* MI_SYS_BufInfo_t */
#define CONF_SIZE	0x78	/* MI_SYS_BufConf_t */

typedef struct { uint32_t mod, dev, chn, port; } chn_port;
typedef int32_t (*bind_cb)(chn_port *self, chn_port *peer, void *usr);
typedef int32_t (*dump_cb)(uint32_t h, uint32_t zero, void *usr);
typedef int32_t (*cmd_cb)(uint32_t h, uint32_t zero, uint8_t argc, char **argv, void *usr);

/* MI_SHADOW_RegisterDevParams_t, 0x5C bytes */
struct params {
	uint32_t mod, dev, in_ports, out_ports, chns;
	bind_cb bind[4];		/* events 0–3 */
	dump_cb dump[5];		/* events 5–9 */
	cmd_cb cmd[7];			/* events 0x0B–0x11 */
	void *bind_usr, *dump_usr;
};
_Static_assert(sizeof(struct params) == 0x5c, "params size");

struct reg_msg { uint32_t mod, dev, in_ports, out_ports, chns, handle; };
struct get_out_msg {
	uint32_t h, chn, port, rsv;
	uint8_t info[INFO_SIZE];
	uint32_t buf, rsv1;
	uint8_t conf[CONF_SIZE];
	uint8_t blocked, rsv2[7];
};
struct get_in_msg { uint32_t h, chn, port, rsv; uint8_t info[INFO_SIZE]; uint32_t buf, rsv1; };
struct two_msg { uint32_t h, v; };
struct wait_msg {
	uint32_t h, zero, type;
	chn_port a, b;
	uint8_t argc, rsv[3];
	char *argv[8];
	uint8_t rsv1[0x80 - 0x50];
	uint32_t timeout;
};
struct status_msg { uint32_t h, chn, port; uint8_t on, whole, input, rsv; };
struct ext_msg { uint32_t h, chn, port; uint8_t ext[8]; };
struct exit_msg { uint32_t h, rsv[5]; };

_Static_assert(sizeof(struct get_out_msg) == 0x1a0, "get_out_msg size");
_Static_assert(sizeof(struct get_in_msg) == 0x120, "get_in_msg size");
_Static_assert(sizeof(struct wait_msg) == 0x84, "wait_msg size");
_Static_assert(sizeof(struct status_msg) == 0x10, "status_msg size");
_Static_assert(sizeof(struct ext_msg) == 0x14, "ext_msg size");
_Static_assert(sizeof(struct exit_msg) == 0x18, "exit_msg size");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_shadow";

/* libcam_os_wrapper's */
typedef struct { uint32_t priority, stack; char *name; } cam_thread_attr;
int CamOsThreadCreate(void **thread, const cam_thread_attr *a, void *(*entry)(void *), void *arg);
int CamOsThreadJoin(void *thread);
void CamOsMsSleep(uint32_t ms);

static struct mi_dev shadow = MI_DEV("shadow");

/* the one registration with callbacks this process has */
static struct {
	uint32_t h;
	void *events[EVENTS];		/* by event type; 4 and 10 have none */
	void *bind_usr, *dump_usr;
	void *thread;
	volatile int running;
} reg;

PUB int32_t _MI_SHADOW_SetCallbackResult(uint32_t h, int32_t result)
{
	struct two_msg m = { h, (uint32_t)result };

	return mi_dev_call(&shadow, __func__, SH_W(0x8, sizeof(m)), &m);
}

static int32_t answer(struct wait_msg *m, char **argv)
{
	void *fn = m->type < EVENTS ? reg.events[m->type] : NULL;
	int32_t r = 0;

	if (!fn)
		return 0;
	if (m->type < 4) {
		r = ((bind_cb)fn)(&m->a, &m->b, reg.bind_usr);
	} else if (m->type < 10) {
		struct two_msg c = { reg.h, (uint32_t)(uintptr_t)reg.dump_usr };

		r = ((dump_cb)fn)(reg.h, 0, reg.dump_usr);
		mi_dev_call(&shadow, "MI_SHADOW_CopyDumpBuf", SH_W(0xd, sizeof(c)), &c);
	} else {
		r = ((cmd_cb)fn)(reg.h, 0, m->argc, argv, NULL);
	}
	return r;
}

static void *event_thread(void *arg)
{
	static char words[8][32];
	char *argv[8];
	struct wait_msg m;
	int32_t rc;
	int i;

	(void)arg;
	for (i = 0; i < 8; i++)
		argv[i] = words[i];
	while (reg.running) {
		memset(words, 0, sizeof(words));
		memset(&m, 0, sizeof(m));
		m.h = reg.h;
		for (i = 0; i < 8; i++)
			m.argv[i] = words[i];
		m.timeout = 500;
		rc = mi_dev_call(&shadow, "MI_SHADOW_WaitCallBack", SH_WR(0x7, sizeof(m)), &m);
		if (m.type == EV_EXIT) {
			printf("mi_shadow: event thread ends\n");
			break;
		}
		if (rc != 0)
			continue;
		_MI_SHADOW_SetCallbackResult(reg.h, answer(&m, argv));
	}
	return NULL;
}

PUB int32_t MI_SHADOW_RegisterDev(struct params *p, uint32_t *ph)
{
	struct reg_msg m;
	cam_thread_attr attr = { 0, 0, "Shadow Callback" };
	int32_t rc;
	int i, any = 0;

	if (!p)
		return E_FAILED;
	m = (struct reg_msg){ p->mod, p->dev, p->in_ports, p->out_ports, p->chns, 0 };
	rc = mi_dev_call(&shadow, __func__, SH_WR(0x0, sizeof(m)), &m);
	if (rc) {
		*ph = BAD_HANDLE;
		return rc;
	}
	*ph = m.handle;
	reg.h = m.handle;
	memset(reg.events, 0, sizeof(reg.events));
	for (i = 0; i < 4; i++)
		reg.events[i] = (void *)p->bind[i];
	for (i = 0; i < 5; i++)
		reg.events[5 + i] = (void *)p->dump[i];
	for (i = 0; i < 7; i++)
		reg.events[11 + i] = (void *)p->cmd[i];
	reg.bind_usr = p->bind_usr;
	reg.dump_usr = p->dump_usr;
	for (i = 0; i < EVENTS; i++)
		any |= reg.events[i] != NULL;
	if (any) {
		reg.running = 1;
		CamOsThreadCreate(&reg.thread, &attr, event_thread, NULL);
	}
	return 0;
}

PUB int32_t MI_SHADOW_UnRegisterDev(uint32_t h)
{
	struct exit_msg e = { h, { 0 } };
	struct two_msg m = { h, 0 };

	reg.running = 0;
	mi_dev_call(&shadow, "MI_SHADOW_ExitEventThread", SH_WR(0xc, sizeof(e)), &e);
	if (reg.thread) {
		CamOsThreadJoin(reg.thread);
		reg.thread = NULL;
	}
	return mi_dev_call(&shadow, __func__, SH_W(0x1, sizeof(m.h)), &m);
}

PUB int32_t MI_SHADOW_GetOutputPortBuf(uint32_t h, uint32_t chn, uint32_t port, const void *conf, uint8_t *blocked,
				       void *info, uint32_t *buf)
{
	struct get_out_msg m;
	int32_t rc;

	if (!conf || !info)
		return E_FAILED;
	memset(&m, 0, sizeof(m));
	m.h = h;
	m.chn = chn;
	m.port = port;
	memcpy(m.conf, conf, CONF_SIZE);
	rc = mi_dev_call(&shadow, __func__, SH_WR(0x2, sizeof(m)), &m);
	if (rc) {
		memset(info, 0x1a, INFO_SIZE);
		return rc;
	}
	memcpy(info, m.info, INFO_SIZE);
	*buf = m.buf;
	if (blocked)
		*blocked = m.blocked;
	return 0;
}

PUB int32_t MI_SHADOW_GetInputPortBuf(uint32_t h, uint32_t chn, uint32_t port, void *info, uint32_t *buf)
{
	struct get_in_msg m;
	int32_t rc;

	if (!info)
		return E_FAILED;
	memset(&m, 0, sizeof(m));
	m.h = h;
	m.chn = chn;
	m.port = port;
	rc = mi_dev_call(&shadow, __func__, SH_WR(0x3, sizeof(m)), &m);
	if (rc) {
		memset(info, 0xf1, INFO_SIZE);
		return rc;
	}
	memcpy(info, m.info, INFO_SIZE);
	*buf = m.buf;
	return 0;
}

static int32_t on_buf(const char *fn, unsigned nr, uint32_t h, uint32_t v)
{
	struct two_msg m = { h, v };

	return mi_dev_call(&shadow, fn, SH_W(nr, sizeof(m)), &m);
}

PUB int32_t MI_SHADOW_FinishBuf(uint32_t h, uint32_t buf)
{
	return on_buf(__func__, 0x4, h, buf);
}

PUB int32_t MI_SHADOW_RewindBuf(uint32_t h, uint32_t buf)
{
	return on_buf(__func__, 0x5, h, buf);
}

PUB int32_t MI_SHADOW_WaitOnInputTaskAvailable(uint32_t h, uint32_t ms)
{
	return on_buf(__func__, 0x6, h, ms);
}

static int32_t status(const char *fn, uint32_t h, uint32_t chn, uint32_t port, int on, int whole, int input)
{
	struct status_msg m = { h, chn, port, (uint8_t)on, (uint8_t)whole, (uint8_t)input, 0 };

	return mi_dev_call(&shadow, fn, SH_W(0x9, sizeof(m)), &m);
}

PUB int32_t MI_SHADOW_EnableChannel(uint32_t h, uint32_t chn)
{
	return status(__func__, h, chn, 0, 1, 1, 0);
}

/* a disable the device may answer busy: asked again every 5 ms, up to 101 busy answers */
static int32_t disable_waiting(const char *fn, uint32_t h, uint32_t chn, uint32_t port, int is_chn, int is_in)
{
	int32_t rc;
	int busy = 0;

	while ((rc = status(fn, h, chn, port, 0, is_chn, is_in)) == E_BUSY && ++busy <= 100)
		CamOsMsSleep(5);
	if (rc == E_BUSY)
		CamOsMsSleep(5);
	return rc;
}

PUB int32_t MI_SHADOW_DisableChannel(uint32_t h, uint32_t chn)
{
	return disable_waiting(__func__, h, chn, 0, 1, 0);
}

PUB int32_t MI_SHADOW_EnableOutputPort(uint32_t h, uint32_t chn, uint32_t port)
{
	return status(__func__, h, chn, port, 1, 0, 0);
}

PUB int32_t MI_SHADOW_DisableOutputPort(uint32_t h, uint32_t chn, uint32_t port)
{
	int32_t rc = status(__func__, h, chn, port, 0, 0, 0);

	if (rc == E_BUSY)
		CamOsMsSleep(5);
	return rc;
}

PUB int32_t MI_SHADOW_EnableInputPort(uint32_t h, uint32_t chn, uint32_t port)
{
	return status(__func__, h, chn, port, 1, 0, 1);
}

PUB int32_t MI_SHADOW_DisableInputPort(uint32_t h, uint32_t chn, uint32_t port)
{
	return disable_waiting(__func__, h, chn, port, 0, 1);
}

static int32_t ext(const char *fn, unsigned nr, uint32_t h, uint32_t chn, uint32_t port, const void *conf)
{
	struct ext_msg m = { h, chn, port, { 0 } };

	if (!conf)
		return E_FAILED;
	memcpy(m.ext, conf, sizeof(m.ext));
	return mi_dev_call(&shadow, fn, SH_WR(nr, sizeof(m)), &m);
}

PUB int32_t MI_SHADOW_SetInputPortBufExtConf(uint32_t h, uint32_t chn, uint32_t port, const void *conf)
{
	return ext(__func__, 0xa, h, chn, port, conf);
}

PUB int32_t MI_SHADOW_SetOutputPortBufExtConf(uint32_t h, uint32_t chn, uint32_t port, const void *conf)
{
	return ext(__func__, 0xb, h, chn, port, conf);
}

PUB int32_t MI_SHADOW_InitDev(void *param)
{
	(void)param;
	return mi_dev_fd(&shadow) < 0 ? 0x1f : 0;
}

PUB int32_t MI_SHADOW_DeInitDev(void)
{
	return mi_dev_close(&shadow);
}
