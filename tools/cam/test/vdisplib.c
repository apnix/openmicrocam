/* SPDX-License-Identifier: MIT-0 */
/*
 * vdisplib: the vendor's libmi_vdisp or libmi_shadow and ours, the same calls on each over the camera's module
 * (libpair.h), for vdisplibcompare.py: every export over success, the module's refusals and the library's own
 * checks; the shadow event thread's start, its answer to an idle second and its end.
 * usage (through ctester.sh): vdisplib vdisp|shadow <the vendor's .so> <ours .so>
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "mi.h"
#include "libpair.h"

/* each call named before it is made: a run that stops in the kernel shows where */
#undef DO
#define DO(name, call, out, len) do { printf("> %s\n", name); pair_begin(); int rc_ = (call); \
	pair_end(name, rc_, out, len); } while (0)

typedef struct { uint32_t bg, fmt; uint64_t pts; uint32_t rate, w, h, rsv; } out_attr;
typedef struct { uint32_t x, y, w, h, free_run; } chn_attr;
int MI_VDISP_Init(void);
int MI_VDISP_Exit(void);
int MI_VDISP_OpenDevice(uint32_t dev);
int MI_VDISP_CloseDevice(uint32_t dev);
int MI_VDISP_SetOutputPortAttr(uint32_t dev, uint32_t port, out_attr *a);
int MI_VDISP_GetOutputPortAttr(uint32_t dev, uint32_t port, out_attr *a);
int MI_VDISP_SetInputChannelAttr(uint32_t dev, uint32_t chn, chn_attr *a);
int MI_VDISP_GetInputChannelAttr(uint32_t dev, uint32_t chn, chn_attr *a);
int MI_VDISP_EnableInputChannel(uint32_t dev, uint32_t chn);
int MI_VDISP_DisableInputChannel(uint32_t dev, uint32_t chn);
int MI_VDISP_StartDev(uint32_t dev);
int MI_VDISP_StopDev(uint32_t dev);
int MI_VDISP_InitDev(void *p);
int MI_VDISP_DeInitDev(void);

typedef struct { uint32_t mod, dev, chn, port; } cport;
typedef struct {
	uint32_t mod, dev, in_ports, out_ports, chns;
	int (*bind[4])(cport *, cport *, void *);
	void *dump[5], *cmd[7];
	void *bind_usr, *dump_usr;
} params;
int MI_SHADOW_RegisterDev(params *p, uint32_t *h);
int MI_SHADOW_UnRegisterDev(uint32_t h);
int MI_SHADOW_GetOutputPortBuf(uint32_t h, uint32_t chn, uint32_t port, void *conf, uint8_t *blocked, void *info,
			       uint32_t *buf);
int MI_SHADOW_GetInputPortBuf(uint32_t h, uint32_t chn, uint32_t port, void *info, uint32_t *buf);
int MI_SHADOW_FinishBuf(uint32_t h, uint32_t buf);
int MI_SHADOW_RewindBuf(uint32_t h, uint32_t buf);
int MI_SHADOW_WaitOnInputTaskAvailable(uint32_t h, uint32_t ms);
int MI_SHADOW_EnableChannel(uint32_t h, uint32_t chn);
int MI_SHADOW_DisableChannel(uint32_t h, uint32_t chn);
int MI_SHADOW_EnableOutputPort(uint32_t h, uint32_t chn, uint32_t port);
int MI_SHADOW_DisableOutputPort(uint32_t h, uint32_t chn, uint32_t port);
int MI_SHADOW_EnableInputPort(uint32_t h, uint32_t chn, uint32_t port);
int MI_SHADOW_DisableInputPort(uint32_t h, uint32_t chn, uint32_t port);
int MI_SHADOW_SetInputPortBufExtConf(uint32_t h, uint32_t chn, uint32_t port, void *ext);
int MI_SHADOW_SetOutputPortBufExtConf(uint32_t h, uint32_t chn, uint32_t port, void *ext);
int _MI_SHADOW_SetCallbackResult(uint32_t h, int32_t r);
int MI_SHADOW_InitDev(void *p);
int MI_SHADOW_DeInitDev(void);

extern int g_last_fd_index;

static void fd_note(const char *name)
{
	NOTE(name, &g_last_fd_index, sizeof g_last_fd_index);
}

