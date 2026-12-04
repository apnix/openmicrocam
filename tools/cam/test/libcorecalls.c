/* The MI core's user libraries — libmi_sys, libmi_rgn, libmi_common, libcam_os_wrapper — function by function, for
 * libcorecompare.py, which runs this once on the vendor's libraries and once on ours and compares the lines.
 *
 * The kernel is played by this program: it defines open, close and ioctl itself, so the libraries' /dev/mi_sys,
 * /dev/mi_rgn, /dev/mi_poll, /dev/msys and /dev/mem reach it, not the drivers — nothing on the camera is touched. Each
 * MI ioctl is logged with its command and the payload as sent; a command that reads answers with a payload filled with
 * a known pattern and the case's scripted result (0, an MI code, or −1). The OS parts run for real: threads, locks,
 * time, /proc and /sys reads.
 * One line a case: «<case>: rc=<answer> <what came back> said=<0|1: printed anything> io=<the ioctls>»; bytes a library
 * leaves unset in a payload, and values that differ by nature, are masked («..»).
 *
 * usage: libcorecalls vendor|ours     ours: the four libraries from /tmp (moved to /tmp/omc-libcore), the vendor's: /config/lib
 *   OMC_TMP=<dir> its scratch files' place (default /tmp); OMC_LIBCORE=1: the libraries are where the loader looks already
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;

/* ---- the libraries' functions, as their callers declare them ---------------------------------------------------- */

int MI_SYS_Init(u16), MI_SYS_Exit(u16);
int MI_SYS_BindChnPort(u16, void *, void *, u32, u32), MI_SYS_BindChnPort2(u16, void *, void *, u32, u32, u32, u32);
int MI_SYS_UnBindChnPort(u16, void *, void *), MI_SYS_GetBindbyDest(u16, void *, void *, u32 *);
int MI_SYS_GetVersion(u16, void *), MI_SYS_GetCurPts(u16, u64 *), MI_SYS_ReadUuid(u16, u64 *);
int MI_SYS_InitPtsBase(u16, u64), MI_SYS_SyncPts(u16, u64);
int MI_SYS_Mmap(u64, u32, void **, u8), MI_SYS_Munmap(void *, u32), MI_SYS_Va2Pa(void *, u64 *);
int MI_SYS_FlushInvCache(void *, u32), MI_SYS_MMA_Alloc(u16, const char *, u32, u64 *), MI_SYS_MMA_Free(u16, u64);
int MI_SYS_PrivateDevChnHeapAlloc(u16, u32, u32, s32, const char *, u32, u64 *, u8);
int MI_SYS_PrivateDevChnHeapFree(u16, u32, u32, s32, u64), MI_SYS_ConfigPrivateMMAPool(u16, void *);
int MI_SYS_SetChnMMAConf(u16, u32, u32, u32, const char *), MI_SYS_GetChnMMAConf(u16, u32, u32, u32, void *, u32);
int MI_SYS_SetReg(u16, u32, u16, u16), MI_SYS_GetReg(u16, u32, u16 *);
int MI_SYS_ChnInputPortGetBuf(void *, void *, void *, s32 *, s32), MI_SYS_ChnInputPortGetBufPa(void *, void *, void *, s32 *, s32);
int MI_SYS_ChnInputPortPutBuf(s32, void *, u8), MI_SYS_ChnInputPortPutBufPa(s32, void *, u8);
int MI_SYS_ChnOutputPortGetBuf(void *, void *, s32 *), MI_SYS_ChnOutputPortGetBufPa(void *, void *, s32 *);
int MI_SYS_ChnOutputPortPutBuf(s32), MI_SYS_ChnOutputPortPutBufPa(s32), MI_SYS_DupBuf(s32, s32 *);
int MI_SYS_ChnPortInjectBuf(s32, void *), MI_SYS_SetChnOutputPortDepth(u16, void *, u32, u32);
int MI_SYS_GetChnOutputPortDepth(u16, void *, u32 *, u32 *), MI_SYS_EnableChnOutputPortLowLatency(u16, void *, u8, u32);
int MI_SYS_GetFd(void *, s32 *), MI_SYS_CloseFd(s32);
int MI_SYS_ChnInputPortSetUserPicture(s32, void *, u32 *), MI_SYS_EnableUserPicture(s32), MI_SYS_DisableUserPicture(s32);
int MI_SYS_MemsetPa(u16, u64, u32, u32), MI_SYS_MemcpyPa(u16, u64, u64, u32);
int MI_SYS_BufFillPa(u16, void *, u32, void *), MI_SYS_BufBlitPa(u16, void *, void *, void *, void *);
int _MI_PRINT_GetDebugLevel(const char *);
extern int g_mi_fd_table[36], g_last_fd_index;

int MI_RGN_Init(u16, void *), MI_RGN_InitDev(u16, void *), MI_RGN_DeInit(u16), MI_RGN_DeInitDev(u16);
int MI_RGN_Create(u16, u32, void *), MI_RGN_Destroy(u16, u32), MI_RGN_GetAttr(u16, u32, void *);
int MI_RGN_SetBitMap(u16, u32, void *), MI_RGN_AttachToChn(u16, u32, void *, void *), MI_RGN_DetachFromChn(u16, u32, void *);
int MI_RGN_SetDisplayAttr(u16, u32, void *, void *), MI_RGN_GetDisplayAttr(u16, u32, void *, void *);
int MI_RGN_ScaleRect(u16, void *, void *, void *), MI_RGN_GetCanvasInfo(u16, u32, void *), MI_RGN_UpdateCanvas(u16, u32);

int MI_OS_Printf(const char *, ...), MI_OS_MsSleep(u32), MI_OS_GetTimeOfDay(struct timespec *);
int MI_OS_SetTimeOfDay(const struct timespec *), MI_OS_GetMonotonicTime(struct timespec *);
int MI_OS_ThreadCreate(void **, void *, void *(*)(void *), void *), MI_OS_ThreadStop(void *);
int MI_OS_ThreadShouldStop(u8 *), MI_OS_ThreadSetName(const char *), MI_OS_ThreadGetName(char *), MI_OS_ThreadGetId(long *);
int MI_OS_MutexInit(void *), MI_OS_MutexDestroy(void *), MI_OS_MutexLock(void *), MI_OS_MutexUnlock(void *);
int MI_OS_SemaphoreInit(void *, u32), MI_OS_SemaphoreDestroy(void *), MI_OS_SemaphoreUp(void *), MI_OS_SemaphoreDown(void *);
int MI_OS_SemaphoreTimedDown(void *, int), MI_OS_SemaphoreGetValue(void *, int *);
int MI_OS_WaitCondInit(void *), MI_OS_WaitCondSignal(void *), MI_OS_WaitCond(void *), MI_OS_WaitCondTimed(void *, int);
int MI_OS_MemAlloc(size_t, void **), MI_OS_MemCalloc(size_t, size_t, void **), MI_OS_MemRelease(void *);
int MI_OS_MathDivU64(u64, u64, u64 *, u64 *), MI_OS_MathDivS64(s64, s64, s64 *, s64 *);
int MI_OS_AtomicRead(int *, int *), MI_OS_AtomicSet(int *, int), MI_OS_AtomicAddReturn(int, int *, int *);
int MI_OS_AtomicSubReturn(int, int *, int *), MI_OS_AtomicIncReturn(int *, int *), MI_OS_AtomicDecReturn(int *, int *);
int MI_OS_AtomicSubAndTest(int, int *, u8 *), MI_OS_AtomicIncAndTest(int *, u8 *), MI_OS_AtomicDecAndTest(int *, u8 *);
int MI_OS_AtomicAddNegative(int, int *, u8 *);

typedef struct { u32 sec, nsec; } cam_time;
typedef struct { u32 priority, stack; char *name; } cam_attr;
void CamOsPrintf(const char *, ...), CamOsPrintString(const char *), CamOsHexdump(char *, u32);
s32 CamOsScanf(const char *, ...), CamOsGetChar(void), CamOsSnprintf(char *, u32, const char *, ...);
char *CamOsStrError(s32), *CamOsVersion(void);
long CamOsStrtol(const char *, char **, s32);
unsigned long CamOsStrtoul(const char *, char **, s32);
unsigned long long CamOsStrtoull(const char *, char **, s32);
void CamOsMsSleep(u32), CamOsUsSleep(u32), CamOsMsDelay(u32), CamOsUsDelay(u32);
void CamOsGetTimeOfDay(cam_time *), CamOsSetTimeOfDay(const cam_time *), CamOsGetMonotonicTime(cam_time *);
s64 CamOsTimeDiff(cam_time *, cam_time *, u32);
u64 CamOsGetTimeInMs(void), CamOsMathDivU64(u64, u64, u64 *);
s64 CamOsMathDivS64(s64, s64, s64 *);
u32 CamOsGetJiffies(void), CamOsGetHz(void), CamOsJiffiesToMs(u32), CamOsMsToJiffies(u32), CamOsJiffiesDiff(u32, u32);
int CamOsThreadCreate(void **, cam_attr *, void *(*)(void *), void *), CamOsThreadChangePriority(void *, u32);
int CamOsThreadJoin(void *), CamOsThreadSetName(void *, const char *), CamOsThreadGetName(void *, char *, u32);
u32 CamOsThreadGetID(void);
int CamOsThreadSchedule(u8, u32), CamOsThreadWakeUp(void *), CamOsThreadStop(void *), CamOsThreadShouldStop(void);
int CamOsMutexInit(void *), CamOsMutexDestroy(void *), CamOsMutexLock(void *), CamOsMutexTryLock(void *), CamOsMutexUnlock(void *);
int CamOsTsemInit(void *, u32), CamOsTsemDeinit(void *), CamOsTsemDownInterruptible(void *);
int CamOsTsemTimedDown(void *, u32), CamOsTsemTryDown(void *);
void CamOsTsemUp(void *), CamOsTsemDown(void *);
int CamOsRwsemInit(void *), CamOsRwsemDeinit(void *), CamOsRwsemTryDownRead(void *), CamOsRwsemTryDownWrite(void *);
void CamOsRwsemUpRead(void *), CamOsRwsemUpWrite(void *), CamOsRwsemDownRead(void *), CamOsRwsemDownWrite(void *);
int CamOsTcondInit(void *), CamOsTcondDeinit(void *), CamOsTcondTimedWait(void *, u32), CamOsTcondWaitInterruptible(void *);
int CamOsTcondTimedWaitInterruptible(void *, u32), CamOsTcondWaitActive(void *);
void CamOsTcondSignal(void *), CamOsTcondSignalAll(void *), CamOsTcondWait(void *);
int CamOsSpinInit(void *), CamOsSpinLock(void *), CamOsSpinUnlock(void *), CamOsSpinLockIrqSave(void *), CamOsSpinUnlockIrqRestore(void *);
void *CamOsMemAlloc(u32), *CamOsMemAllocAtomic(u32), *CamOsMemCalloc(u32, u32), *CamOsMemCallocAtomic(u32, u32);
void *CamOsMemRealloc(void *, u32), *CamOsMemReallocAtomic(void *, u32);
void CamOsMemRelease(void *), CamOsMemFlush(void *, u32), CamOsMemFlushExt(void *, void *, u32), CamOsMemInvalidate(void *, u32);
void CamOsMiuPipeFlush(void);
u32 CamOsCopyFromUpperLayer(void *, const void *, u32), CamOsCopyToUpperLayer(void *, const void *, u32);
void *CamOsMemPhysToVirt(void *), *CamOsMemVirtToPhys(void *), *CamOsDirectMemPhysToVirt(void *), *CamOsDirectMemVirtToPhys(void *);
void *CamOsMemFromUserModeMap(void *, u32);
void CamOsMemFromUserModeUnmap(void *, u32);
int CamOsMemCacheCreate(void *, char *, u32, u8);
void CamOsMemCacheDestroy(void *), *CamOsMemCacheAlloc(void *), *CamOsMemCacheAllocAtomic(void *), CamOsMemCacheFree(void *, void *);
void *CamOsMemMap(void *, u32, u8);
void CamOsMemUnmap(void *, u32);
int CamOsDirectMemAlloc(const char *, u32, void **, u32 *, void **), CamOsDirectMemRelease(void *, u32), CamOsDirectMemStat(void);
void *CamOsDirectMemPhysToMiu(void *), *CamOsDirectMemMiuToPhys(void *);
u32 CamOsMemPhysToMiu(u32), CamOsMemMiuToPhys(u32);
int CamOsPropertySet(const char *, const char *), CamOsPropertyGet(const char *, char *, const char *);
int CamOsTimerInit(void *), CamOsTimerAdd(void *, u32, void *, void (*)(unsigned long)), CamOsTimerModify(void *, u32);
u32 CamOsTimerDelete(void *), CamOsTimerDeleteSync(void *);
s32 CamOsAtomicRead(s32 *), CamOsAtomicAddReturn(s32 *, s32), CamOsAtomicSubReturn(s32 *, s32), CamOsAtomicSubAndTest(s32 *, s32);
s32 CamOsAtomicIncReturn(s32 *), CamOsAtomicDecReturn(s32 *), CamOsAtomicIncAndTest(s32 *), CamOsAtomicDecAndTest(s32 *);
s32 CamOsAtomicAddNegative(s32 *, s32), CamOsAtomicCompareAndSwap(s32 *, s32, s32);
s32 CamOsAtomicAndFetch(s32 *, s32), CamOsAtomicFetchAnd(s32 *, s32), CamOsAtomicNandFetch(s32 *, s32), CamOsAtomicFetchNand(s32 *, s32);
s32 CamOsAtomicOrFetch(s32 *, s32), CamOsAtomicFetchOr(s32 *, s32), CamOsAtomicXorFetch(s32 *, s32), CamOsAtomicFetchXor(s32 *, s32);
void CamOsAtomicSet(s32 *, s32);
int CamOsIdrInit(void *), CamOsIdrInitEx(void *, u32);
void CamOsIdrDestroy(void *), CamOsIdrRemove(void *, s32), *CamOsIdrFind(void *, s32);
s32 CamOsIdrAlloc(void *, void *, s32, s32);
u32 _CamOsFindFirstZeroBit(u32 *, u32, u32);
struct node { struct node *next, *prev; int key, id; };
void CamOsListSort(void *, struct node *, int (*)(void *, struct node *, struct node *));
typedef struct { u32 bytes; u16 type, bus; } cam_dram;
int CamOsDramInfo(cam_dram *);
u32 CamOsPhysMemSize(void), CamOsChipId(void), CamOsChipRevision(void);
int CamOsIrqRequest(u32, void *, const char *, void *), CamOsInInterrupt(void);
void CamOsIrqFree(u32, void *), CamOsIrqEnable(u32), CamOsIrqDisable(u32), CamOsMemoryBarrier(void), CamOsSmpMemoryBarrier(void);
void CamOsPanic(const char *), CamOsCallStack(void);
int CamOsWorkQueueCreate(void **, char *, u32), CamOsWorkQueueDestroy(void *);
int CamOsWorkQueueAdd(void *, void (*)(void *), void *, u32), CamOsWorkQueueCancel(void *, void *);
extern const char cam_os_wrapper_version_string[];

