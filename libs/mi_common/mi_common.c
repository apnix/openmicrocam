// SPDX-License-Identifier: MIT-0
/*
 * libmi_common: the MI_OS layer, ours in place of the vendor's libmi_common.so of the YIZHAN 4K camera (SigmaStar
 * SSC8836 / Mercury6), for the vendor's callers unchanged: threads, locks, semaphores, time, memory and atomics over
 * the C library, with the vendor's answers. The interface: docs/firmware/components/mi-user-abi.md §9.
 *
 * The objects are the caller's own pthread and semaphore objects. A failure answers 0xA010201F and prints the call's
 * name; a semaphore's or a condition's wait that runs out of time answers as §9 says for each.
 *
 * Where ours differs from the vendor's:
 * - MI_OS_ThreadStop frees the thread's record after the join.
 * - MI_OS_ThreadShouldStop in a thread MI_OS_ThreadCreate did not make answers «do not stop»; the vendor's ended the
 *   process.
 * - MI_OS_ThreadCreate with a priority asks for the round-robin real-time policy with it; without the right to it
 *   the thread is not made and the call fails. The vendor's priority was refused and never applied.
 * - MI_OS_MathDivU64 divides unsigned; MI_OS_MathDivS64 signed.
 * - A timed wait's deadline carries at exactly one second of nanoseconds; the vendor's wait failed at once.
 */
#include <errno.h>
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
#include <sys/prctl.h>
#include <sys/syscall.h>

#define OS_FAILED 0xA010201F
#define OS_TIMEOUT 0xA0102019

__attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_common";

static int failed(const char *fn, int err)
{
	printf("[%s] %s\n", fn, strerror(err));
	return OS_FAILED;
}

/* a pthread call's answer, or errno after a call that sets it */
#define PT(fn, call) ({ int e_ = (call); e_ ? failed(fn, e_) : 0; })
#define SYS(fn, call) ((call) == 0 ? 0 : failed(fn, errno))

/* ---- printing, time ---------------------------------------------------------------------------------------------- */

int MI_OS_Printf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stdout, fmt, ap);
	va_end(ap);
	return 0;
}

int MI_OS_MsSleep(unsigned int ms)
{
	usleep(ms * 1000);
	return 0;
}

/* the time goes through a copy of its own: a missing timespec is the caller's fault, met here, not in the kernel */
int MI_OS_GetTimeOfDay(struct timespec *t)
{
	struct timespec now;

	clock_gettime(CLOCK_REALTIME, &now);
	*t = now;
	return 0;
}

int MI_OS_SetTimeOfDay(const struct timespec *t)
{
	struct timespec set = *t;

	clock_settime(CLOCK_REALTIME, &set);
	return 0;
}

int MI_OS_GetMonotonicTime(struct timespec *t)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	*t = now;
	return 0;
}

/* `ms` from now on `clock`. */
static struct timespec deadline(clockid_t clock, int ms)
{
	struct timespec t;

	clock_gettime(clock, &t);
	t.tv_sec += ms / 1000;
	t.tv_nsec += (ms % 1000) * 1000000L;
	if (t.tv_nsec >= 1000000000L) {
		t.tv_sec++;
		t.tv_nsec -= 1000000000L;
	}
	return t;
}

/* ---- threads ----------------------------------------------------------------------------------------------------- */

struct os_thread {
	pthread_t id;
	void *(*entry)(void *);
	void *arg;
	unsigned char stop;
};

struct os_thread_attr {
	uint16_t priority; /* 1..99: the round-robin priority asked for; else none */
	uint16_t stack;    /* the stack size, 0: the default */
};

static pthread_key_t self_key;
static pthread_once_t self_once = PTHREAD_ONCE_INIT;

static void make_self_key(void)
{
	pthread_key_create(&self_key, NULL);
}

static void *thread_start(void *p)
{
	struct os_thread *t = p;

	pthread_once(&self_once, make_self_key);
	pthread_setspecific(self_key, t);
	t->entry(t->arg);
	return t;
}