static void vdisp(void)
{
	out_attr o = { 0x00ff8040, 11, 5, 25, 640, 480, 0 }, g;
	chn_attr c = { 0, 0, 320, 240, 1 }, cg;

	DO("Init", L(MI_VDISP_Init)(), NULL, 0);
	DO("Init again", L(MI_VDISP_Init)(), NULL, 0);
	DO("OpenDevice 0", L(MI_VDISP_OpenDevice)(0), NULL, 0);
	DO("OpenDevice 7", L(MI_VDISP_OpenDevice)(7), NULL, 0);
	memset(&g, 0x33, sizeof g);
	DO("GetOutputPortAttr unset", L(MI_VDISP_GetOutputPortAttr)(0, 0, &g), &g, sizeof g);
	DO("SetOutputPortAttr", L(MI_VDISP_SetOutputPortAttr)(0, 0, &o), &o, sizeof o);
	memset(&g, 0x33, sizeof g);
	DO("GetOutputPortAttr", L(MI_VDISP_GetOutputPortAttr)(0, 0, &g), &g, sizeof g);
	o.fmt = 3;
	DO("SetOutputPortAttr format 3", L(MI_VDISP_SetOutputPortAttr)(0, 0, &o), &o, sizeof o);
	memset(&cg, 0x33, sizeof cg);
	DO("GetInputChannelAttr unset", L(MI_VDISP_GetInputChannelAttr)(0, 4, &cg), &cg, sizeof cg);
	DO("SetInputChannelAttr 0", L(MI_VDISP_SetInputChannelAttr)(0, 0, &c), &c, sizeof c);
	memset(&cg, 0x33, sizeof cg);
	DO("GetInputChannelAttr 0", L(MI_VDISP_GetInputChannelAttr)(0, 0, &cg), &cg, sizeof cg);
	c.x = 1;
	DO("SetInputChannelAttr odd x", L(MI_VDISP_SetInputChannelAttr)(0, 1, &c), &c, sizeof c);
	DO("EnableInputChannel 0", L(MI_VDISP_EnableInputChannel)(0, 0), NULL, 0);
	DO("EnableInputChannel 9 unset", L(MI_VDISP_EnableInputChannel)(0, 9), NULL, 0);
	DO("StartDev", L(MI_VDISP_StartDev)(0), NULL, 0);
	DO("StopDev", L(MI_VDISP_StopDev)(0), NULL, 0);
	DO("CloseDevice with a channel on", L(MI_VDISP_CloseDevice)(0), NULL, 0);
	DO("DisableInputChannel 0", L(MI_VDISP_DisableInputChannel)(0, 0), NULL, 0);
	DO("CloseDevice 0", L(MI_VDISP_CloseDevice)(0), NULL, 0);
	DO("CloseDevice 0 again", L(MI_VDISP_CloseDevice)(0), NULL, 0);
	DO("Exit", L(MI_VDISP_Exit)(), NULL, 0);
	DO("Exit again", L(MI_VDISP_Exit)(), NULL, 0);
	fd_note("fd table top before DeInitDev");
	DO("DeInitDev", L(MI_VDISP_DeInitDev)(), NULL, 0);
	fd_note("fd table top after DeInitDev");
	DO("DeInitDev not open", L(MI_VDISP_DeInitDev)(), NULL, 0);
	DO("InitDev", L(MI_VDISP_InitDev)(NULL), NULL, 0);
	fd_note("fd table top after InitDev");
	DO("OpenDevice after InitDev", L(MI_VDISP_OpenDevice)(1), NULL, 0);
	DO("DeInitDev after a device", L(MI_VDISP_DeInitDev)(), NULL, 0);
	fd_note("fd table top at the end");
}

static volatile int idle_events;

static int on_bind(cport *self, cport *peer, void *usr)
{
	idle_events++;
	return 0;
}

