/* SPDX-License-Identifier: MIT-0 */
/*
 * ldclibcalls: every export of a libmi_ldc.so called against a stand-in for /dev/mi_ldc, for ldclibcompare.py.
 * The device's open, close, fcntl and ioctl are answered here and recorded, with the MI support symbols the library
 * imports (the descriptor table and its lock, the MI debug level); each call prints one line: its answer, the
 * ioctl's command, the wrapper's length, the payload it sent, what it gave back, opens and closes.
 * usage: ldclibcalls <libmi_ldc.so>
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

int g_mi_fd_table[36];
int g_last_fd_index = -1;
uint32_t g_mi_fd_semalock[5];
static int level;

void CamOsTsemDown(void *sem) { (void)sem; }
void CamOsTsemUp(void *sem) { (void)sem; }
int _MI_PRINT_GetDebugLevel(const char *module) { (void)module; return level; }

#define FD 101
static int (*real_ioctl)(int, unsigned long, ...);
static int (*real_close)(int);
static int (*real_open)(const char *, int, ...);
static int (*real_fcntl)(int, int, ...);
static int open_fail, close_rc, rc_next, err_next, opens, closes;
static unsigned long cmd_seen;
static uint32_t len_seen;
static uint8_t sent[0x100], reply[0x100];
static uint32_t reply_len;

int open(const char *path, int flags, ...)
{
	if (strcmp(path, "/dev/mi_ldc"))
		return real_open(path, flags, 0);
	opens++;
	return open_fail ? (errno = ENOENT, -1) : FD;
}

int close(int fd)
{
	if (fd < FD || fd > FD + 40)
		return real_close(fd);
	closes++;
	return close_rc;
}

int fcntl(int fd, int cmd, ...)
{
	va_list ap;
	long arg;

	va_start(ap, cmd);
	arg = va_arg(ap, long);
	va_end(ap);
	if (fd < FD || fd > FD + 40)
		return real_fcntl(fd, cmd, arg);
	return cmd == F_DUPFD ? (int)arg + 1 : 0;
}

int ioctl(int fd, unsigned long cmd, ...)
{
	struct { uint32_t len, pad; uint64_t ptr; } *w;
	va_list ap;
	void *arg;

	va_start(ap, cmd);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (fd < FD || fd > FD + 40)
		return real_ioctl(fd, cmd, arg);
	cmd_seen = cmd;
	w = arg;
	len_seen = w->len;
	memset(sent, 0, sizeof(sent));
	memcpy(sent, (void *)(uintptr_t)w->ptr, w->len < sizeof(sent) ? w->len : sizeof(sent));
	if (reply_len)
		memcpy((void *)(uintptr_t)w->ptr, reply, reply_len < w->len ? reply_len : w->len);
	if (rc_next == -1)
		errno = err_next;
	return rc_next;
}

typedef int32_t (*f_dev)(uint32_t, void *);
typedef int32_t (*f_d)(uint32_t);
typedef int32_t (*f_chn)(uint32_t, uint32_t);
typedef int32_t (*f_ptr)(uint32_t, uint32_t, void *);

static void *lib;

static void *sym(const char *n)
{
	void *f = dlsym(lib, n);

	if (!f) {
		printf("missing %s\n", n);
		exit(1);
	}
	return f;
}

static void hex(const char *tag, const uint8_t *b, uint32_t n)
{
	uint32_t i;

	printf(" %s=", tag);
	for (i = 0; i < n; i++)
		printf("%02x", b[i]);
}

static void line(const char *name, int32_t rc, const uint8_t *out, uint32_t outn)
{
	fflush(stdout);
	printf("%s: rc=%d cmd=%08lx len=%u opens=%d closes=%d top=%d", name, rc, cmd_seen, len_seen, opens, closes,
	       g_last_fd_index);
	hex("sent", sent, len_seen < sizeof(sent) ? len_seen : sizeof(sent));
	if (out)
		hex("out", out, outn);
	printf("\n");
	fflush(stdout);
	cmd_seen = 0;
	len_seen = 0;
}

static void answer(int rc, int err, const uint8_t *data, uint32_t n)
{
	rc_next = rc;
	err_next = err;
	reply_len = n;
	if (n)
		memcpy(reply, data, n);
}

int main(int argc, char **argv)
{
	static const int rcs[] = { 0, (int)0xA0172003, -1 };
	uint8_t attr[0x54], param[0x48], port[8], lut[0xa0], out[0x60], rep[0x60];
	char name[64];
	unsigned i, k;

	real_ioctl = dlsym(RTLD_NEXT, "ioctl");
	real_close = dlsym(RTLD_NEXT, "close");
	real_open = dlsym(RTLD_NEXT, "open");
	real_fcntl = dlsym(RTLD_NEXT, "fcntl");
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2 || !(lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL))) {
		printf("cannot load %s\n", argc > 1 ? argv[1] : "?");
		return 1;
	}
	for (i = 0; i < sizeof(attr); i++)
		attr[i] = (uint8_t)(i * 7 + 1);
	for (i = 0; i < sizeof(param); i++)
		param[i] = (uint8_t)(i * 5 + 3);
	for (i = 0; i < sizeof(lut); i++)
		lut[i] = (uint8_t)(i * 3 + 9);
	for (i = 0; i < sizeof(rep); i++)
		rep[i] = (uint8_t)(0xa0 + i);
	memcpy(port, "\x80\x07\x38\x04\x0b\0\0\0", 8);

	/* devices: created and destroyed, the counter and the close it ends in */
	for (k = 0; k < 3; k++) {
		answer(rcs[k], EINVAL, NULL, 0);
		snprintf(name, sizeof(name), "CreateDevice rc%d", k);
		line(name, ((f_dev)sym("MI_LDC_CreateDevice"))(k, attr), NULL, 0);
	}
	answer(0, 0, NULL, 0);
	line("CreateDevice again", ((f_dev)sym("MI_LDC_CreateDevice"))(0, NULL), NULL, 0);
	for (k = 0; k < 3; k++) {
		answer(rcs[k], EPERM, NULL, 0);
		snprintf(name, sizeof(name), "DestroyDevice rc%d", k);
		line(name, ((f_d)sym("MI_LDC_DestroyDevice"))(k), NULL, 0);
	}
	answer(0, 0, NULL, 0);
	line("DestroyDevice not open", ((f_d)sym("MI_LDC_DestroyDevice"))(0), NULL, 0);
	/* the kernel refuses a destroy while no device is counted and the descriptor is open (a channel call opened
	 * it): the close follows, the answer differs (decided) */
	for (k = 1; k < 3; k++) {
		answer(0, 0, NULL, 0);
		line("StartChannel opens", ((f_chn)sym("MI_LDC_StartChannel"))(0, 0), NULL, 0);
		answer(rcs[k], EPERM, NULL, 0);
		snprintf(name, sizeof(name), "DestroyDevice none left rc%d", k);
		line(name, ((f_d)sym("MI_LDC_DestroyDevice"))(0), NULL, 0);
	}
	answer(0, 0, NULL, 0);
	close_rc = -1;
	answer(0, 0, NULL, 0);
	line("CreateDevice reopen", ((f_dev)sym("MI_LDC_CreateDevice"))(0, NULL), NULL, 0);
	line("DestroyDevice close fails", ((f_d)sym("MI_LDC_DestroyDevice"))(0), NULL, 0);
	close_rc = 0;
	line("DestroyDevice close ok", ((f_d)sym("MI_LDC_DestroyDevice"))(0), NULL, 0);

	/* the channel calls, each over success, an MI error and a failed ioctl, at two debug levels */
	for (k = 0; k < 3; k++) {
		level = k == 1 ? 5 : 0;
		answer(rcs[k], EIO, NULL, 0);
		snprintf(name, sizeof(name), "CreateChannel rc%d", k);
		line(name, ((f_ptr)sym("MI_LDC_CreateChannel"))(0, 3, attr), NULL, 0);
		snprintf(name, sizeof(name), "DestroyChannel rc%d", k);
		line(name, ((f_chn)sym("MI_LDC_DestroyChannel"))(0, 3), NULL, 0);
		level = 5;
		snprintf(name, sizeof(name), "DestroyChannel level5 rc%d", k);
		line(name, ((f_chn)sym("MI_LDC_DestroyChannel"))(0, 4), NULL, 0);
		level = 0;
		snprintf(name, sizeof(name), "StartChannel rc%d", k);
		line(name, ((f_chn)sym("MI_LDC_StartChannel"))(0, 5), NULL, 0);
		snprintf(name, sizeof(name), "StopChannel rc%d", k);
		line(name, ((f_chn)sym("MI_LDC_StopChannel"))(0, 6), NULL, 0);
		snprintf(name, sizeof(name), "SetOutputPortAttr rc%d", k);
		line(name, ((f_ptr)sym("MI_LDC_SetOutputPortAttr"))(0, 7, port), NULL, 0);
		snprintf(name, sizeof(name), "SetChnParam rc%d", k);
		line(name, ((f_ptr)sym("MI_LDC_SetChnParam"))(0, 8, param), NULL, 0);
		snprintf(name, sizeof(name), "DoLutDirectTask rc%d", k);
		line(name, ((f_ptr)sym("MI_LDC_DoLutDirectTask"))(0, 9, lut), NULL, 0);
		answer(rcs[k], EIO, rep, 0x5c);
		memset(out, 0x55, sizeof(out));
		snprintf(name, sizeof(name), "GetOutputPortAttr rc%d", k);
		line(name, ((f_ptr)sym("MI_LDC_GetOutputPortAttr"))(0, 10, out), out, 0x10);
		memset(out, 0x55, sizeof(out));
		snprintf(name, sizeof(name), "GetChnParam rc%d", k);
		line(name, ((f_ptr)sym("MI_LDC_GetChnParam"))(0, 11, out), out, 0x50);
	}
	return 0;
}
