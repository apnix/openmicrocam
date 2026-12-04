/* SPDX-License-Identifier: MIT-0 */
/*
 * libdispcalls: function-by-function unit exercise for libmi_disp.so and libmi_hdmi.so.
 *
 * Interposes open/close/fcntl/ioctl and the MI support hooks (g_mi_fd_table, CamOs*,
 * _MI_PRINT_GetDebugLevel) in-process so that every exported function of both libraries
 * (all 58 in libmi_disp, all 16 in libmi_hdmi) is exercised deterministically without
 * touching /dev/mi_disp or /dev/mi_hdmi on the running camera.
 *
 * For each call it prints one deterministic line recording:
 *   - return code
 *   - ioctl command word, payload length, and input payload bytes sent by the library
 *   - output bytes written back to the caller (or kept untouched on failure)
 *
 * libdispcompare.py runs this binary on the vendor .so pair and on our .so pair and
 * compares every line.
 *
 * usage: libdispcalls <path/to/libmi_disp.so> <path/to/libmi_hdmi.so> [ours]
 *
 * With «ours» as the third argument the run also prints the lines of answers the user decided ours gives and the
 * vendor's cannot («<call>: ok» or «<call>: WRONG»): a NULL pointer the vendor's library ends the process on, and the
 * values that follow from the decided differences.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- Exported MI support symbols expected by libmi_disp.so and libmi_hdmi.so ---- */

int g_mi_fd_table[36];
int g_last_fd_index = -1;
uint32_t g_mi_fd_semalock[5];

static int ours_run;
/* a decided answer of ours, told on a line of its own */
#define DECIDED_CHECK(name, cond) do { if (ours_run) printf("%s: %s\n", (name), (cond) ? "ok" : "WRONG"); } while (0)

static int sem_downs, sem_ups;
static uint32_t last_sleep_ms;
static int mock_debug_level;

void CamOsTsemDown(void *sem)
{
	(void)sem;
	sem_downs++;
}

void CamOsTsemUp(void *sem)
{
	(void)sem;
	sem_ups++;
}

void CamOsMsSleep(uint32_t ms)
{
	last_sleep_ms = ms;
	/* Yield briefly so the hot-plug test finishes in milliseconds instead of seconds. */
	usleep(5000);
}

int32_t _MI_PRINT_GetDebugLevel(const char *mod)
{
	(void)mod;
	return mock_debug_level;
}

/* ---- Mock /dev/mi_disp and /dev/mi_hdmi device layer ---- */

#define FAKE_DISP_FD 101
#define FAKE_HDMI_FD 102
#define MAX_CAPTURE  0x240

struct mi_wrap {
	uint32_t len;
	uint32_t pad;
	uint64_t ptr;
};

static int (*real_open)(const char *, int, ...);
static int (*real_close)(int);
static int (*real_fcntl)(int, int, ...);
static int (*real_ioctl)(int, unsigned long, ...);

static int mock_fail_open;
static int mock_close_rc;
static int mock_ioctl_rc;
static int mock_ioctl_errno;

static int mock_rec_count;
static int mock_rec_fd;
static unsigned long mock_rec_cmd;
static uint32_t mock_rec_wlen;
static int mock_rec_has_wrap;
static uint8_t mock_rec_in[MAX_CAPTURE];
static uint32_t mock_rec_in_len;

static uint8_t mock_reply[MAX_CAPTURE];
static uint32_t mock_reply_len;
static uint32_t mock_reply_off;

/* Special handler hook for multi-ioctl calls (GetSinkInfo, hot-plug thread). */
typedef int (*custom_ioctl_fn)(int fd, unsigned long cmd, struct mi_wrap *w, void *payload);
static custom_ioctl_fn mock_custom_ioctl;

static void mock_reset_rec(void)
{
	mock_rec_count = 0;
	mock_rec_fd = -1;
	mock_rec_cmd = 0;
	mock_rec_wlen = 0;
	mock_rec_has_wrap = 0;
	mock_rec_in_len = 0;
	memset(mock_rec_in, 0, sizeof(mock_rec_in));
}

static void mock_set_reply(uint32_t off, const void *data, uint32_t len, int rc, int err)
{
	mock_ioctl_rc = rc;
	mock_ioctl_errno = err;
	mock_reply_off = off;
	mock_reply_len = len;
	memset(mock_reply, 0, sizeof(mock_reply));
	if (data && len)
		memcpy(mock_reply, data, len);
}

static void init_real_syms(void)
{
	if (!real_open)
		real_open = dlsym(RTLD_NEXT, "open");
	if (!real_close)
		real_close = dlsym(RTLD_NEXT, "close");
	if (!real_fcntl)
		real_fcntl = dlsym(RTLD_NEXT, "fcntl");
	if (!real_ioctl)
		real_ioctl = dlsym(RTLD_NEXT, "ioctl");
}

static int is_fake_fd(int fd)
{
	return fd >= FAKE_DISP_FD && fd <= FAKE_HDMI_FD + 20;
}

int open(const char *path, int flags, ...)
{
	mode_t mode = 0;

	init_real_syms();
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	if (strcmp(path, "/dev/mi_disp") == 0) {
		if (mock_fail_open) {
			errno = ENOENT;
			return -1;
		}
		return FAKE_DISP_FD;
	}
	if (strcmp(path, "/dev/mi_hdmi") == 0) {
		if (mock_fail_open) {
			errno = ENOENT;
			return -1;
		}
		return FAKE_HDMI_FD;
	}
	return real_open(path, flags, mode);
}

int close(int fd)
{
	init_real_syms();
	if (is_fake_fd(fd)) {
		if (mock_close_rc < 0) {
			errno = EIO;
			return -1;
		}
		return 0;
	}
	return real_close(fd);
}

int fcntl(int fd, int cmd, ...)
{
	unsigned long arg = 0;
	va_list ap;

	init_real_syms();
	va_start(ap, cmd);
	arg = va_arg(ap, unsigned long);
	va_end(ap);
	if (is_fake_fd(fd)) {
		if (cmd == F_GETFD)
			return 0;
		if (cmd == F_SETFD)
			return 0;
		if (cmd == F_DUPFD)
			return (int)arg + 1;
		return 0;
	}
	return real_fcntl(fd, cmd, arg);
}

int ioctl(int fd, unsigned long req, ...)
{
	unsigned long arg = 0;
	va_list ap;

	init_real_syms();
	va_start(ap, req);
	arg = va_arg(ap, unsigned long);
	va_end(ap);

	if (!is_fake_fd(fd))
		return real_ioctl(fd, req, arg);

	struct mi_wrap *w = (struct mi_wrap *)(uintptr_t)arg;
	void *payload = NULL;

	mock_rec_count++;
	mock_rec_fd = fd;
	mock_rec_cmd = req;
	mock_rec_has_wrap = (arg != 0);
	if (w) {
		mock_rec_wlen = w->len;
		payload = (void *)(uintptr_t)(uint32_t)w->ptr;
		mock_rec_in_len = w->len < MAX_CAPTURE ? w->len : MAX_CAPTURE;
		if (payload && mock_rec_in_len)
			memcpy(mock_rec_in, payload, mock_rec_in_len);
	} else {
		mock_rec_wlen = 0;
		mock_rec_in_len = 0;
	}

	if (mock_custom_ioctl)
		return mock_custom_ioctl(fd, req, w, payload);

	if (mock_ioctl_rc == -1) {
		errno = mock_ioctl_errno ? mock_ioctl_errno : EIO;
		return -1;
	}
	if (payload && mock_reply_len && mock_reply_off + mock_reply_len <= mock_rec_wlen)
		memcpy((uint8_t *)payload + mock_reply_off, mock_reply, mock_reply_len);
	return mock_ioctl_rc;
}

/* ---- Deterministic output helpers ---- */

static void hex_bytes(char *dst, size_t cap, const uint8_t *src, size_t n)
{
	size_t pos = 0;

	for (size_t i = 0; i < n && pos + 3 < cap; i++)
		pos += (size_t)snprintf(dst + pos, cap - pos, "%02x", src[i]);
	dst[pos] = '\0';
}

static void report_call_in(const char *name, int32_t rc, size_t in_cmp_len, const void *out, size_t out_len)
{
	char in_hex[MAX_CAPTURE * 2 + 1];
	char out_hex[MAX_CAPTURE * 2 + 1];
	size_t n = in_cmp_len < mock_rec_in_len ? in_cmp_len : mock_rec_in_len;

	hex_bytes(in_hex, sizeof(in_hex), mock_rec_in, n);
	if (out && out_len)
		hex_bytes(out_hex, sizeof(out_hex), (const uint8_t *)out, out_len);
	else
		out_hex[0] = '\0';

	printf("%s: rc=%08x n=%d cmd=%08lx w=%d len=%u in=%s",
	       name, (uint32_t)rc, mock_rec_count, mock_rec_cmd, mock_rec_has_wrap, mock_rec_wlen, in_hex);
	if (out_len)
		printf(" out=%s", out_hex);
	printf("\n");
}