int MI_OS_ThreadCreate(void **handle, const struct os_thread_attr *a, void *(*entry)(void *), void *arg)
{
	struct os_thread *t;
	pthread_attr_t attr;
	int e;

	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
	if (a->priority >= 1 && a->priority <= 99) {
		struct sched_param sp = { .sched_priority = a->priority };

		if ((e = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED)) ||
		    (e = pthread_attr_setschedpolicy(&attr, SCHED_RR)) ||
		    (e = pthread_attr_setschedparam(&attr, &sp)))
			printf("[%s] priority %u: %s\n", __func__, a->priority, strerror(e));
	}
	if (a->stack && (e = pthread_attr_setstacksize(&attr, a->stack)))
		printf("[%s] stack %u: %s\n", __func__, a->stack, strerror(e));

	t = malloc(sizeof(*t));
	if (!t) {
		pthread_attr_destroy(&attr);
		printf("[%s] out of memory\n", __func__);
		return ENOMEM;
	}
	*t = (struct os_thread){ .entry = entry, .arg = arg };
	e = pthread_create(&t->id, &attr, thread_start, t);
	pthread_attr_destroy(&attr);
	if (e) {
		free(t);
		return failed(__func__, e);
	}
	*handle = t;
	return 0;
}

int MI_OS_ThreadStop(void *handle)
{
	struct os_thread *t = handle;
	void *ret;

	int rc;

	t->stop = 1;
	rc = PT(__func__, pthread_join(t->id, &ret));
	if (rc == 0)
		free(t);
	return rc;
}

/* Only a thread MI_OS_ThreadCreate made has a stop flag to read. */
int MI_OS_ThreadShouldStop(unsigned char *stop)
{
	struct os_thread *self;

	pthread_once(&self_once, make_self_key);
	self = pthread_getspecific(self_key);
	*stop = self ? self->stop : 0;
	return 0;
}

int MI_OS_ThreadSetName(const char *name)
{
	prctl(PR_SET_NAME, name);
	return 0;
}

int MI_OS_ThreadGetName(char *name)
{
	prctl(PR_GET_NAME, name);
	return 0;
}

int MI_OS_ThreadGetId(long *tid)
{
	*tid = syscall(SYS_gettid);
	return 0;
}

/* ---- mutexes, semaphores, conditions ----------------------------------------------------------------------------- */

int MI_OS_MutexInit(pthread_mutex_t *m)
{
	return PT(__func__, pthread_mutex_init(m, NULL));
}

int MI_OS_MutexDestroy(pthread_mutex_t *m)
{
	return PT(__func__, pthread_mutex_destroy(m));
}

int MI_OS_MutexLock(pthread_mutex_t *m)
{
	return PT(__func__, pthread_mutex_lock(m));
}

int MI_OS_MutexUnlock(pthread_mutex_t *m)
{
	return PT(__func__, pthread_mutex_unlock(m));
}

int MI_OS_SemaphoreInit(sem_t *s, unsigned int value)
{
	return SYS(__func__, sem_init(s, 0, value));
}

int MI_OS_SemaphoreDestroy(sem_t *s)
{
	return SYS(__func__, sem_destroy(s));
}

int MI_OS_SemaphoreUp(sem_t *s)
{
	return SYS(__func__, sem_post(s));
}

int MI_OS_SemaphoreDown(sem_t *s)
{
	return SYS(__func__, sem_wait(s));
}

int MI_OS_SemaphoreTimedDown(sem_t *s, int ms)
{
	struct timespec until = deadline(CLOCK_REALTIME, ms);

	if (sem_timedwait(s, &until) == 0)
		return 0;
	return errno == ETIMEDOUT ? (int)OS_TIMEOUT : failed(__func__, errno);
}

int MI_OS_SemaphoreGetValue(sem_t *s, int *value)
{
	int v;

	if (sem_getvalue(s, &v) != 0)
		return failed(__func__, errno);
	*value = v;
	return 0;
}

/* A wait condition: a mutex and a condition on the monotonic clock, side by side in the caller's object. */
struct os_cond {
	pthread_mutex_t lock;
	pthread_cond_t cond;
};

