/* libmi_jpd — the user library of the MI JPEG decoder (/dev/mi_jpd), a drop-in for SigmaStar's libmi_jpd.so on
 * Mercury6: the same 14 functions, the same arguments, the same answers. Every call is one ioctl of the MI wrapper
 * (mi_dev.h); this library adds the argument checks the vendor's does in user space, and the mapping of a channel's
 * input ring, so that a caller writes the JPEG straight into the buffer GetStreamBuf gives it. */
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include "mi_dev.h"

#define MI_IOW(nr, size)  _IOC(_IOC_WRITE, 'i', nr, size)
#define MI_IOWR(nr, size) _IOC(_IOC_READ | _IOC_WRITE, 'i', nr, size)

#define JPD_CHANNELS 16
#define JPD_ERR(n) ((int)(0xA0202000u | (n)))   /* module 0x20, level ERROR */
#define BAD_DEV   JPD_ERR(0x01)
#define BAD_CHN   JPD_ERR(0x02)
#define NULL_ARG  JPD_ERR(0x06)
#define EXISTS    JPD_ERR(0x04)
#define RING_FULL JPD_ERR(0x0f)
#define FAILED    JPD_ERR(0x1f)

typedef uint64_t phys_t;

/* the caller's structs, as the API lays them out */
struct init_param { uint32_t max_streams; };
struct chn_attr { uint32_t ring_size, pixel_format, max_width, max_height; };          /* create */
struct chn_info { uint32_t ring_size, width, height, pixel_format, buf_width, buf_height; };
struct chn_status { uint32_t word[7]; };   /* bytes and records left, pictures queued, sent, decoded, started */
struct stream_buf {                     /* one reservation in the ring: a head and a tail segment */
    uint8_t *head_va; phys_t head_phys; uint32_t head_len;
    uint8_t *tail_va; phys_t tail_phys; uint32_t tail_len;
    uint32_t content_len;
};
struct direct_in { void *va; phys_t phys; uint32_t len; };
struct stream_info { uint32_t width, height, pixel_format, buf_width, buf_height; };
struct direct_out { uint32_t pixel_format, width, height, stride[2]; phys_t phys[2]; };

/* A channel's input ring, mapped into this process on its first GetStreamBuf and unmapped by DestroyChn. */
static struct ring {
    pthread_mutex_t lock;
    uint32_t handle;
    phys_t phys;
    void *va;
    uint32_t size;
} rings[JPD_CHANNELS] = { [0 ... JPD_CHANNELS - 1] = { .lock = PTHREAD_MUTEX_INITIALIZER } };

extern int MI_SYS_Mmap(phys_t phys, uint32_t size, void **va, int cached);
extern int MI_SYS_Munmap(void *va, uint32_t size);

const char sstar_mi_so_version_string[] = "OpenMicroCam mi_jpd";

static struct mi_dev jpd = MI_DEV("jpd");

/* A wrong argument is told on stdout only when /proc/mi_modules/mi_jpd/debug_level asks for errors. */
extern int _MI_PRINT_GetDebugLevel(const char *module);
static void complain(const char *fn, const char *fmt, ...)
{
    if (_MI_PRINT_GetDebugLevel("jpd") < 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    printf("[%s] ", fn);
    vprintf(fmt, ap);
    putchar('\n');
    va_end(ap);
}

/* the argument checks every call but CreateDev / DestroyDev makes, in the vendor's order: device, channel, pointers */
static int bad_args(const char *fn, unsigned dev, unsigned chn, int n, ...)
{
    if (dev != 0)
        return complain(fn, "device %u does not exist", dev), BAD_DEV;
    if (chn >= JPD_CHANNELS)
        return complain(fn, "channel %u does not exist", chn), BAD_CHN;
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++)
        if (!va_arg(ap, const void *)) {
            va_end(ap);
            return complain(fn, "argument %d is NULL", i + 1), NULL_ARG;
        }
    va_end(ap);
    return 0;
}

int MI_JPD_CreateDev(unsigned dev, struct init_param *p)
{
    if (dev != 0)
        return complain(__func__, "device %u does not exist", dev), BAD_DEV;
    if (!p)
        return complain(__func__, "argument 2 is NULL"), NULL_ARG;
    uint32_t a[2] = { dev, p->max_streams };
    return mi_dev_call(&jpd, __func__, MI_IOW(0, sizeof a), a);
}

int MI_JPD_DestroyDev(unsigned dev)
{
    if (dev != 0)
        return complain(__func__, "device %u does not exist", dev), BAD_DEV;
    uint32_t a = dev;
    return mi_dev_call(&jpd, __func__, MI_IOW(1, sizeof a), &a);
}

int MI_JPD_CreateChn(unsigned dev, unsigned chn, struct chn_attr *attr)
{
    int rc = bad_args(__func__, dev, chn, 1, attr);
    if (rc)
        return rc;
    struct { uint32_t dev, chn; struct chn_attr attr; } a = { dev, chn, *attr };
    rc = mi_dev_call(&jpd, __func__, MI_IOW(2, sizeof a), &a);
    if (rc == EXISTS)
        return 0;                       /* a channel made before is taken as it is */
    if (rc == 0) {
        struct ring *r = &rings[chn];
        r->handle = 0, r->phys = 0, r->va = NULL, r->size = 0;
    }
    return rc;
}

