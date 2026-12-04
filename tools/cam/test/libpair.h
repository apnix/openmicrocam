/* libpair.h — one MI user library's two builds, the vendor's and ours, run through the same calls in one process and
 * compared call by call: the answer, what came back to the caller, and every ioctl each build sent — its command, the
 * payload as the kernel got it and as the kernel left it. For the *lib.c testers beside it.
 *
 * A tester writes its calls once, as a scenario, and runs it on each build:
 *     return pair_main(argc, argv, scenario);       argv: <the vendor's .so> <ours .so>
 * In the scenario each call goes through DO(), which names it and keeps what came back:
 *     DO("CreateChn", L(MI_JPD_CreateChn)(0, 7, &attr), NULL, 0);
 * L(fn) is fn of the build being run (looked up by name; the prototype gives the type). The vendor's build is the one
 * the process was linked with, ours is loaded beside it with its own names.
 * What differs by nature between the two runs (addresses the kernel hands out, its handles) is named after the call:
 *     VARY("out 8-16"); VARY("io0 out 8-16"); VARY("io*");
 * A call whose kernel side must not happen here (it would take a device from its other users) is answered by this
 * file instead: FAKE(rc) before DO() makes each MI ioctl of that call return rc without reaching the kernel;
 * FAKE_N(rc, n) the first n of them, the rest 0. pair_mi_calls counts the MI ioctls of the call made last.
 * Bytes of a payload the vendor's build leaves unset read 0xaa (the stack is painted before each call): ours sending 0
 * there is not a difference, and the line says where they are.
 * Output: one line a call, «<call>: same» or «<call>: DIFF <what>», then «<n> calls, <m> differ»; exit 1 if any
 * differs. */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

#define PAIR_STEPS 512
#define PAIR_IOCTLS 16
#define PAIR_VARY 8

struct pair_io { unsigned long cmd; int rc; uint32_t len; uint8_t *in, *out; uint32_t extra; };
struct pair_step {
    const char *name;
    int rc;
    uint32_t len;
    uint8_t *out;
    int nio;
    struct pair_io io[PAIR_IOCTLS];
    int nvary;
    struct { int io, out; uint32_t from, to; } vary[PAIR_VARY];  /* io -1: the caller's bytes; -2: every ioctl */
};

static struct pair_step pair_steps[2][PAIR_STEPS];
static int pair_n[2], pair_run_no;
static int pair_recording, pair_faking, pair_fake_rc, pair_fake_n = -1;
static uint32_t pair_mi_calls;
static struct pair_io pair_pending[PAIR_IOCTLS];
static int pair_npending;
static void *pair_lib;
/* A tester's own reading of a payload as the kernel gets it (the bytes a pointer in it names), compared as well. */
static uint32_t (*pair_extra)(unsigned long cmd, const void *payload);

static void *pair_copy(const void *p, uint32_t len)
{
    uint8_t *c = malloc(len ? len : 1);
    if (p && len)
        memcpy(c, p, len);
    return c;
}

/* Every ioctl of the process comes here first; the MI ones made during a call are kept. */
int ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    struct { uint32_t len, pad; uint64_t ptr; } *w = arg;
    int mi = pair_recording && _IOC_TYPE(cmd) == 'i' && w, keep = mi && pair_npending < PAIR_IOCTLS;
    struct pair_io *io = &pair_pending[pair_npending];
    void *payload = keep ? (void *)(uintptr_t)w->ptr : NULL;
    if (keep) {
        io->cmd = cmd, io->len = w->len;
        io->in = pair_copy(payload, io->len);
        io->extra = pair_extra ? pair_extra(cmd, payload) : 0;
    }
    pair_mi_calls += mi;
    int rc = mi && pair_faking ? (pair_fake_n < 0 || pair_fake_n-- > 0 ? pair_fake_rc : 0)
                               : syscall(SYS_ioctl, fd, cmd, arg);
    if (keep) {
        io->rc = rc;
        io->out = pair_copy(payload, io->len);
        pair_npending++;
    }
    return rc;
}

/* Unset stack bytes below the caller read 0xaa. */
static void __attribute__((noinline)) pair_paint(void)
{
    uint8_t below[16384];
    memset(below, 0xaa, sizeof below);
    __asm__ volatile("" : : "r"(below) : "memory");     /* kept: nothing reads it here */
}

