// SPDX-License-Identifier: MIT-0
/*
 * libcam_os_wrapper: SigmaStar's CamOs interface in user space, ours in place of the vendor's libcam_os_wrapper.so of
 * the YIZHAN 4K camera (SigmaStar SSC8836 / Mercury6), for the vendor's callers unchanged. The interface and every
 * answer: docs/firmware/components/mi-user-abi.md §7.
 *
 * The lock-like objects live in the caller's memory: a mark word, then the C library's object. An object without the
 * mark is not made: Init makes it (under one lock of the library, so two threads cannot make it twice), Mutex and Spin
 * make it at their first use, the others refuse. What exists only in a kernel (jiffies, IRQs, caches, timers, kernel
 * addresses) answers as the vendor's does and says so.
 *
 * Where ours differs from the vendor's:
 * - CamOsMutexTryLock on a held mutex answers RESOURCE_BUSY, with no print.
 * - The work queues run work: the worker has a stack the C library accepts, and the queue's lock is held in step.
 * - CamOsThreadCreate whose pthread_create fails answers FAIL and gives no handle.
 * - CamOsPrintString prints its string as it is, not as a format.
 * - CamOsRwsemTryDownRead / TryDownWrite on a lock not made answer FAIL.
 * - An id map and the file reads that the vendor's overran are bounded (the last item's three cases).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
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
#include <sys/syscall.h>
#include <sys/time.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;

enum { OK = 0, FAIL = -1, PARAM_ERR = -2, ALLOCMEM_FAIL = -3, TIMEOUT = -4, RESOURCE_BUSY = -5 };

#define MADE 0x55AA5AA5u /* the mark of a made object */

/* the interface's version, and the library's own name with it */
const char cam_os_wrapper_version_string[] = "OpenMicroCam cam_os_wrapper version: wrapper.v1.0.37";

char *CamOsVersion(void)
{
	return "v1.0.37";
}

void CamOsPrintf(const char *fmt, ...);

/* the one lock under which objects are made */
static pthread_mutex_t making = PTHREAD_MUTEX_INITIALIZER;

static void say(const char *fn, const char *what)
{
	CamOsPrintf("%s: %s\n", fn, what);
}

#define KERNEL_ONLY(fn) say(fn, "not supported in user space")

/* ---- text in and out --------------------------------------------------------------------------------------------- */

void CamOsPrintf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stdout, fmt, ap);
	va_end(ap);
}

/* the string is printed as it is (the vendor's goes to printf as its format, and a `%` in it reads arguments) */
void CamOsPrintString(const char *s)
{
	fputs(s, stdout);
}

s32 CamOsScanf(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vfscanf(stdin, fmt, ap);
	va_end(ap);
	return n;
}

s32 CamOsGetChar(void)
{
	return getc(stdin);
}

s32 CamOsSnprintf(char *buf, u32 size, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return n;
}

char *CamOsStrError(s32 err)
{
	return strerror(err);
}

long CamOsStrtol(const char *s, char **end, s32 base)
{
	return strtol(s, end, base);
}

unsigned long CamOsStrtoul(const char *s, char **end, s32 base)
{
	return strtoul(s, end, base);
}

unsigned long long CamOsStrtoull(const char *s, char **end, s32 base)
{
	return strtoull(s, end, base);
}

/*
 * A dump of memory: a header, then one line a 16-byte row of the memory's own addresses — the row's address, the bytes
 * in hex with a gap before each half, and the printable ones between bars. A row the dump starts or ends inside is
 * blank where it has no bytes.
 */
#define HEX_AT 10  /* the hex columns after "%08X  " */
#define TEXT_AT 62 /* the 16 text cells, after "  |" */
#define LINE 80

static void hex_cell(char *line, int *at, unsigned i, const char *text)
{
	if (i % 8 == 0)
		*at += snprintf(line + *at, LINE - *at, " ");
	*at += snprintf(line + *at, LINE - *at, "%s", text);
}

static void hex_line_out(char *line)
{
	line[59] = ' ';
	line[60] = ' ';
	line[61] = '|';
	line[78] = '|';
	CamOsPrintf("%s\n", line);
}

void CamOsHexdump(char *buf, u32 size)
{
	char line[LINE] = { 0 };
	const u8 *p = (const u8 *)buf;
	int at = 0;
	unsigned i;

	CamOsPrintf("\nOffset(h)  00 01 02 03 04 05 06 07  08 09 0A 0B 0C 0D 0E 0F\n"
		    "-----------------------------------------------------------\n");
	if ((uintptr_t)p % 16) {
		at = snprintf(line, LINE, "%08X  ", (unsigned)((uintptr_t)p & ~15u));
		for (i = 0; i < (uintptr_t)p % 16; i++) {
			hex_cell(line, &at, i, "   ");
			line[TEXT_AT + i] = ' ';
		}
	}
	for (u32 n = 0; n < size; n++, p++) {
		unsigned col = (uintptr_t)p % 16;
		char hex[4];

		if (col == 0)
			at = snprintf(line, LINE, "%08X  ", (unsigned)(uintptr_t)p);
		snprintf(hex, sizeof(hex), "%02X ", *p);
		hex_cell(line, &at, col, hex);
		line[TEXT_AT + col] = *p >= 0x20 && *p <= 0x7e ? *p : '.';
		if (col == 15) {
			hex_line_out(line);
		} else if (n == size - 1) {
			for (i = col + 1; i < 16; i++) {
				at += snprintf(line + at, LINE - at, "   ");
				line[TEXT_AT + i] = ' ';
			}
			if (col + 1 < 9)
				at += snprintf(line + at, LINE - at, " ");
			hex_line_out(line);
		}
	}
	CamOsPrintf("\n");
}

/* ---- time -------------------------------------------------------------------------------------------------------- */

typedef struct {
	u32 sec, nsec;
} cam_time;

void CamOsMsSleep(u32 ms)
{
	usleep((ms + 9) / 10 * 10000);
}

void CamOsUsSleep(u32 us)
{
	usleep(us);
}

void CamOsGetTimeOfDay(cam_time *t)
{
	struct timeval tv;

	if (!t)
		return;
	gettimeofday(&tv, NULL);
	t->sec = tv.tv_sec;
	t->nsec = tv.tv_usec * 1000;
}

void CamOsSetTimeOfDay(const cam_time *t)
{
	struct timeval tv;

	if (!t)
		return;
	tv.tv_sec = t->sec;
	tv.tv_usec = t->nsec / 1000;
	settimeofday(&tv, NULL);
}

void CamOsGetMonotonicTime(cam_time *t)
{
	clock_gettime(CLOCK_MONOTONIC, (struct timespec *)t);
}

/* end − start in seconds (the seconds alone), ms, µs or ns (unit 0..3); the nanoseconds' difference truncated to the unit */
s64 CamOsTimeDiff(const cam_time *start, const cam_time *end, u32 unit)
{
	static const s64 per_sec[] = { 1, 1000, 1000000, 1000000000 };
	s64 sec, nsec;

	if (!start || !end || unit > 3)
		return 0;
	sec = (s64)end->sec - start->sec;
	if (unit == 0)
		return sec;
	nsec = (s64)end->nsec - start->nsec;
	return sec * per_sec[unit] + nsec / (1000000000 / per_sec[unit]);
}

