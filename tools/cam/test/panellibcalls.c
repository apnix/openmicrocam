/* SPDX-License-Identifier: MIT-0 */
/*
 * panellibcalls: function-by-function unit exercise for libmi_panel.so and libmi_mipitx.so.
 *
 * Interposes open/close/fcntl/ioctl and the MI support symbols (g_mi_fd_table, g_last_fd_index,
 * g_mi_fd_semalock, CamOsTsemDown/Up) in-process so every exported function of both libraries
 * (all 18 in libmi_panel, all 9 in libmi_mipitx) is exercised deterministically without opening
 * /dev/mi_panel or /dev/mi_mipitx on the running camera.
 *
 * usage: panellibcalls <path/to/libmi_panel.so> <path/to/libmi_mipitx.so>
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- Exported MI support symbols expected by libmi_panel.so and libmi_mipitx.so ---- */

int g_mi_fd_table[36];
int g_last_fd_index = -1;
uint32_t g_mi_fd_semalock[5];

static int sem_downs, sem_ups;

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

/* ---- Mock /dev/mi_panel and /dev/mi_mipitx device layer ---- */

#define FAKE_PNL_FD 101
#define FAKE_MTX_FD 102
#define FAKE_FD_MAX 140
#define MAX_CAP     0xa0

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

static int mock_opens;
static int mock_closes;
static int mock_dups;
static int mock_rec_count;
static int mock_rec_fd;
static unsigned long mock_rec_cmd;
static int mock_rec_null_arg;
static uint32_t mock_rec_wlen;
static uintptr_t mock_rec_wptr;
static uint8_t mock_rec_in[MAX_CAP];
static uint32_t mock_rec_in_len;

static uint8_t mock_reply[MAX_CAP];
static uint32_t mock_reply_off;
static uint32_t mock_reply_len;
static int mock_skip_in_bytes;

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
	return fd >= FAKE_PNL_FD && fd <= FAKE_FD_MAX;
}

static void mock_reset(void)
{
	mock_opens = 0;
	mock_closes = 0;
	mock_dups = 0;
	mock_rec_count = 0;
	mock_rec_fd = -2;
	mock_rec_cmd = 0;
	mock_rec_null_arg = 0;
	mock_rec_wlen = 0;
	mock_rec_wptr = 0;
	mock_rec_in_len = 0;
	mock_skip_in_bytes = 0;
	memset(mock_rec_in, 0, sizeof(mock_rec_in));
}

static void mock_reply_set(uint32_t off, const void *data, uint32_t len, int rc, int err)
{
	mock_ioctl_rc = rc;
	mock_ioctl_errno = err;
	mock_reply_off = off;
	mock_reply_len = len;
	memset(mock_reply, 0, sizeof(mock_reply));
	if (data && len)
		memcpy(mock_reply, data, len);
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
	if (strcmp(path, "/dev/mi_panel") == 0 || strcmp(path, "/dev/mi_mipitx") == 0) {
		if (mock_fail_open) {
			errno = ENOENT;
			return -1;
		}
		mock_opens++;
		return strcmp(path, "/dev/mi_panel") == 0 ? FAKE_PNL_FD : FAKE_MTX_FD;
	}
	return (flags & O_CREAT) ? real_open(path, flags, mode) : real_open(path, flags);
}

int close(int fd)
{
	init_real_syms();
	if (is_fake_fd(fd)) {
		mock_closes++;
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
	va_list ap;
	long arg = 0;

	init_real_syms();
	va_start(ap, cmd);
	if (cmd == F_DUPFD || cmd == F_SETFD || cmd == F_SETFL)
		arg = va_arg(ap, long);
	va_end(ap);

	if (is_fake_fd(fd)) {
		if (cmd == F_DUPFD) {
			mock_dups++;
			return (int)arg + 1;
		}
		if (cmd == F_GETFD)
			return 0;
		if (cmd == F_SETFD)
			return 0;
		return 0;
	}
	return real_fcntl(fd, cmd, arg);
}

int ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	void *arg;

	init_real_syms();
	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (is_fake_fd(fd) || fd == -1) {
		mock_rec_count++;
		mock_rec_fd = fd;
		mock_rec_cmd = req;
		mock_rec_null_arg = (arg == NULL);
		mock_rec_wlen = 0;
		mock_rec_wptr = 0;
		mock_rec_in_len = 0;

		if (fd < 0) {
			errno = EBADF;
			return -1;
		}
		if (arg != NULL) {
			struct mi_wrap *w = (struct mi_wrap *)arg;
			uint8_t *p = (uint8_t *)(uintptr_t)w->ptr;

			mock_rec_wlen = w->len;
			mock_rec_wptr = (uintptr_t)w->ptr;
			if (p && !mock_skip_in_bytes) {
				uint32_t cap = w->len;
				if (cap > MAX_CAP)
					cap = MAX_CAP;
				memcpy(mock_rec_in, p, cap);
				mock_rec_in_len = cap;
			}
			if (p && mock_ioctl_rc != -1 && mock_reply_len > 0 &&
			    mock_reply_off + mock_reply_len <= w->len) {
				memcpy(p + mock_reply_off, mock_reply, mock_reply_len);
			}
		}
		if (mock_ioctl_rc == -1) {
			errno = mock_ioctl_errno ? mock_ioctl_errno : EIO;
			return -1;
		}
		return mock_ioctl_rc;
	}
	return real_ioctl(fd, req, arg);
}