static void report_call(const char *name, int32_t rc, const void *out, size_t out_len)
{
	report_call_in(name, rc, mock_rec_in_len, out, out_len);
}

static void *must_sym(void *h, const char *name)
{
	void *p = dlsym(h, name);

	if (!p) {
		fprintf(stderr, "missing symbol: %s\n", name);
		exit(2);
	}
	return p;
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (uint8_t)(seed + i * 7u);
}

/* ---- libmi_disp tests (all 58 functions + version symbol) ---- */

static void test_disp(const char *path)
{
	void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		fprintf(stderr, "dlopen %s: %s\n", path, dlerror());
		exit(2);
	}

	/* Check version string presence (not contents). */
	printf("disp version_sym: rc=%08x present=%d\n", 0u, dlsym(h, "sstar_mi_so_version_string") != NULL);

	int32_t (*InitDev)(const void *) = must_sym(h, "MI_DISP_InitDev");
	int32_t (*DeInitDev)(void) = must_sym(h, "MI_DISP_DeInitDev");

	/* DeInitDev before InitDev -> -1 */
	mock_reset_rec();
	printf("disp DeInitDev unopened: rc=%08x top=%d\n", (uint32_t)DeInitDev(), g_last_fd_index);

	/* InitDev open failure -> bare 0x1F */
	mock_fail_open = 1;
	printf("disp InitDev fail: rc=%08x top=%d\n", (uint32_t)InitDev(NULL), g_last_fd_index);
	mock_fail_open = 0;

	/* InitDev success -> 0, recorded in g_mi_fd_table */
	printf("disp InitDev ok: rc=%08x top=%d fd=%d\n",
	       (uint32_t)InitDev(NULL), g_last_fd_index, g_last_fd_index >= 0 ? g_mi_fd_table[g_last_fd_index] : -1);

	/* 1-u32 wrappers */
	const struct { const char *sym; uint32_t arg; } u1[] = {
		{ "MI_DISP_Enable", 0 },
		{ "MI_DISP_Disable", 1 },
		{ "MI_DISP_EnableVideoLayer", 2 },
		{ "MI_DISP_DisableVideoLayer", 3 },
		{ "MI_DISP_SetVideoLayerAttrBegin", 1 },
		{ "MI_DISP_SetVideoLayerAttrEnd", 1 },
		{ "MI_DISP_EnableWBC", 0 },
		{ "MI_DISP_DisableWBC", 0 },
	};
	for (size_t i = 0; i < sizeof(u1) / sizeof(u1[0]); i++) {
		int32_t (*fn)(uint32_t) = must_sym(h, u1[i].sym);
		char label[64];

		mock_reset_rec();
		mock_set_reply(0, NULL, 0, 0, 0);
		snprintf(label, sizeof(label), "disp %s", u1[i].sym);
		report_call(label, fn(u1[i].arg), NULL, 0);

		mock_reset_rec();
		mock_set_reply(0, NULL, 0, 0x1F, 0);
		snprintf(label, sizeof(label), "disp %s err", u1[i].sym);
		report_call(label, fn(u1[i].arg), NULL, 0);
	}

	/* 2-u32 wrappers */
	const struct { const char *sym; uint32_t a, b; } u2[] = {
		{ "MI_DISP_DeviceDetach", 0, 1 },
		{ "MI_DISP_BindVideoLayer", 1, 0 },
		{ "MI_DISP_UnBindVideoLayer", 1, 0 },
		{ "MI_DISP_SetPlayToleration", 2, 1234 },
		{ "MI_DISP_EnableInputPort", 0, 5 },
		{ "MI_DISP_DisableInputPort", 0, 5 },
		{ "MI_DISP_PauseInputPort", 1, 0 },
		{ "MI_DISP_ResumeInputPort", 1, 0 },
		{ "MI_DISP_StepInputPort", 2, 7 },
		{ "MI_DISP_ShowInputPort", 3, 0 },
		{ "MI_DISP_HideInputPort", 3, 0 },
	};
	for (size_t i = 0; i < sizeof(u2) / sizeof(u2[0]); i++) {
		int32_t (*fn)(uint32_t, uint32_t) = must_sym(h, u2[i].sym);
		char label[64];

		mock_reset_rec();
		mock_set_reply(0, NULL, 0, 0, 0);
		snprintf(label, sizeof(label), "disp %s", u2[i].sym);
		report_call(label, fn(u2[i].a, u2[i].b), NULL, 0);
	}

	/* 3-scalar wrappers */
	{
		int32_t (*fn_sync)(uint32_t, uint32_t, uint32_t) = must_sym(h, "MI_DISP_SetInputPortSyncMode");
		int32_t (*fn_clr)(uint32_t, uint32_t, uint8_t) = must_sym(h, "MI_DISP_ClearInputPortBuffer");
		int32_t (*fn_att)(uint32_t, uint32_t, const uint32_t *) = must_sym(h, "MI_DISP_DeviceAttach");
		uint32_t mode = 2;

		mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
		report_call("disp MI_DISP_SetInputPortSyncMode", fn_sync(0, 3, 2), NULL, 0);

		mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
		report_call("disp MI_DISP_ClearInputPortBuffer", fn_clr(1, 2, 1), NULL, 0);

		mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
		report_call("disp MI_DISP_DeviceAttach", fn_att(0, 1, &mode), NULL, 0);
	}

	/* Set(id, const void*) wrappers */
	const struct { const char *sym; uint32_t id; size_t sz; } set1[] = {
		{ "MI_DISP_SetPubAttr",              0, 0x34 },
		{ "MI_DISP_SetVideoLayerAttr",       2, 0x14 },
		{ "MI_DISP_SetVgaParam",             0, 0x1c },
		{ "MI_DISP_SetHdmiParam",            0, 0x1c },
		{ "MI_DISP_SetLcdParam",             1, 0x18 },
		{ "MI_DISP_SetCvbsParam",            0, 0x01 },
		{ "MI_DISP_SetVideoLayerRotateMode", 1, 0x04 },
		{ "MI_DISP_DeviceSetColorTempeture", 0, 0x0c },
		{ "MI_DISP_DeviceSetGammaParam",     0, 0x10 },
		{ "MI_DISP_SetWBCSource",            0, 0x08 },
		{ "MI_DISP_SetWBCAttr",              0, 0x0c },
	};
	for (size_t i = 0; i < sizeof(set1) / sizeof(set1[0]); i++) {
		int32_t (*fn)(uint32_t, const void *) = must_sym(h, set1[i].sym);
		uint8_t in[64];
		char label[64];

		fill_pattern(in, set1[i].sz, (uint8_t)(0x10 + i));
		mock_reset_rec();
		mock_set_reply(0, NULL, 0, 0, 0);
		snprintf(label, sizeof(label), "disp %s", set1[i].sym);
		report_call(label, fn(set1[i].id, in), NULL, 0);
	}

	/* Get(id, void*) wrappers: check success copy-back AND error no-overwrite AND ioctl -1 */
	const struct { const char *sym; uint32_t id; size_t sz; } get1[] = {
		{ "MI_DISP_GetPubAttr",              0, 0x34 },
		{ "MI_DISP_GetVideoLayerAttr",       2, 0x14 },
		{ "MI_DISP_GetPlayToleration",       1, 0x04 },
		{ "MI_DISP_GetVgaParam",             0, 0x1c },
		{ "MI_DISP_GetHdmiParam",            0, 0x1c },
		{ "MI_DISP_GetLcdParam",             1, 0x18 },
		{ "MI_DISP_GetCvbsParam",            0, 0x01 },
		{ "MI_DISP_DeviceGetColorTempeture", 0, 0x0c },
		{ "MI_DISP_GetWBCSource",            0, 0x08 },
		{ "MI_DISP_GetWBCAttr",              0, 0x0c },
	};
	for (size_t i = 0; i < sizeof(get1) / sizeof(get1[0]); i++) {
		int32_t (*fn)(uint32_t, void *) = must_sym(h, get1[i].sym);
		uint8_t rep[64], out[64];
		char label[64];

		fill_pattern(rep, get1[i].sz, (uint8_t)(0x40 + i));
		memset(out, 0xaa, get1[i].sz);
		mock_reset_rec();
		mock_set_reply(4, rep, (uint32_t)get1[i].sz, 0, 0);
		snprintf(label, sizeof(label), "disp %s ok", get1[i].sym);
		report_call(label, fn(get1[i].id, out), out, get1[i].sz);

		memset(out, 0x55, get1[i].sz);
		mock_reset_rec();
		mock_set_reply(4, rep, (uint32_t)get1[i].sz, 0x1F, 0);
		snprintf(label, sizeof(label), "disp %s err", get1[i].sym);
		report_call(label, fn(get1[i].id, out), out, get1[i].sz);

		memset(out, 0x33, get1[i].sz);
		mock_reset_rec();
		mock_set_reply(4, rep, (uint32_t)get1[i].sz, -1, EINVAL);
		snprintf(label, sizeof(label), "disp %s sysfail", get1[i].sym);
		report_call(label, fn(get1[i].id, out), out, get1[i].sz);
	}

	/* Set(layer, port, const void*) wrappers */
	const struct { const char *sym; uint32_t l, p; size_t sz; } set2[] = {
		{ "MI_DISP_SetInputPortAttr",    0, 2, 0x0c },
		{ "MI_DISP_SetInputPortDispPos", 1, 0, 0x04 },
		{ "MI_DISP_SetZoomInWindow",     0, 1, 0x08 },
	};
	for (size_t i = 0; i < sizeof(set2) / sizeof(set2[0]); i++) {
		int32_t (*fn)(uint32_t, uint32_t, const void *) = must_sym(h, set2[i].sym);
		uint8_t in[32];
		char label[64];

		fill_pattern(in, set2[i].sz, (uint8_t)(0x80 + i));
		mock_reset_rec();
		mock_set_reply(0, NULL, 0, 0, 0);
		snprintf(label, sizeof(label), "disp %s", set2[i].sym);
		report_call(label, fn(set2[i].l, set2[i].p, in), NULL, 0);
	}

	/* Get(layer, port, void*) wrappers */
	const struct { const char *sym; uint32_t l, p; size_t sz; } get2[] = {
		{ "MI_DISP_GetInputPortAttr",    0, 2, 0x0c },
		{ "MI_DISP_GetInputPortDispPos", 1, 0, 0x04 },
		{ "MI_DISP_QueryInputPortStat",  0, 3, 0x08 },
	};
	for (size_t i = 0; i < sizeof(get2) / sizeof(get2[0]); i++) {
		int32_t (*fn)(uint32_t, uint32_t, void *) = must_sym(h, get2[i].sym);
		uint8_t rep[32], out[32];
		char label[64];

		fill_pattern(rep, get2[i].sz, (uint8_t)(0x90 + i));
		memset(out, 0xbb, get2[i].sz);
		mock_reset_rec();
		mock_set_reply(8, rep, (uint32_t)get2[i].sz, 0, 0);
		snprintf(label, sizeof(label), "disp %s ok", get2[i].sym);
		report_call(label, fn(get2[i].l, get2[i].p, out), out, get2[i].sz);

		memset(out, 0x66, get2[i].sz);
		mock_reset_rec();
		mock_set_reply(8, rep, (uint32_t)get2[i].sz, 0x1F, 0);
		snprintf(label, sizeof(label), "disp %s err", get2[i].sym);
		report_call(label, fn(get2[i].l, get2[i].p, out), out, get2[i].sz);
	}

	/* Screen-frame stubs */
	{
		int32_t (*g1)(void) = must_sym(h, "_mi_disp_GetScreenFrame");
		int32_t (*r1)(void) = must_sym(h, "_mi_disp_ReleaseScreenFrame");
		int32_t (*g2)(uint32_t, void *) = must_sym(h, "MI_DISP_GetScreenFrame");
		int32_t (*r2)(uint32_t, void *) = must_sym(h, "MI_DISP_ReleaseScreenFrame");

		printf("disp _mi_disp_GetScreenFrame: rc=%08x\n", (uint32_t)g1());
		printf("disp _mi_disp_ReleaseScreenFrame: rc=%08x\n", (uint32_t)r1());
		printf("disp MI_DISP_GetScreenFrame: rc=%08x\n", (uint32_t)g2(0, NULL));
		printf("disp MI_DISP_ReleaseScreenFrame: rc=%08x\n", (uint32_t)r2(0, NULL));
	}

	/* mi_disp_GetOutputResolution for timings 0..41 (including USER=40 with +0x24/+0x26) */
	{
		int32_t (*fn)(const void *, uint32_t *, uint32_t *) = must_sym(h, "mi_disp_GetOutputResolution");
		char buf[1024] = "";

		for (uint32_t t = 0; t <= 41; t++) {
			uint8_t msg[0x30];
			uint32_t w = 9999, ht = 9999;
			int32_t rc;
			char item[32];

			memset(msg, 0, sizeof(msg));
			memcpy(msg + 4, &t, 4);
			if (t == 40) {
				uint16_t uw = 1111, uh = 666, hact = 1920, vact = 1080;
				memcpy(msg + 0x24, &uw, 2);     /* u16Hpw, u16Vpw */
				memcpy(msg + 0x26, &uh, 2);
				memcpy(msg + 0x16, &hact, 2);   /* u16Hact, u16Vact */
				memcpy(msg + 0x0e, &vact, 2);
			}
			rc = fn(msg, &w, &ht);
			if (ours_run && (t == 29 || t == 30 || t == 32 || t == 40)) {
				uint32_t ew = t == 32 ? 3840 : t == 40 ? 1920 : 2560, eh = t == 32 ? 2160 : t == 40 ? 1080 : 1440;
				char name[64];

				snprintf(name, sizeof(name), "disp decided GetOutputResolution t=%u", t);
				DECIDED_CHECK(name, w == ew && ht == eh && rc == 0);
			}
			snprintf(item, sizeof(item), "%u:%ux%u(%d) ", t, w, ht, rc);
			strncat(buf, item, sizeof(buf) - strlen(buf) - 1);
		}
		printf("disp mi_disp_GetOutputResolution 0..41: rc=00000000 %s\n", buf);
	}

	/* mi_disp_AdjustScreenFrameSize */
	{
		int32_t (*fn)(uint32_t *, uint32_t *) = must_sym(h, "mi_disp_AdjustScreenFrameSize");
		uint32_t cases[][2] = { { 640, 480 }, { 1280, 720 }, { 1281, 721 }, { 3840, 2160 }, { 800, 1080 } };
		char buf[256] = "";

		for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			uint32_t w = cases[i][0], ht = cases[i][1];
			int32_t rc = fn(&w, &ht);
			char item[40];
			snprintf(item, sizeof(item), "%ux%u(%d) ", w, ht, rc);
			strncat(buf, item, sizeof(buf) - strlen(buf) - 1);
		}
		printf("disp mi_disp_AdjustScreenFrameSize: rc=00000000 %s\n", buf);
	}

	/* mi_disp_GetScreenFrameSize */
	{
		int32_t (*fn)(uint32_t *, uint32_t *, uint32_t *, uint32_t *) = must_sym(h, "mi_disp_GetScreenFrameSize");
		uint32_t timings[] = { 16 /* 1080p60 -> capped 1280x720 */, 6 /* 720x480 */, 21 /* 1366x768 -> 1280x720 */, 40 };

		for (size_t i = 0; i < sizeof(timings) / sizeof(timings[0]); i++) {
			uint8_t rep[0x30];
			uint32_t sz = 0xdead, w = 0xdead, ht = 0xdead, st = 0xdead;
			char label[64], out_s[96];

			memset(rep, 0, sizeof(rep));
			memcpy(rep + 4, &timings[i], 4);
			if (timings[i] == 40) {
				uint16_t uw = 321, uh = 200, hpw = 7, vpw = 9;
				memcpy(rep + 0x16, &uw, 2);     /* u16Hact, u16Vact */
				memcpy(rep + 0x0e, &uh, 2);
				memcpy(rep + 0x24, &hpw, 2);    /* u16Hpw, u16Vpw */
				memcpy(rep + 0x26, &vpw, 2);
			}
			mock_reset_rec();
			mock_set_reply(0, rep, sizeof(rep), 0, 0);
			int32_t rc = fn(&sz, &w, &ht, &st);
			snprintf(label, sizeof(label), "disp mi_disp_GetScreenFrameSize t=%u", timings[i]);
			snprintf(out_s, sizeof(out_s), "sz=%u w=%u h=%u st=%u", sz, w, ht, st);
			printf("%s: rc=%08x cmd=%08lx %s\n", label, (uint32_t)rc, mock_rec_cmd, out_s);
		}

		/* error path leaves outputs untouched */
		uint32_t sz = 11, w = 22, ht = 33, st = 44;
		mock_reset_rec();
		mock_set_reply(0, NULL, 0, 0x1F, 0);
		int32_t rc = fn(&sz, &w, &ht, &st);
		printf("disp mi_disp_GetScreenFrameSize err: rc=%08x sz=%u w=%u h=%u st=%u\n",
		       (uint32_t)rc, sz, w, ht, st);
	}

	/* A NULL pointer: the vendor's library ends the process, ours answers MI_ERR_DISP_NULL_PTR and sends nothing. */
	if (ours_run) {
		static const char *const id_ptr[] = {
			"MI_DISP_SetPubAttr", "MI_DISP_GetPubAttr", "MI_DISP_SetVideoLayerAttr", "MI_DISP_GetVideoLayerAttr",
			"MI_DISP_GetPlayToleration", "MI_DISP_GetVgaParam", "MI_DISP_SetVgaParam", "MI_DISP_GetHdmiParam",
			"MI_DISP_SetHdmiParam", "MI_DISP_GetLcdParam", "MI_DISP_SetLcdParam", "MI_DISP_GetCvbsParam",
			"MI_DISP_SetCvbsParam", "MI_DISP_DeviceSetColorTempeture", "MI_DISP_DeviceGetColorTempeture",
			"MI_DISP_DeviceSetGammaParam", "MI_DISP_SetWBCSource", "MI_DISP_GetWBCSource", "MI_DISP_SetWBCAttr",
			"MI_DISP_GetWBCAttr", "MI_DISP_SetVideoLayerRotateMode",
		};
		static const char *const lp_ptr[] = {
			"MI_DISP_SetInputPortAttr", "MI_DISP_GetInputPortAttr", "MI_DISP_SetInputPortDispPos",
			"MI_DISP_GetInputPortDispPos", "MI_DISP_QueryInputPortStat", "MI_DISP_SetZoomInWindow",
		};
		char name[96];
		uint32_t ok_w = 0, ok_h = 0, ok_a = 0, ok_b = 0;
		uint8_t pl[0x30] = { 0 };

		for (size_t i = 0; i < sizeof(id_ptr) / sizeof(id_ptr[0]); i++) {
			int32_t (*fn)(uint32_t, void *) = must_sym(h, id_ptr[i]);

			mock_reset_rec();
			int32_t rc = fn(0, NULL);
			snprintf(name, sizeof(name), "disp decided NULL %s", id_ptr[i]);
			DECIDED_CHECK(name, (uint32_t)rc == 0xA00F8006u && mock_rec_count == 0);
		}
		for (size_t i = 0; i < sizeof(lp_ptr) / sizeof(lp_ptr[0]); i++) {
			int32_t (*fn)(uint32_t, uint32_t, void *) = must_sym(h, lp_ptr[i]);

			mock_reset_rec();
			int32_t rc = fn(0, 0, NULL);
			snprintf(name, sizeof(name), "disp decided NULL %s", lp_ptr[i]);
			DECIDED_CHECK(name, (uint32_t)rc == 0xA00F8006u && mock_rec_count == 0);
		}
		{
			int32_t (*attach)(uint32_t, uint32_t, const void *) = must_sym(h, "MI_DISP_DeviceAttach");
			int32_t (*res)(const void *, uint32_t *, uint32_t *) = must_sym(h, "mi_disp_GetOutputResolution");
			int32_t (*adj)(uint32_t *, uint32_t *) = must_sym(h, "mi_disp_AdjustScreenFrameSize");
			int32_t (*size)(uint32_t *, uint32_t *, uint32_t *, uint32_t *) = must_sym(h, "mi_disp_GetScreenFrameSize");

			mock_reset_rec();
			DECIDED_CHECK("disp decided NULL MI_DISP_DeviceAttach",
				      (uint32_t)attach(0, 1, NULL) == 0xA00F8006u && mock_rec_count == 0);
			DECIDED_CHECK("disp decided NULL mi_disp_GetOutputResolution",
				      (uint32_t)res(NULL, &ok_w, &ok_h) == 0xA00F8006u && (uint32_t)res(pl, NULL, &ok_h) == 0xA00F8006u &&
				      (uint32_t)res(pl, &ok_w, NULL) == 0xA00F8006u);
			DECIDED_CHECK("disp decided NULL mi_disp_AdjustScreenFrameSize",
				      (uint32_t)adj(NULL, &ok_h) == 0xA00F8006u && (uint32_t)adj(&ok_w, NULL) == 0xA00F8006u);
			DECIDED_CHECK("disp decided NULL mi_disp_GetScreenFrameSize",
				      (uint32_t)size(NULL, &ok_w, &ok_h, &ok_a) == 0xA00F8006u &&
				      (uint32_t)size(&ok_b, NULL, &ok_h, &ok_a) == 0xA00F8006u &&
				      (uint32_t)size(&ok_b, &ok_w, NULL, &ok_a) == 0xA00F8006u &&
				      (uint32_t)size(&ok_b, &ok_w, &ok_h, NULL) == 0xA00F8006u && mock_rec_count == 0);
		}
	}

	/* DeInitDev closes fd and pops g_mi_fd_table */
	printf("disp DeInitDev ok: rc=%08x top=%d\n", (uint32_t)DeInitDev(), g_last_fd_index);
	printf("disp DeInitDev twice: rc=%08x top=%d\n", (uint32_t)DeInitDev(), g_last_fd_index);

	dlclose(h);
}

