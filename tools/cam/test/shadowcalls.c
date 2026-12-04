/* SPDX-License-Identifier: MIT-0 */
/*
 * shadowcalls: the calls of /dev/mi_shadow through the vendor's libmi_shadow, for vdispcompare.py — registration,
 * channel and port switches, the events of a bind, of the procfs view, help and commands as the callbacks see them,
 * and RAW buffers moved from one shadow device's output to another's input (the consumer in a child process: one
 * registration with callbacks a process). One line a call: «<name>: rc=<answer> …».
 * usage (through ctester.sh, LDLIBS=-lmi_shadow): shadowcalls
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include "mi.h"

typedef struct { uint32_t mod, dev, chn, port; } cport;
typedef int (*bind_cb)(cport *self, cport *peer, void *usr);
typedef int (*dump_cb)(uint32_t h, uint32_t zero, void *usr);
typedef int (*cmd_cb)(uint32_t h, uint32_t zero, uint8_t argc, char **argv, void *usr);
typedef struct {
	uint32_t mod, dev, in_ports, out_ports, chns;
	bind_cb bind[4];
	dump_cb dump[5];
	cmd_cb cmd[7];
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
int MI_SHADOW_InitDev(void *p);
int MI_SHADOW_DeInitDev(void);

#define MOD_VDF 1
#define SIZE 4096
static char dump[0x8000];
static volatile int binds, bogus, cmds;
static cport seen_self, seen_peer;
static uint32_t me;

static void line(const char *name, int rc)
{
	printf("%s: rc=%08x\n", name, (unsigned)rc);
}

static int on_bind(cport *self, cport *peer, void *usr)
{
	if (!self->mod && !peer->mod) {
		bogus++;	/* the vendor's library: a second without an event comes as event 0 */
		return 0;
	}
	seen_self = *self;
	seen_peer = *peer;
	binds++;
	return 0;
}

static int on_dump_dev(uint32_t h, uint32_t zero, void *usr)
{
	snprintf(usr, 0x8000, "shadow dev %u: dumped\nsecond line\n", me);
	return 0;
}

static int on_help(uint32_t h, uint32_t zero, void *usr)
{
	snprintf(usr, 0x8000, "help line one\nhelp line two\n");
	return 0;
}

static int on_cmd(uint32_t h, uint32_t zero, uint8_t argc, char **argv, void *usr)
{
	printf("command event: rc=00000000 argc=%u", argc);
	for (int i = 0; i < argc && i < 8; i++)
		printf(" «%s»", argv[i]);
	printf("\n");
	cmds++;
	return 7;
}

static void proc_cat(const char *tag, const char *file)
{
	char buf[512];
	FILE *f = fopen(file, "r");
	int n = 0;

	if (!f) {
		printf("%s: rc=ffffffff no %s\n", tag, file);
		return;
	}
	while (fgets(buf, sizeof buf, f))
		if (strstr(buf, "dumped") || strstr(buf, "second line")) {
			buf[strcspn(buf, "\n")] = 0;
			printf("%s line %d: rc=00000000 %s\n", tag, n++, buf);
		}
	fclose(f);
	printf("%s: rc=00000000 %d lines\n", tag, n);
}

static void proc_cmd(const char *file, const char *cmd)
{
	FILE *f = fopen(file, "w");

	if (f) {
		fprintf(f, "%s\n", cmd);
		fclose(f);
	}
	printf("proc cmd «%s»: rc=%08x\n", cmd, f ? 0 : -1);
}

static void raw_conf(uint8_t *conf, uint32_t kind, uint32_t size)
{
	memset(conf, 0, 0x78);
	*(uint32_t *)conf = kind;
	*(uint32_t *)(conf + 0x18) = size;
	if (kind == 1) {	/* a frame: 64 × 64 NV12 */
		*(uint16_t *)(conf + 0x18) = 64;
		*(uint16_t *)(conf + 0x1a) = 64;
		*(uint32_t *)(conf + 0x20) = 11;
	}
}

/*
 * UnRegisterDev straight to the module (ioctl 1, the handle): the vendor's library frees its own record a second time
 * on a second call and aborts before the kernel sees it. The fd stays open: any close takes every device down.
 */
static int unregister_raw(uint32_t h)
{
	struct { uint32_t len, pad; uint64_t ptr; } w = { 4, 0, (uint64_t)(int64_t)(intptr_t)&h };
	int fd = open("/dev/mi_shadow", O_RDWR);

	return fd < 0 ? -1 : ioctl(fd, _IOC(_IOC_WRITE, 'i', 1, 4), &w);
}

