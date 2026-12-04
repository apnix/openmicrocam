/* SPDX-License-Identifier: MIT-0 */
/*
 * mi_dev.h: the part every MI user library has in common — its /dev/mi_<module> descriptor and the call through it.
 * Header only: each library compiles its own copy; the descriptor table they share is libmi_sys's (g_mi_fd_table).
 * The interface it keeps: docs/firmware/components/mi-user-abi.md §2 (the descriptor), §3.1 (the call), §4.1 (the answer).
 *
 *   static struct mi_dev dev = MI_DEV("venc");
 *   int fd = mi_dev_fd(&dev);                            the descriptor, opened at the first use and again after fork()
 *   int rc = mi_dev_call(&dev, __func__, cmd, &payload); −1 when ioctl() fails, else the kernel's MI answer
 *   int rc = mi_dev_close(&dev);                         0 when closed, −1 when not open in this process or close() fails
 *
 * A library's descriptor is kept above every MI descriptor opened before it, and recorded in the table; a close takes
 * it off the table whatever the order of the closes (the vendor's left the slot of a descriptor closed out of order),
 * and the table's top follows the last slot in use. A table that is full, or a descriptor that cannot be moved above
 * the top, fails the open: the call that needed it answers −1 (the vendor's ended the process). The table's lock is a
 * CamOs semaphore that MI_SYS_Init makes: before that, CamOsTsemDown only complains and the open is not locked.
 */
#ifndef MI_DEV_H
#define MI_DEV_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#define MI_FD_SLOTS 36

/* libmi_sys's data */
extern int g_mi_fd_table[MI_FD_SLOTS];
extern int g_last_fd_index;
extern uint32_t g_mi_fd_semalock[5]; /* a CamOsTsem_t: its mark word and the sem_t */

/* libcam_os_wrapper's */
void CamOsTsemDown(void *sem);
void CamOsTsemUp(void *sem);

struct mi_dev {
	const char *path;
	int fd;
	pid_t pid;
};
#define MI_DEV(module) { "/dev/mi_" module, -1, 0 }

/* A new descriptor placed above the last one recorded, then recorded; −1, the descriptor closed, when the table is full
 * or the move fails. */
static inline int mi_dev_record(int fd)
{
	int top = g_last_fd_index;

	if (top >= 0 && fd < g_mi_fd_table[top]) {
		int above = fcntl(fd, F_DUPFD, g_mi_fd_table[top]);

		close(fd);
		fd = above < 0 ? -1 : above;
	}
	if (fd <= 0 || top >= MI_FD_SLOTS - 1) {
		printf("mi: cannot record fd %d in the MI fd table (last slot %d)\n", fd, top);
		if (fd > 0)
			close(fd);
		errno = EMFILE;
		return -1;
	}
	g_mi_fd_table[++g_last_fd_index] = fd;
	return fd;
}

static inline int mi_dev_fd(struct mi_dev *d)
{
	if (d->fd == -1 || d->pid != getpid()) {
		CamOsTsemDown(g_mi_fd_semalock);
		d->fd = open(d->path, O_RDWR);
		if (d->fd > 0)
			d->fd = mi_dev_record(d->fd);
		d->pid = getpid();
		fcntl(d->fd, F_SETFD, fcntl(d->fd, F_GETFD) | FD_CLOEXEC);
		CamOsTsemUp(g_mi_fd_semalock);
	}
	if (d->fd < 0)
		printf("mi: cannot open %s: %s\n", d->path, strerror(errno));
	return d->fd;
}

/* The MI call: the payload's length and address in the 16-byte block the kernel reads first; the address goes as the
 * 32-bit pointer sign-extended, the way the kernel side was built to take it. */
static inline int mi_dev_call(struct mi_dev *d, const char *fn, unsigned long cmd, void *payload)
{
	struct {
		uint32_t len;
		uint32_t pad;
		uint64_t ptr;
	} w = { _IOC_SIZE(cmd), 0, (uint64_t)(int64_t)(intptr_t)payload };
	int rc = ioctl(mi_dev_fd(d), cmd, &w);

	if (rc == -1)
		printf("[%s] ioctl 0x%08lx: %s\n", fn, cmd, strerror(errno));
	return rc;
}

static inline int mi_dev_close(struct mi_dev *d)
{
	int rc = -1;

	CamOsTsemDown(g_mi_fd_semalock);
	if (d->fd < 0 || d->pid != getpid()) {
		printf("mi: %s is not open in this process\n", d->path);
	} else if ((rc = close(d->fd)) != 0) {
		printf("mi: cannot close %s: %s\n", d->path, strerror(errno));
	} else {
		for (int i = g_last_fd_index; i >= 0; i--) {
			if (g_mi_fd_table[i] == d->fd) {
				g_mi_fd_table[i] = -1;
				break;
			}
		}
		while (g_last_fd_index >= 0 && g_mi_fd_table[g_last_fd_index] == -1)
			g_last_fd_index--;
		d->fd = -1;
	}
	CamOsTsemUp(g_mi_fd_semalock);
	return rc;
}

#endif