/* ---- Formatting helpers ---- */

static void fmt_hex(char *dst, size_t dsz, const uint8_t *src, size_t n)
{
	size_t pos = 0;

	if (n == 0) {
		snprintf(dst, dsz, "-");
		return;
	}
	for (size_t i = 0; i < n && pos + 3 < dsz; i++)
		pos += (size_t)snprintf(dst + pos, dsz - pos, "%02x", src[i]);
}

static void report_call(const char *tag, int32_t rc, const uint8_t *out, size_t out_len)
{
	char inh[MAX_CAP * 2 + 4], outh[MAX_CAP * 2 + 4];

	fmt_hex(inh, sizeof(inh), mock_rec_in, mock_rec_in_len);
	fmt_hex(outh, sizeof(outh), out, out_len);
	printf("%s: rc=%08x n=%d cmd=%08lx null=%d wlen=%u in=%s out=%s open=%d close=%d dup=%d top=%d\n",
	       tag, (uint32_t)rc, mock_rec_count, mock_rec_cmd, mock_rec_null_arg, mock_rec_wlen,
	       inh, outh, mock_opens, mock_closes, mock_dups, g_last_fd_index);
}

static void fill_seq(uint8_t *buf, size_t n, uint8_t base)
{
	for (size_t i = 0; i < n; i++)
		buf[i] = (uint8_t)(base + i);
}

/* ---- Function pointer types ---- */

typedef int32_t (*fn_u32_t)(uint32_t);
typedef int32_t (*fn_void_t)(void);
typedef int32_t (*fn_ptr_t)(void *);
typedef int32_t (*fn_u32_cptr_t)(uint32_t, const void *);
typedef int32_t (*fn_u32_ptr_t)(uint32_t, void *);

static void *must_sym(void *h, const char *name)
{
	void *p = dlsym(h, name);
	if (!p) {
		fprintf(stderr, "missing symbol: %s\n", name);
		exit(2);
	}
	return p;
}