int MI_OS_WaitCondInit(struct os_cond *c)
{
	pthread_condattr_t attr;
	int e;

	if (pthread_mutex_init(&c->lock, NULL))
		return failed(__func__, errno);
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	e = pthread_cond_init(&c->cond, &attr);
	pthread_condattr_destroy(&attr);
	return e ? failed(__func__, errno) : 0;
}

int MI_OS_WaitCondSignal(struct os_cond *c)
{
	int e;

	if (pthread_mutex_lock(&c->lock))
		return failed(__func__, errno);
	e = pthread_cond_signal(&c->cond);
	if (pthread_mutex_unlock(&c->lock) || e)
		return failed(__func__, errno);
	return 0;
}

/* the two waits: the caller holds the condition's mutex */
int MI_OS_WaitCond(struct os_cond *c)
{
	return pthread_cond_wait(&c->cond, &c->lock) ? failed(__func__, errno) : 0;
}

int MI_OS_WaitCondTimed(struct os_cond *c, int ms)
{
	struct timespec until = deadline(CLOCK_MONOTONIC, ms);

	return pthread_cond_timedwait(&c->cond, &c->lock, &until) ? failed(__func__, errno) : 0;
}

/* ---- memory, arithmetic ------------------------------------------------------------------------------------------ */

int MI_OS_MemAlloc(size_t size, void **p)
{
	*p = malloc(size);
	return 0;
}

int MI_OS_MemCalloc(size_t n, size_t size, void **p)
{
	*p = calloc(n, size);
	return 0;
}

int MI_OS_MemRelease(void *p)
{
	free(p);
	return 0;
}

int MI_OS_MathDivU64(uint64_t dividend, uint64_t divisor, uint64_t *remainder, uint64_t *quotient)
{
	if (divisor == 0) {
		raise(SIGFPE); /* as the C library's division by zero */
		return 0;
	}
	if (remainder)
		*remainder = dividend % divisor;
	if (quotient)
		*quotient = dividend / divisor;
	return 0;
}

int MI_OS_MathDivS64(int64_t dividend, int64_t divisor, int64_t *remainder, int64_t *quotient)
{
	if (divisor == 0) {
		raise(SIGFPE);
		return 0;
	}
	if (remainder)
		*remainder = dividend % divisor;
	if (quotient)
		*quotient = dividend / divisor;
	return 0;
}

/* ---- atomics: each read-modify-write a full barrier --------------------------------------------------------------- */

int MI_OS_AtomicRead(int *a, int *value)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	*value = *(volatile int *)a;
	return 0;
}

int MI_OS_AtomicSet(int *a, int value)
{
	__atomic_store_n(a, value, __ATOMIC_SEQ_CST);
	return 0;
}

int MI_OS_AtomicAddReturn(int v, int *a, int *value)
{
	*value = __atomic_add_fetch(a, v, __ATOMIC_SEQ_CST);
	return 0;
}

int MI_OS_AtomicSubReturn(int v, int *a, int *value)
{
	*value = __atomic_sub_fetch(a, v, __ATOMIC_SEQ_CST);
	return 0;
}

int MI_OS_AtomicIncReturn(int *a, int *value)
{
	return MI_OS_AtomicAddReturn(1, a, value);
}

int MI_OS_AtomicDecReturn(int *a, int *value)
{
	return MI_OS_AtomicSubReturn(1, a, value);
}

int MI_OS_AtomicSubAndTest(int v, int *a, unsigned char *zero)
{
	*zero = __atomic_sub_fetch(a, v, __ATOMIC_SEQ_CST) == 0;
	return 0;
}

int MI_OS_AtomicIncAndTest(int *a, unsigned char *zero)
{
	*zero = __atomic_add_fetch(a, 1, __ATOMIC_SEQ_CST) == 0;
	return 0;
}

int MI_OS_AtomicDecAndTest(int *a, unsigned char *zero)
{
	*zero = __atomic_sub_fetch(a, 1, __ATOMIC_SEQ_CST) == 0;
	return 0;
}

int MI_OS_AtomicAddNegative(int v, int *a, unsigned char *negative)
{
	*negative = __atomic_add_fetch(a, v, __ATOMIC_SEQ_CST) < 0;
	return 0;
}