static void spin_for(u32 n, u32 unit)
{
	cam_time from = { 0 }, now = { 0 };

	CamOsGetMonotonicTime(&from);
	do
		CamOsGetMonotonicTime(&now);
	while (CamOsTimeDiff(&from, &now, unit) < n);
}

void CamOsMsDelay(u32 ms)
{
	spin_for(ms, 1);
}

void CamOsUsDelay(u32 us)
{
	spin_for(us, 2);
}

u64 CamOsMathDivU64(u64 n, u64 d, u64 *remainder)
{
	if (!d) {
		raise(SIGFPE);
		return 0;
	}
	if (remainder)
		*remainder = n % d;
	return n / d;
}

s64 CamOsMathDivS64(s64 n, s64 d, s64 *remainder)
{
	if (!d) {
		raise(SIGFPE);
		return 0;
	}
	if (remainder)
		*remainder = n % d;
	return n / d;
}

u64 CamOsGetTimeInMs(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (s64)t.tv_sec * 1000 + CamOsMathDivU64((s64)t.tv_nsec, 1000000, NULL);
}

/* a deadline `ms` from now on `clock`, for the timed waits */
static struct timespec after_ms(clockid_t clock, u32 ms, const char *fn)
{
	struct timespec t = { 0 };
	s64 ns;

	if (clock_gettime(clock, &t) == -1)
		say(fn, "clock_gettime failed");
	ns = (s64)ms * 1000000 + t.tv_nsec;
	t.tv_sec += ns / 1000000000;
	t.tv_nsec = ns % 1000000000;
	return t;
}

u32 CamOsGetJiffies(void) { KERNEL_ONLY(__func__); return 0; }
u32 CamOsGetHz(void) { KERNEL_ONLY(__func__); return 0; }
u32 CamOsJiffiesToMs(u32 j) { KERNEL_ONLY(__func__); return 0; }
u32 CamOsMsToJiffies(u32 ms) { KERNEL_ONLY(__func__); return 0; }
u32 CamOsJiffiesDiff(u32 a, u32 b) { KERNEL_ONLY(__func__); return 0; }

/* ---- threads ----------------------------------------------------------------------------------------------------- */

typedef struct {
	u32 priority; /* 1..70: a nice level; 71..100: round-robin real time; 0: the default */
	u32 stack;
	char *name;
} cam_thread_attr;

int CamOsTsemInit(void *t, u32 value);
int CamOsTsemDeinit(void *t);
void CamOsTsemUp(void *t);
int CamOsTsemTimedDown(void *t, u32 ms);
int CamOsThreadSetName(void *t, const char *name);

/* the handle CamOsThreadCreate gives: the thread, its entry, and its kernel id once the thread has started */
struct cam_thread {
	pthread_t id;
	void *(*entry)(void *);
	void *arg;
	u32 tid;
	u32 started[5]; /* a CamOsTsem the thread raises when its tid is known */
};

static int nice_of(u32 priority)
{
	if (priority == 0)
		return 0;
	return priority <= 50 ? 19 - (int)(priority * 19 / 50) : 50 - (int)priority;
}

static int rr_of(u32 priority)
{
	if (priority < 95)
		return (priority * 93 - 6603) / 23 + 1;
	return priority > 98 ? 99 : (int)priority;
}

u32 CamOsThreadGetID(void)
{
	return syscall(SYS_gettid);
}

static void *thread_start(void *p)
{
	struct cam_thread *t = p;

	t->tid = CamOsThreadGetID();
	CamOsTsemUp(t->started);
	return t->entry ? t->entry(t->arg) : NULL;
}

/* pthread_create refused: the handle's record goes, there is no thread to join */
static int thread_not_made(struct cam_thread *t)
{
	say("CamOsThreadCreate", "the thread is not made");
	CamOsTsemDeinit(t->started);
	free(t);
	return FAIL;
}

int CamOsThreadCreate(struct cam_thread **handle, const cam_thread_attr *a, void *(*entry)(void *), void *arg)
{
	struct cam_thread *t;
	pthread_attr_t attr;
	int rc = OK;

	*handle = NULL;
	t = calloc(sizeof(*t), 1);
	if (!t) {
		say(__func__, "no memory for the handle");
		return ALLOCMEM_FAIL;
	}
	t->entry = entry;
	t->arg = arg;
	CamOsTsemInit(t->started, 0);
	if (!a) {
		if (pthread_create(&t->id, NULL, thread_start, t))
			return thread_not_made(t);
		*handle = t;
		return OK;
	}

	pthread_attr_init(&attr);
	if (a->priority >= 71 && a->priority <= 100) {
		struct sched_param sp;

		pthread_attr_getschedparam(&attr, &sp);
		pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
		pthread_attr_setschedpolicy(&attr, SCHED_RR);
		sp.sched_priority = rr_of(a->priority);
		if (pthread_attr_setschedparam(&attr, &sp)) {
			say(__func__, "the priority is refused");
			rc = FAIL;
		}
	}
	if (rc == OK && a->stack && pthread_attr_setstacksize(&attr, a->stack)) {
		say(__func__, "the stack size is refused");
		rc = FAIL;
	}
	if (rc == OK && pthread_create(&t->id, &attr, thread_start, t)) {
		pthread_attr_destroy(&attr);
		return thread_not_made(t);
	}
	pthread_attr_destroy(&attr);

	if (a->name)
		CamOsThreadSetName(t, a->name);
	if (a->priority >= 1 && a->priority <= 70) {
		if (CamOsTsemTimedDown(t->started, 1000) == OK && t->tid)
			setpriority(PRIO_PROCESS, t->tid, nice_of(a->priority));
		else
			say(__func__, "the priority is not set: the thread did not start");
	}
	*handle = t;
	return rc;
}

int CamOsThreadChangePriority(struct cam_thread *t, u32 priority)
{
	struct sched_param sp = { 0 };

	if (t && priority <= 70) {
		setpriority(PRIO_PROCESS, t->tid, nice_of(priority));
		if (pthread_setschedparam(t->id, SCHED_OTHER, &sp)) {
			say(__func__, "the scheduler is refused");
			return FAIL;
		}
		return OK;
	}
	if (!t || priority < 71 || priority > 100)
		return PARAM_ERR;
	sp.sched_priority = rr_of(priority);
	if (pthread_setschedparam(t->id, SCHED_RR, &sp)) {
		say(__func__, "the priority is refused");
		return FAIL;
	}
	return OK;
}

int CamOsThreadJoin(struct cam_thread *t)
{
	if (!t)
		return PARAM_ERR;
	if (t->id)
		pthread_join(t->id, NULL);
	free(t);
	return OK;
}

int CamOsThreadSetName(void *handle, const char *name)
{
	struct cam_thread *t = handle;

	if (!t || !t->id || strlen(name) >= 16 || pthread_setname_np(t->id, name))
		return PARAM_ERR;
	return OK;
}