/* ---- the kernel played here -------------------------------------------------------------------------------------- */

enum kind { REAL, SYS, RGN, POLL, MSYS, MEM };
static const char *const kind_name[] = { "", "sys", "rgn", "poll", "msys", "mem" };
static enum kind kind_of[256];
static char memfile[200]; /* /dev/mem played by a file */
#define MEMFILE memfile

static int script[16], scripted, next_answer; /* the answers of the case's ioctls in turn; then 0 */
static u32 fail_open;                         /* a mask of kinds whose open fails */
static char io[16384];
static int io_len;
static u8 masked[0x200];                      /* payload bytes not compared */
static int in_case;

static void answer(int n, ...)
{
	va_list ap;

	va_start(ap, n);
	for (scripted = 0; scripted < n; scripted++)
		script[scripted] = va_arg(ap, int);
	va_end(ap);
	next_answer = 0;
}

static void mask(int from, int len)
{
	memset(masked + from, 1, len);
}

static void logf_(const char *fmt, ...)
{
	va_list ap;

	if (!in_case)
		return;
	va_start(ap, fmt);
	io_len += vsnprintf(io + io_len, sizeof(io) - io_len, fmt, ap);
	va_end(ap);
	if (io_len > (int)sizeof(io) - 2)
		io_len = sizeof(io) - 2;
}

static enum kind kind_of_path(const char *p)
{
	static const char *const paths[] = { NULL, "/dev/mi_sys", "/dev/mi_rgn", "/dev/mi_poll", "/dev/msys", "/dev/mem" };

	for (int k = SYS; k <= MEM; k++)
		if (strcmp(p, paths[k]) == 0)
			return k;
	return REAL;
}

static int fake_open(const char *path, int flags, int mode)
{
	enum kind k = kind_of_path(path);
	int fd;

	if (k == REAL)
		return syscall(SYS_openat, AT_FDCWD, path, flags, mode);
	if (fail_open & 1u << k) {
		logf_("[open %s refused]", kind_name[k]);
		errno = ENOENT;
		return -1;
	}
	fd = syscall(SYS_openat, AT_FDCWD, k == MEM ? MEMFILE : "/dev/null", O_RDWR, 0);
	if (fd >= 0 && fd < 256)
		kind_of[fd] = k;
	logf_("[open %s fd %d]", kind_name[k], fd);
	return fd;
}

int open(const char *path, int flags, ...)
{
	va_list ap;
	int mode;

	va_start(ap, flags);
	mode = va_arg(ap, int);
	va_end(ap);
	return fake_open(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
	va_list ap;
	int mode;

	va_start(ap, flags);
	mode = va_arg(ap, int);
	va_end(ap);
	return fake_open(path, flags | O_LARGEFILE, mode);
}

int close(int fd)
{
	if (fd >= 0 && fd < 256 && kind_of[fd] != REAL) {
		logf_("[close %s fd %d]", kind_name[kind_of[fd]], fd);
		kind_of[fd] = REAL;
	}
	return syscall(SYS_close, fd);
}

static u8 pattern(int i)
{
	return 0x40 + i * 7;
}

/* bytes a command's payload always has unset in the vendor's library, whichever case sends it */
static int unset_always(unsigned long cmd, int i)
{
	return cmd == 0xc018690a && ((i >= 1 && i < 4) || (i >= 8 && i < 16)); /* MI_SYS_Mmap */
}

static void hex(unsigned long cmd, const u8 *p, int n, int masked_too)
{
	for (int i = 0; i < n; i++)
		logf_(masked_too && (masked[i] || unset_always(cmd, i)) ? ".." : "%02x", p[i]);
}

int ioctl(int fd, unsigned long cmd, ...)
{
	va_list ap;
	void *arg;
	enum kind k;
	int rc;

	va_start(ap, cmd);
	arg = va_arg(ap, void *);
	va_end(ap);
	k = fd >= 0 && fd < 256 ? kind_of[fd] : REAL;
	if (k == REAL)
		return syscall(SYS_ioctl, fd, cmd, arg);
	rc = next_answer < scripted ? script[next_answer++] : 0;
	logf_("[%s fd %d 0x%08lx", kind_name[k], fd, cmd);

	if ((k == SYS || k == RGN) && _IOC_SIZE(cmd) && _IOC_TYPE(cmd) == 'i') {
		u32 *w = arg;
		u8 *p = (u8 *)(uintptr_t)w[2];

		logf_(" len %u %s in ", w[0], w[3] == ((int32_t)w[2] < 0 ? 0xFFFFFFFFu : 0) ? "ext" : "ZEXT?");
		hex(cmd, p, w[0], 1);
		if (rc != -1 && (_IOC_DIR(cmd) & _IOC_READ))
			for (u32 i = 0; i < w[0]; i++)
				p[i] = pattern(i);
	} else if (k == MSYS) {
		u32 *m = arg;

		if (cmd == 0x5310 || cmd == 0x5311) {
			logf_(" ver %08x name %.32s len %u size %u", m[0], (char *)&m[1], m[9], m[15]);
			if (cmd == 0x5310 && rc == 0) {
				if (scripted > next_answer && script[next_answer] == 1) { /* the next answer: give less */
					next_answer++;
					m[9] /= 2;
				}
				m[10] = 0x2000;
				m[11] = 0;
			}
		} else {
			u8 *b = arg;
			u32 a;

			memcpy(&a, b + 4, 4);
			logf_(" ver %08x addr %08x size %u", m[0], a, *(u32 *)(b + 12));
			a = cmd == 0x5313 ? a + 0x1000 : a - 0x1000;
			memcpy(b + 4, &a, 4);
		}
	} else {
		logf_(" arg %lx", (unsigned long)(uintptr_t)arg);
	}
	logf_(" -> %d]", rc);
	if (rc == -1)
		errno = ENOTTY;
	return rc;
}

/* the wall clock's nanoseconds set, for a deadline that lands on exactly one second: the libraries' timed waits read it */
static long fake_nsec = -1;

int clock_gettime(clockid_t c, struct timespec *t)
{
	long rc = syscall(SYS_clock_gettime, c, t);

	if (fake_nsec >= 0 && c == CLOCK_REALTIME)
		t->tv_nsec = fake_nsec;
	return rc;
}

/* ---- a case: the call with stdout and stderr caught, then its line ----------------------------------------------- */

static int capfd = -1, saved1, saved2;
static char said[8192];
static int said_len;

static void __attribute__((noinline)) paint(void)
{
	volatile u8 stack[16384];

	memset((u8 *)stack, 0xaa, sizeof(stack));
}

static void begin(void)
{
	fflush(stdout);
	fflush(stderr);
	if (ftruncate(capfd, 0)) {}
	lseek(capfd, 0, SEEK_SET);
	saved1 = dup(1);
	saved2 = dup(2);
	dup2(capfd, 1);
	dup2(capfd, 2);
	io_len = 0;
	io[0] = 0;
	in_case = 1;
	paint();
}

static void end(const char *name, long long rc, const char *fmt, ...)
{
	char out[4096] = "";
	va_list ap;

	in_case = 0;
	fflush(stdout);
	fflush(stderr);
	dup2(saved1, 1);
	dup2(saved2, 2);
	syscall(SYS_close, saved1);
	syscall(SYS_close, saved2);
	said_len = pread(capfd, said, sizeof(said) - 1, 0);
	if (said_len < 0)
		said_len = 0;
	said[said_len] = 0;
	if (fmt) {
		va_start(ap, fmt);
		vsnprintf(out, sizeof(out), fmt, ap);
		va_end(ap);
	}
	printf("%s: rc=%08llx%s%s said=%d io=%s\n", name, rc, *out ? " " : "", out, said_len > 0, io);
	fflush(stdout);
	scripted = next_answer = 0;
	fail_open = 0;
	memset(masked, 0, sizeof(masked));
}

/* what was printed, for the calls whose output is their purpose: read from the capture at the call's end */
static const char *said_text(void)
{
	static char t[8192];
	int j = 0;

	fflush(stdout);
	fflush(stderr);
	said_len = pread(capfd, said, sizeof(said) - 1, 0);
	if (said_len < 0)
		said_len = 0;
	said[said_len] = 0;

	for (int i = 0; i < said_len && j < (int)sizeof(t) - 4; i++)
		j += snprintf(t + j, sizeof(t) - j, said[i] == '\n' ? "\\n" : "%c", said[i]);
	t[j] = 0;
	return t;
}

static char *bytes(const void *p, int n)
{
	static char t[4][1100];
	static int which;
	char *s = t[which++ % 4];

	for (int i = 0; i < n && i < 540; i++)
		sprintf(s + 2 * i, "%02x", ((const u8 *)p)[i]);
	if (!n)
		s[0] = 0;
	return s;
}

/* a call in a child process, for the ones that end the process: how it ended */
static void in_child(const char *name, void (*fn)(void))
{
	int st;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		int null = syscall(SYS_openat, AT_FDCWD, "/dev/null", O_WRONLY, 0);

		dup2(null, 1);
		dup2(null, 2);
		fn();
		_exit(0);
	}
	waitpid(pid, &st, 0);
	printf("%s: rc=%08x %s\n", name, 0, WIFSIGNALED(st) ? (WTERMSIG(st) == SIGSEGV ? "ended by SIGSEGV" :
		WTERMSIG(st) == SIGABRT ? "ended by SIGABRT" : WTERMSIG(st) == SIGFPE ? "ended by SIGFPE" : "ended by a signal")
		: WEXITSTATUS(st) ? "exited non-zero" : "returned");
}