static void * __attribute__((noinline)) pair_fn(const char *name)
{
    void *f = dlsym(pair_lib, name);
    if (!f) {
        printf("%s: not in the library\n", name);
        exit(2);
    }
    pair_paint();                       /* last, so that nothing between it and the call writes the stack */
    return f;
}
#define L(fn) ((__typeof__(&fn))pair_fn(#fn))

static void pair_begin(void)
{
    pair_npending = 0;
    pair_mi_calls = 0;
    pair_recording = 1;
}

static void pair_end(const char *name, int rc, const void *out, uint32_t len)
{
    pair_recording = pair_faking = 0;
    if (pair_n[pair_run_no] == PAIR_STEPS)
        return;
    struct pair_step *s = &pair_steps[pair_run_no][pair_n[pair_run_no]++];
    s->name = name, s->rc = rc, s->len = len, s->out = pair_copy(out, len);
    s->nio = pair_npending;
    memcpy(s->io, pair_pending, sizeof pair_pending);
}

#define FAKE(rc) (pair_faking = 1, pair_fake_rc = (rc), pair_fake_n = -1)
#define FAKE_N(rc, n) (pair_faking = 1, pair_fake_rc = (rc), pair_fake_n = (n))
#define DO(name, call, out, len) do { pair_begin(); int rc_ = (call); pair_end(name, rc_, out, len); } while (0)

/* What came back that is not an answer: a value the tester reads after the calls (a checksum, a counter). */
static inline void NOTE(const char *name, const void *v, uint32_t len)
{
    pair_begin();
    pair_end(name, 0, v, len);
}

/* «out a-b»: the caller's bytes; «ioK in a-b» / «ioK out a-b»: ioctl K's payload; «ioK» / «io*»: that ioctl's, every
 * ioctl's payload whole; «io* in a-b» those bytes of every ioctl's. Applies to the call made last. */
static inline void VARY(const char *what)
{
    struct pair_step *s = &pair_steps[pair_run_no][pair_n[pair_run_no] - 1];
    if (s->nvary == PAIR_VARY)
        return;
    __typeof__(s->vary[0]) *v = &s->vary[s->nvary++];
    char dir[4] = "";
    v->from = 0, v->to = ~0u, v->out = -1;
    if (sscanf(what, "out %x-%x", &v->from, &v->to) == 2)
        v->io = -1;
    else if (!strncmp(what, "io*", 3)) {
        v->io = -2;
        if (sscanf(what + 3, " %3s %x-%x", dir, &v->from, &v->to) == 3)
            v->out = !strcmp(dir, "out");
    }
    else if (sscanf(what, "io%d %3s %x-%x", &v->io, dir, &v->from, &v->to) == 4)
        v->out = !strcmp(dir, "out");
    else if (sscanf(what, "io%d", &v->io) != 1)
        s->nvary--;
}

static int pair_varies(const struct pair_step *s, int io, int out, uint32_t at)
{
    for (int i = 0; i < s->nvary; i++) {
        const __typeof__(s->vary[0]) *v = &s->vary[i];
        if ((v->io == io || (v->io == -2 && io >= 0)) && (v->out == -1 || v->out == out) && at >= v->from && at < v->to)
            return 1;
    }
    return 0;
}

/* Bytes that differ, as «a-b» ranges into *buf; unset ones (0xaa in the vendor's, 0 in ours) into *unset. */
static int pair_bytes(const struct pair_step *s, int io, int out, const uint8_t *a, const uint8_t *b, uint32_t len,
                      char *buf, size_t size, char *unset, size_t usize, const uint8_t *a_in, const uint8_t *b_in)
{
    int differ = 0;
    /* a byte the kernel gave back as each build sent it was judged on the way in */
#define PAIR_SAME(i) (a[i] == b[i] || pair_varies(s, io, out, i) || (a_in && a[i] == a_in[i] && b[i] == b_in[i]))
    for (uint32_t i = 0; i < len;) {
        if (PAIR_SAME(i)) {
            i++;
            continue;
        }
        int is_unset = !out && a[i] == 0xaa && b[i] == 0;
        uint32_t j = i;
        while (j < len && !PAIR_SAME(j) && (!out && a[j] == 0xaa && b[j] == 0) == is_unset)
            j++;
        char *to = is_unset ? unset : buf;
        size_t n = strlen(to), cap = is_unset ? usize : size;
        n += snprintf(to + n, cap - n, "%s%x-%x", n ? "," : "", i, j);
        if (!is_unset && n < cap)
            for (uint32_t k = i; k < j && k < i + 4 && n + 6 < cap; k++)
                n += snprintf(to + n, cap - n, "%s%02x/%02x", k == i ? " " : ".", a[k], b[k]);
        differ |= !is_unset;
        i = j;
    }
    return differ;
}