/* ---- libmi_hdmi tests (all 16 functions + EDID vectors + hot-plug thread) ---- */

static volatile uint8_t hp_connect_val;
static int hp_events_n;
static uint32_t hp_events[8][3]; /* {dev, evt, (uint32_t)(uintptr_t)usr} */
static pthread_mutex_t hp_mu = PTHREAD_MUTEX_INITIALIZER;

static int32_t hp_callback(uint32_t dev, uint32_t evt, void *param, void *usr)
{
	(void)param;
	pthread_mutex_lock(&hp_mu);
	if (hp_events_n < 8) {
		hp_events[hp_events_n][0] = dev;
		hp_events[hp_events_n][1] = evt;
		hp_events[hp_events_n][2] = (uint32_t)(uintptr_t)usr;
		hp_events_n++;
	}
	pthread_mutex_unlock(&hp_mu);
	return 0;
}

static int hotplug_mock_ioctl(int fd, unsigned long cmd, struct mi_wrap *w, void *payload)
{
	(void)fd;
	(void)w;
	unsigned nr = _IOC_NR(cmd);

	if (nr == 0 || nr == 1)
		return 0;
	if (nr == 5 && payload) {
		uint8_t *p = (uint8_t *)payload;
		memset(p + 4, 0, 0x30);
		p[4] = hp_connect_val;
		return 0;
	}
	return 0;
}