/* the consumer: device VDF 1, one channel, takes one buffer from its input and reports it */
static int consumer(int ready_fd, int go_fd)
{
	char c;
	params p = { MOD_VDF, 1, 1, 1, 1 };
	uint8_t info[0x108];
	uint32_t h = 0, buf = 0;
	int rc = -1, i;

	p.bind[0] = p.bind[2] = on_bind;
	me = 1;
	MI_SHADOW_InitDev(NULL);
	line("consumer register", MI_SHADOW_RegisterDev(&p, &h));
	line("consumer enable chn", MI_SHADOW_EnableChannel(h, 0));
	line("consumer enable input", MI_SHADOW_EnableInputPort(h, 0, 0));
	line("consumer first get input", MI_SHADOW_GetInputPortBuf(h, 0, 0, info, &buf));
	if (write(ready_fd, "r", 1) != 1)
		return 1;
	for (i = 0; i < 300 && rc; i++) {
		MI_SHADOW_WaitOnInputTaskAvailable(h, 20);
		rc = MI_SHADOW_GetInputPortBuf(h, 0, 0, info, &buf);
	}
	if (!rc) {
		uint8_t *va = (uint8_t *)*(uintptr_t *)(info + 0x20);

		printf("consumer got: rc=00000000 kind=%u size=%u handle-range=%s first=%02x last=%02x\n",
		       *(uint32_t *)(info + 0x10), *(uint32_t *)(info + 0x30), buf >= 0x40 && buf < 0x400 ? "input" : "?",
		       va ? va[0] : 0, va ? va[SIZE - 1] : 0);
		line("consumer finish", MI_SHADOW_FinishBuf(h, buf));
	} else {
		line("consumer got", rc);
	}
	printf("consumer bind events: rc=00000000 %d self %u/%u/%u/%u peer %u/%u/%u/%u\n", binds, seen_self.mod,
	       seen_self.dev, seen_self.chn, seen_self.port, seen_peer.mod, seen_peer.dev, seen_peer.chn, seen_peer.port);
	if (write(ready_fd, "g", 1) != 1 || read(go_fd, &c, 1) != 1)
		return 1;
	line("consumer disable input", MI_SHADOW_DisableInputPort(h, 0, 0));
	line("consumer disable chn", MI_SHADOW_DisableChannel(h, 0));
	line("consumer unregister", MI_SHADOW_UnRegisterDev(h));
	return 0;
}

