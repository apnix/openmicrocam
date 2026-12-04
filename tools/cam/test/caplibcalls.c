/* SPDX-License-Identifier: MIT-0 */
/*
 * caplibcalls: function-by-function unit exercise for libmi_sensor.so and libmi_vif.so.
 *
 * Interposes open/close/fcntl/ioctl and the MI support symbols (g_mi_fd_table, g_last_fd_index,
 * g_mi_fd_semalock, CamOsTsemDown/Up) in-process so that every exported function of both libraries
 * (all 19 in libmi_sensor, all 16 in libmi_vif) is exercised deterministically without opening
 * /dev/mi_sensor or /dev/mi_vif on the running camera.
 *
 * For each call it prints one deterministic line recording:
 *   - return code
 *   - ioctl count, command word, wrapper length, and input payload bytes sent by the library
 *   - output bytes written back to the caller (or kept untouched on failure)
 *   - mock fd open/close counts and g_last_fd_index
 *
 * caplibcompare.py runs this binary on the vendor .so pair and on our .so pair and compares every line.
 * A third argument, "ours", adds the cases the vendor's libraries cannot take — a NULL pointer, a full descriptor
 * table, each of which ends the process there — and a child process after fork().
 *
 * usage: caplibcalls <path/to/libmi_sensor.so> <path/to/libmi_vif.so> [ours]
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
#include <sys/wait.h>
#include <unistd.h>

/* ---- Exported MI support symbols expected by libmi_sensor.so and libmi_vif.so ---- */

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

/* ---- Mock /dev/mi_sensor and /dev/mi_vif device layer ---- */

#define FAKE_SNR_FD 101
#define FAKE_VIF_FD 102
#define FAKE_FD_MAX 140
#define MAX_CAP     0x80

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
static uint32_t mock_rec_wlen;
static uint8_t mock_rec_in[MAX_CAP];
static uint32_t mock_rec_in_len;

static uint8_t mock_reply[MAX_CAP];
static uint32_t mock_reply_off;
static uint32_t mock_reply_len;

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
	return fd >= FAKE_SNR_FD && fd <= FAKE_FD_MAX;
}

static void mock_reset(void)
{
	mock_opens = 0;
	mock_closes = 0;
	mock_dups = 0;
	mock_rec_count = 0;
	mock_rec_fd = -2;
	mock_rec_cmd = 0;
	mock_rec_wlen = 0;
	mock_rec_in_len = 0;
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
	if (strcmp(path, "/dev/mi_sensor") == 0 || strcmp(path, "/dev/mi_vif") == 0) {
		if (mock_fail_open) {
			errno = ENOENT;
			return -1;
		}
		mock_opens++;
		return strcmp(path, "/dev/mi_sensor") == 0 ? FAKE_SNR_FD : FAKE_VIF_FD;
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
		if (cmd == F_GETFD || cmd == F_SETFD)
			return 0;
	}
	return real_fcntl(fd, cmd, arg);
}

int ioctl(int fd, unsigned long cmd, ...)
{
	va_list ap;
	void *arg;

	init_real_syms();
	va_start(ap, cmd);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (_IOC_TYPE(cmd) == 'i' && (is_fake_fd(fd) || fd == -1)) {
		struct mi_wrap *w = (struct mi_wrap *)arg;
		void *payload = w ? (void *)(uintptr_t)w->ptr : NULL;

		mock_rec_count++;
		mock_rec_fd = fd;
		mock_rec_cmd = cmd;
		mock_rec_wlen = w ? w->len : 0;
		if (payload && mock_rec_wlen <= MAX_CAP) {
			mock_rec_in_len = mock_rec_wlen;
			memcpy(mock_rec_in, payload, mock_rec_wlen);
		}
		if (fd < 0) {
			errno = EBADF;
			return -1;
		}
		if (mock_ioctl_rc == -1) {
			errno = mock_ioctl_errno ? mock_ioctl_errno : EIO;
			return -1;
		}
		if (payload && mock_reply_len && mock_reply_off + mock_reply_len <= mock_rec_wlen)
			memcpy((uint8_t *)payload + mock_reply_off, mock_reply, mock_reply_len);
		return mock_ioctl_rc;
	}
	return real_ioctl(fd, cmd, arg);
}

/* ---- Helpers ---- */

static void __attribute__((noinline)) paint_stack(void)
{
	volatile uint8_t buf[2048];

	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = 0xaa;
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t base)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (uint8_t)(base + i * 7 + (i >> 2));
}

static void print_hex(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		printf("%02x", buf[i]);
}

static void table(const char *tag)
{
	printf("%s: rc=00000000 last=%d slots=", tag, g_last_fd_index);
	for (int i = 0; i <= g_last_fd_index; i++)
		printf("%d%s", g_mi_fd_table[i], i < g_last_fd_index ? "," : "");
	printf("\n");
}

static void report(const char *tag, int32_t rc, const void *out, size_t out_len)
{
	printf("%s: rc=%08x io=%d fd=%d cmd=%08lx wlen=%x open=%d close=%d dup=%d idx=%d top=%d in=",
	       tag, (uint32_t)rc, mock_rec_count, mock_rec_fd, mock_rec_cmd, mock_rec_wlen,
	       mock_opens, mock_closes, mock_dups, g_last_fd_index,
	       g_last_fd_index >= 0 ? g_mi_fd_table[g_last_fd_index] : -1);
	print_hex(mock_rec_in, mock_rec_in_len);
	printf(" out=");
	print_hex((const uint8_t *)out, out_len);
	printf("\n");
}