/* Mock state for MI_HDMI_GetSinkInfo tests */
static struct {
	int getattr_rc;
	uint8_t connected;
	int edid_rc;
	uint8_t edid_valid;
	uint32_t edid_len;
	uint8_t edid[512];
	int support_fail_at; /* -1 = never, else fail SupportTimimg when timing == this */
	int support_calls;
	uint32_t attr_dev;   /* the device the last GetAttr was sent for */
} sink_mock;

/* Same supported set as mi_hdmi.ko (mi_disp-mi_hdmi.md §2.3 nr 0xd) */
static uint8_t kernel_supports_timing(uint32_t t)
{
	switch (t) {
	case 1: case 3: case 4: case 5: case 7: case 9: case 10: case 11: case 12:
	case 13: case 14: case 15: case 17: case 24:
	case 36: case 37: case 38: case 39: case 40: case 41: case 42:
		return 1;
	default:
		return 0;
	}
}

static int sink_mock_ioctl(int fd, unsigned long cmd, struct mi_wrap *w, void *payload)
{
	(void)fd;
	(void)w;
	unsigned nr = _IOC_NR(cmd);
	uint8_t *p = (uint8_t *)payload;

	if (nr == 5) { /* GetAttr */
		memcpy(&sink_mock.attr_dev, p, 4);
		if (sink_mock.getattr_rc == -1) { errno = EIO; return -1; }
		if (sink_mock.getattr_rc != 0) return sink_mock.getattr_rc;
		memset(p + 4, 0, 0x30);
		p[4] = sink_mock.connected;
		return 0;
	}
	if (nr == 9) { /* ForceGetEdid */
		if (sink_mock.edid_rc == -1) { errno = EIO; return -1; }
		if (sink_mock.edid_rc != 0) return sink_mock.edid_rc;
		p[4] = sink_mock.edid_valid;
		memcpy(p + 8, &sink_mock.edid_len, 4);
		memcpy(p + 12, sink_mock.edid, 512);
		return 0;
	}
	if (nr == 0x0d) { /* SupportTimimg */
		uint32_t t = 0;
		memcpy(&t, p + 4, 4);
		sink_mock.support_calls++;
		if (sink_mock.support_fail_at >= 0 && (int)t == sink_mock.support_fail_at)
			return (int)0xA00B201Fu;
		p[8] = kernel_supports_timing(t);
		return 0;
	}
	return 0;
}