int MI_JPD_DestroyChn(unsigned dev, unsigned chn)
{
    int rc = bad_args(__func__, dev, chn, 0);
    if (rc)
        return rc;
    struct ring *r = &rings[chn];
    pthread_mutex_lock(&r->lock);
    if (r->va && MI_SYS_Munmap(r->va, r->size) != 0)
        rc = FAILED;
    else {
        r->phys = 0, r->va = NULL, r->size = 0;
        uint32_t a[2] = { 0, chn };
        rc = mi_dev_call(&jpd, __func__, MI_IOW(3, sizeof a), a);
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

/* the calls that carry only {device, channel} */
static int chn_call(const char *fn, unsigned nr, unsigned dev, unsigned chn)
{
    int rc = bad_args(fn, dev, chn, 0);
    if (rc)
        return rc;
    uint32_t a[2] = { dev, chn };
    return mi_dev_call(&jpd, fn, MI_IOW(nr, sizeof a), a);
}

int MI_JPD_StartChn(unsigned dev, unsigned chn) { return chn_call(__func__, 5, dev, chn); }
int MI_JPD_StopChn(unsigned dev, unsigned chn) { return chn_call(__func__, 6, dev, chn); }
int MI_JPD_ResetChn(unsigned dev, unsigned chn) { return chn_call(__func__, 8, dev, chn); }

int MI_JPD_GetChnAttr(unsigned dev, unsigned chn, struct chn_info *out)
{
    int rc = bad_args(__func__, dev, chn, 1, out);
    if (rc)
        return rc;
    struct { uint32_t dev, chn; struct chn_info info; } a = { dev, chn };
    rc = mi_dev_call(&jpd, __func__, MI_IOWR(4, sizeof a), &a);
    if (rc == 0)
        *out = a.info;
    return rc;
}

int MI_JPD_GetChnStatus(unsigned dev, unsigned chn, struct chn_status *out)
{
    int rc = bad_args(__func__, dev, chn, 1, out);
    if (rc)
        return rc;
    struct { uint32_t dev, chn; struct chn_status st; } a = { dev, chn };
    rc = mi_dev_call(&jpd, __func__, MI_IOWR(7, sizeof a), &a);
    if (rc == 0)
        *out = a.st;
    return rc;
}

/* The ring's handle and its physical range, asked once per channel, and its mapping into this process. */
static int ring_ready(const char *fn, unsigned chn, struct ring *r)
{
    if (!r->handle) {
        struct { uint32_t dev, chn, handle; } a = { 0, chn };
        if (mi_dev_call(&jpd, fn, MI_IOWR(0xf, sizeof a), &a) != 0)
            return FAILED;
        r->handle = a.handle;
    }
    if (!r->va) {
        struct { uint32_t handle, pad; phys_t phys; uint32_t size, pad2; } a = { r->handle };
        if (mi_dev_call(&jpd, fn, MI_IOWR(0xe, sizeof a), &a) != 0)
            return FAILED;
        r->phys = a.phys, r->size = a.size;
        if (MI_SYS_Mmap(r->phys, r->size, &r->va, 0) != 0)
            return FAILED;
    }
    return 0;
}

int MI_JPD_GetStreamBuf(unsigned dev, unsigned chn, uint32_t len, struct stream_buf *out, int32_t wait_ms)
{
    int rc = bad_args(__func__, dev, chn, 1, out);
    if (rc)
        return rc;
    struct ring *r = &rings[chn];
    pthread_mutex_lock(&r->lock);
    rc = ring_ready(__func__, chn, r);
    if (rc == 0) {
        struct { uint32_t dev, chn, len, pad; struct stream_buf buf; int32_t wait_ms, pad2; } a = { 0, chn, len };
        a.wait_ms = wait_ms;
        rc = mi_dev_call(&jpd, __func__, MI_IOWR(9, sizeof a), &a);
        if (rc == 0) {
            *out = a.buf;
            out->head_va = (uint8_t *)r->va + (uint32_t)(out->head_phys - r->phys);
        }
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

/* PutStreamBuf commits a reservation, DropStreamBuf gives it up */
static int buf_call(const char *fn, unsigned nr, unsigned dev, unsigned chn, struct stream_buf *buf)
{
    int rc = bad_args(fn, dev, chn, 1, buf);
    if (rc)
        return rc;
    struct { uint32_t dev, chn; struct stream_buf buf; } a = { dev, chn, *buf };
    return mi_dev_call(&jpd, fn, MI_IOW(nr, sizeof a), &a);
}

int MI_JPD_PutStreamBuf(unsigned dev, unsigned chn, struct stream_buf *buf) { return buf_call(__func__, 0xa, dev, chn, buf); }
int MI_JPD_DropStreamBuf(unsigned dev, unsigned chn, struct stream_buf *buf) { return buf_call(__func__, 0xb, dev, chn, buf); }

int MI_JPD_QueryStreamInfo(unsigned dev, unsigned chn, struct direct_in *in, struct stream_info *out)
{
    int rc = bad_args(__func__, dev, chn, 2, in, out);
    if (rc)
        return rc;
    struct { uint32_t dev, chn; struct direct_in in; struct stream_info info; uint32_t pad; } a = { dev, chn, *in };
    rc = mi_dev_call(&jpd, __func__, MI_IOWR(0xc, sizeof a), &a);
    if (rc == 0)
        *out = a.info;
    return rc;
}

int MI_JPD_DirectBufDecode(unsigned dev, unsigned chn, struct direct_in *in, struct direct_out *out)
{
    int rc = bad_args(__func__, dev, chn, 2, in, out);
    if (rc)
        return rc;
    struct { uint32_t dev, chn; struct direct_in in; struct direct_out out; } a = { dev, chn, *in, *out };
    return mi_dev_call(&jpd, __func__, MI_IOW(0xd, sizeof a), &a);
}