/* a handle without a thread names the calling one */
int CamOsThreadGetName(struct cam_thread *t, char *name, u32 len)
{
	if (!name || len < 16)
		return PARAM_ERR;
	return pthread_getname_np(t && t->id ? t->id : pthread_self(), name, len) ? PARAM_ERR : OK;
}

int CamOsThreadSchedule(u8 interruptible, u32 ms) { KERNEL_ONLY(__func__); return FAIL; }
int CamOsThreadWakeUp(void *t) { KERNEL_ONLY(__func__); return FAIL; }
int CamOsThreadStop(void *t) { KERNEL_ONLY(__func__); return FAIL; }
int CamOsThreadShouldStop(void) { KERNEL_ONLY(__func__); return FAIL; }

/* ---- the lock-like objects --------------------------------------------------------------------------------------- */

struct cam_mutex {
	u32 mark;
	pthread_mutex_t m;
};

struct cam_tsem {
	u32 mark;
	sem_t s;
};

struct cam_rwsem {
	u32 mark;
	pthread_rwlock_t l;
};

struct cam_tcond {
	u32 mark;
	pthread_mutex_t m;
	pthread_cond_t c;
};

struct cam_spin {
	u32 mark;
	pthread_spinlock_t s;
};

int CamOsMutexInit(struct cam_mutex *m)
{
	int rc = OK;

	if (!m)
		return PARAM_ERR;
	if (m->mark == MADE) {
		say(__func__, "already made");
		return FAIL;
	}
	pthread_mutex_lock(&making);
	if (m->mark != MADE) {
		if (pthread_mutex_init(&m->m, NULL) == 0) {
			m->mark = MADE;
		} else {
			say(__func__, "pthread_mutex_init failed");
			rc = FAIL;
		}
	}
	pthread_mutex_unlock(&making);
	return rc;
}