int main(void)
{
	params p = { MOD_VDF, 0, 1, 1, 2 };
	uint8_t info[0x108], conf[0x78], ext[8] = { 16, 0, 16, 0, 16, 0, 0, 0 }, blocked = 9;
	uint32_t h = 0, h2 = 0, buf = 0;
	int rc, i, pipefd[2], gofd[2];
	const char *proc = "/proc/mi_modules/mi_shadow/mi_vdf0";
	MI_SYS_ChnPort_t src = { MOD_VDF, 0, 0, 0 }, dst = { MOD_VDF, 1, 0, 0 };

	setvbuf(stdout, NULL, _IOLBF, 0);
	line("sys init", MI_SYS_Init(0));
	line("init dev", MI_SHADOW_InitDev(NULL));
	line("register null", MI_SHADOW_RegisterDev(NULL, &h));
	p.bind[0] = p.bind[1] = p.bind[2] = p.bind[3] = on_bind;
	p.dump[0] = on_dump_dev;
	p.dump[4] = on_help;
	for (i = 0; i < 7; i++)
		p.cmd[i] = on_cmd;
	p.dump_usr = dump;
	me = 0;
	line("register vdf 0", MI_SHADOW_RegisterDev(&p, &h));
	line("enable chn 0", MI_SHADOW_EnableChannel(h, 0));
	/* the stock module hands mi_sys a channel beyond the device's unchecked: a BUG in the kernel, the caller stuck */
	if (getenv("OURS"))
		line("enable chn 5 beyond the device", MI_SHADOW_EnableChannel(h, 5));
	line("enable output", MI_SHADOW_EnableOutputPort(h, 0, 0));
	line("enable input", MI_SHADOW_EnableInputPort(h, 0, 0));
	line("input ext conf", MI_SHADOW_SetInputPortBufExtConf(h, 0, 0, ext));
	line("output ext conf", MI_SHADOW_SetOutputPortBufExtConf(h, 0, 0, ext));
	line("input ext conf null", MI_SHADOW_SetInputPortBufExtConf(h, 0, 0, NULL));
	line("wait input 20 ms", MI_SHADOW_WaitOnInputTaskAvailable(h, 20));
	/* the stock module's error path for a channel not enabled unlocks a mutex it never took */
	if (getenv("OURS")) {
		memset(info, 0, sizeof info);
		rc = MI_SHADOW_GetInputPortBuf(h, 1, 0, info, &buf);
		printf("get input chn 1 off: rc=%08x fill=%02x\n", (unsigned)rc, info[0]);
	}
	line("get input null", MI_SHADOW_GetInputPortBuf(h, 0, 0, NULL, &buf));
	line("get input", MI_SHADOW_GetInputPortBuf(h, 0, 0, info, &buf));
	line("get input again", MI_SHADOW_GetInputPortBuf(h, 0, 0, info, &buf));
	line("get output null conf", MI_SHADOW_GetOutputPortBuf(h, 0, 0, NULL, &blocked, info, &buf));
	line("finish unknown", MI_SHADOW_FinishBuf(h, 0x41));
	line("rewind unknown", MI_SHADOW_RewindBuf(h, 0x401));
	line("disable input", MI_SHADOW_DisableInputPort(h, 0, 0));
	line("disable chn 1 never on", MI_SHADOW_DisableChannel(h, 1));

	/* the procfs view, help and commands become the callbacks' */
	proc_cat("proc view", proc);
	proc_cmd(proc, "log_level 3");
	proc_cmd(proc, "en_chn 1 0");
	proc_cmd(proc, "dump_image 0 /tmp 1");
	proc_cmd(proc, "trace 7 1");
	proc_cmd(proc, "help");
	printf("commands seen: rc=00000000 %d\n", cmds);

	/* a bind to the consumer, RAW buffers from our output to its input */
	if (pipe(pipefd) || pipe(gofd))
		return 1;
	pid_t child = fork();
	if (!child) {
		close(pipefd[0]);
		close(gofd[1]);
		_exit(consumer(pipefd[1], gofd[0]));
	}
	close(pipefd[1]);
	close(gofd[0]);
	char c;
	if (read(pipefd[0], &c, 1) != 1)
		return 1;
	line("bind vdf 0 to vdf 1", MI_SYS_BindChnPort2(0, &src, &dst, 30, 30, E_MI_SYS_BIND_TYPE_FRAME_BASE, 0));
	/* on stock, a slow child open lets an idle timeout leave bResultEvent set, so Bind returns before on_bind runs */
	for (i = 0; i < 20 && binds < 1; i++)
		usleep(10000);
	printf("producer bind events: rc=00000000 %d self %u/%u/%u/%u peer %u/%u/%u/%u\n", binds, seen_self.mod,
	       seen_self.dev, seen_self.chn, seen_self.port, seen_peer.mod, seen_peer.dev, seen_peer.chn, seen_peer.port);
	raw_conf(conf, 1, 0);
	for (i = 0, rc = -1; i < 20 && rc; i++) {
		rc = MI_SHADOW_GetOutputPortBuf(h, 0, 0, conf, &blocked, info, &buf);
		usleep(10000);
	}
	printf("get output frame conf, 20 tries: rc=%08x fill=%02x\n", (unsigned)rc, info[0]);
	if (!rc)
		MI_SHADOW_RewindBuf(h, buf);
	raw_conf(conf, 0, SIZE);
	for (i = 0, rc = -1; i < 100 && rc; i++) {
		rc = MI_SHADOW_GetOutputPortBuf(h, 0, 0, conf, &blocked, info, &buf);
		if (rc)
			usleep(10000);
	}
	if (!rc) {
		uint8_t *va = (uint8_t *)*(uintptr_t *)(info + 0x20);

		printf("get output raw: rc=00000000 kind=%u size=%u blocked=%u handle-range=%s\n", *(uint32_t *)(info + 0x10),
		       *(uint32_t *)(info + 0x30), blocked, buf >= 0x400 && buf < 0x800 ? "output" : "?");
		if (va) {
			memset(va, 0x5a, SIZE);
			va[SIZE - 1] = 0xa5;
		}
		line("finish output", MI_SHADOW_FinishBuf(h, buf));
		line("finish output again", MI_SHADOW_FinishBuf(h, buf));
	} else {
		line("get output raw", rc);
	}
	/* the consumer has its buffer: our side goes first, while its device is there (any process's close takes
	 * every shadow device down, and the stock module oopses on a handle already gone) */
	if (read(pipefd[0], &c, 1) != 1)
		return 1;
	line("unbind vdf 0 from vdf 1", MI_SYS_UnBindChnPort(0, &src, &dst));
	for (i = 0; i < 20 && binds < 2; i++)
		usleep(10000);
	printf("unbind events: rc=00000000 %d\n", binds);
	sleep(2);
	printf("idle seconds came as events: rc=00000000 %s\n", bogus ? "yes" : "no");
	line("disable output", MI_SHADOW_DisableOutputPort(h, 0, 0));
	line("disable chn 0", MI_SHADOW_DisableChannel(h, 0));
	line("unregister", MI_SHADOW_UnRegisterDev(h));
	if (getenv("OURS"))
		line("unregister again", unregister_raw(h));
	if (write(gofd[1], "g", 1) != 1)
		return 1;
	int st = 0;
	waitpid(child, &st, 0);
	line("deinit dev", MI_SHADOW_DeInitDev());
	return 0;
}