static void make_base_edid(uint8_t e[512])
{
	static const uint8_t hdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	/* CEA 1080p60 DTD prefix (first 12 bytes) */
	static const uint8_t dtd_1080p60[12] = { 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00 };
	/* CEA 4K30 DTD prefix */
	static const uint8_t dtd_4k30[12]    = { 0x04, 0x74, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58, 0x8a, 0x00 };

	memset(e, 0, 512);
	memcpy(e, hdr, 8);
	/* Manufacturer "PHL": P=16, H=8, L=12 -> (16<<10)|(8<<5)|12 = 0x410c */
	e[8] = 0x41; e[9] = 0x0c;
	/* Product code 0x1234, serial 0x11223344, week 25, year 30 (2020) */
	e[0x0a] = 0x34; e[0x0b] = 0x12;
	e[0x0c] = 0x44; e[0x0d] = 0x33; e[0x0e] = 0x22; e[0x0f] = 0x11;
	e[0x10] = 25; e[0x11] = 30;
	/* Version 1.3 */
	e[0x12] = 1; e[0x13] = 3;
	/* Established timings: bit 11 (1024x768@60 -> timing 36) + bit 0 (800x600@60 -> 48) */
	e[0x23] = 0x01; e[0x24] = 0x08; e[0x25] = 0x00;
	/* Standard timings: 1280x1024@60 (x=(1280/8)-31=129, 5:4=2<<6, 60Hz=0 -> 0x81,0x80),
	 * 1440x900@60 (x=149, 16:10=0<<6, 60Hz -> 0x95,0x00),
	 * 1680x1050@75 (ignored != 60Hz: x=179, 0<<6 | 15 -> 0xb3,0x0f),
	 * unknown 1152x864@60 (x=113, 4:3=1<<6 -> 0x71,0x40), rest 01 01 */
	e[0x26] = 0x81; e[0x27] = 0x80;
	e[0x28] = 0x95; e[0x29] = 0x00;
	e[0x2a] = 0xb3; e[0x2b] = 0x0f;
	e[0x2c] = 0x71; e[0x2d] = 0x40;
	for (int i = 4; i < 8; i++) { e[0x26 + i * 2] = 1; e[0x26 + i * 2 + 1] = 1; }
	/* Block 0 descriptors: #0 = 1080p60 DTD, #1 = 4K30 DTD, #2 = 0xFC name, #3 = 0xFD range */
	memcpy(e + 0x36, dtd_1080p60, 12);
	memcpy(e + 0x48, dtd_4k30, 12);
	e[0x5a + 3] = 0xfc; memcpy(e + 0x5a + 5, "TESTMON\n", 8);
	e[0x6c + 3] = 0xfd; e[0x6c + 5] = 24; e[0x6c + 6] = 60; e[0x6c + 7] = 30; e[0x6c + 8] = 135; e[0x6c + 9] = 30;
	/* Extension block count = 1 */
	e[0x7e] = 1;

	/* Block 1: CEA-861 rev 3 */
	uint8_t *b1 = e + 0x80;
	b1[0] = 0x02; b1[1] = 0x03;
	b1[3] = 0x30; /* YCbCr444 (bit 5) + YCbCr422 (bit 4) */
	int p = 4;
	/* Tag 2 Video Data Block: VIC 16 (1080p60, native bit set 0x90), VIC 4 (720p60), VIC 95 (4K30), VIC 97 (4K60 unsupported by driver), VIC 31 (1080p50) */
	b1[p++] = (2 << 5) | 5;
	b1[p++] = 0x90; b1[p++] = 4; b1[p++] = 95; b1[p++] = 97; b1[p++] = 31;
	/* Tag 1 Audio Data Block: 2 SADs: LPCM 2ch (fmt=1, ch-1=1 -> 0x09) rates 0x07 (32/44/48k); AC-3 (fmt=2 -> 0x15) rate 0x10 (96k) */
	b1[p++] = (1 << 5) | 6;
	b1[p++] = 0x09; b1[p++] = 0x07; b1[p++] = 0x07;
	b1[p++] = 0x15; b1[p++] = 0x10; b1[p++] = 0x50;
	/* Tag 3 HDMI VSDB: len 12, OUI 03 0c 00, phy 1.2.3.4, flags 0xf9 (AI+48+36+30+Y444+DVI_dual), TMDS=60 (300MHz),
	 * video_flags 0xe0 (lat+ilat+vid), latencies 10, 20, 30, 40 */
	b1[p++] = (3 << 5) | 12;
	b1[p++] = 0x03; b1[p++] = 0x0c; b1[p++] = 0x00;
	b1[p++] = 0x12; b1[p++] = 0x34;
	b1[p++] = 0xf9;
	b1[p++] = 60;
	b1[p++] = 0xe0;
	b1[p++] = 10; b1[p++] = 20; b1[p++] = 30; b1[p++] = 40;
	/* Tag 4 Speaker Allocation: 3 bytes, first non-zero */
	b1[p++] = (4 << 5) | 3;
	b1[p++] = 0x01; b1[p++] = 0x00; b1[p++] = 0x00;
	/* Tag 7 Extended Colorimetry (ext tag 5): xvYCC601 + xvYCC709 */
	b1[p++] = (7 << 5) | 3;
	b1[p++] = 0x05; b1[p++] = 0x03; b1[p++] = 0x00;
	b1[2] = (uint8_t)p; /* dtd offset */
}

/* A Detailed Timing Descriptor from its numbers (the pixel clock in 10 kHz). */
static void put_dtd(uint8_t *d, unsigned clock, unsigned ha, unsigned hb, unsigned va, unsigned vb, int interlaced)
{
	memset(d, 0, 18);
	d[0] = clock & 0xff;
	d[1] = clock >> 8;
	d[2] = ha & 0xff;
	d[3] = hb & 0xff;
	d[4] = (uint8_t)(((ha >> 4) & 0xf0) | (hb >> 8));
	d[5] = va & 0xff;
	d[6] = vb & 0xff;
	d[7] = (uint8_t)(((va >> 4) & 0xf0) | (vb >> 8));
	d[17] = interlaced ? 0x80 : 0;
}

/* what the last run_sink_case got */
static uint8_t last_sink[0xa8];
static int32_t last_rc;
static int last_sup;
static int sink_print = 1;      /* the lines of the vectors only ours is run on are not printed */

static void run_sink_case(const char *label, int32_t (*GetSinkInfo)(uint32_t, void *), uint32_t dev)
{
	uint8_t sink[0xa8];
	char hex[0xa8 * 2 + 1];

	memset(sink, 0xcc, sizeof(sink));
	sink_mock.support_calls = 0;
	int32_t rc = GetSinkInfo(dev, sink);
	hex_bytes(hex, sizeof(hex), sink, sizeof(sink));
	if (sink_print)
		printf("hdmi GetSinkInfo %s: rc=%08x sup=%d out=%s\n", label, (uint32_t)rc, sink_mock.support_calls, hex);
	memcpy(last_sink, sink, sizeof(sink));
	last_rc = rc;
	last_sup = sink_mock.support_calls;
}

static uint32_t sink_u32(unsigned off)
{
	uint32_t v;

	memcpy(&v, last_sink + off, 4);
	return v;
}