/* a call in a child process whose own case line is printed: for the ones that end the process or are per process */
static void in_child_case(void (*fn)(void))
{
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		fn();
		_exit(0);
	}
	waitpid(pid, NULL, 0);
}

static const char *took(struct timespec *a)
{
	struct timespec b;
	long ms;

	clock_gettime(CLOCK_MONOTONIC, &b);
	ms = (b.tv_sec - a->tv_sec) * 1000 + (b.tv_nsec - a->tv_nsec) / 1000000;
	return ms < 5 ? "<5ms" : ms < 9 ? "5-9ms" : ms < 30 ? "9-30ms" : ms < 900 ? "30-900ms" : ms < 1500 ? "~1s" : ">1.5s";
}

#define ARENA ((u8 *)0x31000000) /* inputs at the same address in both runs */

static u8 *at(u32 off, const void *src, u32 n)
{
	memcpy(ARENA + off, src, n);
	return ARENA + off;
}

/* ---- libmi_sys ----------------------------------------------------------------------------------------------------- */

static u32 port_a[4] = { 0x22, 1, 2, 0 }, port_b[4] = { 0x07, 0, 3, 1 };

static void table(const char *name)
{
	char t[400] = "";
	int n = 0;

	for (int i = 0; i <= g_last_fd_index && i < 36; i++)
		n += snprintf(t + n, sizeof(t) - n, "%d,", g_mi_fd_table[i]);
	printf("%s: rc=%08x last %d table %s\n", name, 0, g_last_fd_index, t);
}