static int pair_compare(void)
{
    int n = pair_n[0] > pair_n[1] ? pair_n[0] : pair_n[1], bad = 0;
    for (int k = 0; k < n; k++) {
        if (k >= pair_n[0] || k >= pair_n[1] || strcmp(pair_steps[0][k].name, pair_steps[1][k].name)) {
            printf("%s: DIFF the runs part here (vendor %d calls, ours %d)\n",
                   k < pair_n[0] ? pair_steps[0][k].name : pair_steps[1][k].name, pair_n[0], pair_n[1]);
            return bad + 1;
        }
        const struct pair_step *v = &pair_steps[0][k], *o = &pair_steps[1][k];
        char why[512] = "", unset[256] = "", r[256];
        if (v->rc != o->rc)
            snprintf(why + strlen(why), sizeof why - strlen(why), " answer %08x, ours %08x;", v->rc, o->rc);
        r[0] = 0;
        if (pair_bytes(v, -1, 1, v->out, o->out, v->len, r, sizeof r, unset, sizeof unset, NULL, NULL))
            snprintf(why + strlen(why), sizeof why - strlen(why), " caller's bytes %s;", r);
        if (v->nio != o->nio)
            snprintf(why + strlen(why), sizeof why - strlen(why), " %d ioctls, ours %d;", v->nio, o->nio);
        for (int i = 0; i < v->nio && i < o->nio; i++) {
            const struct pair_io *a = &v->io[i], *b = &o->io[i];
            if (a->cmd != b->cmd || a->len != b->len) {
                snprintf(why + strlen(why), sizeof why - strlen(why), " ioctl %d: %08lx/%x, ours %08lx/%x;", i,
                         a->cmd, a->len, b->cmd, b->len);
                continue;
            }
            if (a->rc != b->rc)
                snprintf(why + strlen(why), sizeof why - strlen(why), " ioctl %d answer %08x, ours %08x;", i, a->rc, b->rc);
            if (a->extra != b->extra)
                snprintf(why + strlen(why), sizeof why - strlen(why), " ioctl %d data %08x, ours %08x;", i, a->extra, b->extra);
            char u[128] = "";
            r[0] = 0;
            /* a payload only the kernel writes (_IOR): what it held before is not read */
            if (_IOC_DIR(a->cmd) != _IOC_READ && pair_bytes(v, i, 0, a->in, b->in, a->len, r, sizeof r, u, sizeof u, NULL, NULL))
                snprintf(why + strlen(why), sizeof why - strlen(why), " ioctl %08lx sent %s;", a->cmd, r);
            if (*u)
                snprintf(unset + strlen(unset), sizeof unset - strlen(unset), "%sioctl %08lx bytes %s", *unset ? "; " : "",
                         a->cmd, u);
            r[0] = 0;
            if (pair_bytes(v, i, 1, a->out, b->out, a->len, r, sizeof r, u, sizeof u, a->in, b->in))
                snprintf(why + strlen(why), sizeof why - strlen(why), " ioctl %08lx came back %s;", a->cmd, r);
        }
        if (*why) {
            bad++;
            printf("%s: DIFF%s\n", v->name, why);
        } else
            printf("%s: same%s%s%s\n", v->name, *unset ? " (the vendor's leaves unset: " : "", unset, *unset ? ")" : "");
    }
    printf("%d calls, %d differ\n", n, bad);
    return bad;
}

static int pair_main(int argc, char **argv, void (*scenario)(void))
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) {
        printf("usage: %s <the vendor's library> <ours>\n", argv[0]);
        return 2;
    }
    for (pair_run_no = 0; pair_run_no < 2; pair_run_no++) {
        pair_lib = dlopen(argv[1 + pair_run_no], RTLD_NOW | RTLD_LOCAL);
        if (!pair_lib) {
            printf("%s: %s\n", argv[1 + pair_run_no], dlerror());
            return 2;
        }
        scenario();
    }
    return pair_compare() ? 1 : 0;
}