static void *sym(void *h, const char *name)
{
	void *p = dlsym(h, name);

	if (!p) {
		fprintf(stderr, "caplibcalls: missing symbol %s\n", name);
		exit(2);
	}
	return p;
}

/* ---- Function pointer types ---- */

typedef int32_t (*fn_void)(void);
typedef int32_t (*fn_u32)(uint32_t);
typedef int32_t (*fn_u32_u32)(uint32_t, uint32_t);
typedef int32_t (*fn_u32_u8)(uint32_t, uint8_t);
typedef int32_t (*fn_u32_u8_u8)(uint32_t, uint8_t, uint8_t);
typedef int32_t (*fn_u32_ptr)(uint32_t, void *);
typedef int32_t (*fn_u32_cptr)(uint32_t, const void *);
typedef int32_t (*fn_u32_cptr_cptr)(uint32_t, const void *, const void *);
typedef int32_t (*fn_u32_u32_ptr)(uint32_t, uint32_t, void *);
typedef int32_t (*fn_u32_u32_cptr)(uint32_t, uint32_t, const void *);
typedef int32_t (*fn_u32_u8_ptr)(uint32_t, uint8_t, void *);
typedef int32_t (*fn_u32_pu8_ptr)(uint32_t, uint8_t *, void *);
typedef int32_t (*fn_u32_pu8_pu8)(uint32_t, uint8_t *, uint8_t *);
typedef int32_t (*fn_u32_pu8)(uint32_t, uint8_t *);
typedef int32_t (*fn_u32_pu32)(uint32_t, uint32_t *);
typedef int32_t (*fn_cust)(uint32_t, uint32_t, uint32_t, void *, uint32_t);

#define SNR_ERR 0xA01B201F
#define SNR_EPARAM 0xA01B2003
#define VIF_ERR 0xA0062003
#define VIF_DEVOFF 0xA0062081
#define VIF_DEVON 0xA0062082
#define VIF_PORTON 0xA0062084
#define VIF_BADPORT 0xA0062080

/* ---- libmi_sensor test suite (all 19 exports) ---- */