static void test_hdmi(const char *path)
{
	void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		fprintf(stderr, "dlopen %s: %s\n", path, dlerror());
		exit(2);
	}

	printf("hdmi version_sym: rc=%08x present=%d\n", 0u, dlsym(h, "sstar_mi_so_version_string") != NULL);

	struct { int32_t (*cb)(uint32_t, uint32_t, void *, void *); void *arg; } initp = { hp_callback, (void *)0x12345678 };
	int32_t (*Init)(const void *) = must_sym(h, "MI_HDMI_Init");
	int32_t (*DeInit)(void) = must_sym(h, "MI_HDMI_DeInit");
	int32_t (*InitDev)(const void *) = must_sym(h, "MI_HDMI_InitDev");
	int32_t (*DeInitDev)(void) = must_sym(h, "MI_HDMI_DeInitDev");
	int32_t (*Open)(uint32_t) = must_sym(h, "MI_HDMI_Open");
	int32_t (*Close)(uint32_t) = must_sym(h, "MI_HDMI_Close");
	int32_t (*SetAttr)(uint32_t, const void *) = must_sym(h, "MI_HDMI_SetAttr");
	int32_t (*GetAttr)(uint32_t, void *) = must_sym(h, "MI_HDMI_GetAttr");
	int32_t (*Start)(uint32_t) = must_sym(h, "MI_HDMI_Start");
	int32_t (*Stop)(uint32_t) = must_sym(h, "MI_HDMI_Stop");
	int32_t (*SetAvMute)(uint32_t, uint8_t) = must_sym(h, "MI_HDMI_SetAvMute");
	int32_t (*ForceGetEdid)(uint32_t, void *) = must_sym(h, "MI_HDMI_ForceGetEdid");
	int32_t (*SetInfoFrame)(uint32_t, const void *) = must_sym(h, "MI_HDMI_SetInfoFrame");
	int32_t (*GetInfoFrame)(uint32_t, uint32_t, void *) = must_sym(h, "MI_HDMI_GetInfoFrame");
	int32_t (*SetAnalogDrv)(uint32_t, const void *) = must_sym(h, "MI_HDMI_SetAnalogDrvCurrent");
	int32_t (*GetSinkInfo)(uint32_t, void *) = must_sym(h, "MI_HDMI_GetSinkInfo");

	/* InitDev open fail -> bare 0x1F */
	mock_fail_open = 1;
	printf("hdmi InitDev fail: rc=%08x\n", (uint32_t)InitDev(&initp));
	mock_fail_open = 0;

	/* Init + hot-plug poll thread transitions (0 -> 1 -> 0) + duplicate Init + DeInit */
	hp_connect_val = 0;
	hp_events_n = 0;
	last_sleep_ms = 0;
	mock_custom_ioctl = hotplug_mock_ioctl;
	int32_t rc_init = Init(&initp);
	usleep(20000);
	int ev0 = hp_events_n; /* must be 0 at initial state */
	hp_connect_val = 1;
	usleep(25000);
	hp_connect_val = 0;
	usleep(25000);
	int32_t rc_init2 = Init(&initp); /* thread already running */
	int32_t rc_deinit = DeInit();
	usleep(20000); /* let thread see poll_running == 0 and exit */
	mock_custom_ioctl = NULL;
	printf("hdmi hotplug: rc=%08x init2=%08x deinit=%08x sleep=%u ev0=%d n=%d e0=%u,%u,%x e1=%u,%u,%x\n",
	       (uint32_t)rc_init, (uint32_t)rc_init2, (uint32_t)rc_deinit, last_sleep_ms, ev0, hp_events_n,
	       hp_events[0][0], hp_events[0][1], hp_events[0][2],
	       hp_events[1][0], hp_events[1][1], hp_events[1][2]);

	/* Ours: DeInit waits for the poll thread, so that an Init at once after it meets no old thread and no old
	 * callback (the vendor's thread may run on and call back on its own). */
	if (ours_run) {
		struct { int32_t (*cb)(uint32_t, uint32_t, void *, void *); void *arg; } second = { hp_callback, (void *)0x2468ace0 };
		int quiet, n_after;

		hp_connect_val = 0;
		hp_events_n = 0;
		mock_custom_ioctl = hotplug_mock_ioctl;
		Init(&initp);
		usleep(15000);
		DeInit();
		n_after = mock_rec_count;
		usleep(30000);
		quiet = mock_rec_count == n_after;
		Init(&second);
		usleep(15000);
		hp_connect_val = 1;
		usleep(30000);
		DECIDED_CHECK("hdmi decided DeInit waits for the poll thread", quiet);
		DECIDED_CHECK("hdmi decided Init after DeInit has one thread and the new callback",
			      hp_events_n == 1 && hp_events[0][2] == 0x2468ace0u);
		hp_connect_val = 0;
		DeInit();
		mock_custom_ioctl = NULL;
	}

	/* InitDev ok (with ioctl returning non-zero so no extra thread is spawned) */
	mock_reset_rec(); mock_set_reply(0, NULL, 0, (int)0xA00B201Fu, 0);
	report_call("hdmi InitDev ioctl_err", InitDev(&initp), NULL, 0);

	/* Simple 1-u32 wrappers */
	mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
	report_call("hdmi MI_HDMI_Open", Open(0), NULL, 0);
	mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
	report_call("hdmi MI_HDMI_Close", Close(0), NULL, 0);
	mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
	report_call("hdmi MI_HDMI_Start", Start(0), NULL, 0);
	mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
	report_call("hdmi MI_HDMI_Stop", Stop(0), NULL, 0);

	/* SetAvMute: only 5 bytes (dev + u8 mute) are defined; the vendor leaves 3 stack padding bytes uninitialised */
	mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
	report_call_in("hdmi MI_HDMI_SetAvMute", SetAvMute(0, 1), 5, NULL, 0);

	/* SetAttr / GetAttr (including NULL and error; GetAttr sends 4 input bytes, vendor leaves 0x30 output bytes unzeroed) */
	{
		uint8_t attr[0x30], rep[0x30];
		fill_pattern(attr, sizeof(attr), 0x21);
		mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
		report_call("hdmi MI_HDMI_SetAttr", SetAttr(0, attr), NULL, 0);

		mock_reset_rec();
		printf("hdmi MI_HDMI_GetAttr NULL: rc=%08x n=%d\n", (uint32_t)GetAttr(0, NULL), mock_rec_count);

		fill_pattern(rep, sizeof(rep), 0x31);
		memset(attr, 0xaa, sizeof(attr));
		mock_reset_rec(); mock_set_reply(4, rep, sizeof(rep), 0, 0);
		report_call_in("hdmi MI_HDMI_GetAttr ok", GetAttr(0, attr), 4, attr, sizeof(attr));

		memset(attr, 0x55, sizeof(attr));
		mock_reset_rec(); mock_set_reply(4, rep, sizeof(rep), (int)0xA00B2015u, 0);
		report_call_in("hdmi MI_HDMI_GetAttr err", GetAttr(0, attr), 4, attr, sizeof(attr));
	}

	/* ForceGetEdid (NULL, ok, kernel err -> 0xA00B21E7, ioctl -1 -> 0xA00B21E7) */
	{
		uint8_t edid[0x208], rep[0x208];
		mock_reset_rec();
		printf("hdmi MI_HDMI_ForceGetEdid NULL: rc=%08x n=%d\n", (uint32_t)ForceGetEdid(0, NULL), mock_rec_count);

		fill_pattern(rep, sizeof(rep), 0x51);
		memset(edid, 0xaa, sizeof(edid));
		mock_reset_rec(); mock_set_reply(4, rep, sizeof(rep), 0, 0);
		int32_t rc = ForceGetEdid(0, edid);
		printf("hdmi MI_HDMI_ForceGetEdid ok: rc=%08x cmd=%08lx len=%u match=%d\n",
		       (uint32_t)rc, mock_rec_cmd, mock_rec_wlen, memcmp(edid, rep, sizeof(edid)) == 0);

		memset(edid, 0x77, sizeof(edid));
		mock_reset_rec(); mock_set_reply(4, rep, sizeof(rep), (int)0xA00B201Fu, 0);
		rc = ForceGetEdid(0, edid);
		printf("hdmi MI_HDMI_ForceGetEdid kerr: rc=%08x untouched=%d\n", (uint32_t)rc, edid[0] == 0x77 && edid[0x207] == 0x77);

		memset(edid, 0x88, sizeof(edid));
		mock_reset_rec(); mock_set_reply(4, rep, sizeof(rep), -1, EIO);
		rc = ForceGetEdid(0, edid);
		printf("hdmi MI_HDMI_ForceGetEdid sysfail: rc=%08x untouched=%d\n", (uint32_t)rc, edid[0] == 0x88);
	}

	/* SetInfoFrame / GetInfoFrame (NULL, ok, err; GetInfoFrame sends 8 input bytes) */
	{
		uint8_t fr[0x28], rep[0x28];
		fill_pattern(fr, sizeof(fr), 0x61);
		mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
		report_call("hdmi MI_HDMI_SetInfoFrame", SetInfoFrame(0, fr), NULL, 0);

		mock_reset_rec();
		printf("hdmi MI_HDMI_GetInfoFrame NULL: rc=%08x n=%d\n", (uint32_t)GetInfoFrame(0, 0, NULL), mock_rec_count);

		fill_pattern(rep, sizeof(rep), 0x71);
		memset(fr, 0xaa, sizeof(fr));
		mock_reset_rec(); mock_set_reply(8, rep, sizeof(rep), 0, 0);
		report_call_in("hdmi MI_HDMI_GetInfoFrame ok", GetInfoFrame(0, 2, fr), 8, fr, sizeof(fr));

		memset(fr, 0x55, sizeof(fr));
		mock_reset_rec(); mock_set_reply(8, rep, sizeof(rep), (int)0xA00B2003u, 0);
		report_call_in("hdmi MI_HDMI_GetInfoFrame err", GetInfoFrame(0, 5, fr), 8, fr, sizeof(fr));
	}

	/* SetAnalogDrvCurrent (11 bytes -> 16-byte payload) */
	{
		uint8_t drv[11];
		fill_pattern(drv, sizeof(drv), 0xa1);
		mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
		int32_t rc = SetAnalogDrv(0, drv);
		/* Byte 15 of the 16-byte payload is struct padding; compare the 15 defined bytes. */
		char in15[31];
		hex_bytes(in15, sizeof(in15), mock_rec_in, 15);
		printf("hdmi MI_HDMI_SetAnalogDrvCurrent: rc=%08x cmd=%08lx len=%u in15=%s\n",
		       (uint32_t)rc, mock_rec_cmd, mock_rec_wlen, in15);
	}

	/* MI_HDMI_GetSinkInfo across 15 EDID and error scenarios */
	mock_custom_ioctl = sink_mock_ioctl;

	printf("hdmi GetSinkInfo NULL: rc=%08x\n", (uint32_t)GetSinkInfo(0, NULL));

	/* 1: disconnected */
	memset(&sink_mock, 0, sizeof(sink_mock));
	sink_mock.support_fail_at = -1;
	sink_mock.connected = 0;
	run_sink_case("disconnected", GetSinkInfo, 0);

	/* 2: GetAttr fails */
	sink_mock.getattr_rc = (int)0xA00B2015u;
	run_sink_case("getattr_fail", GetSinkInfo, 0);

	/* 3: ForceGetEdid fails */
	sink_mock.getattr_rc = 0; sink_mock.connected = 1; sink_mock.edid_rc = (int)0xA00B201Fu;
	run_sink_case("edid_fail", GetSinkInfo, 0);

	/* 4: edid invalid / zero length */
	sink_mock.edid_rc = 0; sink_mock.edid_valid = 0; sink_mock.edid_len = 256;
	run_sink_case("edid_invalid", GetSinkInfo, 0);
	sink_mock.edid_valid = 1; sink_mock.edid_len = 0;
	run_sink_case("edid_len0", GetSinkInfo, 0);

	/* 5: full rich CEA-861 rev 3 EDID (1080p60 native, 4K30, Audio, Video, HDMI VSDB len 12, Speaker, Colorimetry) */
	sink_mock.edid_len = 256;
	make_base_edid(sink_mock.edid);
	run_sink_case("full_cea", GetSinkInfo, 0);

	/* 6: bad header */
	make_base_edid(sink_mock.edid);
	sink_mock.edid[3] = 0x00;
	run_sink_case("bad_header", GetSinkInfo, 0);

	/* 7: bad manufacturer letter (0) */
	make_base_edid(sink_mock.edid);
	sink_mock.edid[8] = 0x00; sink_mock.edid[9] = 0x00;
	run_sink_case("bad_mfg", GetSinkInfo, 0);

	/* 8: single-block DVI EDID (block 1 all zeros -> 0xA00B21E8, block-0 fields preserved!) */
	make_base_edid(sink_mock.edid);
	sink_mock.edid[0x7e] = 0;
	memset(sink_mock.edid + 0x80, 0, 128);
	run_sink_case("single_block_dvi", GetSinkInfo, 0);

	/* 9: CEA rev 2 -> error */
	make_base_edid(sink_mock.edid);
	sink_mock.edid[0x81] = 2;
	run_sink_case("cea_rev2", GetSinkInfo, 0);

	/* 10: CEA dtd_off == 0 and dtd_off == 4 -> error (d==4 writes YCbCr flags first, d==0 does not) */
	make_base_edid(sink_mock.edid);
	sink_mock.edid[0x82] = 0;
	run_sink_case("cea_d0", GetSinkInfo, 0);
	sink_mock.edid[0x82] = 4;
	run_sink_case("cea_d4", GetSinkInfo, 0);

	/* 11: Non-HDMI VSDB (DVI OUI) + ext_block_num > 3 clamped to 3 + unmatched first DTD */
	make_base_edid(sink_mock.edid);
	sink_mock.edid[0x7e] = 5;
	memset(sink_mock.edid + 0x36, 0x11, 12); /* unmatched DTD -> native becomes 48 after driver check */
	{
		uint8_t *b1 = sink_mock.edid + 0x80;
		b1[3] = 0x00;
		b1[4] = (3 << 5) | 5; /* VSDB len 5, non-HDMI OUI */
		b1[5] = 0xaa; b1[6] = 0xbb; b1[7] = 0xcc; b1[8] = 0x12; b1[9] = 0x34;
		b1[2] = 10;
	}
	run_sink_case("dvi_vsdb_unmatched_dtd", GetSinkInfo, 0);

	/* 12: Short HDMI VSDB len 5 (phy addr only) + unsupported SVD (VIC 1 -> timing 48 aliases YCbCr444!) */
	make_base_edid(sink_mock.edid);
	{
		uint8_t *b1 = sink_mock.edid + 0x80;
		b1[3] = 0x10; /* YCbCr422 only, YCbCr444 = 0 */
		int p = 4;
		b1[p++] = (3 << 5) | 5;
		b1[p++] = 0x03; b1[p++] = 0x0c; b1[p++] = 0x00; b1[p++] = 0x21; b1[p++] = 0x43;
		b1[p++] = (2 << 5) | 2;
		b1[p++] = 1; /* VIC 1 -> eTiming 48 -> sets support_ycbcr444 = 1! */
		b1[p++] = 16; /* 1080p60 */
		b1[2] = (uint8_t)p;
	}
	run_sink_case("short_vsdb_vic1_alias", GetSinkInfo, 0);

	/* 13: HDMI VSDB len 7 (phy + deep color + max TMDS) + all 7 audio formats + speaker 0 */
	make_base_edid(sink_mock.edid);
	{
		uint8_t *b1 = sink_mock.edid + 0x80;
		int p = 4;
		b1[p++] = (3 << 5) | 7;
		b1[p++] = 0x03; b1[p++] = 0x0c; b1[p++] = 0x00; b1[p++] = 0x10; b1[p++] = 0x00; b1[p++] = 0x18; b1[p++] = 45;
		b1[p++] = (1 << 5) | 21;
		for (int f = 1; f <= 7; f++) {
			b1[p++] = (uint8_t)((f << 3) | (f == 1 ? 5 : 1));
			b1[p++] = (uint8_t)(1u << (f - 1));
			b1[p++] = 0;
		}
		b1[p++] = (4 << 5) | 3;
		b1[p++] = 0; b1[p++] = 0; b1[p++] = 0;
		b1[2] = (uint8_t)p;
	}
	run_sink_case("vsdb7_all_audio", GetSinkInfo, 0);

	/* 14: Block-2 DTD (placed at 0x100 + d, which the vendor's block-1 DTD loop actually reads!) */
	make_base_edid(sink_mock.edid);
	{
		static const uint8_t dtd_720p50[12] = { 0x01, 0x1d, 0x00, 0xbc, 0x52, 0xd0, 0x1e, 0x20, 0xb8, 0x28, 0x55, 0x40 };
		uint8_t d = sink_mock.edid[0x82];
		memcpy(sink_mock.edid + 0x100 + d, dtd_720p50, 12);
	}
	run_sink_case("block2_dtd_quirk", GetSinkInfo, 0);

	/* 15: SupportTimimg fails on last queried timing (42) -> returns 0xA00B21E8 */
	make_base_edid(sink_mock.edid);
	sink_mock.support_fail_at = 37; /* standard timing 1280x1024@60 = 37 is the highest set flag */
	run_sink_case("support_fail_last", GetSinkInfo, 0);
	sink_mock.support_fail_at = -1;

	/* The decided differences, on EDIDs of their own: ours alone is judged on what each gives. */
	if (ours_run) {
		sink_print = 0;
		/* 16: the monitor's own block-1 descriptors are read from block 1 (720p50 there, nothing in block 2) */
		make_base_edid(sink_mock.edid);
		put_dtd(sink_mock.edid + 0x80 + sink_mock.edid[0x82], 7425, 1280, 700, 720, 30, 0);
		run_sink_case("block1_dtd", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided block-1 DTD read from block 1", last_rc == 0 && last_sink[8 + 4] == 1);

		/* 17: a descriptor's mode is worked out from its numbers: 1080p24 (native) and 2160p25 */
		make_base_edid(sink_mock.edid);
		put_dtd(sink_mock.edid + 0x36, 7425, 1920, 830, 1080, 45, 0);
		put_dtd(sink_mock.edid + 0x48, 29700, 3840, 1440, 2160, 90, 0);
		run_sink_case("dtd_derived", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided DTD mode from its numbers",
			      last_rc == 0 && sink_u32(4) == 12 && last_sink[8 + 12] == 1 && last_sink[8 + 24] == 1);

		/* 18: eight-channel LPCM and every rate a descriptor lists */
		make_base_edid(sink_mock.edid);
		{
			uint8_t *b1 = sink_mock.edid + 0x80;
			int p = 4;

			b1[p++] = (1 << 5) | 9;
			b1[p++] = 0x0f; b1[p++] = 0x7f; b1[p++] = 0x07;
			b1[p++] = 0x09; b1[p++] = 0x07; b1[p++] = 0x07;
			b1[p++] = 0x15; b1[p++] = 0x10; b1[p++] = 0x50;
			b1[2] = (uint8_t)p;
			memset(b1 + p, 0, 0x7f - p);
		}
		run_sink_case("audio_lpcm8", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided audio all rates and the most channels",
			      last_rc == 0 && sink_u32(0x70) == 8 && sink_u32(0x4c) == 32000 && sink_u32(0x50) == 44100 &&
			      sink_u32(0x54) == 48000 && sink_u32(0x58) == 88200 && sink_u32(0x5c) == 96000 &&
			      sink_u32(0x60) == 176400 && sink_u32(0x64) == 192000);

		/* 19, 20: latency bytes only as the flags say */
		for (int v = 0; v < 2; v++) {
			make_base_edid(sink_mock.edid);
			uint8_t *b1 = sink_mock.edid + 0x80;
			int p = 4;

			b1[p++] = (3 << 5) | 12;
			b1[p++] = 0x03; b1[p++] = 0x0c; b1[p++] = 0x00;
			b1[p++] = 0x12; b1[p++] = 0x34; b1[p++] = 0x00; b1[p++] = 60;
			b1[p++] = v ? 0x80 : 0x20;      /* the progressive pair present / none */
			b1[p++] = 11; b1[p++] = 22; b1[p++] = 33; b1[p++] = 44;
			b1[2] = (uint8_t)p;
			memset(b1 + p, 0, 0x7f - p);
			run_sink_case(v ? "latency_pair" : "latency_none", GetSinkInfo, 0);
			DECIDED_CHECK(v ? "hdmi decided latency pair the flag names" : "hdmi decided latency none without the flags",
				      last_rc == 0 && last_sink[0xa3] == (v ? 11 : 0) && last_sink[0xa4] == (v ? 22 : 0) &&
				      last_sink[0xa5] == 0 && last_sink[0xa6] == 0);
		}

		/* 21: GetSinkInfo asks about the device it is given, and only about the timings that are set */
		make_base_edid(sink_mock.edid);
		sink_mock.attr_dev = 99;
		run_sink_case("dev1", GetSinkInfo, 1);
		DECIDED_CHECK("hdmi decided GetSinkInfo asks the device named", sink_mock.attr_dev == 1);
		DECIDED_CHECK("hdmi decided GetSinkInfo queries the set timings only", last_sup == 9);

		/* 22: the first failed query is the answer, whatever the later ones did */
		make_base_edid(sink_mock.edid);
		sink_mock.support_fail_at = 36;
		run_sink_case("support_fail_first", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided first failed query kept", (uint32_t)last_rc == 0xA00B21E8u);
		sink_mock.support_fail_at = -1;

		/* 23: no extension, and an extension with no data blocks, are whole EDIDs */
		make_base_edid(sink_mock.edid);
		sink_mock.edid[0x7e] = 0;
		memset(sink_mock.edid + 0x80, 0, 128);
		run_sink_case("no_extension", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided EDID without extension accepted", last_rc == 0 && last_sink[8 + 9] == 1);
		make_base_edid(sink_mock.edid);
		sink_mock.edid[0x82] = 4;
		memset(sink_mock.edid + 0x84, 0, 124);
		run_sink_case("cea_no_data_blocks", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided CEA block without data blocks accepted",
			      last_rc == 0 && last_sink[0x38] == 1 && last_sink[0x39] == 1);

		/* 24: a code the driver cannot output sets nothing (timing 48 no longer lands on the YCbCr 4:4:4 flag) */
		make_base_edid(sink_mock.edid);
		sink_mock.edid[0x80 + 3] = 0x10;
		{
			uint8_t *b1 = sink_mock.edid + 0x80;
			int p = 4;

			b1[p++] = (2 << 5) | 1;
			b1[p++] = 1;                    /* VIC 1: no timing */
			b1[2] = (uint8_t)p;
			memset(b1 + p, 0, 0x7f - p);
		}
		run_sink_case("unknown_timing", GetSinkInfo, 0);
		DECIDED_CHECK("hdmi decided unknown timing sets no YCbCr flag", last_rc == 0 && last_sink[0x38] == 0);
	}

	/* A NULL pointer: ours answers MI_HDMI_ERR_PARAM and sends nothing (the vendor's library ends the process). */
	if (ours_run) {
		mock_reset_rec();
		DECIDED_CHECK("hdmi decided NULL SetAttr", (uint32_t)SetAttr(0, NULL) == 0xA00B2003u && mock_rec_count == 0);
		DECIDED_CHECK("hdmi decided NULL SetInfoFrame",
			      (uint32_t)SetInfoFrame(0, NULL) == 0xA00B2003u && mock_rec_count == 0);
		DECIDED_CHECK("hdmi decided NULL SetAnalogDrvCurrent",
			      (uint32_t)SetAnalogDrv(0, NULL) == 0xA00B2003u && mock_rec_count == 0);
		DECIDED_CHECK("hdmi decided NULL Init", (uint32_t)Init(NULL) == 0xA00B2003u && mock_rec_count == 0);
		DECIDED_CHECK("hdmi decided NULL InitDev", (uint32_t)InitDev(NULL) == 0xA00B2003u && mock_rec_count == 0);
	}

	mock_custom_ioctl = NULL;

	/* DeInitDev closes fd and pops g_mi_fd_table */
	mock_reset_rec(); mock_set_reply(0, NULL, 0, 0, 0);
	printf("hdmi DeInitDev ok: rc=%08x cmd=%08lx top=%d\n", (uint32_t)DeInitDev(), mock_rec_cmd, g_last_fd_index);
	printf("hdmi DeInitDev twice: rc=%08x top=%d\n", (uint32_t)DeInitDev(), g_last_fd_index);

	dlclose(h);
}

/* Two of the libraries' descriptors recorded in the shared table, the lower one closed first: the vendor's library
 * leaves the lower slot standing, ours takes it off. */
static void test_close_order(const char *disp_path, const char *hdmi_path)
{
	void *hd = dlopen(disp_path, RTLD_NOW | RTLD_LOCAL), *hh = dlopen(hdmi_path, RTLD_NOW | RTLD_LOCAL);

	if (!hd || !hh) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		exit(2);
	}
	int32_t (*disp_init)(const void *) = must_sym(hd, "MI_DISP_InitDev");
	int32_t (*disp_deinit)(void) = must_sym(hd, "MI_DISP_DeInitDev");
	int32_t (*hdmi_init)(const void *) = must_sym(hh, "MI_HDMI_InitDev");
	int32_t (*hdmi_deinit)(void) = must_sym(hh, "MI_HDMI_DeInitDev");
	struct { int32_t (*cb)(uint32_t, uint32_t, void *, void *); void *arg; } param = { hp_callback, NULL };

	mock_reset_rec();
	mock_set_reply(0, NULL, 0, (int)0xA00B201Fu, 0);        /* the HDMI ioctl refuses: no poll thread */
	disp_init(NULL);
	hdmi_init(&param);
	disp_deinit();
	printf("disp table after the lower close: slot0=%d top=%d\n", g_mi_fd_table[0], g_last_fd_index);
	DECIDED_CHECK("disp decided table slot taken off at a close out of order",
		      g_mi_fd_table[0] == -1 && g_last_fd_index == 1);
	hdmi_deinit();
	printf("disp table after both closes: top=%d\n", g_last_fd_index);
	DECIDED_CHECK("disp decided table empty after both closes", g_last_fd_index == -1);
	dlclose(hh);
	dlclose(hd);
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <libmi_disp.so> <libmi_hdmi.so> [ours]\n", argv[0]);
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	ours_run = argc > 3 && strcmp(argv[3], "ours") == 0;
	test_disp(argv[1]);
	test_hdmi(argv[2]);
	test_close_order(argv[1], argv[2]);
	return 0;
}