static void run_panel_tests(void *h)
{
	fn_u32_t      p_Init          = must_sym(h, "MI_PANEL_Init");
	fn_void_t     p_DeInit        = must_sym(h, "MI_PANEL_DeInit");
	fn_ptr_t      p_GetTotalNum   = must_sym(h, "MI_PANEL_GetTotalNum");
	fn_u32_cptr_t p_SetPowerOn    = must_sym(h, "MI_PANEL_SetPowerOn");
	fn_u32_ptr_t  p_GetPowerOn    = must_sym(h, "MI_PANEL_GetPowerOn");
	fn_u32_cptr_t p_SetBL         = must_sym(h, "MI_PANEL_SetBackLight");
	fn_u32_ptr_t  p_GetBL         = must_sym(h, "MI_PANEL_GetBackLight");
	fn_u32_cptr_t p_SetBLLvl      = must_sym(h, "MI_PANEL_SetBackLightLevel");
	fn_u32_ptr_t  p_GetBLLvl      = must_sym(h, "MI_PANEL_GetBackLightLevel");
	fn_u32_cptr_t p_SetSsc        = must_sym(h, "MI_PANEL_SetSscConfig");
	fn_u32_cptr_t p_SetDsi        = must_sym(h, "MI_PANEL_SetMipiDsiConfig");
	fn_u32_cptr_t p_SetTiming     = must_sym(h, "MI_PANEL_SetTimingConfig");
	fn_u32_cptr_t p_SetDrvCur     = must_sym(h, "MI_PANEL_SetDrvCurrentConfig");
	fn_u32_cptr_t p_SetPattern    = must_sym(h, "MI_PANEL_SetOutputPattern");
	fn_u32_cptr_t p_SetParam      = must_sym(h, "MI_PANEL_SetPanelParam");
	fn_u32_ptr_t  p_GetParam      = must_sym(h, "MI_PANEL_GetPanelParam");
	fn_ptr_t      p_InitDev       = must_sym(h, "MI_PANEL_InitDev");
	fn_void_t     p_DeInitDev     = must_sym(h, "MI_PANEL_DeInitDev");
	const char   *ver             = must_sym(h, "sstar_mi_so_version_string");

	printf("pnl version_present: rc=%08x len_gt0=%d\n", 0u, ver && ver[0] != '\0' ? 1 : 0);

	/* 1. Open failure: InitDev returns 0x1F; Init returns -1 */
	mock_fail_open = 1;
	{
		uint32_t ip = 11;
		mock_reset();
		int32_t rc = p_InitDev(&ip);
		report_call("pnl InitDev open_fail", rc, NULL, 0);

		mock_reset();
		rc = p_Init(11);
		report_call("pnl Init open_fail", rc, NULL, 0);
	}
	mock_fail_open = 0;

	/* 2. InitDev ok: passes caller pointer straight in w.ptr */
	{
		uint32_t ip = 11;
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		int32_t rc = p_InitDev(&ip);
		uint8_t same_ptr = (mock_rec_wptr == (uintptr_t)&ip) ? 1 : 0;
		report_call("pnl InitDev ok", rc, &same_ptr, 1);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0x1f, 0);
		rc = p_InitDev(&ip);
		report_call("pnl InitDev err", rc, NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EIO);
		rc = p_InitDev(&ip);
		report_call("pnl InitDev -1", rc, NULL, 0);
	}

	/* 3. Init / DeInit */
	{
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl Init ok", p_Init(0), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0x1f, 0);
		report_call("pnl Init err", p_Init(15), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl DeInit ok", p_DeInit(), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EIO);
		report_call("pnl DeInit -1", p_DeInit(), NULL, 0);
	}

	/* 4. GetTotalNum (skip uninitialized input stack bytes; check cmd, wlen, copy-back) */
	{
		uint32_t out = 0xdeadbeefu, rep = 0x12345678u;
		mock_reset();
		mock_skip_in_bytes = 1;
		mock_reply_set(0, &rep, 4, 0, 0);
		int32_t rc = p_GetTotalNum(&out);
		report_call("pnl GetTotalNum ok", rc, (uint8_t *)&out, 4);

		out = 0xdeadbeefu;
		mock_reset();
		mock_skip_in_bytes = 1;
		mock_reply_set(0, &rep, 4, 0x1f, 0);
		rc = p_GetTotalNum(&out);
		report_call("pnl GetTotalNum err", rc, (uint8_t *)&out, 4);

		out = 0xdeadbeefu;
		mock_reset();
		mock_skip_in_bytes = 1;
		mock_reply_set(0, &rep, 4, -1, EIO);
		rc = p_GetTotalNum(&out);
		report_call("pnl GetTotalNum -1", rc, (uint8_t *)&out, 4);
	}

	/* 5. SetPowerOn / GetPowerOn */
	{
		uint8_t in = 1, out = 0xaa, rep[4] = { 0x01, 0x22, 0x33, 0x44 };
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetPowerOn ok", p_SetPowerOn(0, &in), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EIO);
		report_call("pnl SetPowerOn -1", p_SetPowerOn(11, &in), NULL, 0);

		mock_reset();
		mock_reply_set(4, rep, 4, 0, 0);
		report_call("pnl GetPowerOn ok", p_GetPowerOn(0, &out), &out, 1);

		out = 0xaa;
		mock_reset();
		mock_reply_set(4, rep, 4, 0x1f, 0);
		report_call("pnl GetPowerOn err", p_GetPowerOn(0, &out), &out, 1);

		out = 0xaa;
		mock_reset();
		mock_reply_set(4, rep, 4, -1, EIO);
		report_call("pnl GetPowerOn -1", p_GetPowerOn(0, &out), &out, 1);
	}

	/* 6. SetBackLight (the vendor's sends DeInit's number, refused) / GetBackLight */
	{
		uint8_t in[6], out[6], rep[8];
		fill_seq(in, sizeof(in), 0x11);
		fill_seq(rep, sizeof(rep), 0x41);

		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EINVAL);
		report_call("pnl SetBackLight", p_SetBL(11, in), NULL, 0);

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, 8, 0, 0);
		report_call("pnl GetBackLight ok", p_GetBL(11, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, 8, 0x1f, 0);
		report_call("pnl GetBackLight err", p_GetBL(11, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, 8, -1, EIO);
		report_call("pnl GetBackLight -1", p_GetBL(11, out), out, sizeof(out));
	}

	/* 7. SetBackLightLevel / GetBackLightLevel */
	{
		uint8_t in[6], out[6], rep[8];
		fill_seq(in, sizeof(in), 0x21);
		fill_seq(rep, sizeof(rep), 0x51);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetBackLightLevel ok", p_SetBLLvl(0, in), NULL, 0);

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, 8, 0, 0);
		report_call("pnl GetBackLightLevel ok", p_GetBLLvl(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, 8, 0x1f, 0);
		report_call("pnl GetBackLightLevel err", p_GetBLLvl(0, out), out, sizeof(out));
	}

	/* 8. SetSscConfig */
	{
		uint8_t in[6];
		fill_seq(in, sizeof(in), 0x31);
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetSscConfig ok", p_SetSsc(0, in), NULL, 0);
	}

	/* 9. SetMipiDsiConfig */
	{
		uint8_t in[0x4c];
		fill_seq(in, sizeof(in), 0x60);
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetMipiDsiConfig ok", p_SetDsi(11, in), NULL, 0);
	}

	/* 10. SetTimingConfig */
	{
		uint8_t in[0x1a];
		fill_seq(in, sizeof(in), 0x70);
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetTimingConfig ok", p_SetTiming(0, in), NULL, 0);
	}

	/* 11. SetDrvCurrentConfig */
	{
		uint16_t cur = 0x1234;
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetDrvCurrentConfig ok", p_SetDrvCur(0, &cur), NULL, 0);
	}

	/* 12. SetOutputPattern */
	{
		uint8_t in[8];
		fill_seq(in, sizeof(in), 0x80);
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetOutputPattern ok", p_SetPattern(0, in), NULL, 0);
	}

	/* 13. SetPanelParam / GetPanelParam */
	{
		uint8_t in[0x90], out[0x90], rep[0x90];
		fill_seq(in, sizeof(in), 0x10);
		fill_seq(rep, sizeof(rep), 0x90);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl SetPanelParam ok", p_SetParam(0, in), NULL, 0);

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), 0, 0);
		report_call("pnl GetPanelParam ok", p_GetParam(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), 0x1f, 0);
		report_call("pnl GetPanelParam err", p_GetParam(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), -1, EIO);
		report_call("pnl GetPanelParam -1", p_GetParam(0, out), out, sizeof(out));
	}

	/* 14. DeInitDev: ioctl fails (-1) but close succeeds (0); close failure (-1); close when closed */
	{
		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EIO);
		report_call("pnl DeInitDev ioctl_fail", p_DeInitDev(), NULL, 0);

		/* reopen then fail close */
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl Init reopen", p_Init(0), NULL, 0);

		mock_close_rc = -1;
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl DeInitDev close_fail", p_DeInitDev(), NULL, 0);
		mock_close_rc = 0;

		/* clean close */
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("pnl DeInitDev ok", p_DeInitDev(), NULL, 0);
	}
}