static void test_sensor(void *h)
{
	fn_void InitDev = sym(h, "MI_SNR_InitDev");
	fn_void DeInitDev = sym(h, "MI_SNR_DeInitDev");
	fn_u32 Enable = sym(h, "MI_SNR_Enable");
	fn_u32 Disable = sym(h, "MI_SNR_Disable");
	fn_u32_ptr GetPadInfo = sym(h, "MI_SNR_GetPadInfo");
	fn_u32_u32_ptr GetPlaneInfo = sym(h, "MI_SNR_GetPlaneInfo");
	fn_u32_pu32 GetFps = sym(h, "MI_SNR_GetFps");
	fn_u32_u32 SetFps = sym(h, "MI_SNR_SetFps");
	fn_u32_u32_ptr GetAnadec = sym(h, "MI_SNR_GetAnadecSrcAttr");
	fn_u32_u32_cptr SetAnadec = sym(h, "MI_SNR_SetAnadecSrcAttr");
	fn_u32_pu32 QueryResCount = sym(h, "MI_SNR_QueryResCount");
	fn_u32_u8_ptr GetRes = sym(h, "MI_SNR_GetRes");
	fn_u32_pu8_ptr GetCurRes = sym(h, "MI_SNR_GetCurRes");
	fn_u32_u8 SetRes = sym(h, "MI_SNR_SetRes");
	fn_u32_u8_u8 SetOrien = sym(h, "MI_SNR_SetOrien");
	fn_u32_pu8_pu8 GetOrien = sym(h, "MI_SNR_GetOrien");
	fn_u32_u8 SetPlaneMode = sym(h, "MI_SNR_SetPlaneMode");
	fn_u32_pu8 GetPlaneMode = sym(h, "MI_SNR_GetPlaneMode");
	fn_cust CustFunction = sym(h, "MI_SNR_CustFunction");

	uint8_t buf[0x60], rep[0x60];
	uint32_t u32v, u32rep;
	uint8_t u8a, u8b, cur_rep[0x38], cur_out[0x35];
	int32_t rc;

	/* Reset shared fd table */
	memset(g_mi_fd_table, 0xff, sizeof(g_mi_fd_table));
	g_last_fd_index = -1;
	mock_fail_open = 0;
	mock_close_rc = 0;

	/* 1. InitDev open failure -> bare 0x1f; DeInitDev when closed -> -1 */
	mock_reset();
	mock_fail_open = 1;
	paint_stack();
	rc = InitDev();
	report("snr InitDev open_fail", rc, NULL, 0);

	mock_reset();
	mock_fail_open = 1;
	paint_stack();
	rc = Enable(0);
	report("snr Enable open_fail", rc, NULL, 0);

	mock_reset();
	mock_fail_open = 0;
	paint_stack();
	rc = DeInitDev();
	report("snr DeInitDev not_open", rc, NULL, 0);

	/* 2. InitDev success and idempotent second call */
	mock_reset();
	paint_stack();
	rc = InitDev();
	report("snr InitDev ok", rc, NULL, 0);

	mock_reset();
	paint_stack();
	rc = InitDev();
	report("snr InitDev again", rc, NULL, 0);

	/* 3. Enable / Disable */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = Enable(0);
	report("snr Enable ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = Enable(4);
	report("snr Enable err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = Enable(0);
	report("snr Enable ioctl_-1", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = Disable(0);
	report("snr Disable ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = Disable(5);
	report("snr Disable err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = Disable(0);
	report("snr Disable ioctl_-1", rc, NULL, 0);

	/* 4. GetPadInfo (0x34) */
	fill_pattern(buf, 0x34, 0x11);
	fill_pattern(rep, 0x34, 0x80);
	mock_reset();
	mock_reply_set(0x04, rep, 0x34, 0, 0);
	paint_stack();
	rc = GetPadInfo(0, buf);
	report("snr GetPadInfo ok", rc, buf, 0x34);

	fill_pattern(buf, 0x34, 0x5a);
	mock_reset();
	mock_reply_set(0x04, rep, 0x34, SNR_ERR, 0);
	paint_stack();
	rc = GetPadInfo(4, buf);
	report("snr GetPadInfo err", rc, buf, 0x34);

	fill_pattern(buf, 0x34, 0x5b);
	mock_reset();
	mock_reply_set(0x04, rep, 0x34, -1, EIO);
	paint_stack();
	rc = GetPadInfo(0, buf);
	report("snr GetPadInfo ioctl_-1", rc, buf, 0x34);

	/* 5. GetPlaneInfo (0x48) */
	fill_pattern(buf, 0x48, 0x21);
	fill_pattern(rep, 0x48, 0x91);
	mock_reset();
	mock_reply_set(0x08, rep, 0x48, 0, 0);
	paint_stack();
	rc = GetPlaneInfo(0, 1, buf);
	report("snr GetPlaneInfo ok", rc, buf, 0x48);

	fill_pattern(buf, 0x48, 0x5c);
	mock_reset();
	mock_reply_set(0x08, rep, 0x48, SNR_ERR, 0);
	paint_stack();
	rc = GetPlaneInfo(0, 9, buf);
	report("snr GetPlaneInfo err", rc, buf, 0x48);

	fill_pattern(buf, 0x48, 0x5d);
	mock_reset();
	mock_reply_set(0x08, rep, 0x48, -1, EIO);
	paint_stack();
	rc = GetPlaneInfo(0, 0, buf);
	report("snr GetPlaneInfo ioctl_-1", rc, buf, 0x48);

	/* 6. GetFps / SetFps */
	u32v = 0x11223344;
	u32rep = 45000;
	mock_reset();
	mock_reply_set(0x04, &u32rep, 4, 0, 0);
	paint_stack();
	rc = GetFps(0, &u32v);
	report("snr GetFps ok", rc, &u32v, 4);

	u32v = 0x5a5a5a5a;
	mock_reset();
	mock_reply_set(0x04, &u32rep, 4, SNR_ERR, 0);
	paint_stack();
	rc = GetFps(4, &u32v);
	report("snr GetFps err", rc, &u32v, 4);

	u32v = 0x5b5b5b5b;
	mock_reset();
	mock_reply_set(0x04, &u32rep, 4, -1, EIO);
	paint_stack();
	rc = GetFps(0, &u32v);
	report("snr GetFps ioctl_-1", rc, &u32v, 4);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetFps(0, 30);
	report("snr SetFps ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = SetFps(4, 30);
	report("snr SetFps err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetFps(0, 30);
	report("snr SetFps ioctl_-1", rc, NULL, 0);

	/* 7. GetAnadecSrcAttr / SetAnadecSrcAttr (0x14) */
	fill_pattern(buf, 0x14, 0x31);
	fill_pattern(rep, 0x14, 0xa1);
	mock_reset();
	mock_reply_set(0x08, rep, 0x14, 0, 0);
	paint_stack();
	rc = GetAnadec(0, 2, buf);
	report("snr GetAnadecSrcAttr ok", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x5e);
	mock_reset();
	mock_reply_set(0x08, rep, 0x14, SNR_ERR, 0);
	paint_stack();
	rc = GetAnadec(0, 5, buf);
	report("snr GetAnadecSrcAttr err", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x5f);
	mock_reset();
	mock_reply_set(0x08, rep, 0x14, -1, EIO);
	paint_stack();
	rc = GetAnadec(0, 0, buf);
	report("snr GetAnadecSrcAttr ioctl_-1", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x41);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetAnadec(1, 2, buf);
	report("snr SetAnadecSrcAttr ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = SetAnadec(4, 0, buf);
	report("snr SetAnadecSrcAttr err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetAnadec(1, 2, buf);
	report("snr SetAnadecSrcAttr ioctl_-1", rc, NULL, 0);

	/* 8. QueryResCount */
	u32v = 0xdeadbeef;
	u32rep = 31;
	mock_reset();
	mock_reply_set(0x04, &u32rep, 4, 0, 0);
	paint_stack();
	rc = QueryResCount(0, &u32v);
	report("snr QueryResCount ok", rc, &u32v, 4);

	u32v = 0x5a5a5a5a;
	mock_reset();
	mock_reply_set(0x04, &u32rep, 4, SNR_ERR, 0);
	paint_stack();
	rc = QueryResCount(4, &u32v);
	report("snr QueryResCount err", rc, &u32v, 4);

	u32v = 0x5b5b5b5b;
	mock_reset();
	mock_reply_set(0x04, &u32rep, 4, -1, EIO);
	paint_stack();
	rc = QueryResCount(0, &u32v);
	report("snr QueryResCount ioctl_-1", rc, &u32v, 4);

	/* 9. GetRes (0x34) */
	fill_pattern(buf, 0x34, 0x44);
	fill_pattern(rep, 0x34, 0xb1);
	mock_reset();
	mock_reply_set(0x08, rep, 0x34, 0, 0);
	paint_stack();
	rc = GetRes(0, 7, buf);
	report("snr GetRes ok", rc, buf, 0x34);

	fill_pattern(buf, 0x34, 0x60);
	mock_reset();
	mock_reply_set(0x08, rep, 0x34, SNR_ERR, 0);
	paint_stack();
	rc = GetRes(0, 99, buf);
	report("snr GetRes err", rc, buf, 0x34);

	fill_pattern(buf, 0x34, 0x61);
	mock_reset();
	mock_reply_set(0x08, rep, 0x34, -1, EIO);
	paint_stack();
	rc = GetRes(0, 7, buf);
	report("snr GetRes ioctl_-1", rc, buf, 0x34);

	/* 10. GetCurRes (zeroes payload +4..+0x3b before ioctl; outputs idx and 0x34 res on 0) */
	u8a = 0xfe;
	fill_pattern(buf, 0x34, 0x62);
	memset(cur_rep, 0, sizeof(cur_rep));
	cur_rep[0] = 29;
	fill_pattern(cur_rep + 4, 0x34, 0xc1);
	mock_reset();
	mock_reply_set(0x04, cur_rep, 0x38, 0, 0);
	paint_stack();
	rc = GetCurRes(0, &u8a, buf);
	cur_out[0] = u8a;
	memcpy(cur_out + 1, buf, 0x34);
	report("snr GetCurRes ok", rc, cur_out, sizeof(cur_out));

	u8a = 0xfd;
	fill_pattern(buf, 0x34, 0x63);
	mock_reset();
	mock_reply_set(0x04, cur_rep, 0x38, SNR_ERR, 0);
	paint_stack();
	rc = GetCurRes(4, &u8a, buf);
	cur_out[0] = u8a;
	memcpy(cur_out + 1, buf, 0x34);
	report("snr GetCurRes err", rc, cur_out, sizeof(cur_out));

	u8a = 0xfc;
	fill_pattern(buf, 0x34, 0x64);
	mock_reset();
	mock_reply_set(0x04, cur_rep, 0x38, -1, EIO);
	paint_stack();
	rc = GetCurRes(0, &u8a, buf);
	cur_out[0] = u8a;
	memcpy(cur_out + 1, buf, 0x34);
	report("snr GetCurRes ioctl_-1", rc, cur_out, sizeof(cur_out));

	/* 11. SetRes */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetRes(0, 29);
	report("snr SetRes ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = SetRes(0, 99);
	report("snr SetRes err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetRes(0, 29);
	report("snr SetRes ioctl_-1", rc, NULL, 0);

	/* 12. SetOrien / GetOrien */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetOrien(0, 1, 0);
	report("snr SetOrien ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = SetOrien(4, 1, 1);
	report("snr SetOrien err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetOrien(0, 0, 1);
	report("snr SetOrien ioctl_-1", rc, NULL, 0);

	u8a = 0x51;
	u8b = 0x52;
	rep[0] = 1;
	rep[1] = 1;
	mock_reset();
	mock_reply_set(0x04, rep, 2, 0, 0);
	paint_stack();
	rc = GetOrien(0, &u8a, &u8b);
	buf[0] = u8a;
	buf[1] = u8b;
	report("snr GetOrien ok", rc, buf, 2);

	u8a = 0x53;
	u8b = 0x54;
	mock_reset();
	mock_reply_set(0x04, rep, 2, SNR_ERR, 0);
	paint_stack();
	rc = GetOrien(4, &u8a, &u8b);
	buf[0] = u8a;
	buf[1] = u8b;
	report("snr GetOrien err", rc, buf, 2);

	u8a = 0x55;
	u8b = 0x56;
	mock_reset();
	mock_reply_set(0x04, rep, 2, -1, EIO);
	paint_stack();
	rc = GetOrien(0, &u8a, &u8b);
	buf[0] = u8a;
	buf[1] = u8b;
	report("snr GetOrien ioctl_-1", rc, buf, 2);

	/* 13. SetPlaneMode / GetPlaneMode */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetPlaneMode(0, 1);
	report("snr SetPlaneMode ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_ERR, 0);
	paint_stack();
	rc = SetPlaneMode(4, 0);
	report("snr SetPlaneMode err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetPlaneMode(0, 0);
	report("snr SetPlaneMode ioctl_-1", rc, NULL, 0);

	u8a = 0x77;
	rep[0] = 1;
	mock_reset();
	mock_reply_set(0x04, rep, 1, 0, 0);
	paint_stack();
	rc = GetPlaneMode(0, &u8a);
	report("snr GetPlaneMode ok", rc, &u8a, 1);

	u8a = 0x78;
	mock_reset();
	mock_reply_set(0x04, rep, 1, SNR_ERR, 0);
	paint_stack();
	rc = GetPlaneMode(4, &u8a);
	report("snr GetPlaneMode err", rc, &u8a, 1);

	u8a = 0x79;
	mock_reset();
	mock_reply_set(0x04, rep, 1, -1, EIO);
	paint_stack();
	rc = GetPlaneMode(0, &u8a);
	report("snr GetPlaneMode ioctl_-1", rc, &u8a, 1);

	/* 14. CustFunction */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = CustFunction(0, 0x102, 16, (void *)(uintptr_t)0x12345678, 1);
	report("snr CustFunction dir1 ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, SNR_EPARAM, 0);
	paint_stack();
	rc = CustFunction(0, 0x200, 8, (void *)(uintptr_t)0x23456789, 2);
	report("snr CustFunction dir2 err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = CustFunction(0, 0x201, 4, (void *)(uintptr_t)0x3456789a, 0);
	report("snr CustFunction ioctl_-1", rc, NULL, 0);

	/* 15. DeInitDev close error, then clean close, then second close */
	mock_reset();
	mock_close_rc = -1;
	paint_stack();
	rc = DeInitDev();
	report("snr DeInitDev close_fail", rc, NULL, 0);

	mock_reset();
	mock_close_rc = 0;
	paint_stack();
	rc = DeInitDev();
	report("snr DeInitDev ok", rc, NULL, 0);

	mock_reset();
	paint_stack();
	rc = DeInitDev();
	report("snr DeInitDev again", rc, NULL, 0);

	/* 16. F_DUPFD above higher fd in g_mi_fd_table + out-of-order close */
	g_mi_fd_table[0] = 110;
	g_last_fd_index = 0;
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = Enable(0);
	report("snr reopen F_DUPFD above 110", rc, NULL, 0);

	/* Push another fd on top so sensor fd is not the top slot when closing */
	g_mi_fd_table[++g_last_fd_index] = 120;
	mock_reset();
	paint_stack();
	rc = DeInitDev();
	report("snr DeInitDev out_of_order", rc, NULL, 0);
}

/* ---- libmi_vif test suite (all 16 exports) ---- */

static void test_vif(void *h)
{
	fn_u32_cptr CreateDevGroup = sym(h, "MI_VIF_CreateDevGroup");
	fn_u32_cptr_cptr CreateDevGroupExt = sym(h, "MI_VIF_CreateDevGroupExt");
	fn_u32 DestroyDevGroup = sym(h, "MI_VIF_DestroyDevGroup");
	fn_u32_ptr GetDevGroupAttr = sym(h, "MI_VIF_GetDevGroupAttr");
	fn_u32_cptr SetDevAttr = sym(h, "MI_VIF_SetDevAttr");
	fn_u32_ptr GetDevAttr = sym(h, "MI_VIF_GetDevAttr");
	fn_u32 EnableDev = sym(h, "MI_VIF_EnableDev");
	fn_u32 DisableDev = sym(h, "MI_VIF_DisableDev");
	fn_u32_ptr GetDevStatus = sym(h, "MI_VIF_GetDevStatus");
	fn_u32_u32_cptr SetOutputPortAttr = sym(h, "MI_VIF_SetOutputPortAttr");
	fn_u32_u32_ptr GetOutputPortAttr = sym(h, "MI_VIF_GetOutputPortAttr");
	fn_u32_u32 EnableOutputPort = sym(h, "MI_VIF_EnableOutputPort");
	fn_u32_u32 DisableOutputPort = sym(h, "MI_VIF_DisableOutputPort");
	fn_u32_u32_ptr Query = sym(h, "MI_VIF_Query");
	fn_u32_cptr CallBackReg = sym(h, "MI_VIF_CallBackTask_Register");
	fn_u32_cptr CallBackUnreg = sym(h, "MI_VIF_CallBackTask_UnRegister");

	uint8_t buf[0x40], ext[0x20], rep[0x40];
	int32_t rc;

	memset(g_mi_fd_table, 0xff, sizeof(g_mi_fd_table));
	g_last_fd_index = -1;
	mock_fail_open = 0;
	mock_close_rc = 0;

	/* 1. CallBackTask_Register / UnRegister: no open, no ioctl, returns 0 */
	fill_pattern(buf, 0x14, 0x10);
	mock_reset();
	paint_stack();
	rc = CallBackReg(0, buf);
	report("vif CallBackTask_Register", rc, NULL, 0);

	mock_reset();
	paint_stack();
	rc = CallBackReg(0, NULL);
	report("vif CallBackTask_Register null", rc, NULL, 0);

	mock_reset();
	paint_stack();
	rc = CallBackUnreg(0, buf);
	report("vif CallBackTask_UnRegister", rc, NULL, 0);

	mock_reset();
	paint_stack();
	rc = CallBackUnreg(0, NULL);
	report("vif CallBackTask_UnRegister null", rc, NULL, 0);

	/* 2. GetDevGroupAttr (0x1c): zeroes payload before ioctl, copies back only on 0 */
	fill_pattern(buf, 0x1c, 0x5a);
	fill_pattern(rep, 0x1c, 0x81);
	mock_reset();
	mock_reply_set(0x04, rep, 0x1c, 0, 0);
	paint_stack();
	rc = GetDevGroupAttr(0, buf);
	report("vif GetDevGroupAttr ok", rc, buf, 0x1c);

	fill_pattern(buf, 0x1c, 0x5b);
	mock_reset();
	mock_reply_set(0x04, rep, 0x1c, VIF_ERR, 0);
	paint_stack();
	rc = GetDevGroupAttr(5, buf);
	report("vif GetDevGroupAttr err", rc, buf, 0x1c);

	fill_pattern(buf, 0x1c, 0x5c);
	mock_reset();
	mock_reply_set(0x04, rep, 0x1c, -1, EIO);
	paint_stack();
	rc = GetDevGroupAttr(0, buf);
	report("vif GetDevGroupAttr ioctl_-1", rc, buf, 0x1c);

	/* 3. DestroyDevGroup at count 0: MI error & -1 still close fd and return close()'s 0 */
	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_ERR, 0);
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup err_at_0", rc, NULL, 0);

	/* Re-open via GetDevGroupAttr, then DestroyDevGroup ioctl -1 at count 0 */
	mock_reset();
	mock_reply_set(0x04, rep, 0x1c, 0, 0);
	paint_stack();
	(void)GetDevGroupAttr(0, buf);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup ioctl_-1_at_0", rc, NULL, 0);

	/* Open failure on DestroyDevGroup at count 0 -> ioctl -1, close fails -> -1 */
	mock_reset();
	mock_fail_open = 1;
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup open_fail", rc, NULL, 0);
	mock_fail_open = 0;

	/* 4. CreateDevGroup + CreateDevGroupExt refcount 0 -> 1 -> 2 */
	fill_pattern(buf, 0x1c, 0x20);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = CreateDevGroup(0, buf);
	report("vif CreateDevGroup ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_ERR, 0);
	paint_stack();
	rc = CreateDevGroup(4, buf);
	report("vif CreateDevGroup err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = CreateDevGroup(0, buf);
	report("vif CreateDevGroup ioctl_-1", rc, NULL, 0);

	fill_pattern(buf, 0x1c, 0x28);
	fill_pattern(ext, 0x14, 0x38);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = CreateDevGroupExt(1, buf, ext);
	report("vif CreateDevGroupExt ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_ERR, 0);
	paint_stack();
	rc = CreateDevGroupExt(5, buf, ext);
	report("vif CreateDevGroupExt err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = CreateDevGroupExt(1, buf, ext);
	report("vif CreateDevGroupExt ioctl_-1", rc, NULL, 0);

	/* DestroyDevGroup failure at count 2: returns kernel rc, does NOT close fd */
	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_ERR, 0);
	paint_stack();
	rc = DestroyDevGroup(9);
	report("vif DestroyDevGroup err_at_2", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = DestroyDevGroup(9);
	report("vif DestroyDevGroup ioctl_-1_at_2", rc, NULL, 0);

	/* 5. SetDevAttr / GetDevAttr (0x14) */
	fill_pattern(buf, 0x14, 0x42);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetDevAttr(0, buf);
	report("vif SetDevAttr ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_DEVON, 0);
	paint_stack();
	rc = SetDevAttr(0, buf);
	report("vif SetDevAttr err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetDevAttr(0, buf);
	report("vif SetDevAttr ioctl_-1", rc, NULL, 0);

	fill_pattern(buf, 0x14, 0x5d);
	fill_pattern(rep, 0x14, 0x92);
	mock_reset();
	mock_reply_set(0x04, rep, 0x14, 0, 0);
	paint_stack();
	rc = GetDevAttr(0, buf);
	report("vif GetDevAttr ok", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x5e);
	mock_reset();
	mock_reply_set(0x04, rep, 0x14, VIF_ERR, 0);
	paint_stack();
	rc = GetDevAttr(16, buf);
	report("vif GetDevAttr err", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x5f);
	mock_reset();
	mock_reply_set(0x04, rep, 0x14, -1, EIO);
	paint_stack();
	rc = GetDevAttr(0, buf);
	report("vif GetDevAttr ioctl_-1", rc, buf, 0x14);

	/* 6. EnableDev / DisableDev */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = EnableDev(0);
	report("vif EnableDev ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0x1f, 0);
	paint_stack();
	rc = EnableDev(1);
	report("vif EnableDev err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = EnableDev(0);
	report("vif EnableDev ioctl_-1", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = DisableDev(0);
	report("vif DisableDev ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_DEVOFF, 0);
	paint_stack();
	rc = DisableDev(1);
	report("vif DisableDev err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = DisableDev(0);
	report("vif DisableDev ioctl_-1", rc, NULL, 0);

	/* 7. GetDevStatus (0x14): copies caller struct IN before ioctl, back on 0 */
	fill_pattern(buf, 0x14, 0x60);
	fill_pattern(rep, 0x14, 0xa2);
	mock_reset();
	mock_reply_set(0x04, rep, 0x14, 0, 0);
	paint_stack();
	rc = GetDevStatus(0, buf);
	report("vif GetDevStatus ok", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x61);
	mock_reset();
	mock_reply_set(0x04, rep, 0x14, VIF_ERR, 0);
	paint_stack();
	rc = GetDevStatus(16, buf);
	report("vif GetDevStatus err", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x62);
	mock_reset();
	mock_reply_set(0x04, rep, 0x14, -1, EIO);
	paint_stack();
	rc = GetDevStatus(0, buf);
	report("vif GetDevStatus ioctl_-1", rc, buf, 0x14);

	/* 8. SetOutputPortAttr / GetOutputPortAttr (0x14) */
	fill_pattern(buf, 0x14, 0x48);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = SetOutputPortAttr(0, 0, buf);
	report("vif SetOutputPortAttr ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_PORTON, 0);
	paint_stack();
	rc = SetOutputPortAttr(0, 1, buf);
	report("vif SetOutputPortAttr err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = SetOutputPortAttr(0, 0, buf);
	report("vif SetOutputPortAttr ioctl_-1", rc, NULL, 0);

	fill_pattern(buf, 0x14, 0x63);
	fill_pattern(rep, 0x14, 0xb2);
	mock_reset();
	mock_reply_set(0x08, rep, 0x14, 0, 0);
	paint_stack();
	rc = GetOutputPortAttr(0, 1, buf);
	report("vif GetOutputPortAttr ok", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x64);
	mock_reset();
	mock_reply_set(0x08, rep, 0x14, VIF_BADPORT, 0);
	paint_stack();
	rc = GetOutputPortAttr(0, 2, buf);
	report("vif GetOutputPortAttr err", rc, buf, 0x14);

	fill_pattern(buf, 0x14, 0x65);
	mock_reset();
	mock_reply_set(0x08, rep, 0x14, -1, EIO);
	paint_stack();
	rc = GetOutputPortAttr(0, 0, buf);
	report("vif GetOutputPortAttr ioctl_-1", rc, buf, 0x14);

	/* 9. EnableOutputPort / DisableOutputPort */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = EnableOutputPort(0, 0);
	report("vif EnableOutputPort ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0x80, 0);
	paint_stack();
	rc = EnableOutputPort(0, 1);
	report("vif EnableOutputPort err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = EnableOutputPort(0, 0);
	report("vif EnableOutputPort ioctl_-1", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = DisableOutputPort(0, 0);
	report("vif DisableOutputPort ok", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, VIF_DEVOFF, 0);
	paint_stack();
	rc = DisableOutputPort(0, 1);
	report("vif DisableOutputPort err", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, -1, EIO);
	paint_stack();
	rc = DisableOutputPort(0, 0);
	report("vif DisableOutputPort ioctl_-1", rc, NULL, 0);

	/* 10. Query (0x1c) */
	fill_pattern(buf, 0x1c, 0x66);
	fill_pattern(rep, 0x1c, 0xc2);
	mock_reset();
	mock_reply_set(0x08, rep, 0x1c, 0, 0);
	paint_stack();
	rc = Query(0, 0, buf);
	report("vif Query ok", rc, buf, 0x1c);

	fill_pattern(buf, 0x1c, 0x67);
	mock_reset();
	mock_reply_set(0x08, rep, 0x1c, VIF_BADPORT, 0);
	paint_stack();
	rc = Query(0, 2, buf);
	report("vif Query err", rc, buf, 0x1c);

	fill_pattern(buf, 0x1c, 0x68);
	mock_reset();
	mock_reply_set(0x08, rep, 0x1c, -1, EIO);
	paint_stack();
	rc = Query(0, 0, buf);
	report("vif Query ioctl_-1", rc, buf, 0x1c);

	/* 11. Tear down refcount 2 -> 1 -> 0 */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = DestroyDevGroup(1);
	report("vif DestroyDevGroup count_2_to_1", rc, NULL, 0);

	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup count_1_to_0", rc, NULL, 0);

	/* 12. u16 underflow (0 -> 0xffff -> 0) and close failure */
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup underflow", rc, NULL, 0);

	fill_pattern(buf, 0x1c, 0x24);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	paint_stack();
	rc = CreateDevGroup(0, buf);
	report("vif CreateDevGroup wrap_to_0", rc, NULL, 0);

	mock_reset();
	mock_close_rc = -1;
	mock_reply_set(0, NULL, 0, VIF_ERR, 0);
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup close_fail", rc, NULL, 0);

	mock_reset();
	mock_close_rc = 0;
	mock_reply_set(0, NULL, 0, VIF_ERR, 0);
	paint_stack();
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup cleanup_close", rc, NULL, 0);
}

/* ---- the cases of ours alone, and the fork the vendor's survives ---- */

static void test_ours_only(void *hs, void *hv)
{
	uint8_t buf[0x60], b1 = 0, b2 = 0;
	uint32_t u32v = 0;
	int32_t rc;

#define NULL_CALL(tag, call) do { mock_reset(); mock_reply_set(0, NULL, 0, 0, 0); rc = (call); report(tag, rc, NULL, 0); } while (0)
	fn_u32_ptr GetPadInfo = sym(hs, "MI_SNR_GetPadInfo");
	fn_u32_u32_ptr GetPlaneInfo = sym(hs, "MI_SNR_GetPlaneInfo");
	fn_u32_pu32 GetFps = sym(hs, "MI_SNR_GetFps");
	fn_u32_u32_ptr GetAnadec = sym(hs, "MI_SNR_GetAnadecSrcAttr");
	fn_u32_u32_cptr SetAnadec = sym(hs, "MI_SNR_SetAnadecSrcAttr");
	fn_u32_pu32 QueryResCount = sym(hs, "MI_SNR_QueryResCount");
	fn_u32_u8_ptr GetRes = sym(hs, "MI_SNR_GetRes");
	fn_u32_pu8_ptr GetCurRes = sym(hs, "MI_SNR_GetCurRes");
	fn_u32_pu8_pu8 GetOrien = sym(hs, "MI_SNR_GetOrien");
	fn_u32_pu8 GetPlaneMode = sym(hs, "MI_SNR_GetPlaneMode");
	fn_void SnrInit = sym(hs, "MI_SNR_InitDev");
	fn_void SnrDeInit = sym(hs, "MI_SNR_DeInitDev");

	memset(g_mi_fd_table, 0xff, sizeof(g_mi_fd_table));
	g_last_fd_index = -1;
	mock_fail_open = 0;
	mock_close_rc = 0;
	NULL_CALL("snr GetPadInfo null", GetPadInfo(0, NULL));
	NULL_CALL("snr GetPlaneInfo null", GetPlaneInfo(0, 0, NULL));
	NULL_CALL("snr GetFps null", GetFps(0, NULL));
	NULL_CALL("snr GetAnadecSrcAttr null", GetAnadec(0, 0, NULL));
	NULL_CALL("snr SetAnadecSrcAttr null", SetAnadec(0, 0, NULL));
	NULL_CALL("snr QueryResCount null", QueryResCount(0, NULL));
	NULL_CALL("snr GetRes null", GetRes(0, 0, NULL));
	NULL_CALL("snr GetCurRes null idx", GetCurRes(0, NULL, buf));
	NULL_CALL("snr GetCurRes null res", GetCurRes(0, &b1, NULL));
	NULL_CALL("snr GetOrien null mirror", GetOrien(0, NULL, &b2));
	NULL_CALL("snr GetOrien null flip", GetOrien(0, &b1, NULL));
	NULL_CALL("snr GetPlaneMode null", GetPlaneMode(0, NULL));

	/* the table full: the call that needs a descriptor answers, the vendor's ends the process */
	memset(g_mi_fd_table, 0xff, sizeof(g_mi_fd_table));
	for (int i = 0; i < 36; i++)
		g_mi_fd_table[i] = 10 + i;
	g_last_fd_index = 35;
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	rc = SnrInit();
	report("snr InitDev table_full", rc, NULL, 0);
	mock_reset();
	rc = SnrDeInit();
	report("snr DeInitDev table_full", rc, NULL, 0);

	/* a descriptor closed below the top leaves the table, and the top follows the last slot in use: libmi_sensor under
	 * libmi_vif, the sensor closed first, then the vif */
	fn_u32_cptr CreateGroup = sym(hv, "MI_VIF_CreateDevGroup");
	fn_u32 DestroyGroup = sym(hv, "MI_VIF_DestroyDevGroup");
	fn_u32 EnableDev = sym(hv, "MI_VIF_EnableDev");

	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	fill_pattern(buf, 0x1c, 0x40);
	CreateGroup(0, buf);
	for (int i = 0; i < 4 && !mock_closes; i++)
		DestroyGroup(0); /* the vif library's descriptor closed: it opens afresh below */
	memset(g_mi_fd_table, 0xff, sizeof(g_mi_fd_table));
	g_mi_fd_table[0] = 5;
	g_last_fd_index = 0;
	mock_reset();
	rc = SnrInit();
	report("snr InitDev above 5", rc, NULL, 0);
	mock_reset();
	rc = EnableDev(0);
	report("vif EnableDev above the sensor", rc, NULL, 0);
	table("snr table, two open");
	mock_reset();
	rc = SnrDeInit();
	report("snr DeInitDev below top", rc, NULL, 0);
	table("snr table, the sensor closed");
	mock_reset();
	CreateGroup(0, buf);
	rc = DestroyGroup(0);
	report("vif DestroyDevGroup closes last", rc, NULL, 0);
	table("snr table, the vif closed");
	(void)u32v;

	fn_u32_cptr CreateDevGroup = sym(hv, "MI_VIF_CreateDevGroup");
	fn_u32_cptr_cptr CreateDevGroupExt = sym(hv, "MI_VIF_CreateDevGroupExt");
	fn_u32_ptr GetDevGroupAttr = sym(hv, "MI_VIF_GetDevGroupAttr");
	fn_u32_cptr SetDevAttr = sym(hv, "MI_VIF_SetDevAttr");
	fn_u32_ptr GetDevAttr = sym(hv, "MI_VIF_GetDevAttr");
	fn_u32_ptr GetDevStatus = sym(hv, "MI_VIF_GetDevStatus");
	fn_u32_u32_cptr SetOutputPortAttr = sym(hv, "MI_VIF_SetOutputPortAttr");
	fn_u32_u32_ptr GetOutputPortAttr = sym(hv, "MI_VIF_GetOutputPortAttr");
	fn_u32_u32_ptr Query = sym(hv, "MI_VIF_Query");

	NULL_CALL("vif CreateDevGroup null", CreateDevGroup(0, NULL));
	NULL_CALL("vif CreateDevGroupExt null attr", CreateDevGroupExt(0, NULL, buf));
	NULL_CALL("vif CreateDevGroupExt null ext", CreateDevGroupExt(0, buf, NULL));
	NULL_CALL("vif GetDevGroupAttr null", GetDevGroupAttr(0, NULL));
	NULL_CALL("vif SetDevAttr null", SetDevAttr(0, NULL));
	NULL_CALL("vif GetDevAttr null", GetDevAttr(0, NULL));
	NULL_CALL("vif GetDevStatus null", GetDevStatus(0, NULL));
	NULL_CALL("vif SetOutputPortAttr null", SetOutputPortAttr(0, 0, NULL));
	NULL_CALL("vif GetOutputPortAttr null", GetOutputPortAttr(0, 0, NULL));
	NULL_CALL("vif Query null", Query(0, 0, NULL));
#undef NULL_CALL
}

/* A group made here is not the child's: after fork() the child counts from 0 and opens its own descriptor. */
static void test_vif_fork(void *h)
{
	fn_u32_cptr CreateDevGroup = sym(h, "MI_VIF_CreateDevGroup");
	fn_u32 DestroyDevGroup = sym(h, "MI_VIF_DestroyDevGroup");
	uint8_t buf[0x1c];
	int32_t rc;
	pid_t pid;

	memset(g_mi_fd_table, 0xff, sizeof(g_mi_fd_table));
	g_last_fd_index = -1;
	mock_fail_open = 0;
	mock_close_rc = 0;
	fill_pattern(buf, sizeof(buf), 0x30);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	rc = CreateDevGroup(0, buf);
	report("vif CreateDevGroup before fork", rc, NULL, 0);
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		mock_reset();
		mock_reply_set(0, NULL, 0, 0, 0);
		rc = DestroyDevGroup(0);
		report("vif DestroyDevGroup in child", rc, NULL, 0);
		fflush(stdout);
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
	mock_reset();
	mock_reply_set(0, NULL, 0, 0, 0);
	rc = DestroyDevGroup(0);
	report("vif DestroyDevGroup after fork", rc, NULL, 0);
}

int main(int argc, char **argv)
{
	void *h_snr, *h_vif;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 3) {
		fprintf(stderr, "usage: %s <libmi_sensor.so> <libmi_vif.so>\n", argv[0]);
		return 2;
	}
	h_snr = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!h_snr) {
		fprintf(stderr, "dlopen %s: %s\n", argv[1], dlerror());
		return 2;
	}
	h_vif = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
	if (!h_vif) {
		fprintf(stderr, "dlopen %s: %s\n", argv[2], dlerror());
		return 2;
	}
	test_sensor(h_snr);
	test_vif_fork(h_vif);
	test_vif(h_vif);
	if (argc > 3 && !strcmp(argv[3], "ours"))
		test_ours_only(h_snr, h_vif);
	dlclose(h_vif);
	dlclose(h_snr);
	return 0;
}