static void shadow(void)
{
	params p = { 1, 2, 1, 1, 2 };
	uint8_t conf[0x78] = { 0 }, info[0x108], ext[8] = { 32, 0, 0, 0, 0, 0, 0, 0 }, blocked = 7;
	uint32_t h = 0, buf = 0x77;
	int n;

	DO("InitDev", L(MI_SHADOW_InitDev)(NULL), NULL, 0);
	fd_note("fd table top after InitDev");
	DO("RegisterDev null", L(MI_SHADOW_RegisterDev)(NULL, &h), &h, sizeof h);
	DO("RegisterDev", L(MI_SHADOW_RegisterDev)(&p, &h), &h, sizeof h);
	VARY("out 0-4");
	VARY("io0 out 14-18");
	DO("EnableChannel 0", L(MI_SHADOW_EnableChannel)(h, 0), NULL, 0);
	VARY("io* in 0-4");
	DO("EnableInputPort", L(MI_SHADOW_EnableInputPort)(h, 0, 0), NULL, 0);
	VARY("io* in 0-4");
	DO("EnableOutputPort", L(MI_SHADOW_EnableOutputPort)(h, 0, 0), NULL, 0);
	VARY("io* in 0-4");
	DO("SetInputPortBufExtConf", L(MI_SHADOW_SetInputPortBufExtConf)(h, 0, 0, ext), NULL, 0);
	VARY("io* in 0-4");
	DO("SetOutputPortBufExtConf", L(MI_SHADOW_SetOutputPortBufExtConf)(h, 0, 0, ext), NULL, 0);
	VARY("io* in 0-4");
	DO("SetInputPortBufExtConf null", L(MI_SHADOW_SetInputPortBufExtConf)(h, 0, 0, NULL), NULL, 0);
	DO("SetOutputPortBufExtConf null", L(MI_SHADOW_SetOutputPortBufExtConf)(h, 0, 0, NULL), NULL, 0);
	memset(info, 0, sizeof info);
	DO("GetInputPortBuf", L(MI_SHADOW_GetInputPortBuf)(h, 0, 0, info, &buf), info, sizeof info);
	VARY("io* in 0-4");
	DO("GetInputPortBuf null", L(MI_SHADOW_GetInputPortBuf)(h, 0, 0, NULL, &buf), NULL, 0);
	*(uint32_t *)conf = 0;
	*(uint32_t *)(conf + 0x18) = 4096;
	memset(info, 0, sizeof info);
	DO("GetOutputPortBuf", L(MI_SHADOW_GetOutputPortBuf)(h, 0, 0, conf, &blocked, info, &buf), info, sizeof info);
	VARY("io* in 0-4");
	DO("GetOutputPortBuf null conf", L(MI_SHADOW_GetOutputPortBuf)(h, 0, 0, NULL, &blocked, info, &buf), NULL, 0);
	DO("GetOutputPortBuf null info", L(MI_SHADOW_GetOutputPortBuf)(h, 0, 0, conf, &blocked, NULL, &buf), NULL, 0);
	DO("FinishBuf unknown", L(MI_SHADOW_FinishBuf)(h, 0x55), NULL, 0);
	VARY("io* in 0-4");
	DO("RewindBuf unknown", L(MI_SHADOW_RewindBuf)(h, 0x455), NULL, 0);
	VARY("io* in 0-4");
	DO("WaitOnInputTaskAvailable 10 ms", L(MI_SHADOW_WaitOnInputTaskAvailable)(h, 10), NULL, 0);
	VARY("io* in 0-4");
	DO("_SetCallbackResult", L(_MI_SHADOW_SetCallbackResult)(h, 3), NULL, 0);
	VARY("io* in 0-4");
	/* the device busy for 150 answers: the vendor's asks until it is not, ours 101 times */
	FAKE_N(0xA0142012, 150);
	DO("DisableInputPort busy 150", L(MI_SHADOW_DisableInputPort)(h, 0, 0), NULL, 0);
	n = (int)pair_mi_calls;
	NOTE("DisableInputPort busy 150 ioctls", &n, sizeof n);
	FAKE_N(0xA0142012, 150);
	DO("DisableOutputPort busy", L(MI_SHADOW_DisableOutputPort)(h, 0, 0), NULL, 0);
	n = (int)pair_mi_calls;
	NOTE("DisableOutputPort busy ioctls", &n, sizeof n);
	DO("DisableInputPort", L(MI_SHADOW_DisableInputPort)(h, 0, 0), NULL, 0);
	VARY("io* in 0-4");
	DO("DisableOutputPort", L(MI_SHADOW_DisableOutputPort)(h, 0, 0), NULL, 0);
	VARY("io* in 0-4");
	DO("DisableChannel 0", L(MI_SHADOW_DisableChannel)(h, 0), NULL, 0);
	VARY("io* in 0-4");
	DO("UnRegisterDev", L(MI_SHADOW_UnRegisterDev)(h), NULL, 0);
	VARY("io* in 0-4");
	/* ExitEventThread: the vendor's sends its own stack after the handle (its wrapper); the kernel reads the handle only */
	VARY("io0 in 4-18");

	/* not made: a channel the device has not enabled (the stock module's error path unlocks a mutex it never
	 * took) and any call with a handle already unregistered (it reaches mi_sys and oopses), a second registration of the same
	 * device (the close then unregisters it from mi_sys twice: oops) — vdispcompare's
	 * module run checks ours there */

	/* with a callback: the event thread; the vendor's passes an idle second to it as event 0, ours does not */
	p.bind[0] = on_bind;
	idle_events = 0;
	DO("RegisterDev with a callback", L(MI_SHADOW_RegisterDev)(&p, &h), &h, sizeof h);
	VARY("out 0-4");
	VARY("io0 out 14-18");
	usleep(1300000);
	n = idle_events;
	NOTE("idle events in 1.3 s", &n, sizeof n);
	DO("UnRegisterDev with the thread", L(MI_SHADOW_UnRegisterDev)(h), NULL, 0);
	VARY("io* in 0-4");
	/* ExitEventThread: the vendor's sends its own stack after the handle (its wrapper); the kernel reads the handle only */
	VARY("io0 in 4-18");
	DO("DeInitDev", L(MI_SHADOW_DeInitDev)(), NULL, 0);
	fd_note("fd table top after DeInitDev");
	DO("DeInitDev not open", L(MI_SHADOW_DeInitDev)(), NULL, 0);
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		printf("usage: %s vdisp|shadow <the vendor's .so> <ours .so>\n", argv[0]);
		return 2;
	}
	MI_SYS_Init(0);
	return pair_main(argc - 1, argv + 1, strcmp(argv[1], "vdisp") ? shadow : vdisp);
}