static void run_mipitx_tests(void *h_pnl, void *h_mtx)
{
	fn_u32_cptr_t m_Create     = must_sym(h_mtx, "MI_MipiTx_CreateChannel");
	fn_u32_t      m_Destroy    = must_sym(h_mtx, "MI_MipiTx_DestroyChannel");
	fn_u32_ptr_t  m_GetAttr    = must_sym(h_mtx, "MI_MipiTx_GetChannelAttr");
	fn_u32_t      m_Start      = must_sym(h_mtx, "MI_MipiTx_StartChannel");
	fn_u32_t      m_Stop       = must_sym(h_mtx, "MI_MipiTx_StopChannel");
	fn_u32_cptr_t m_SetTiming  = must_sym(h_mtx, "MI_MipiTx_SetTimingConfig");
	fn_u32_ptr_t  m_GetTiming  = must_sym(h_mtx, "MI_MipiTx_GetTimingConfig");
	fn_void_t     m_InitDev    = must_sym(h_mtx, "MI_MipiTx_InitDev");
	fn_void_t     m_DeInitDev  = must_sym(h_mtx, "MI_MipiTx_DeInitDev");
	const char   *ver          = must_sym(h_mtx, "sstar_mi_so_version_string");
	fn_u32_t      p_Init       = must_sym(h_pnl, "MI_PANEL_Init");
	fn_void_t     p_DeInitDev  = must_sym(h_pnl, "MI_PANEL_DeInitDev");

	printf("mtx version_present: rc=%08x len_gt0=%d\n", 0u, ver && ver[0] != '\0' ? 1 : 0);

	/* 1. DeInitDev before open -> -1 */
	mock_reset();
	report_call("mtx DeInitDev not_open", m_DeInitDev(), NULL, 0);

	/* 2. InitDev open failure -> 0x1F; CreateChannel open failure -> -1 */
	mock_fail_open = 1;
	mock_reset();
	report_call("mtx InitDev open_fail", m_InitDev(), NULL, 0);

	{
		uint8_t attr[0x1c];
		fill_seq(attr, sizeof(attr), 0x10);
		mock_reset();
		report_call("mtx CreateChannel open_fail", m_Create(0, attr), NULL, 0);
	}
	mock_fail_open = 0;

	/* 3. InitDev ok */
	mock_reset();
	report_call("mtx InitDev ok", m_InitDev(), NULL, 0);

	/* 4. CreateChannel / DestroyChannel / StartChannel / StopChannel */
	{
		uint8_t attr[0x1c];
		fill_seq(attr, sizeof(attr), 0x20);
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx CreateChannel ok", m_Create(0, attr), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, (int)0xa01e1016u, 0);
		report_call("mtx CreateChannel exist", m_Create(0, attr), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx StartChannel ok", m_Start(0), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EIO);
		report_call("mtx StartChannel -1", m_Start(0), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx StopChannel ok", m_Stop(0), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, (int)0xa01e1014u, 0);
		report_call("mtx DestroyChannel err", m_Destroy(0), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx DestroyChannel ok", m_Destroy(0), NULL, 0);
	}

	/* 5. GetChannelAttr: the answer copied back (the vendor's copies zeros on error and -1 too) */
	{
		uint8_t out[0x1c], rep[0x1c];
		fill_seq(rep, sizeof(rep), 0x40);

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), 0, 0);
		report_call("mtx GetChannelAttr ok", m_GetAttr(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, NULL, 0, (int)0xa01e1002u, 0);
		report_call("mtx GetChannelAttr err", m_GetAttr(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), -1, EIO);
		report_call("mtx GetChannelAttr -1", m_GetAttr(0, out), out, sizeof(out));
	}

	/* 6. SetTimingConfig / GetTimingConfig (copy-back as in 5) */
	{
		uint8_t in[9], out[9], rep[9];
		fill_seq(in, sizeof(in), 0x31);
		fill_seq(rep, sizeof(rep), 0x71);

		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx SetTimingConfig ok", m_SetTiming(0, in), NULL, 0);

		mock_reset();
		mock_reply_set(0, NULL, 0, -1, EIO);
		report_call("mtx SetTimingConfig -1", m_SetTiming(0, in), NULL, 0);

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), 0, 0);
		report_call("mtx GetTimingConfig ok", m_GetTiming(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, NULL, 0, (int)0xa01e1002u, 0);
		report_call("mtx GetTimingConfig err", m_GetTiming(0, out), out, sizeof(out));

		memset(out, 0xaa, sizeof(out));
		mock_reset();
		mock_reply_set(4, rep, sizeof(rep), -1, EIO);
		report_call("mtx GetTimingConfig -1", m_GetTiming(0, out), out, sizeof(out));
	}

	/* 7. fd table ordering across panel + mipitx (F_DUPFD when panel opens with lower fd) */
	{
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx fd_order panel_open", p_Init(0), NULL, 0);

		/* close mipitx out of order (panel is on top) */
		mock_reset();
		report_call("mtx fd_order close_mtx_ooo", m_DeInitDev(), NULL, 0);

		/* close panel (top slot removed) */
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		report_call("mtx fd_order close_pnl", p_DeInitDev(), NULL, 0);
	}
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: %s <libmi_panel.so> <libmi_mipitx.so>\n", argv[0]);
		return 2;
	}
	void *h_pnl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!h_pnl) {
		fprintf(stderr, "dlopen(%s): %s\n", argv[1], dlerror());
		return 2;
	}
	void *h_mtx = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
	if (!h_mtx) {
		fprintf(stderr, "dlopen(%s): %s\n", argv[2], dlerror());
		return 2;
	}
	run_panel_tests(h_pnl);
	run_mipitx_tests(h_pnl, h_mtx);
	dlclose(h_mtx);
	dlclose(h_pnl);
	return 0;
}