static void sys_cases(void)
{
	static const int rcs[] = { 0, (int)0xA0092003, -1 };
	static const char *const rcn[] = { "ok", "code", "fail" };
	u8 buf[0x200], buf2[0x200];
	u64 v64;
	u32 a, b;
	u16 r16;
	s32 h;
	void *va;
	int rc, i;

	begin();
	rc = MI_SYS_Init(0);
	end("SYS Init", rc, NULL);
	table("SYS fd table after Init");

	for (i = 0; i < 3; i++) {
		char n[64];

		snprintf(n, sizeof(n), "SYS BindChnPort %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x28, 8);
		rc = MI_SYS_BindChnPort(0, port_a, port_b, 30, 15);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS BindChnPort2 %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_BindChnPort2(0, port_a, port_b, 30, 15, 2, 0x55);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS UnBindChnPort %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x20, 0x10);
		rc = MI_SYS_UnBindChnPort(0, port_a, port_b);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS GetBindbyDest %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0, 0x10); mask(0x20, 0x10);
		memset(buf, 0x5a, 0x10); a = 0x5a5a5a5a;
		rc = MI_SYS_GetBindbyDest(0, port_b, buf, &a);
		end(n, rc, "src %s type %08x", bytes(buf, 16), a);
		snprintf(n, sizeof(n), "SYS GetVersion %s", rcn[i]);
		begin(); answer(1, rcs[i]); memset(buf, 0x11, 0x80);
		rc = MI_SYS_GetVersion(0, buf);
		end(n, rc, "out %s", bytes(buf, 0x80));
		snprintf(n, sizeof(n), "SYS GetCurPts %s", rcn[i]);
		begin(); answer(1, rcs[i]); v64 = 0x1111111111111111ull;
		rc = MI_SYS_GetCurPts(0, &v64);
		end(n, rc, "pts %016llx", v64);
		snprintf(n, sizeof(n), "SYS ReadUuid %s", rcn[i]);
		begin(); answer(1, rcs[i]); v64 = 0x1111111111111111ull;
		rc = MI_SYS_ReadUuid(0, &v64);
		end(n, rc, "uuid %016llx", v64);
		snprintf(n, sizeof(n), "SYS InitPtsBase %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_InitPtsBase(0, 0x123456789abcdef0ull);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS SyncPts %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_SyncPts(0, 0xfedcba9876543210ull);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS Mmap %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(1, 3); mask(8, 8); va = (void *)0x12345678;
		rc = MI_SYS_Mmap(0x123456000ull, 0x4000, &va, 1);
		end(n, rc, "va %p", va);
		snprintf(n, sizeof(n), "SYS Munmap %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_Munmap((void *)0x40001000, 0x4000);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS Va2Pa %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(4, 4); v64 = 0x1111111111111111ull;
		rc = MI_SYS_Va2Pa((void *)0x40002000, &v64);
		end(n, rc, "pa %016llx", v64);
		snprintf(n, sizeof(n), "SYS FlushInvCache %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_FlushInvCache((void *)0x40003000, 0x800);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS SetReg %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_SetReg(0, 0x1f203c00, 0x1234, 0xff00);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS GetReg %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(4, 4); r16 = 0x1111;
		rc = MI_SYS_GetReg(0, 0x1f203c00, &r16);
		end(n, rc, "value %04x", r16);
		snprintf(n, sizeof(n), "SYS MMA_Alloc %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x28, 8); v64 = 0x1111111111111111ull;
		rc = MI_SYS_MMA_Alloc(0, "mma_heap_name0", 0x10000, &v64);
		end(n, rc, "phys %016llx", v64);
		snprintf(n, sizeof(n), "SYS MMA_Free %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_MMA_Free(0, 0x1234567890ull);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS PrivateDevChnHeapAlloc %s", rcn[i]);
		begin(); answer(1, rcs[i]); v64 = 0x1111111111111111ull;
		rc = MI_SYS_PrivateDevChnHeapAlloc(0, 0x22, 1, 2, "omc#heap", 0x8000, &v64, 1);
		end(n, rc, "phys %016llx", v64);
		snprintf(n, sizeof(n), "SYS PrivateDevChnHeapFree %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x14, 4);
		rc = MI_SYS_PrivateDevChnHeapFree(0, 0x22, 1, 2, 0x22334455ull);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS SetChnMMAConf %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0xc + 15, 0x40 - 15);
		rc = MI_SYS_SetChnMMAConf(0, 0x22, 1, 2, "mma_heap_name0");
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS GetChnMMAConf %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0xc, 0x40); memset(buf, 0x5a, 0x80);
		rc = MI_SYS_GetChnMMAConf(0, 0x22, 1, 2, buf, 0x10);
		end(n, rc, "out %s", bytes(buf, 0x48));
		snprintf(n, sizeof(n), "SYS ChnOutputPortGetBuf %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x10, 0x110); mask(0x124, 4); h = 0x11111111;
		rc = MI_SYS_ChnOutputPortGetBuf(port_a, buf, &h);
		end(n, rc, "info %s handle %08x", bytes(buf, 0x108), h);
		snprintf(n, sizeof(n), "SYS ChnOutputPortGetBufPa %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x10, 0x110); mask(0x124, 4); h = 0x11111111;
		rc = MI_SYS_ChnOutputPortGetBufPa(port_a, buf, &h);
		end(n, rc, "info %s handle %08x", bytes(buf, 0x108), h);
		snprintf(n, sizeof(n), "SYS ChnInputPortGetBuf %s", rcn[i]);
		for (int j = 0; j < 0x78; j++)
			buf2[j] = j;
		begin(); answer(1, rcs[i]); mask(0x88, 0x10c); mask(0x19c, 4); h = 0x11111111;
		rc = MI_SYS_ChnInputPortGetBuf(port_b, buf2, buf, &h, 40);
		end(n, rc, "info %s handle %08x", bytes(buf, 0x108), h);
		snprintf(n, sizeof(n), "SYS ChnInputPortGetBufPa %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x88, 0x10c); mask(0x19c, 4); h = 0x11111111;
		rc = MI_SYS_ChnInputPortGetBufPa(port_b, buf2, buf, &h, -1);
		end(n, rc, "info %s handle %08x", bytes(buf, 0x108), h);
		for (int j = 0; j < 0x108; j++)
			buf2[j] = 0x80 + j;
		snprintf(n, sizeof(n), "SYS ChnInputPortPutBuf %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(4, 4); mask(0x111, 7);
		rc = MI_SYS_ChnInputPortPutBuf(0x45, buf2, 1);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS ChnInputPortPutBufPa %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(4, 4); mask(0x111, 7);
		rc = MI_SYS_ChnInputPortPutBufPa(0x46, buf2, 0);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS ChnInputPortSetUserPicture %s", rcn[i]);
		a = 25;
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_ChnInputPortSetUserPicture(0x47, buf2, &a);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS ChnOutputPortPutBuf %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_ChnOutputPortPutBuf(0x2001);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS ChnOutputPortPutBufPa %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_ChnOutputPortPutBufPa(0x2002);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS DupBuf %s", rcn[i]);
		begin(); answer(1, rcs[i]); h = 0x11111111;
		rc = MI_SYS_DupBuf(0x2003, &h);
		end(n, rc, "dup %08x", h);
		snprintf(n, sizeof(n), "SYS ChnPortInjectBuf %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_ChnPortInjectBuf(0x2004, port_b);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS SetChnOutputPortDepth %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_SetChnOutputPortDepth(0, port_a, 2, 4);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS GetChnOutputPortDepth %s", rcn[i]);
		begin(); answer(1, rcs[i]); mask(0x10, 8); a = b = 0x11111111;
		rc = MI_SYS_GetChnOutputPortDepth(0, port_a, &a, &b);
		end(n, rc, "user %08x queue %08x", a, b);
		snprintf(n, sizeof(n), "SYS EnableChnOutputPortLowLatency %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_EnableChnOutputPortLowLatency(0, port_a, 1, 0x30);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS EnableUserPicture %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_EnableUserPicture(0x48);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS DisableUserPicture %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_DisableUserPicture(0x48);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS MemsetPa %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_MemsetPa(0, 0x1a2b3c4d5ull, 0x7f, 0x1000);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS MemcpyPa %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_MemcpyPa(0, 0x100000ull, 0x200000ull, 0x1000);
		end(n, rc, NULL);
		for (int j = 0; j < 0x68 * 2 + 16; j++)
			buf2[j] = 0x10 + j;
		snprintf(n, sizeof(n), "SYS BufFillPa %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_BufFillPa(0, buf2, 0x00ff8080, buf2 + 0xe0);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "SYS BufBlitPa %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_SYS_BufBlitPa(0, buf2, buf2 + 0xe0, buf2 + 0x68, buf2 + 0xe8);
		end(n, rc, NULL);
	}

	/* the heap names: none, at the limits, too long */
	{
		static const char *const names[] = { NULL, "", "a234567890123456789012345678901",
						     "a2345678901234567890123456789012345" };
		for (i = 0; i < 4; i++) {
			char n[64];

			snprintf(n, sizeof(n), "SYS MMA_Alloc name %d", i);
			begin(); mask(0x28, 8);
			rc = MI_SYS_MMA_Alloc(0, names[i], 0x1000, &v64);
			end(n, rc, NULL);
			snprintf(n, sizeof(n), "SYS PrivateDevChnHeapAlloc name %d", i);
			begin();
			rc = MI_SYS_PrivateDevChnHeapAlloc(0, 2, 0, 0, names[i], 0x1000, &v64, 0);
			end(n, rc, NULL);
		}
		begin(); mask(0xc + 0x40, 0);
		rc = MI_SYS_SetChnMMAConf(0, 1, 2, 3, "b23456789012345678901234567890123456789012345678901234567890123");
		end("SYS SetChnMMAConf name 0x3f", rc, NULL);
		for (u32 len = 0; len <= 0x80; len += 0x40) {
			char n[64];

			snprintf(n, sizeof(n), "SYS GetChnMMAConf len %u", len);
			memset(buf, 0x5a, 0x80);
			begin(); mask(0xc, 0x40);
			rc = MI_SYS_GetChnMMAConf(0, 1, 2, 3, buf, len);
			end(n, rc, "out %s", bytes(buf, 0x80));
		}
	}

	/* ConfigPrivateMMAPool: each type, the names at their limits, an unknown type */
	for (int type = 0; type <= 4; type++)
		for (int nl = 30; nl <= 33; nl += 3) {
			u32 c[0x10];
			char n[64];

			memset(c, 0, sizeof(c));
			c[0] = type;
			c[1] = 1;
			for (int j = 2; j < 16; j++)
				c[j] = 0x100 * j + type;
			memset((u8 *)c + (type == 0 ? 0xc : type == 3 ? 0x18 : 0x14), 'h', nl);
			((u8 *)c)[(type == 0 ? 0xc : type == 3 ? 0x18 : 0x14) + nl] = 0;
			if (type != 0) {
				c[13] = 0x13000 + type;
				if (type == 3)
					c[14] = 0x14000;
			}
			snprintf(n, sizeof(n), "SYS ConfigPrivateMMAPool type %d name %d", type, nl);
			begin();
			rc = MI_SYS_ConfigPrivateMMAPool(0, c);
			end(n, rc, NULL);
		}

	/* GetFd: registered already; made anew; each step of making it failing */
	{
		static const struct { const char *n; int k; int rcs[4]; u32 fail; } fds[] = {
			{ "SYS GetFd registered", 1, { 0 }, 0 },
			{ "SYS GetFd made", 4, { (int)0xA0092005, 0, 0, 0 }, 0 },
			{ "SYS GetFd unknown fails", 4, { -1, 0, 0, 0 }, 0 },
			{ "SYS GetFd object refused", 2, { (int)0xA0092005, (int)0xA0092003 }, 0 },
			{ "SYS GetFd object fails", 2, { (int)0xA0092005, -1 }, 0 },
			{ "SYS GetFd bind refused", 4, { (int)0xA0092005, 0, -1, 0 }, 0 },
			{ "SYS GetFd register refused", 4, { (int)0xA0092005, 0, 0, (int)0xA009201F }, 0 },
			{ "SYS GetFd poll open fails", 1, { (int)0xA0092005 }, 1u << POLL },
		};
		for (i = 0; i < (int)(sizeof(fds) / sizeof(fds[0])); i++) {
			s32 fd = 0x1111;

			begin();
			answer(fds[i].k, fds[i].rcs[0], fds[i].rcs[1], fds[i].rcs[2], fds[i].rcs[3]);
			fail_open = fds[i].fail;
			mask(0x10, 4);
			rc = MI_SYS_GetFd(port_a, &fd);
			end(fds[i].n, rc, "fd %d", fd);
			if (rc == 0 && fd >= 0 && fd < 256 && kind_of[fd] == POLL) {
				begin();
				rc = MI_SYS_CloseFd(fd);
				end("SYS CloseFd", rc, NULL);
			}
		}
		begin(); answer(1, (int)0xA0092003);
		rc = MI_SYS_CloseFd(200);
		end("SYS CloseFd not open", rc, NULL);
		begin(); answer(1, -1);
		rc = MI_SYS_CloseFd(201);
		end("SYS CloseFd fails", rc, NULL);
	}

	begin();
	rc = _MI_PRINT_GetDebugLevel("sys");
	end("SYS _MI_PRINT_GetDebugLevel sys", rc, NULL);
	begin();
	rc = _MI_PRINT_GetDebugLevel("nosuch");
	end("SYS _MI_PRINT_GetDebugLevel nosuch", rc, NULL);
}

/* the descriptor table: after fork the child opens again; a library opened below the last recorded one is moved above
 * it; a full table ends the process */
static void child_reopens(void)
{
	u64 pts;

	in_case = 1;
	MI_SYS_GetCurPts(0, &pts);
	in_case = 0;
	_exit(strstr(io, "[open sys") ? 0 : 3);
}

static void table_full(void)
{
	g_last_fd_index = 35;
	child_reopens();
}

/* ---- libmi_rgn ----------------------------------------------------------------------------------------------------- */

/* the table's lock after MI_SYS_Exit, while libmi_rgn holds a descriptor: a process that opens it again takes the lock */
static void rgn_opens_after_exit(void)
{
	int rc;

	begin(); mask(4, 4);
	rc = MI_RGN_Init(0, at(0, "palette", 8));
	end("SYS Exit then a library opens again", rc, "said %s", said_text());
}

static void rgn_cases(void)
{
	static const int rcs[] = { 0, (int)0xA0032001, -1 };
	static const char *const rcn[] = { "ok", "code", "fail" };
	u8 attr[16] = { 0, 6, 0, 0, 64, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0, 0 }, param[40], out[64];
	u32 port[4] = { 0x22, 0, 0, 1 }, sizes[4] = { 1920, 1080, 3840, 2160 };
	void *palette = at(0, "palette", 8), *init[1] = { palette };
	int rc, i;

	for (i = 0; i < 40; i++)
		param[i] = 0x30 + i;

	begin(); fail_open = 1u << RGN;
	rc = MI_RGN_InitDev(0, init);
	end("RGN InitDev no device", rc, NULL);
	table("RGN fd table before");
	begin(); mask(4, 4);
	rc = MI_RGN_InitDev(0, init);
	end("RGN InitDev", rc, NULL);
	table("RGN fd table after InitDev");
	begin(); answer(1, (int)0xA0032005);
	rc = MI_RGN_DeInitDev(0);
	end("RGN DeInitDev code", rc, NULL);
	begin();
	rc = MI_RGN_DeInitDev(0);
	end("RGN DeInitDev", rc, NULL);
	table("RGN fd table after DeInitDev");
	begin(); answer(1, -1);
	rc = MI_RGN_DeInitDev(0);
	end("RGN DeInitDev fails", rc, NULL);
	/* opened again below the last recorded descriptor: moved above it */
	g_mi_fd_table[++g_last_fd_index] = 60;
	begin(); mask(4, 4); answer(1, -1);
	rc = MI_RGN_Init(0, palette);
	end("RGN Init fails", rc, NULL);
	table("RGN fd table moved above");
	begin(); mask(4, 4);
	rc = MI_RGN_Init(0, palette);
	end("RGN Init", rc, NULL);

	for (i = 0; i < 3; i++) {
		char n[64];

		snprintf(n, sizeof(n), "RGN Create %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_Create(0, 5, attr);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "RGN GetAttr %s", rcn[i]);
		memset(out, 0x5a, 16);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_GetAttr(0, 5, out);
		end(n, rc, "attr %s", bytes(out, 16));
		snprintf(n, sizeof(n), "RGN SetBitMap %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_SetBitMap(0, 5, at(0x100, "\x06\0\0\0\x10\0\0\0\x08\0\0\0\0\x20\0\x31", 16));
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "RGN AttachToChn %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_AttachToChn(0, 5, port, param);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "RGN SetDisplayAttr %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_SetDisplayAttr(0, 5, port, param);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "RGN GetDisplayAttr %s", rcn[i]);
		memset(out, 0x5a, 40);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_GetDisplayAttr(0, 5, port, out);
		end(n, rc, "param %s", bytes(out, 40));
		snprintf(n, sizeof(n), "RGN DetachFromChn %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_DetachFromChn(0, 5, port);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "RGN ScaleRect %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_ScaleRect(0, port, sizes, sizes + 2);
		end(n, rc, NULL);
		snprintf(n, sizeof(n), "RGN Destroy %s", rcn[i]);
		begin(); answer(1, rcs[i]);
		rc = MI_RGN_Destroy(0, 5);
		end(n, rc, NULL);
	}

	/* canvases: mapped at the first ask, kept, given back at the update */
	memset(out, 0x5a, 32);
	begin(); answer(1, (int)0xA0032001);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo code", rc, "info %s", bytes(out, 32));
	begin(); answer(1, -1);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo fails", rc, "info %s", bytes(out, 32));
	begin(); answer(2, 0, (int)0xA0092003); mask(0x10, 4);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo map refused", rc, "info %s", bytes(out, 32));
	begin(); mask(0x10, 4);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo", rc, "info %s", bytes(out, 32));
	begin(); mask(0x10, 4);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo again", rc, "info %s", bytes(out, 32));
	begin(); answer(1, (int)0xA0092003);
	rc = MI_RGN_UpdateCanvas(0, 7);
	end("RGN UpdateCanvas flush refused", rc, NULL);
	begin(); answer(2, 0, -1);
	rc = MI_RGN_UpdateCanvas(0, 7);
	end("RGN UpdateCanvas unmap fails", rc, NULL);
	begin();
	rc = MI_RGN_UpdateCanvas(0, 7);
	end("RGN UpdateCanvas", rc, NULL);
	begin(); answer(1, (int)0xA0032001);
	rc = MI_RGN_UpdateCanvas(0, 7);
	end("RGN UpdateCanvas unmapped", rc, NULL);
	begin(); answer(1, -1);
	rc = MI_RGN_UpdateCanvas(0, 8);
	end("RGN UpdateCanvas fails", rc, NULL);
	begin(); mask(0x10, 4);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo after update", rc, "info %s", bytes(out, 32));
	begin();
	rc = MI_RGN_Destroy(0, 7);
	end("RGN Destroy a mapped canvas", rc, NULL);
	begin(); mask(0x10, 4);
	rc = MI_RGN_GetCanvasInfo(0, 7, out);
	end("RGN GetCanvasInfo after Destroy", rc, "info %s", bytes(out, 32));

	begin(); answer(1, (int)0xA0032005);
	rc = MI_RGN_DeInit(0);
	end("RGN DeInit code", rc, NULL);
	begin(); answer(1, -1);
	rc = MI_RGN_DeInit(0);
	end("RGN DeInit fails", rc, NULL);
	begin();
	rc = MI_RGN_DeInit(0);
	end("RGN DeInit", rc, NULL);
	table("RGN fd table at the end");
}

/* ---- libmi_common -------------------------------------------------------------------------------------------------- */

static volatile int ran, ended;

static void *os_entry(void *arg)
{
	u8 stop = 9;
	char name[20] = "";
	long tid = 0;

	MI_OS_ThreadShouldStop(&stop);
	MI_OS_ThreadSetName("omc-mi-os");
	MI_OS_ThreadGetName(name);
	MI_OS_ThreadGetId(&tid);
	ran = 0x100 * stop + (strcmp(name, "omc-mi-os") == 0) * 0x10 + (tid == syscall(SYS_gettid));
	while (!stop) {
		usleep(1000);
		MI_OS_ThreadShouldStop(&stop);
	}
	ended = 0x10 + stop;
	return arg;
}

static void os_should_stop_outside(void)
{
	u8 stop;

	MI_OS_ThreadShouldStop(&stop);
}

static void os_div0(void)
{
	u64 q, r;

	MI_OS_MathDivU64(5, 0, &r, &q);
}

static void os_set_null(void)
{
	MI_OS_SetTimeOfDay(NULL);
}

struct os_cond { pthread_mutex_t m; pthread_cond_t c; };

static void *os_signaller(void *c)
{
	usleep(20000);
	MI_OS_WaitCondSignal(c);
	return NULL;
}

static void common_cases(void)
{
	struct timespec t0, t;
	pthread_mutex_t mx;
	sem_t sem;
	struct os_cond cond;
	u16 attr[2];
	void *h, *p;
	int rc, v, out;
	u8 flag;

	begin();
	rc = MI_OS_Printf("%s %d %x|", "text", -5, 0xbeef);
	end("COMMON Printf", rc, "text %s", said_text());
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin();
	rc = MI_OS_MsSleep(12);
	end("COMMON MsSleep 12", rc, "took %s", took(&t0));
	begin();
	rc = MI_OS_GetTimeOfDay(&t);
	end("COMMON GetTimeOfDay", rc, "set %d", t.tv_sec > 1000000);
	begin();
	rc = MI_OS_GetMonotonicTime(&t);
	end("COMMON GetMonotonicTime", rc, "near %d", llabs((long long)t.tv_sec - t0.tv_sec) < 2);
	in_child("COMMON SetTimeOfDay NULL", os_set_null);

	static const u16 attrs[][2] = { { 0, 0 }, { 50, 0 }, { 0, 32768 }, { 0, 100 }, { 120, 0 } };
	for (int i = 0; i < 5; i++) {
		char n[64];

		attr[0] = attrs[i][0];
		attr[1] = attrs[i][1];
		ran = 0;
		h = NULL;
		snprintf(n, sizeof(n), "COMMON ThreadCreate prio %u stack %u", attr[0], attr[1]);
		begin();
		rc = MI_OS_ThreadCreate(&h, attr, os_entry, (void *)0x77);
		usleep(20000);
		end(n, rc, "handle %d ran %x", h != NULL, ran);
		if (h) {
			ended = 0;
			begin();
			rc = MI_OS_ThreadStop(h);
			end("COMMON ThreadStop", rc, "the thread saw stop %x", ended);
		}
	}
	in_child("COMMON ThreadShouldStop outside", os_should_stop_outside);
	{
		char name[20] = "";
		long tid = 0;

		begin();
		rc = MI_OS_ThreadSetName("omc-main");
		end("COMMON ThreadSetName", rc, NULL);
		begin();
		rc = MI_OS_ThreadGetName(name);
		end("COMMON ThreadGetName", rc, "name %s", name);
		MI_OS_ThreadSetName("libcorecalls");
		begin();
		rc = MI_OS_ThreadGetId(&tid);
		end("COMMON ThreadGetId", rc, "self %d", tid == syscall(SYS_gettid));
	}

	begin(); rc = MI_OS_MutexInit(&mx); end("COMMON MutexInit", rc, NULL);
	begin(); rc = MI_OS_MutexLock(&mx); end("COMMON MutexLock", rc, NULL);
	begin(); rc = MI_OS_MutexDestroy(&mx); end("COMMON MutexDestroy locked", rc, NULL);
	begin(); rc = MI_OS_MutexUnlock(&mx); end("COMMON MutexUnlock", rc, NULL);
	begin(); rc = MI_OS_MutexDestroy(&mx); end("COMMON MutexDestroy", rc, NULL);

	begin(); rc = MI_OS_SemaphoreInit(&sem, 1); end("COMMON SemaphoreInit", rc, NULL);
	begin(); rc = MI_OS_SemaphoreInit(&sem, 0x80000000u); end("COMMON SemaphoreInit too big", rc, NULL);
	MI_OS_SemaphoreInit(&sem, 1);
	begin(); rc = MI_OS_SemaphoreDown(&sem); end("COMMON SemaphoreDown", rc, NULL);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); rc = MI_OS_SemaphoreTimedDown(&sem, 15); end("COMMON SemaphoreTimedDown empty", rc, "took %s", took(&t0));
	begin(); rc = MI_OS_SemaphoreUp(&sem); end("COMMON SemaphoreUp", rc, NULL);
	begin(); rc = MI_OS_SemaphoreTimedDown(&sem, 15); end("COMMON SemaphoreTimedDown", rc, NULL);
	MI_OS_SemaphoreUp(&sem);
	fake_nsec = 999000000; /* the deadline's nanoseconds sum to exactly one second */
	begin(); rc = MI_OS_SemaphoreTimedDown(&sem, 1); end("COMMON SemaphoreTimedDown at one second", rc, NULL);
	fake_nsec = -1;
	MI_OS_SemaphoreUp(&sem);
	MI_OS_SemaphoreUp(&sem);
	v = -1;
	begin(); rc = MI_OS_SemaphoreGetValue(&sem, &v); end("COMMON SemaphoreGetValue", rc, "value %d", v);
	begin(); rc = MI_OS_SemaphoreDestroy(&sem); end("COMMON SemaphoreDestroy", rc, NULL);

	begin(); rc = MI_OS_WaitCondInit(&cond); end("COMMON WaitCondInit", rc, NULL);
	pthread_mutex_lock(&cond.m);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); rc = MI_OS_WaitCondTimed(&cond, 15); end("COMMON WaitCondTimed none", rc, "took %s", took(&t0));
	{
		pthread_t sig;

		pthread_create(&sig, NULL, os_signaller, &cond);
		begin(); rc = MI_OS_WaitCondTimed(&cond, 2000); end("COMMON WaitCondTimed signalled", rc, NULL);
		pthread_mutex_unlock(&cond.m);
		pthread_join(sig, NULL);
		pthread_mutex_lock(&cond.m);
		pthread_create(&sig, NULL, os_signaller, &cond);
		begin(); rc = MI_OS_WaitCond(&cond); end("COMMON WaitCond", rc, NULL);
		pthread_mutex_unlock(&cond.m);
		pthread_join(sig, NULL);
	}
	begin(); rc = MI_OS_WaitCondSignal(&cond); end("COMMON WaitCondSignal", rc, NULL);

	p = NULL;
	begin(); rc = MI_OS_MemAlloc(100, &p); end("COMMON MemAlloc", rc, "got %d", p != NULL);
	begin(); rc = MI_OS_MemRelease(p); end("COMMON MemRelease", rc, NULL);
	p = NULL;
	begin(); rc = MI_OS_MemCalloc(10, 10, &p); end("COMMON MemCalloc", rc, "zero %d", p && !((u8 *)p)[99]);
	MI_OS_MemRelease(p);
	begin(); rc = MI_OS_MemRelease(NULL); end("COMMON MemRelease NULL", rc, NULL);

	{
		static const u64 divs[][2] = { { 100, 7 }, { 0x8000000000000005ull, 3 }, { 7, 0xfffffffffffffffeull },
					       { 0xffffffffffffffffull, 0xffffffffffffffffull } };
		for (int i = 0; i < 4; i++) {
			u64 q = 1, r = 1;
			s64 sq = 1, sr = 1;
			char n[64];

			snprintf(n, sizeof(n), "COMMON MathDivU64 %d", i);
			begin(); rc = MI_OS_MathDivU64(divs[i][0], divs[i][1], &r, &q);
			end(n, rc, "q %016llx r %016llx", q, r);
			snprintf(n, sizeof(n), "COMMON MathDivS64 %d", i);
			begin(); rc = MI_OS_MathDivS64(divs[i][0], divs[i][1], &sr, &sq);
			end(n, rc, "q %016llx r %016llx", sq, sr);
		}
		begin(); rc = MI_OS_MathDivU64(9, 4, NULL, NULL); end("COMMON MathDivU64 no outputs", rc, NULL);
		in_child("COMMON MathDivU64 by 0", os_div0);
	}

	{
		int a = 5;

		begin(); rc = MI_OS_AtomicRead(&a, &out); end("COMMON AtomicRead", rc, "%d", out);
		begin(); rc = MI_OS_AtomicSet(&a, -3); end("COMMON AtomicSet", rc, "%d", a);
		begin(); rc = MI_OS_AtomicAddReturn(4, &a, &out); end("COMMON AtomicAddReturn", rc, "%d %d", out, a);
		begin(); rc = MI_OS_AtomicSubReturn(2, &a, &out); end("COMMON AtomicSubReturn", rc, "%d %d", out, a);
		begin(); rc = MI_OS_AtomicIncReturn(&a, &out); end("COMMON AtomicIncReturn", rc, "%d %d", out, a);
		begin(); rc = MI_OS_AtomicDecReturn(&a, &out); end("COMMON AtomicDecReturn", rc, "%d %d", out, a);
		begin(); rc = MI_OS_AtomicSubAndTest(-1, &a, &flag); end("COMMON AtomicSubAndTest", rc, "%u %d", flag, a);
		a = -1;
		begin(); rc = MI_OS_AtomicIncAndTest(&a, &flag); end("COMMON AtomicIncAndTest", rc, "%u %d", flag, a);
		begin(); rc = MI_OS_AtomicDecAndTest(&a, &flag); end("COMMON AtomicDecAndTest", rc, "%u %d", flag, a);
		begin(); rc = MI_OS_AtomicAddNegative(1, &a, &flag); end("COMMON AtomicAddNegative", rc, "%u %d", flag, a);
		begin(); rc = MI_OS_AtomicAddNegative(-5, &a, &flag); end("COMMON AtomicAddNegative neg", rc, "%u %d", flag, a);
	}
}

/* ---- libcam_os_wrapper --------------------------------------------------------------------------------------------- */

static void *cam_entry(void *arg)
{
	char name[20] = "";

	usleep(3000); /* the creator names the thread after it starts */
	pthread_getname_np(pthread_self(), name, sizeof(name));
	ran = 0x10 + (strcmp(name, "omc-cam") == 0);
	usleep((uintptr_t)arg * 1000);
	return arg;
}

static void cam_panic(void) { CamOsPanic("stop"); }
static void cam_div0(void) { CamOsMathDivU64(5, 0, NULL); }

static void *cam_holder(void *m)
{
	CamOsMutexLock(m);
	usleep(60000);
	CamOsMutexUnlock(m);
	return NULL;
}

static void *cam_signaller(void *c)
{
	usleep(20000);
	CamOsTcondSignal(c);
	return NULL;
}

static int sort_wrong_priv;

static int by_key(void *priv, struct node *a, struct node *b)
{
	sort_wrong_priv += priv != (void *)0x55;
	return a->key - b->key;
}

static void list_case(const char *name, int n, int mod)
{
	struct node *nodes = calloc(n, sizeof(*nodes)), head;
	char order[200] = "";
	u32 h = 0;
	int j = 0, ok = 1, prevk = -1, previd = -1;

	head.next = head.prev = &head;
	for (int i = 0; i < n; i++) {
		nodes[i].key = (i * 7919 + 13) % mod;
		nodes[i].id = i;
		nodes[i].prev = head.prev;
		nodes[i].next = &head;
		head.prev->next = &nodes[i];
		head.prev = &nodes[i];
	}
	sort_wrong_priv = 0;
	begin();
	CamOsListSort((void *)0x55, &head, by_key);
	end(name, 0, "wrong priv %d", sort_wrong_priv);
	for (struct node *x = head.next; x != &head; x = x->next) {
		if (x->next->prev != x || x->key < prevk || (x->key == prevk && x->id < previd))
			ok = 0;
		prevk = x->key;
		previd = x->id;
		h = h * 33 + x->id;
		if (j < 180)
			j += snprintf(order + j, sizeof(order) - j, "%d,", x->id);
	}
	printf("%s order: rc=%08x sorted %d hash %08x %s\n", name, 0, ok, h, n <= 30 ? order : "");
	free(nodes);
}

static void wq_fn(void *arg)
{
	ran++;
}

static void cam_cases(void)
{
	char text[64];
	cam_time t1 = { 100, 900000000 }, t2 = { 103, 100000000 }, t3 = { 0xfffffff0, 5 }, t4 = { 5, 0xfffffff0 };
	struct timespec t0;
	u32 mutex[11], mutex2[11], tsem[16], rw[20], cond[20], spin[2], idr[20], dram[2];
	void *h, *p, *va, *miu;
	u32 phys;
	int rc;
	s64 r64;
	u64 u;

	begin(); CamOsPrintf("%s %d %x|", "text", -5, 0xbeef); end("CAM Printf", 0, "text %s", said_text());
	begin(); CamOsPrintString("50% done|"); end("CAM PrintString", 0, "text %s", said_text());
	begin(); rc = CamOsSnprintf(text, 8, "%s-%d", "abcdef", 42); end("CAM Snprintf", rc, "text %s", text);
	begin(); rc = CamOsScanf("%d", &rc); end("CAM Scanf", rc, NULL);
	begin(); rc = CamOsGetChar(); end("CAM GetChar", rc, NULL);
	begin(); end("CAM StrError", 0, "%s", CamOsStrError(2));
	{
		char *e = NULL;
		long l = CamOsStrtol("  -0x1fz", &e, 0);
		unsigned long ul = CamOsStrtoul("777", NULL, 8);
		unsigned long long ull = CamOsStrtoull("ffffffffff", NULL, 16);

		begin(); end("CAM Strtol", l, "end %s", e); begin(); end("CAM Strtoul", ul, NULL);
		begin(); end("CAM Strtoull", ull, NULL);
	}
	for (int k = 0; k < 256; k++)
		ARENA[0x1000 + k] = k * 5 + 3;
	{
		static const u32 dumps[][2] = { { 0x1000, 32 }, { 0x1003, 20 }, { 0x1008, 0 }, { 0x100f, 1 }, { 0x1000, 9 },
						 { 0x1009, 7 }, { 0x1001, 40 } };
		for (int i = 0; i < 7; i++) {
			char n[64];

			snprintf(n, sizeof(n), "CAM Hexdump %d", i);
			begin(); CamOsHexdump((char *)ARENA + dumps[i][0], dumps[i][1]); end(n, 0, "text %s", said_text());
		}
	}

	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); CamOsMsSleep(1); end("CAM MsSleep 1", 0, "took %s", took(&t0));
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); CamOsMsSleep(0); end("CAM MsSleep 0", 0, "took %s", took(&t0));
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); CamOsUsSleep(2000); end("CAM UsSleep 2000", 0, "took %s", took(&t0));
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); CamOsMsDelay(6); end("CAM MsDelay 6", 0, "took %s", took(&t0));
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); CamOsUsDelay(6000); end("CAM UsDelay 6000", 0, "took %s", took(&t0));
	{
		cam_time now = { 0, 0 };

		begin(); CamOsGetTimeOfDay(&now); CamOsGetTimeOfDay(NULL); end("CAM GetTimeOfDay", 0, "set %d ns %d", now.sec > 1000000, now.nsec % 1000 == 0);
		begin(); CamOsSetTimeOfDay(NULL); end("CAM SetTimeOfDay NULL", 0, NULL);
		begin(); CamOsGetMonotonicTime(&now); end("CAM GetMonotonicTime", 0, "set %d", now.sec || now.nsec);
		begin(); u = CamOsGetTimeInMs(); end("CAM GetTimeInMs", 0, "near %d", llabs((long long)u - ((long long)now.sec * 1000 + now.nsec / 1000000)) < 50);
	}
	for (u32 unit = 0; unit <= 4; unit++) {
		char n[64];

		snprintf(n, sizeof(n), "CAM TimeDiff unit %u", unit);
		begin();
		r64 = CamOsTimeDiff(&t1, &t2, unit);
		end(n, r64, "back %lld wrap %lld nsec %lld", CamOsTimeDiff(&t2, &t1, unit), CamOsTimeDiff(&t3, &t1, unit),
		    CamOsTimeDiff(&t1, &t4, unit));
	}
	begin(); r64 = CamOsTimeDiff(NULL, &t1, 1); end("CAM TimeDiff NULL", r64, NULL);
	{
		u64 rem = 1;
		s64 srem = 1;

		begin(); u = CamOsMathDivU64(0xfffffffffffffff1ull, 10, &rem); end("CAM MathDivU64", u, "rem %llu", rem);
		begin(); u = CamOsMathDivU64(100, 7, NULL); end("CAM MathDivU64 no rem", u, NULL);
		begin(); r64 = CamOsMathDivS64(-100, 7, &srem); end("CAM MathDivS64", r64, "rem %lld", srem);
		begin(); r64 = CamOsMathDivS64(-100, -7, NULL); end("CAM MathDivS64 no rem", r64, NULL);
		in_child("CAM MathDivU64 by 0", cam_div0);
	}
	begin(); rc = CamOsGetJiffies(); end("CAM GetJiffies", rc, NULL);
	begin(); rc = CamOsGetHz(); end("CAM GetHz", rc, NULL);
	begin(); rc = CamOsJiffiesToMs(5); end("CAM JiffiesToMs", rc, NULL);
	begin(); rc = CamOsMsToJiffies(5); end("CAM MsToJiffies", rc, NULL);
	begin(); rc = CamOsJiffiesDiff(5, 9); end("CAM JiffiesDiff", rc, NULL);

	/* threads */
	{
		static const struct { u32 prio, stack; char *name; } attrs[] = {
			{ 0, 0, NULL }, { 0, 0, "omc-cam" }, { 30, 0, NULL }, { 60, 0, "omc-cam" }, { 80, 0, NULL },
			{ 96, 0, NULL }, { 100, 65536, NULL }, { 101, 0, NULL }, { 0, 0x800, NULL }, { 40, 0x800, NULL },
			{ 0, 0, "omc-cam-name-too-long" },
		};
		ran = 0;
		h = (void *)1;
		begin(); rc = CamOsThreadCreate(&h, NULL, cam_entry, (void *)20); usleep(5000);
		end("CAM ThreadCreate no attr", rc, "handle %d ran %x", h != NULL, ran);
		begin(); rc = CamOsThreadJoin(h); end("CAM ThreadJoin", rc, NULL);
		for (u32 i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
			cam_attr a = { attrs[i].prio, attrs[i].stack, attrs[i].name };

			if (a.priority > 70 && a.priority <= 100 && geteuid() != 0)
				continue; /* real-time threads need root: the camera's run has them */
			u32 *t;
			char n[80], name[20] = "?";
			int policy = -1, nice = 99;
			struct sched_param sp = { 0 };

			ran = 0;
			snprintf(n, sizeof(n), "CAM ThreadCreate prio %u stack %u name %s", a.priority, a.stack, a.name ? a.name : "-");
			begin();
			rc = CamOsThreadCreate(&h, &a, cam_entry, (void *)40);
			usleep(5000);
			t = h;
			if (t && t[0]) {
				pthread_getschedparam(t[0], &policy, &sp);
				errno = 0;
				nice = getpriority(PRIO_PROCESS, t[3]);
				pthread_getname_np(t[0], name, sizeof(name));
			}
			end(n, rc, "handle %d thread %d tid %d ran %x policy %d prio %d nice %d name %s", t != NULL, t && t[0],
			    t && t[3], ran, policy, sp.sched_priority, nice, name);
			if (t && t[0] && i == 2) {
				begin(); rc = CamOsThreadChangePriority(h, 10);
				nice = getpriority(PRIO_PROCESS, t[3]);
				end("CAM ThreadChangePriority 10", rc, "nice %d", nice);
				begin(); rc = CamOsThreadChangePriority(h, 90);
				pthread_getschedparam(t[0], &policy, &sp);
				end("CAM ThreadChangePriority 90", rc, "policy %d prio %d", policy, sp.sched_priority);
				begin(); rc = CamOsThreadChangePriority(h, 101); end("CAM ThreadChangePriority 101", rc, NULL);
				begin(); rc = CamOsThreadChangePriority(NULL, 10); end("CAM ThreadChangePriority NULL", rc, NULL);
				begin(); rc = CamOsThreadSetName(h, "omc-renamed"); end("CAM ThreadSetName", rc, NULL);
				begin(); rc = CamOsThreadSetName(h, "omc-name-of-16ch"); end("CAM ThreadSetName 16", rc, NULL);
				begin(); rc = CamOsThreadGetName(h, name, 16); end("CAM ThreadGetName", rc, "name %s", name);
				begin(); rc = CamOsThreadGetName(h, name, 15); end("CAM ThreadGetName short", rc, NULL);
				begin(); rc = CamOsThreadGetName(NULL, name, 20); end("CAM ThreadGetName self", rc, "name %s", name);
			}
			begin(); rc = h ? CamOsThreadJoin(h) : -99; end("CAM ThreadJoin", rc, NULL);
		}
		{
			cam_attr big = { 0, 0xf0000000u, NULL }; /* a stack the address space cannot hold: pthread_create fails */

			h = (void *)1;
			begin(); rc = CamOsThreadCreate(&h, &big, cam_entry, (void *)40);
			end("CAM ThreadCreate pthread_create fails", rc, "handle %d", h != NULL);
			if (h) {
				begin(); rc = CamOsThreadJoin(h);
				end("CAM ThreadJoin of a handle without a thread", rc, NULL);
			}
		}
		begin(); rc = CamOsThreadJoin(NULL); end("CAM ThreadJoin NULL", rc, NULL);
		begin(); rc = CamOsThreadSetName(NULL, "x"); end("CAM ThreadSetName NULL", rc, NULL);
		begin(); rc = CamOsThreadGetID(); end("CAM ThreadGetID", 0, "self %d", rc == syscall(SYS_gettid));
		begin(); rc = CamOsThreadSchedule(1, 10); end("CAM ThreadSchedule", rc, NULL);
		begin(); rc = CamOsThreadWakeUp(NULL); end("CAM ThreadWakeUp", rc, NULL);
		begin(); rc = CamOsThreadStop(NULL); end("CAM ThreadStop", rc, NULL);
		begin(); rc = CamOsThreadShouldStop(); end("CAM ThreadShouldStop", rc, NULL);
	}

	/* the lock-like objects: their mark word and answers */
#define OBJ(name, call, o) do { begin(); rc = (call); end(name, rc, "mark %08x", (o)[0]); } while (0)
#define VOBJ(name, call, o) do { begin(); call; end(name, 0, "mark %08x", (o)[0]); } while (0)
	memset(mutex, 0, sizeof(mutex));
	OBJ("CAM MutexInit NULL", CamOsMutexInit(NULL), mutex);
	OBJ("CAM MutexLock unmade", CamOsMutexLock(mutex), mutex);
	OBJ("CAM MutexTryLock held by self", CamOsMutexTryLock(mutex), mutex);
	OBJ("CAM MutexUnlock", CamOsMutexUnlock(mutex), mutex);
	OBJ("CAM MutexInit made", CamOsMutexInit(mutex), mutex);
	OBJ("CAM MutexTryLock", CamOsMutexTryLock(mutex), mutex);
	OBJ("CAM MutexUnlock 2", CamOsMutexUnlock(mutex), mutex);
	{
		pthread_t holder;

		pthread_create(&holder, NULL, cam_holder, mutex);
		usleep(15000);
		OBJ("CAM MutexTryLock held by another", CamOsMutexTryLock(mutex), mutex);
		pthread_join(holder, NULL);
	}
	OBJ("CAM MutexDestroy", CamOsMutexDestroy(mutex), mutex);
	OBJ("CAM MutexDestroy unmade", CamOsMutexDestroy(mutex), mutex);
	memset(mutex2, 0, sizeof(mutex2));
	OBJ("CAM MutexUnlock unmade", CamOsMutexUnlock(mutex2), mutex2);
	OBJ("CAM MutexLock NULL", CamOsMutexLock(NULL), mutex2);

	memset(tsem, 0, sizeof(tsem));
	VOBJ("CAM TsemUp unmade", CamOsTsemUp(tsem), tsem);
	VOBJ("CAM TsemDown unmade", CamOsTsemDown(tsem), tsem);
	OBJ("CAM TsemDownInterruptible unmade", CamOsTsemDownInterruptible(tsem), tsem);
	OBJ("CAM TsemTimedDown unmade", CamOsTsemTimedDown(tsem, 5), tsem);
	OBJ("CAM TsemTryDown unmade", CamOsTsemTryDown(tsem), tsem);
	OBJ("CAM TsemDeinit unmade", CamOsTsemDeinit(tsem), tsem);
	OBJ("CAM TsemInit", CamOsTsemInit(tsem, 1), tsem);
	OBJ("CAM TsemInit made", CamOsTsemInit(tsem, 1), tsem);
	OBJ("CAM TsemTryDown", CamOsTsemTryDown(tsem), tsem);
	OBJ("CAM TsemTryDown empty", CamOsTsemTryDown(tsem), tsem);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); rc = CamOsTsemTimedDown(tsem, 15); end("CAM TsemTimedDown empty", rc, "took %s", took(&t0));
	VOBJ("CAM TsemUp", CamOsTsemUp(tsem), tsem);
	OBJ("CAM TsemTimedDown", CamOsTsemTimedDown(tsem, 15), tsem);
	VOBJ("CAM TsemUp 2", CamOsTsemUp(tsem), tsem);
	VOBJ("CAM TsemDown", CamOsTsemDown(tsem), tsem);
	VOBJ("CAM TsemUp 3", CamOsTsemUp(tsem), tsem);
	OBJ("CAM TsemDownInterruptible", CamOsTsemDownInterruptible(tsem), tsem);
	OBJ("CAM TsemDeinit", CamOsTsemDeinit(tsem), tsem);
	OBJ("CAM TsemInit NULL", CamOsTsemInit(NULL, 0), tsem);
	OBJ("CAM TsemTimedDown NULL", CamOsTsemTimedDown(NULL, 0), tsem);

	memset(rw, 0, sizeof(rw));
	OBJ("CAM RwsemTryDownRead unmade", CamOsRwsemTryDownRead(rw), rw);
	OBJ("CAM RwsemTryDownWrite unmade", CamOsRwsemTryDownWrite(rw), rw);
	VOBJ("CAM RwsemDownRead unmade", CamOsRwsemDownRead(rw), rw);
	VOBJ("CAM RwsemUpWrite unmade", CamOsRwsemUpWrite(rw), rw);
	OBJ("CAM RwsemDeinit unmade", CamOsRwsemDeinit(rw), rw);
	OBJ("CAM RwsemInit", CamOsRwsemInit(rw), rw);
	OBJ("CAM RwsemInit made", CamOsRwsemInit(rw), rw);
	VOBJ("CAM RwsemDownRead", CamOsRwsemDownRead(rw), rw);
	OBJ("CAM RwsemTryDownRead", CamOsRwsemTryDownRead(rw), rw);
	OBJ("CAM RwsemTryDownWrite read-held", CamOsRwsemTryDownWrite(rw), rw);
	VOBJ("CAM RwsemUpRead", CamOsRwsemUpRead(rw), rw);
	VOBJ("CAM RwsemUpRead 2", CamOsRwsemUpRead(rw), rw);
	VOBJ("CAM RwsemDownWrite", CamOsRwsemDownWrite(rw), rw);
	VOBJ("CAM RwsemUpWrite", CamOsRwsemUpWrite(rw), rw);
	OBJ("CAM RwsemTryDownWrite", CamOsRwsemTryDownWrite(rw), rw);
	VOBJ("CAM RwsemUpWrite 2", CamOsRwsemUpWrite(rw), rw);
	OBJ("CAM RwsemDeinit", CamOsRwsemDeinit(rw), rw);
	OBJ("CAM RwsemInit NULL", CamOsRwsemInit(NULL), rw);

	memset(cond, 0, sizeof(cond));
	OBJ("CAM TcondTimedWait unmade", CamOsTcondTimedWait(cond, 5), cond);
	VOBJ("CAM TcondSignal unmade", CamOsTcondSignal(cond), cond);
	VOBJ("CAM TcondWait unmade", CamOsTcondWait(cond), cond);
	OBJ("CAM TcondDeinit unmade", CamOsTcondDeinit(cond), cond);
	OBJ("CAM TcondInit", CamOsTcondInit(cond), cond);
	OBJ("CAM TcondInit made", CamOsTcondInit(cond), cond);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	begin(); rc = CamOsTcondTimedWait(cond, 15); end("CAM TcondTimedWait none", rc, "took %s", took(&t0));
	{
		pthread_t sig;

		pthread_create(&sig, NULL, cam_signaller, cond);
		OBJ("CAM TcondTimedWaitInterruptible signalled", CamOsTcondTimedWaitInterruptible(cond, 2000), cond);
		pthread_join(sig, NULL);
		pthread_create(&sig, NULL, cam_signaller, cond);
		OBJ("CAM TcondWaitInterruptible", CamOsTcondWaitInterruptible(cond), cond);
		pthread_join(sig, NULL);
		pthread_create(&sig, NULL, cam_signaller, cond);
		VOBJ("CAM TcondWait", CamOsTcondWait(cond), cond);
		pthread_join(sig, NULL);
	}
	VOBJ("CAM TcondSignalAll", CamOsTcondSignalAll(cond), cond);
	OBJ("CAM TcondWaitActive", CamOsTcondWaitActive(cond), cond);
	OBJ("CAM TcondDeinit", CamOsTcondDeinit(cond), cond);
	OBJ("CAM TcondInit NULL", CamOsTcondInit(NULL), cond);

	memset(spin, 0, sizeof(spin));
	OBJ("CAM SpinLock unmade", CamOsSpinLock(spin), spin);
	OBJ("CAM SpinUnlock", CamOsSpinUnlock(spin), spin);
	OBJ("CAM SpinInit made", CamOsSpinInit(spin), spin);
	OBJ("CAM SpinLock NULL", CamOsSpinLock(NULL), spin);
	spin[0] = 0;
	OBJ("CAM SpinInit", CamOsSpinInit(spin), spin);
	OBJ("CAM SpinLockIrqSave", CamOsSpinLockIrqSave(spin), spin);
	OBJ("CAM SpinUnlockIrqRestore", CamOsSpinUnlockIrqRestore(spin), spin);

	/* memory */
	p = CamOsMemAlloc(64);
	begin(); end("CAM MemAlloc", 0, "got %d", p != NULL);
	p = CamOsMemRealloc(p, 128);
	begin(); end("CAM MemRealloc", 0, "got %d", p != NULL);
	CamOsMemRelease(p);
	p = CamOsMemCalloc(16, 4);
	begin(); end("CAM MemCalloc", 0, "zero %d", p && !((u8 *)p)[63]);
	CamOsMemRelease(p);
	p = CamOsMemAllocAtomic(8);
	p = CamOsMemReallocAtomic(p, 16);
	CamOsMemRelease(p);
	p = CamOsMemCallocAtomic(2, 2);
	begin(); CamOsMemRelease(p); CamOsMemRelease(NULL); end("CAM MemRelease", 0, NULL);
	begin(); rc = CamOsCopyFromUpperLayer(text, "copied", 7); end("CAM CopyFromUpperLayer", rc, "%s", text);
	begin(); rc = CamOsCopyToUpperLayer(text, "back", 5); end("CAM CopyToUpperLayer", rc, "%s", text);
	begin(); CamOsMemFlush(text, 4); end("CAM MemFlush", 0, NULL);
	begin(); CamOsMemFlushExt(text, text, 4); end("CAM MemFlushExt", 0, NULL);
	begin(); CamOsMemInvalidate(text, 4); end("CAM MemInvalidate", 0, NULL);
	begin(); CamOsMiuPipeFlush(); end("CAM MiuPipeFlush", 0, NULL);
	begin(); p = CamOsMemPhysToVirt((void *)0x1000); end("CAM MemPhysToVirt", (uintptr_t)p, NULL);
	begin(); p = CamOsMemVirtToPhys((void *)0x1000); end("CAM MemVirtToPhys", (uintptr_t)p, NULL);
	begin(); p = CamOsDirectMemPhysToVirt((void *)0x1000); end("CAM DirectMemPhysToVirt", (uintptr_t)p, NULL);
	begin(); p = CamOsDirectMemVirtToPhys((void *)0x1000); end("CAM DirectMemVirtToPhys", (uintptr_t)p, NULL);
	begin(); p = CamOsMemFromUserModeMap((void *)0x1000, 4); end("CAM MemFromUserModeMap", (uintptr_t)p, NULL);
	begin(); CamOsMemFromUserModeUnmap((void *)0x1000, 4); end("CAM MemFromUserModeUnmap", 0, NULL);
	begin(); rc = CamOsMemCacheCreate(text, "c", 4, 0); end("CAM MemCacheCreate", rc, NULL);
	begin(); CamOsMemCacheDestroy(text); end("CAM MemCacheDestroy", 0, NULL);
	begin(); p = CamOsMemCacheAlloc(text); end("CAM MemCacheAlloc", (uintptr_t)p, NULL);
	begin(); p = CamOsMemCacheAllocAtomic(text); end("CAM MemCacheAllocAtomic", (uintptr_t)p, NULL);
	begin(); CamOsMemCacheFree(text, NULL); end("CAM MemCacheFree", 0, NULL);

	/* /dev/mem and /dev/msys, played here: a file for the memory, the msys driver's answers */
	begin(); va = CamOsMemMap((void *)0x1000, 0x1000, 1);
	end("CAM MemMap", 0, "mapped %d bytes %s", va != NULL, va ? bytes(va, 8) : "");
	begin(); CamOsMemUnmap(va, 0x1000); end("CAM MemUnmap", 0, NULL);
	begin(); CamOsMemUnmap((void *)0x1001, 0x1000); end("CAM MemUnmap bad", 0, NULL);
	begin(); fail_open = 1u << MEM; va = CamOsMemMap((void *)0x1000, 0x1000, 0); end("CAM MemMap no device", (uintptr_t)va, NULL);
	begin(); p = CamOsDirectMemPhysToMiu((void *)0x2000); end("CAM DirectMemPhysToMiu", (uintptr_t)p, NULL);
	begin(); p = CamOsDirectMemMiuToPhys((void *)0x3000); end("CAM DirectMemMiuToPhys", (uintptr_t)p, NULL);
	begin(); answer(1, -1); p = CamOsDirectMemPhysToMiu((void *)0x2000); end("CAM DirectMemPhysToMiu fails", (uintptr_t)p, NULL);
	begin(); fail_open = 1u << MSYS; p = CamOsDirectMemMiuToPhys((void *)0x3000); end("CAM DirectMemMiuToPhys no device", (uintptr_t)p, NULL);
	begin(); rc = CamOsMemPhysToMiu(0x2000); end("CAM MemPhysToMiu", (u32)rc, NULL);
	begin(); rc = CamOsMemMiuToPhys(0x3000); end("CAM MemMiuToPhys", (u32)rc, NULL);
	begin(); answer(1, -1); rc = CamOsMemMiuToPhys(0x3000); end("CAM MemMiuToPhys fails", (u32)rc, NULL);
	{
		static const struct { const char *n; int k, rcs[3]; u32 fail; } dm[] = {
			{ "CAM DirectMemAlloc request refused", 1, { -1 }, 0 },
			{ "CAM DirectMemAlloc less given", 3, { 0, 1, 0 }, 0 },
			{ "CAM DirectMemAlloc no MIU address", 2, { 0, -1 }, 0 },
			{ "CAM DirectMemAlloc no msys", 0, { 0 }, 1u << MSYS },
			{ "CAM DirectMemAlloc no mem", 0, { 0 }, 1u << MEM },
			{ "CAM DirectMemAlloc", 0, { 0 }, 0 },
			{ "CAM DirectMemAlloc same name", 0, { 0 }, 0 },
		};
		for (u32 i = 0; i < sizeof(dm) / sizeof(dm[0]); i++) {
			va = miu = (void *)0x11;
			phys = 0x11;
			begin();
			answer(dm[i].k, dm[i].rcs[0], dm[i].rcs[1], dm[i].rcs[2]);
			fail_open = dm[i].fail;
			rc = CamOsDirectMemAlloc("omc-dmem", 0x1000, &va, &phys, &miu);
			end(dm[i].n, rc, "va %s phys %x miu %p bytes %s", va == (void *)0x11 ? "untouched" : va ? "set" : "0",
			    phys, miu, va && va != (void *)0x11 ? bytes(va, 4) : "");
		}
		begin(); rc = CamOsDirectMemStat(); end("CAM DirectMemStat", rc, NULL);
		begin(); rc = CamOsDirectMemRelease((void *)0x7777, 0x1000); end("CAM DirectMemRelease unknown", rc, NULL);
		begin(); rc = CamOsDirectMemRelease(NULL, 0x1000); end("CAM DirectMemRelease NULL", rc, NULL);
		begin(); answer(1, -1); rc = CamOsDirectMemRelease((void *)0x2000, 0x800); end("CAM DirectMemRelease refused", rc, NULL);
		begin(); rc = CamOsDirectMemRelease((void *)0x2000, 0x800); end("CAM DirectMemRelease by phys", rc, NULL);
		begin(); rc = CamOsDirectMemRelease((void *)0x2000, 0x800); end("CAM DirectMemRelease again", rc, NULL);
		begin(); rc = CamOsDirectMemAlloc("omc-dmem2", 0x1000, &va, &phys, &miu); end("CAM DirectMemAlloc 2", rc, NULL);
		begin(); rc = CamOsDirectMemRelease(va, 0x1000); end("CAM DirectMemRelease by va", rc, NULL);
		begin(); fail_open = 1u << MSYS; rc = CamOsDirectMemRelease(va, 0x1000); end("CAM DirectMemRelease no msys", rc, NULL);
	}
	begin(); rc = CamOsPropertySet("k", "v"); end("CAM PropertySet", rc, NULL);
	begin(); rc = CamOsPropertyGet("k", text, "d"); end("CAM PropertyGet", rc, NULL);

	begin(); rc = CamOsTimerInit(text); end("CAM TimerInit", rc, NULL);
	begin(); rc = CamOsTimerAdd(text, 5, NULL, NULL); end("CAM TimerAdd", rc, NULL);
	begin(); rc = CamOsTimerModify(text, 5); end("CAM TimerModify", rc, NULL);
	begin(); rc = CamOsTimerDelete(text); end("CAM TimerDelete", rc, NULL);
	begin(); rc = CamOsTimerDeleteSync(text); end("CAM TimerDeleteSync", rc, NULL);

	/* atomics */
	{
		s32 a = 10;

		begin(); rc = CamOsAtomicRead(&a); end("CAM AtomicRead", rc, NULL);
		begin(); rc = CamOsAtomicRead(NULL); end("CAM AtomicRead NULL", rc, NULL);
		begin(); CamOsAtomicSet(&a, 3); CamOsAtomicSet(NULL, 3); end("CAM AtomicSet", a, NULL);
#define AT(name, call) do { begin(); rc = (call); end(name, rc, "now %d", a); } while (0)
		AT("CAM AtomicAddReturn", CamOsAtomicAddReturn(&a, 4));
		AT("CAM AtomicSubReturn", CamOsAtomicSubReturn(&a, 9));
		AT("CAM AtomicSubAndTest", CamOsAtomicSubAndTest(&a, -2));
		AT("CAM AtomicIncReturn", CamOsAtomicIncReturn(&a));
		AT("CAM AtomicDecReturn", CamOsAtomicDecReturn(&a));
		AT("CAM AtomicIncAndTest", CamOsAtomicIncAndTest(&a));
		AT("CAM AtomicDecAndTest", CamOsAtomicDecAndTest(&a));
		AT("CAM AtomicAddNegative", CamOsAtomicAddNegative(&a, -1));
		AT("CAM AtomicCompareAndSwap hit", CamOsAtomicCompareAndSwap(&a, -1, 0x0f0f));
		AT("CAM AtomicCompareAndSwap miss", CamOsAtomicCompareAndSwap(&a, 5, 6));
		AT("CAM AtomicAndFetch", CamOsAtomicAndFetch(&a, 0x00ff));
		AT("CAM AtomicFetchAnd", CamOsAtomicFetchAnd(&a, 0x0f00));
		a = 0x0ff0;
		AT("CAM AtomicNandFetch", CamOsAtomicNandFetch(&a, 0x00ff));
		AT("CAM AtomicFetchNand", CamOsAtomicFetchNand(&a, 0x0f00));
		AT("CAM AtomicOrFetch", CamOsAtomicOrFetch(&a, 0x1000));
		AT("CAM AtomicFetchOr", CamOsAtomicFetchOr(&a, 0x2));
		AT("CAM AtomicXorFetch", CamOsAtomicXorFetch(&a, 0xffff));
		AT("CAM AtomicFetchXor", CamOsAtomicFetchXor(&a, 0x1));
		AT("CAM AtomicAddReturn NULL", CamOsAtomicAddReturn(NULL, 4));
		AT("CAM AtomicSubAndTest NULL", CamOsAtomicSubAndTest(NULL, 4));
		AT("CAM AtomicIncAndTest NULL", CamOsAtomicIncAndTest(NULL));
		AT("CAM AtomicAddNegative NULL", CamOsAtomicAddNegative(NULL, -4));
		AT("CAM AtomicCompareAndSwap NULL", CamOsAtomicCompareAndSwap(NULL, 0, 1));
		AT("CAM AtomicAndFetch NULL", CamOsAtomicAndFetch(NULL, 1));
		AT("CAM AtomicFetchXor NULL", CamOsAtomicFetchXor(NULL, 1));
	}

	/* id maps and the bit search */
	{
		u32 map[3] = { 0xffffffff, 0x0000ffff, 0x80000000 };
		static const u32 q[][2] = { { 96, 0 }, { 96, 40 }, { 96, 48 }, { 80, 64 }, { 64, 32 }, { 50, 50 }, { 49, 30 },
					    { 96, 95 }, { 32, 0 } };
		for (u32 i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
			char n[64];

			snprintf(n, sizeof(n), "CAM _CamOsFindFirstZeroBit %u from %u", q[i][0], q[i][1]);
			begin(); rc = _CamOsFindFirstZeroBit(map, q[i][0], q[i][1]); end(n, rc, NULL);
		}
		memset(idr, 0, sizeof(idr));
		begin(); rc = CamOsIdrInitEx(idr, 40); end("CAM IdrInitEx", rc, "entries %u", idr[2]);
		static const s32 al[][2] = { { 0, 0 }, { 0, 0 }, { 5, 0 }, { 5, 5 }, { 6, 6 }, { 7, 3 }, { 38, 39 }, { 38, 39 },
					     { 38, 39 }, { 39, 0 }, { 0, 2 } };
		for (u32 i = 0; i < sizeof(al) / sizeof(al[0]); i++) {
			char n[64];

			snprintf(n, sizeof(n), "CAM IdrAlloc %d..%d #%u", al[i][0], al[i][1], i);
			begin(); rc = CamOsIdrAlloc(idr, (void *)(0x1000 + i), al[i][0], al[i][1]); end(n, rc, NULL);
		}
		begin(); rc = CamOsIdrAlloc(idr, NULL, 0, 0); end("CAM IdrAlloc NULL", rc, NULL);
		begin(); p = CamOsIdrFind(idr, 5); end("CAM IdrFind", (uintptr_t)p, NULL);
		begin(); CamOsIdrRemove(idr, 5); p = CamOsIdrFind(idr, 5); end("CAM IdrRemove", (uintptr_t)p, NULL);
		begin(); rc = CamOsIdrAlloc(idr, (void *)0x2000, 3, 0); end("CAM IdrAlloc after remove", rc, NULL);
		begin(); p = CamOsIdrFind(idr, 30); end("CAM IdrFind free", (uintptr_t)p, NULL);
		begin(); CamOsIdrDestroy(idr); CamOsIdrDestroy(NULL); end("CAM IdrDestroy", 0, NULL);
		memset(idr, 0, sizeof(idr));
		begin(); rc = CamOsIdrInit(idr); end("CAM IdrInit", rc, "entries %u", idr[2]);
		begin(); rc = CamOsIdrAlloc(idr, (void *)1, 0x3ffe, 0); end("CAM IdrAlloc default high", rc, NULL);
		CamOsIdrDestroy(idr);
		begin(); rc = CamOsIdrInit(NULL); end("CAM IdrInit NULL", rc, NULL);
		begin(); rc = CamOsIdrAlloc(NULL, (void *)1, 0, 0); end("CAM IdrAlloc no map", rc, NULL);
		begin(); p = CamOsIdrFind(NULL, 1); CamOsIdrRemove(NULL, 1); end("CAM IdrFind no map", (uintptr_t)p, NULL);
	}

	list_case("CAM ListSort 1", 1, 5);
	list_case("CAM ListSort 2", 2, 5);
	list_case("CAM ListSort 23", 23, 6);
	list_case("CAM ListSort 600", 600, 50);
	{
		struct node head = { &head, &head };

		begin(); CamOsListSort(NULL, &head, by_key); end("CAM ListSort empty", 0, "same %d", head.next == &head);
	}

	begin(); memset(dram, 0xee, sizeof(dram)); rc = CamOsDramInfo((cam_dram *)dram);
	end("CAM DramInfo", rc, "%08x %08x", dram[0], dram[1]);
	begin(); rc = CamOsDramInfo(NULL); end("CAM DramInfo NULL", rc, NULL);
	begin(); rc = CamOsPhysMemSize(); end("CAM PhysMemSize", rc, NULL);
	begin(); rc = CamOsChipId(); end("CAM ChipId", rc, NULL);
	begin(); rc = CamOsChipRevision(); end("CAM ChipRevision", rc, NULL);
	begin(); rc = CamOsIrqRequest(5, NULL, "x", NULL); end("CAM IrqRequest", rc, NULL);
	begin(); CamOsIrqFree(5, NULL); end("CAM IrqFree", 0, NULL);
	begin(); CamOsIrqEnable(5); end("CAM IrqEnable", 0, NULL);
	begin(); CamOsIrqDisable(5); end("CAM IrqDisable", 0, NULL);
	begin(); rc = CamOsInInterrupt(); end("CAM InInterrupt", rc, NULL);
	begin(); CamOsMemoryBarrier(); end("CAM MemoryBarrier", 0, NULL);
	begin(); CamOsSmpMemoryBarrier(); end("CAM SmpMemoryBarrier", 0, NULL);
	begin(); CamOsCallStack(); end("CAM CallStack", 0, "first %.26s", said);
	in_child("CAM Panic", cam_panic);
	begin(); end("CAM version string", 0, "%s", cam_os_wrapper_version_string);
	begin(); end("CAM Version", 0, "%s", CamOsVersion());

	/* work queues: made without a running worker (its 2 KB stack is refused), so no work runs */
	{
		void *wq = NULL;

		ran = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		begin(); rc = CamOsWorkQueueCreate(&wq, "omc-wq", 2); end("CAM WorkQueueCreate", rc, "took %s made %d", took(&t0), wq != NULL);
		begin(); rc = CamOsWorkQueueAdd(wq, wq_fn, (void *)1, 0); usleep(30000); end("CAM WorkQueueAdd", rc, "ran %d", ran);
		begin(); rc = CamOsWorkQueueAdd(wq, wq_fn, (void *)2, 10); end("CAM WorkQueueAdd delayed", rc, NULL);
		begin(); rc = CamOsWorkQueueAdd(wq, wq_fn, (void *)3, 0); end("CAM WorkQueueAdd full", rc, NULL);
		begin(); rc = CamOsWorkQueueCancel(wq, (void *)1); end("CAM WorkQueueCancel", rc, NULL);
		begin(); rc = CamOsWorkQueueCancel(wq, (void *)2); end("CAM WorkQueueCancel delayed", rc, NULL);
		begin(); rc = CamOsWorkQueueAdd(wq, wq_fn, (void *)4, 0); end("CAM WorkQueueAdd after cancel", rc, NULL);
		begin(); rc = CamOsWorkQueueDestroy(wq); end("CAM WorkQueueDestroy", rc, "ran %d", ran);
		begin(); rc = CamOsWorkQueueDestroy(NULL); end("CAM WorkQueueDestroy NULL", rc, NULL);
	}
}

/* ---- the run ------------------------------------------------------------------------------------------------------- */

static const char *const ours[] = { "libmi_sys.so", "libmi_rgn.so", "libmi_common.so", "libcam_os_wrapper.so" };

int main(int argc, char **argv)
{
	char path[200];
	int memfd;

	if (argc < 2 || (strcmp(argv[1], "ours") && strcmp(argv[1], "vendor"))) {
		fprintf(stderr, "usage: libcorecalls vendor|ours\n");
		return 2;
	}
	/* ours: the libraries put beside this program are moved to a directory of their own and found first */
	if (strcmp(argv[1], "ours") == 0 && !getenv("OMC_LIBCORE")) {
		mkdir("/tmp/omc-libcore", 0755);
		for (int i = 0; i < 4; i++) {
			snprintf(path, sizeof(path), "/tmp/omc-libcore/%s", ours[i]);
			rename(ours[i], path);
		}
		setenv("LD_LIBRARY_PATH", "/tmp/omc-libcore", 1);
		setenv("OMC_LIBCORE", "1", 1);
		execv("/proc/self/exe", argv);
		perror("execv");
		return 1;
	}
	const char *tmp = getenv("OMC_TMP") ? getenv("OMC_TMP") : "/tmp";
	char said_path[200];

	snprintf(memfile, sizeof(memfile), "%s/omc-libcore.mem", tmp);
	snprintf(said_path, sizeof(said_path), "%s/omc-libcore.said", tmp);
	if (mmap(ARENA, 0x10000, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != ARENA)
		return 1;
	memfd = syscall(SYS_openat, AT_FDCWD, MEMFILE, O_RDWR | O_CREAT | O_TRUNC, 0600);
	for (int i = 0; i < 0x4000; i++) {
		u8 b = i * 3 + 1;

		if (pwrite(memfd, &b, 1, i) != 1)
			return 1;
	}
	syscall(SYS_close, memfd);
	capfd = syscall(SYS_openat, AT_FDCWD, said_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	setvbuf(stdout, NULL, _IOFBF, 1 << 16);

	{
		int null = syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDONLY, 0);

		dup2(null, 0); /* Scanf and GetChar read an empty stdin */
		syscall(SYS_close, null);
	}
	sys_cases();
	in_child("SYS child opens again", child_reopens);
	in_child("SYS fd table full", table_full);
	rgn_cases();
	begin();
	{
		int rc = MI_SYS_Exit(0);

		end("SYS Exit", rc, NULL);
	}
	in_child_case(rgn_opens_after_exit);
	common_cases();
	cam_cases();
	syscall(SYS_unlinkat, AT_FDCWD, MEMFILE, 0);
	syscall(SYS_unlinkat, AT_FDCWD, said_path, 0);
	return 0;
}