int CamOsMutexDestroy(struct cam_mutex *m)
{
	if (!m)
		return PARAM_ERR;
	if (m->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	pthread_mutex_destroy(&m->m);
	m->mark = 0;
	return OK;
}

int CamOsMutexLock(struct cam_mutex *m)
{
	if (!m)
		return PARAM_ERR;
	if (m->mark != MADE)
		CamOsMutexInit(m);
	if (pthread_mutex_lock(&m->m)) {
		say(__func__, "lock failed");
		return FAIL;
	}
	return OK;
}

/* a mutex another thread holds answers RESOURCE_BUSY: trylock's EBUSY (the vendor's tests for EAGAIN, which it never
 * gives, and answers FAIL with a print) */
int CamOsMutexTryLock(struct cam_mutex *m)
{
	int e;

	if (!m)
		return PARAM_ERR;
	if (m->mark != MADE)
		CamOsMutexInit(m);
	e = pthread_mutex_trylock(&m->m);
	if (e == 0)
		return OK;
	if (e == EBUSY)
		return RESOURCE_BUSY;
	say(__func__, "trylock failed");
	return FAIL;
}

int CamOsMutexUnlock(struct cam_mutex *m)
{
	if (!m)
		return PARAM_ERR;
	if (m->mark != MADE)
		CamOsMutexInit(m);
	if (pthread_mutex_unlock(&m->m)) {
		say(__func__, "unlock failed");
		return FAIL;
	}
	return OK;
}

int CamOsTsemInit(void *p, u32 value)
{
	struct cam_tsem *t = p;
	int rc = OK;

	if (!t)
		return PARAM_ERR;
	if (t->mark == MADE) {
		say(__func__, "already made");
		return FAIL;
	}
	pthread_mutex_lock(&making);
	if (sem_init(&t->s, 1, value) == 0) {
		t->mark = MADE;
	} else {
		CamOsPrintf("%s: sem_init failed, errno %d\n", __func__, errno);
		rc = FAIL;
	}
	pthread_mutex_unlock(&making);
	return rc;
}

int CamOsTsemDeinit(void *p)
{
	struct cam_tsem *t = p;
	int e;

	if (!t)
		return PARAM_ERR;
	if (t->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	e = sem_destroy(&t->s);
	t->mark = 0;
	return e ? FAIL : OK;
}

/* without the mark these only complain: the semaphore is neither raised nor waited on */
void CamOsTsemUp(void *p)
{
	struct cam_tsem *t = p;

	if (!t)
		return;
	if (t->mark == MADE)
		sem_post(&t->s);
	else
		say(__func__, "not made");
}

void CamOsTsemDown(void *p)
{
	struct cam_tsem *t = p;

	if (!t)
		return;
	if (t->mark == MADE)
		sem_wait(&t->s);
	else
		say(__func__, "not made");
}

int CamOsTsemDownInterruptible(struct cam_tsem *t)
{
	if (!t)
		return PARAM_ERR;
	if (t->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	sem_wait(&t->s);
	return OK;
}

int CamOsTsemTimedDown(void *p, u32 ms)
{
	struct cam_tsem *t = p;
	struct timespec until;

	if (!t)
		return PARAM_ERR;
	until = after_ms(CLOCK_REALTIME, ms, __func__);
	if (t->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	if (sem_timedwait(&t->s, &until) == 0)
		return OK;
	if (errno == ETIMEDOUT)
		return TIMEOUT;
	say(__func__, "wait failed");
	return FAIL;
}

int CamOsTsemTryDown(struct cam_tsem *t)
{
	if (!t)
		return PARAM_ERR;
	if (t->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	if (sem_trywait(&t->s) == 0)
		return OK;
	if (errno == EAGAIN)
		return RESOURCE_BUSY;
	say(__func__, "trywait failed");
	return FAIL;
}

int CamOsRwsemInit(struct cam_rwsem *r)
{
	int rc = OK;

	if (!r)
		return PARAM_ERR;
	if (r->mark == MADE) {
		say(__func__, "already made");
		return FAIL;
	}
	pthread_mutex_lock(&making);
	if (pthread_rwlock_init(&r->l, NULL) == 0) {
		r->mark = MADE;
	} else {
		say(__func__, "pthread_rwlock_init failed");
		rc = FAIL;
	}
	pthread_mutex_unlock(&making);
	return rc;
}

int CamOsRwsemDeinit(struct cam_rwsem *r)
{
	int e;

	if (!r)
		return PARAM_ERR;
	if (r->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	e = pthread_rwlock_destroy(&r->l);
	r->mark = 0;
	return e ? FAIL : OK;
}

static void rw_do(struct cam_rwsem *r, int (*op)(pthread_rwlock_t *), const char *fn)
{
	if (!r)
		return;
	if (r->mark == MADE)
		op(&r->l);
	else
		say(fn, "not made");
}

void CamOsRwsemUpRead(struct cam_rwsem *r) { rw_do(r, pthread_rwlock_unlock, __func__); }
void CamOsRwsemUpWrite(struct cam_rwsem *r) { rw_do(r, pthread_rwlock_unlock, __func__); }
void CamOsRwsemDownRead(struct cam_rwsem *r) { rw_do(r, pthread_rwlock_rdlock, __func__); }
void CamOsRwsemDownWrite(struct cam_rwsem *r) { rw_do(r, pthread_rwlock_wrlock, __func__); }

/* a lock not made answers FAIL (the vendor's answers OK with nothing taken) */
static int rw_try(struct cam_rwsem *r, int (*op)(pthread_rwlock_t *), const char *fn)
{
	int e;

	if (!r)
		return PARAM_ERR;
	if (r->mark != MADE) {
		say(fn, "not made");
		return FAIL;
	}
	e = op(&r->l);
	if (e == 0)
		return OK;
	if (e == EBUSY)
		return RESOURCE_BUSY;
	say(fn, "trylock failed");
	return FAIL;
}

int CamOsRwsemTryDownRead(struct cam_rwsem *r) { return rw_try(r, pthread_rwlock_tryrdlock, __func__); }
int CamOsRwsemTryDownWrite(struct cam_rwsem *r) { return rw_try(r, pthread_rwlock_trywrlock, __func__); }

int CamOsTcondInit(struct cam_tcond *c)
{
	pthread_condattr_t attr;
	int rc = OK;

	if (!c)
		return PARAM_ERR;
	if (c->mark == MADE) {
		say(__func__, "already made");
		return FAIL;
	}
	pthread_mutex_lock(&making);
	if (pthread_condattr_init(&attr) || pthread_condattr_setclock(&attr, CLOCK_MONOTONIC)) {
		say(__func__, "the monotonic clock is refused");
		rc = FAIL;
	}
	if (pthread_cond_init(&c->c, &attr)) {
		say(__func__, "pthread_cond_init failed");
		rc = FAIL;
	}
	if (pthread_mutex_init(&c->m, NULL) == 0) {
		c->mark = MADE;
	} else {
		say(__func__, "pthread_mutex_init failed");
		rc = FAIL;
	}
	pthread_mutex_unlock(&making);
	return rc;
}

int CamOsTcondDeinit(struct cam_tcond *c)
{
	if (!c)
		return PARAM_ERR;
	if (c->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	pthread_cond_destroy(&c->c);
	pthread_mutex_destroy(&c->m);
	c->mark = 0;
	return OK;
}

/* signal, broadcast and the wait each take the condition's own mutex around the call */
static void tcond_do(struct cam_tcond *c, int (*op)(pthread_cond_t *), const char *fn)
{
	if (!c)
		return;
	if (c->mark != MADE) {
		say(fn, "not made");
		return;
	}
	pthread_mutex_lock(&c->m);
	op(&c->c);
	pthread_mutex_unlock(&c->m);
}

void CamOsTcondSignal(struct cam_tcond *c) { tcond_do(c, pthread_cond_signal, __func__); }
void CamOsTcondSignalAll(struct cam_tcond *c) { tcond_do(c, pthread_cond_broadcast, __func__); }

void CamOsTcondWait(struct cam_tcond *c)
{
	if (!c)
		return;
	if (c->mark != MADE) {
		say(__func__, "not made");
		return;
	}
	pthread_mutex_lock(&c->m);
	pthread_cond_wait(&c->c, &c->m);
	pthread_mutex_unlock(&c->m);
}

int CamOsTcondTimedWait(struct cam_tcond *c, u32 ms)
{
	struct timespec until;
	int e;

	if (!c)
		return PARAM_ERR;
	if (c->mark != MADE) {
		say(__func__, "not made");
		return FAIL;
	}
	until = after_ms(CLOCK_MONOTONIC, ms, __func__);
	pthread_mutex_lock(&c->m);
	e = pthread_cond_timedwait(&c->c, &c->m, &until);
	pthread_mutex_unlock(&c->m);
	if (e == 0)
		return OK;
	if (e == ETIMEDOUT)
		return TIMEOUT;
	say(__func__, "wait failed");
	return FAIL;
}

int CamOsTcondWaitInterruptible(struct cam_tcond *c)
{
	CamOsTcondWait(c);
	return OK;
}

int CamOsTcondTimedWaitInterruptible(struct cam_tcond *c, u32 ms)
{
	return CamOsTcondTimedWait(c, ms);
}

int CamOsTcondWaitActive(struct cam_tcond *c) { KERNEL_ONLY(__func__); return FAIL; }

int CamOsSpinInit(struct cam_spin *s)
{
	if (!s)
		return PARAM_ERR;
	if (s->mark == MADE) {
		say(__func__, "already made");
		return FAIL;
	}
	pthread_mutex_lock(&making);
	if (s->mark != MADE) {
		pthread_spin_init(&s->s, PTHREAD_PROCESS_PRIVATE);
		s->mark = MADE;
	}
	pthread_mutex_unlock(&making);
	return OK;
}

int CamOsSpinLock(struct cam_spin *s)
{
	if (!s)
		return PARAM_ERR;
	if (s->mark != MADE)
		CamOsSpinInit(s);
	pthread_spin_lock(&s->s);
	return OK;
}

int CamOsSpinUnlock(struct cam_spin *s)
{
	if (!s)
		return PARAM_ERR;
	if (s->mark != MADE)
		CamOsSpinInit(s);
	pthread_spin_unlock(&s->s);
	return OK;
}

int CamOsSpinLockIrqSave(void *s) { KERNEL_ONLY(__func__); return FAIL; }
int CamOsSpinUnlockIrqRestore(void *s) { KERNEL_ONLY(__func__); return FAIL; }

/* ---- memory ------------------------------------------------------------------------------------------------------ */

void *CamOsMemAlloc(u32 size) { return malloc(size); }
void *CamOsMemAllocAtomic(u32 size) { return malloc(size); }
void *CamOsMemCalloc(u32 n, u32 size) { return calloc(n, size); }
void *CamOsMemCallocAtomic(u32 n, u32 size) { return calloc(n, size); }
void *CamOsMemRealloc(void *p, u32 size) { return realloc(p, size); }
void *CamOsMemReallocAtomic(void *p, u32 size) { return realloc(p, size); }

void CamOsMemRelease(void *p)
{
	if (p)
		free(p);
}

u32 CamOsCopyFromUpperLayer(void *to, const void *from, u32 len)
{
	memcpy(to, from, len);
	return 0;
}

u32 CamOsCopyToUpperLayer(void *to, const void *from, u32 len)
{
	memcpy(to, from, len);
	return 0;
}

void CamOsMemFlush(void *p, u32 size) { KERNEL_ONLY(__func__); }
void CamOsMemFlushExt(void *va, void *pa, u32 size) { KERNEL_ONLY(__func__); }
void CamOsMemInvalidate(void *p, u32 size) { KERNEL_ONLY(__func__); }
void CamOsMiuPipeFlush(void) { KERNEL_ONLY(__func__); }
void *CamOsMemPhysToVirt(void *p) { KERNEL_ONLY(__func__); return NULL; }
void *CamOsMemVirtToPhys(void *p) { KERNEL_ONLY(__func__); return NULL; }
void *CamOsDirectMemPhysToVirt(void *p) { KERNEL_ONLY(__func__); return NULL; }
void *CamOsDirectMemVirtToPhys(void *p) { KERNEL_ONLY(__func__); return NULL; }
void *CamOsMemFromUserModeMap(void *p, u32 size) { KERNEL_ONLY(__func__); return NULL; }
void CamOsMemFromUserModeUnmap(void *p, u32 size) { KERNEL_ONLY(__func__); }
int CamOsMemCacheCreate(void *c, char *name, u32 size, u8 align) { KERNEL_ONLY(__func__); return FAIL; }
void CamOsMemCacheDestroy(void *c) { KERNEL_ONLY(__func__); }
void *CamOsMemCacheAlloc(void *c) { KERNEL_ONLY(__func__); return NULL; }
void *CamOsMemCacheAllocAtomic(void *c) { KERNEL_ONLY(__func__); return NULL; }
void CamOsMemCacheFree(void *c, void *p) { KERNEL_ONLY(__func__); }

#define DEV_OPEN (O_RDWR | O_SYNC)

/* a physical range mapped through /dev/mem; the cache flag is not used */
void *CamOsMemMap(void *phys, u32 size, u8 cached)
{
	int fd = open("/dev/mem", DEV_OPEN);
	void *va;

	if (fd < 0) {
		fprintf(stderr, "%s: cannot open /dev/mem\n", __func__);
		return NULL;
	}
	va = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(uintptr_t)phys);
	close(fd);
	return va == MAP_FAILED ? NULL : va;
}

void CamOsMemUnmap(void *va, u32 size)
{
	if (munmap(va, size))
		fprintf(stderr, "%s: munmap %p size %u: %s\n", __func__, va, size, strerror(errno));
}

/*
 * Memory from the msys driver's reserve (/dev/msys), mapped through /dev/mem. The driver's request record is the one
 * of its 0x4D530100 interface version: a name of 32 bytes and a 64-bit kernel address.
 */
#define MSYS_VERSION 0x4D530100u
#define MSYS_REQUEST_DMEM 0x5310
#define MSYS_RELEASE_DMEM 0x5311
#define MSYS_PHYS_TO_MIU 0x5313
#define MSYS_MIU_TO_PHYS 0x5314

struct msys_dmem {
	u32 version;
	char name[32];
	u32 length;
	u64 phys;
	u64 kvirt;
	u32 option;
	u32 size;
};

struct msys_addr {
	u32 version;
	u64 addr;
	u32 size;
} __attribute__((packed));

_Static_assert(sizeof(struct msys_dmem) == 0x40, "msys request");
_Static_assert(sizeof(struct msys_addr) == 0x10, "msys address");

/* the msys driver's translation of one address; 0 when it refuses */
static u32 msys_translate(unsigned long cmd, u32 addr, const char *fn)
{
	struct msys_addr a = { MSYS_VERSION, addr, sizeof(a) };
	int fd = open("/dev/msys", DEV_OPEN);
	u32 out = 0;

	if (fd < 0) {
		fprintf(stderr, "%s: cannot open /dev/msys\n", fn);
		return 0;
	}
	if (ioctl(fd, cmd, &a) == 0)
		out = a.addr;
	else
		fprintf(stderr, "%s: the msys driver refused the address\n", fn);
	close(fd);
	return out;
}

void *CamOsDirectMemPhysToMiu(void *p) { return (void *)(uintptr_t)msys_translate(MSYS_PHYS_TO_MIU, (uintptr_t)p, __func__); }
void *CamOsDirectMemMiuToPhys(void *p) { return (void *)(uintptr_t)msys_translate(MSYS_MIU_TO_PHYS, (uintptr_t)p, __func__); }
u32 CamOsMemPhysToMiu(u32 p) { return msys_translate(MSYS_PHYS_TO_MIU, p, __func__); }
u32 CamOsMemMiuToPhys(u32 p) { return msys_translate(MSYS_MIU_TO_PHYS, p, __func__); }

/* the blocks this process holds, by name */
struct dmem {
	struct dmem *next, *prev;
	u32 phys;
	void *va;
	struct msys_dmem *req;
	char *name;
	u32 length;
};

static struct dmem dmems = { &dmems, &dmems };
static pthread_mutex_t dmem_lock = PTHREAD_MUTEX_INITIALIZER;

int CamOsDirectMemAlloc(const char *name, u32 size, void **va_out, u32 *phys_out, void **miu_out)
{
	struct msys_addr miu = { MSYS_VERSION, 0, sizeof(miu) };
	struct msys_dmem *req;
	struct dmem *d;
	int msys, mem, taken = 0;
	void *va;

	pthread_mutex_lock(&dmem_lock);
	for (d = dmems.next; d != &dmems; d = d->next)
		if (d->phys && d->va && d->name && strcmp(name, d->name) == 0) {
			fprintf(stderr, "%s: a block named %s is held already\n", __func__, name);
			taken = 1;
		}
	pthread_mutex_unlock(&dmem_lock);
	if (taken) {
		if (va_out)
			*va_out = NULL;
		if (phys_out)
			*phys_out = 0;
		if (miu_out)
			*miu_out = NULL;
		return PARAM_ERR;
	}

	msys = open("/dev/msys", DEV_OPEN);
	if (msys < 0) {
		fprintf(stderr, "%s: cannot open /dev/msys\n", __func__);
		return FAIL;
	}
	mem = open("/dev/mem", DEV_OPEN);
	if (mem < 0) {
		fprintf(stderr, "%s: cannot open /dev/mem\n", __func__);
		close(msys);
		return FAIL;
	}
	req = calloc(1, sizeof(*req));
	req->version = MSYS_VERSION;
	req->size = sizeof(*req);
	req->length = size;
	snprintf(req->name, sizeof(req->name), "%s", name);

	if (ioctl(msys, MSYS_REQUEST_DMEM, req)) {
		fprintf(stderr, "%s: [%s] %u bytes refused\n", __func__, name, size);
		goto fail;
	}
	if (req->length < size) {
		fprintf(stderr, "%s: [%s] %u bytes given of %u\n", __func__, name, req->length, size);
		goto release;
	}
	if (phys_out)
		*phys_out = req->phys;
	miu.addr = req->phys;
	if (ioctl(msys, MSYS_PHYS_TO_MIU, &miu)) {
		fprintf(stderr, "%s: [%s] no MIU address for %u bytes\n", __func__, name, size);
		goto release;
	}
	if (miu_out)
		*miu_out = (void *)(uintptr_t)(u32)miu.addr;
	va = mmap(NULL, req->length, PROT_READ | PROT_WRITE, MAP_SHARED, mem, (off_t)(u32)req->phys);
	if (va == MAP_FAILED) {
		fprintf(stderr, "%s: mapping 0x%x size 0x%x: %s\n", __func__, (u32)req->phys, req->length,
			strerror(errno));
		goto release;
	}
	*va_out = va;
	fprintf(stderr, "%s: <%s> phys 0x%x, %u bytes\n", __func__, name, (u32)req->phys, req->length);

	d = malloc(sizeof(*d));
	*d = (struct dmem){ .phys = *phys_out, .va = *va_out, .req = req, .name = strdup(name),
			    .length = req->length };
	pthread_mutex_lock(&dmem_lock);
	d->next = &dmems;
	d->prev = dmems.prev;
	dmems.prev->next = d;
	dmems.prev = d;
	pthread_mutex_unlock(&dmem_lock);
	close(msys);
	close(mem);
	return OK;

release:
	ioctl(msys, MSYS_RELEASE_DMEM, req);
fail:
	free(req);
	close(msys);
	close(mem);
	return FAIL;
}

/* a block found by its physical or virtual address; it is unmapped whole, whatever size is given */
int CamOsDirectMemRelease(void *addr, u32 size)
{
	struct msys_dmem *req = NULL;
	struct dmem *d, *next;
	int msys, rc = FAIL;

	if (!addr)
		return OK;
	msys = open("/dev/msys", DEV_OPEN);
	if (msys < 0) {
		fprintf(stderr, "%s: cannot open /dev/msys\n", __func__);
		return FAIL;
	}
	pthread_mutex_lock(&dmem_lock);
	for (d = dmems.next; d != &dmems; d = d->next)
		if (d->phys == (uintptr_t)addr || d->va == addr) {
			req = d->req;
			break;
		}
	pthread_mutex_unlock(&dmem_lock);

	if (!req) {
		fprintf(stderr, "%s: no block at 0x%08X\n", __func__, (u32)(uintptr_t)addr);
	} else {
		if (munmap(d->va, req->length))
			fprintf(stderr, "%s: munmap %p size %u: %s\n", __func__, d->va, req->length, strerror(errno));
		if (ioctl(msys, MSYS_RELEASE_DMEM, req)) {
			fprintf(stderr, "%s: the msys driver kept phys 0x%x\n", __func__, (u32)req->phys);
		} else {
			free(req);
			pthread_mutex_lock(&dmem_lock);
			for (d = dmems.next; d != &dmems; d = next) {
				next = d->next;
				if (d->phys != (uintptr_t)addr && d->va != addr)
					continue;
				free(d->name);
				d->prev->next = d->next;
				d->next->prev = d->prev;
				free(d);
			}
			pthread_mutex_unlock(&dmem_lock);
			rc = OK;
		}
	}
	close(msys);
	return rc;
}

int CamOsDirectMemStat(void)
{
	pthread_mutex_lock(&dmem_lock);
	for (struct dmem *d = dmems.next; d != &dmems; d = d->next)
		if (d->va)
			fprintf(stderr, "%s: %p %s\n", __func__, d->va, d->name);
	pthread_mutex_unlock(&dmem_lock);
	return OK;
}

/* ---- properties (Android-style, through libat.so when a firmware has it) ----------------------------------------- */

static void *property_fn(const char *name, void **lib, const char *fn)
{
	void *f;

	*lib = dlopen("libat.so", RTLD_NOW);
	if (!*lib) {
		fprintf(stderr, "%s: no libat.so\n", fn);
		return NULL;
	}
	f = dlsym(*lib, name);
	if (!f) {
		fprintf(stderr, "%s: no %s: %s\n", fn, name, dlerror());
		dlclose(*lib);
	}
	return f;
}

int CamOsPropertySet(const char *key, const char *value)
{
	void *lib;
	int (*set)(const char *, const char *) = property_fn("property_set", &lib, __func__);

	if (!set)
		return FAIL;
	set(key, value);
	dlclose(lib);
	return OK;
}

int CamOsPropertyGet(const char *key, char *value, const char *dflt)
{
	void *lib;
	int (*get)(const char *, char *, const char *) = property_fn("property_get", &lib, __func__);

	if (!get)
		return FAIL;
	get(key, value, dflt);
	dlclose(lib);
	return OK;
}

/* ---- timers: kernel only ----------------------------------------------------------------------------------------- */

int CamOsTimerInit(void *t) { KERNEL_ONLY(__func__); return FAIL; }
u32 CamOsTimerDelete(void *t) { KERNEL_ONLY(__func__); return 0; }
u32 CamOsTimerDeleteSync(void *t) { KERNEL_ONLY(__func__); return 0; }
int CamOsTimerAdd(void *t, u32 ms, void *data, void (*fn)(unsigned long)) { KERNEL_ONLY(__func__); return FAIL; }
int CamOsTimerModify(void *t, u32 ms) { KERNEL_ONLY(__func__); return FAIL; }

/* ---- atomics ----------------------------------------------------------------------------------------------------- */

#define SC __ATOMIC_SEQ_CST

s32 CamOsAtomicRead(s32 *a) { return a ? *(volatile s32 *)a : 0; }

void CamOsAtomicSet(s32 *a, s32 v)
{
	if (a)
		*(volatile s32 *)a = v;
}

s32 CamOsAtomicAddReturn(s32 *a, s32 v) { return a ? __atomic_add_fetch(a, v, SC) : 0; }
s32 CamOsAtomicSubReturn(s32 *a, s32 v) { return a ? __atomic_sub_fetch(a, v, SC) : 0; }
s32 CamOsAtomicSubAndTest(s32 *a, s32 v) { return a ? __atomic_sub_fetch(a, v, SC) == 0 : 0; }
s32 CamOsAtomicIncReturn(s32 *a) { return a ? __atomic_add_fetch(a, 1, SC) : 0; }
s32 CamOsAtomicDecReturn(s32 *a) { return a ? __atomic_sub_fetch(a, 1, SC) : 0; }
s32 CamOsAtomicIncAndTest(s32 *a) { return a ? __atomic_add_fetch(a, 1, SC) == 0 : 0; }
s32 CamOsAtomicDecAndTest(s32 *a) { return a ? __atomic_sub_fetch(a, 1, SC) == 0 : 0; }
s32 CamOsAtomicAddNegative(s32 *a, s32 v) { return a ? __atomic_add_fetch(a, v, SC) < 0 : 0; }

s32 CamOsAtomicCompareAndSwap(s32 *a, s32 old, s32 new)
{
	return a ? __atomic_compare_exchange_n(a, &old, new, 0, SC, SC) : 0;
}

/* the bitwise ones complain about a missing atomic */
#define BITWISE(name, expr)                                    \
	s32 name(s32 *a, s32 v)                                \
	{                                                      \
		if (!a) {                                      \
			say(__func__, "no atomic given");      \
			return 0;                              \
		}                                              \
		return expr;                                   \
	}

BITWISE(CamOsAtomicAndFetch, __atomic_and_fetch(a, v, SC))
BITWISE(CamOsAtomicFetchAnd, __atomic_fetch_and(a, v, SC))
BITWISE(CamOsAtomicNandFetch, __atomic_nand_fetch(a, v, SC))
BITWISE(CamOsAtomicFetchNand, __atomic_fetch_nand(a, v, SC))
BITWISE(CamOsAtomicOrFetch, __atomic_or_fetch(a, v, SC))
BITWISE(CamOsAtomicFetchOr, __atomic_fetch_or(a, v, SC))
BITWISE(CamOsAtomicXorFetch, __atomic_xor_fetch(a, v, SC))
BITWISE(CamOsAtomicFetchXor, __atomic_fetch_xor(a, v, SC))

/* ---- id maps ----------------------------------------------------------------------------------------------------- */

/* the index of the first 0 bit at or after `from` in a map of `bits` bits, or `bits` when there is none */
u32 _CamOsFindFirstZeroBit(const u32 *map, u32 bits, u32 from)
{
	for (u32 i = from; i < bits; i++) {
		u32 w = map[i / 32];

		if (w == 0xFFFFFFFFu) {
			i |= 31;
			continue;
		}
		if (!(w >> (i % 32) & 1))
			return i;
	}
	return bits;
}

struct cam_idr {
	void **slots;
	u32 *used;
	u32 n;
};

#define IDR_DEFAULT_SLOTS 0x4000

int _CamOsIdrInit(struct cam_idr *idr, u32 n)
{
	if (!idr)
		return PARAM_ERR;
	idr->n = n ? n : IDR_DEFAULT_SLOTS;
	idr->slots = calloc(idr->n, sizeof(void *));
	idr->used = calloc((idr->n + 31) / 32, sizeof(u32));
	if (!idr->slots || !idr->used) {
		free(idr->slots);
		free(idr->used);
		idr->slots = NULL;
		idr->used = NULL;
		return ALLOCMEM_FAIL;
	}
	return OK;
}

void _CamOsIdrDestroy(struct cam_idr *idr)
{
	if (!idr)
		return;
	if (idr->slots)
		free(idr->slots);
	if (idr->used)
		free(idr->used);
}

/* the lowest free id from `start`, up to `end`, or to the map's end when `end` is 0 or below `start` */
s32 _CamOsIdrAlloc(struct cam_idr *idr, void *p, s32 start, s32 end)
{
	s32 last, id;

	if (!idr || !p || !idr->slots)
		return -1;
	last = end == 0 || end < start ? (s32)idr->n - 1 : end;
	id = _CamOsFindFirstZeroBit(idr->used, idr->n, start);
	if (id < start || id > last || id >= (s32)idr->n) /* a full map answers its size, which is no slot */
		return -1;
	idr->slots[id] = p;
	idr->used[id / 32] |= 1u << (id % 32);
	return id;
}

void _CamOsIdrRemove(struct cam_idr *idr, s32 id)
{
	if (!idr || !idr->slots)
		return;
	idr->slots[id] = NULL;
	idr->used[id / 32] &= ~(1u << (id % 32));
}

void *_CamOsIdrFind(struct cam_idr *idr, s32 id)
{
	if (!idr || !idr->slots || !(idr->used[id / 32] >> (id % 32) & 1))
		return NULL;
	return idr->slots[id];
}

int CamOsIdrInit(struct cam_idr *idr) { return _CamOsIdrInit(idr, 0); }
int CamOsIdrInitEx(struct cam_idr *idr, u32 n) { return _CamOsIdrInit(idr, n); }
void CamOsIdrDestroy(struct cam_idr *idr) { _CamOsIdrDestroy(idr); }
s32 CamOsIdrAlloc(struct cam_idr *idr, void *p, s32 start, s32 end) { return _CamOsIdrAlloc(idr, p, start, end); }
void CamOsIdrRemove(struct cam_idr *idr, s32 id) { _CamOsIdrRemove(idr, id); }
void *CamOsIdrFind(struct cam_idr *idr, s32 id) { return _CamOsIdrFind(idr, id); }

/* ---- list sort --------------------------------------------------------------------------------------------------- */

struct cam_list {
	struct cam_list *next, *prev;
};

typedef int (*cam_list_cmp)(void *priv, struct cam_list *a, struct cam_list *b);

/* two sorted chains, ended by NULL, into one; on equal elements the one from `a` goes first, so the sort is stable */
static struct cam_list *chain_merge(void *priv, cam_list_cmp cmp, struct cam_list *a, struct cam_list *b)
{
	struct cam_list first, *end = &first;

	while (a && b) {
		struct cam_list **from = cmp(priv, a, b) <= 0 ? &a : &b;

		end = end->next = *from;
		*from = (*from)->next;
	}
	end->next = a ? a : b;
	return first.next;
}

/* the first n elements of a chain, sorted: each half sorted, then the halves merged */
static struct cam_list *chain_sort(void *priv, cam_list_cmp cmp, struct cam_list *first, size_t n)
{
	struct cam_list *cut = first, *second;
	size_t i;

	if (n < 2)
		return first;
	for (i = 1; i < n / 2; i++)
		cut = cut->next;
	second = cut->next;
	cut->next = NULL;
	first = chain_sort(priv, cmp, first, n / 2);
	second = chain_sort(priv, cmp, second, n - n / 2);
	return chain_merge(priv, cmp, first, second);
}

/* sorts the ring at `head` in place, stable: equal elements keep their order */
void CamOsListSort(void *priv, struct cam_list *head, cam_list_cmp cmp)
{
	struct cam_list *x, *back = head;
	size_t n = 0;

	for (x = head->next; x != head; x = x->next)
		n++;
	if (n < 2)
		return;
	head->prev->next = NULL;
	head->next = chain_sort(priv, cmp, head->next, n);
	for (x = head->next; x; back = x, x = x->next)
		x->prev = back;
	back->next = head;
	head->prev = back;
}

/* ---- the chip and its memory ------------------------------------------------------------------------------------- */

typedef struct {
	u32 bytes;
	u16 type;
	u16 bus_width;
} cam_dram_info;

/* the driver's text: what it prints first are the type and the size, the bus width last */
int CamOsDramInfo(cam_dram_info *info)
{
	char text[0x200] = { 0 };
	int fd, freq, pll, rate;

	if (!info)
		return PARAM_ERR;
	fd = open("/sys/devices/system/miu/miu0/dram_info", O_RDONLY);
	if (fd < 0)
		return FAIL;
	read(fd, text, sizeof(text) - 1);
	sscanf(text, "DRAM Type:   DDR%hd\nDRAM Size:   %dMB\nDRAM Freq:   %dMHz\nMIUPLL Freq: %dMHz\n"
		     "Data Rate:   %dx Mode\nBus Width:   %hdbit",
	       (short *)&info->type, (int *)&info->bytes, &freq, &pll, &rate, (short *)&info->bus_width);
	close(fd);
	info->bytes <<= 20;
	return OK;
}

/* log2 of the DRAM size in MB (CamOsMemSize_e), 0 when it is not known */
u32 CamOsPhysMemSize(void)
{
	cam_dram_info info = { 0 };
	u32 half_mb, n = 0;

	CamOsDramInfo(&info);
	for (half_mb = info.bytes >> 21; half_mb; half_mb >>= 1)
		n++;
	return n;
}

static u32 msys_value(const char *path, const char *format)
{
	char text[0x21] = { 0 };
	u32 v = 0;
	int fd = open(path, O_RDONLY);

	if (fd >= 0) {
		read(fd, text, sizeof(text) - 1);
		sscanf(text, format, &v);
		close(fd);
	}
	return v;
}

u32 CamOsChipId(void)
{
	return msys_value("/sys/devices/virtual/mstar/msys/CHIP_ID", "Chip_ID: 0x%X");
}

/* the revision the driver prints, plus one; 0 without the driver */
u32 CamOsChipRevision(void)
{
	char text[0x21] = { 0 };
	u32 v = 0;
	int fd = open("/sys/devices/virtual/mstar/msys/CHIP_VERSION", O_RDONLY);

	if (fd >= 0) {
		read(fd, text, sizeof(text) - 1);
		sscanf(text, "Chip_Version: %u", &v);
		v++;
		close(fd);
	}
	return v;
}

/* ---- interrupts, barriers, the end ------------------------------------------------------------------------------- */

int CamOsIrqRequest(u32 irq, void *handler, const char *name, void *dev) { KERNEL_ONLY(__func__); return 0; }
void CamOsIrqFree(u32 irq, void *dev) { KERNEL_ONLY(__func__); }
void CamOsIrqEnable(u32 irq) { KERNEL_ONLY(__func__); }
void CamOsIrqDisable(u32 irq) { KERNEL_ONLY(__func__); }
int CamOsInInterrupt(void) { KERNEL_ONLY(__func__); return 0; }
void CamOsMemoryBarrier(void) {}
void CamOsSmpMemoryBarrier(void) { KERNEL_ONLY(__func__); }

void CamOsPanic(const char *message)
{
	CamOsPrintf("%s: %s\n", __func__, message);
	abort();
}

void CamOsCallStack(void)
{
	void *at[64];
	int n = backtrace(at, 64);
	char **names;

	printf("backtrace() returned %d addresses\n", n);
	names = backtrace_symbols(at, n);
	if (!names) {
		perror("backtrace_symbols");
		exit(1);
	}
	for (int i = 0; i < n; i++)
		puts(names[i]);
	free(names);
}

/* ---- work queues ------------------------------------------------------------------------------------------------- */

/*
 * A queue with its worker thread. The vendor's worker asks for a 2 KB stack, below what the C library allows, so it is
 * never started and no work runs (mi-user-abi.md §7.4), and its queue lock is the kernel-only IRQ one, which holds
 * nothing. Ours starts the worker on the default stack and holds the queue with the spin lock user space has. Work with a delay needs the timers, which user space does not
 * have.
 */
enum { WORK_FREE, WORK_QUEUED, WORK_TIMED, WORK_RUNNING };

struct cam_wq;

struct work {
	struct cam_wq *wq;
	void (*fn)(void *);
	void *arg;
	u32 state;
	u64 seq;
	u32 timer[2];
};

struct cam_wq {
	struct cam_tcond wake;
	struct cam_thread *worker;
	struct work *work;
	u32 n;
	u64 seq;
	struct cam_spin lock;
	s32 running;
};

static void *wq_worker(void *p)
{
	struct cam_wq *wq = p;

	for (;;) {
		int rc = CamOsTcondTimedWaitInterruptible(&wq->wake, 5000);

		if (!CamOsAtomicRead(&wq->running))
			return NULL;
		if (rc != OK && rc != TIMEOUT)
			return NULL;
		for (;;) {
			struct work *next = NULL;

			CamOsSpinLock(&wq->lock);
			for (u32 i = 0; i < wq->n; i++)
				if (wq->work[i].state == WORK_QUEUED && (!next || wq->work[i].seq < next->seq))
					next = &wq->work[i];
			if (next)
				next->state = WORK_RUNNING;
			CamOsSpinUnlock(&wq->lock);
			if (!next)
				break;
			if (next->fn)
				next->fn(next->arg);
			CamOsSpinLock(&wq->lock);
			next->fn = NULL;
			next->state = WORK_FREE;
			CamOsSpinUnlock(&wq->lock);
		}
	}
}

int CamOsWorkQueueCreate(struct cam_wq **out, char *name, u32 n)
{
	cam_thread_attr attr = { 50, 0, name };
	struct cam_wq *wq = CamOsMemCalloc(1, sizeof(*wq));

	CamOsSpinInit(&wq->lock);
	wq->work = CamOsMemCalloc(1, n * sizeof(struct work));
	for (u32 i = 0; i < n; i++)
		wq->work[i].wq = wq;
	wq->n = n;
	CamOsTcondInit(&wq->wake);
	CamOsAtomicSet(&wq->running, 1);
	CamOsThreadCreate(&wq->worker, &attr, wq_worker, wq);
	*out = wq;
	return OK;
}

int CamOsWorkQueueDestroy(struct cam_wq *wq)
{
	if (!wq)
		return FAIL;
	CamOsAtomicSet(&wq->running, 0);
	CamOsTcondSignal(&wq->wake);
	CamOsThreadJoin(wq->worker);
	CamOsTcondDeinit(&wq->wake);
	for (u32 i = 0; i < wq->n; i++)
		if (wq->work[i].state == WORK_TIMED)
			CamOsTimerDeleteSync(wq->work[i].timer);
	CamOsMemRelease(wq->work);
	CamOsMemRelease(wq);
	return OK;
}

int CamOsWorkQueueAdd(struct cam_wq *wq, void (*fn)(void *), void *arg, u32 delay_ms)
{
	if (!CamOsAtomicRead(&wq->running))
		return FAIL;
	CamOsSpinLock(&wq->lock);
	for (u32 i = 0; i < wq->n; i++) {
		struct work *w = &wq->work[i];

		if (w->state != WORK_FREE)
			continue;
		w->fn = fn;
		w->arg = arg;
		if (delay_ms) {
			w->state = WORK_TIMED;
			CamOsSpinUnlock(&wq->lock);
			CamOsTimerInit(w->timer);
			CamOsTimerAdd(w->timer, delay_ms, w, NULL);
			return OK;
		}
		w->state = WORK_QUEUED;
		w->seq = ++wq->seq;
		CamOsSpinUnlock(&wq->lock);
		CamOsTcondSignal(&wq->wake);
		return OK;
	}
	CamOsSpinUnlock(&wq->lock);
	CamOsPrintf("%s: all %u work slots are taken\n", __func__, wq->n);
	return FAIL;
}

int CamOsWorkQueueCancel(struct cam_wq *wq, void *arg)
{
	if (!CamOsAtomicRead(&wq->running))
		return FAIL;
	CamOsSpinLock(&wq->lock);
	for (u32 i = 0; i < wq->n; i++) {
		struct work *w = &wq->work[i];

		if (w->arg != arg || (w->state != WORK_QUEUED && w->state != WORK_TIMED))
			continue;
		if (w->state == WORK_TIMED)
			CamOsTimerDeleteSync(w->timer);
		w->fn = NULL;
		w->state = WORK_FREE;
	}
	CamOsSpinUnlock(&wq->lock);
	return OK;
}

_Static_assert(sizeof(struct cam_thread) == 0x24, "thread handle");
_Static_assert(sizeof(struct cam_mutex) == 0x1c, "CamOsMutex use");
_Static_assert(sizeof(struct cam_tsem) == 0x14, "CamOsTsem use");
_Static_assert(sizeof(struct cam_rwsem) == 0x24, "CamOsRwsem use");
_Static_assert(sizeof(struct cam_tcond) == 0x50, "CamOsTcond use");
_Static_assert(sizeof(struct work) == 0x20, "work slot");
_Static_assert(sizeof(struct cam_wq) == 0x78, "work queue");
