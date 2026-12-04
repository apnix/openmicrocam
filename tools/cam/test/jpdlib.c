/* libmi_jpd, the vendor's against ours: every function with good and wrong arguments, the ring path (reserve, write the
 * picture through the address given, commit or drop), the direct decode into a buffer of the tester's — in one process,
 * compared call by call by libpair.h. Its channel is 7, beside the channels of the decoder's other users (microcamd);
 * the device is made before both runs, and DestroyDev is answered without the kernel (libpair.h FAKE). Its exit still
 * takes the device from them: the stock module and ours take it down at the close of any /dev/mi_jpd descriptor.
 * The decided differences (the user, 2026-11-22): a second DestroyChn does not unmap the ring's mapping again (the
 * vendor's makes the MI_SYS_Munmap call a second time), and a reservation answered BUF_FULL does not wait 30 ms more
 * (timed). A NULL init word, which the vendor's library ends the process on, is run on ours alone:
 * «decided CreateDev NULL: ok» or «WRONG».
 * usage: jpdlib <the vendor's libmi_jpd.so> <ours> <a JPEG, baseline, up to 1 MiB> */
#include <fcntl.h>
#include <time.h>
#include "libpair.h"

struct chn_attr { uint32_t ring_size, pixel_format, max_width, max_height; };
struct stream_buf { uint8_t *head_va; uint64_t head_phys; uint32_t head_len; uint8_t *tail_va; uint64_t tail_phys;
                    uint32_t tail_len, content_len; };
struct direct_in { void *va; uint64_t phys; uint32_t len; };
struct direct_out { uint32_t pixel_format, width, height, stride[2]; uint64_t phys[2]; };

int MI_JPD_CreateDev(unsigned dev, uint32_t *p);
int MI_JPD_DestroyDev(unsigned dev);
int MI_JPD_CreateChn(unsigned dev, unsigned chn, struct chn_attr *a);
int MI_JPD_DestroyChn(unsigned dev, unsigned chn);
int MI_JPD_GetChnAttr(unsigned dev, unsigned chn, uint32_t out[6]);
int MI_JPD_StartChn(unsigned dev, unsigned chn);
int MI_JPD_StopChn(unsigned dev, unsigned chn);
int MI_JPD_GetChnStatus(unsigned dev, unsigned chn, uint32_t out[7]);
int MI_JPD_ResetChn(unsigned dev, unsigned chn);
int MI_JPD_GetStreamBuf(unsigned dev, unsigned chn, uint32_t len, struct stream_buf *b, int32_t ms);
int MI_JPD_PutStreamBuf(unsigned dev, unsigned chn, struct stream_buf *b);
int MI_JPD_DropStreamBuf(unsigned dev, unsigned chn, struct stream_buf *b);
int MI_JPD_QueryStreamInfo(unsigned dev, unsigned chn, struct direct_in *in, uint32_t out[5]);
int MI_JPD_DirectBufDecode(unsigned dev, unsigned chn, struct direct_in *in, struct direct_out *out);

int MI_SYS_MMA_Alloc(unsigned short soc, unsigned char *heap, unsigned size, uint64_t *phys);
int MI_SYS_MMA_Free(unsigned short soc, uint64_t phys);
int MI_SYS_Mmap(uint64_t phys, unsigned size, void **va, unsigned char cached);
int MI_SYS_Munmap(void *va, unsigned size);

#define C 7
#define OUT_W 1024
#define OUT_H 1024
#define OUT_SIZE (OUT_W * 2 * OUT_H)

static uint8_t jpeg[1 << 20];
static uint32_t jpeg_len;
static uint64_t frame_phys;
static void *frame_va;

static uint32_t sum(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

/* The ring reservation's addresses come from the kernel and the mapping: the length is what is compared. */
static void vary_reservation(void) { VARY("out 0-10"); VARY("out 14-20"); }
static void vary_commit(void) { VARY("io0 in 8-c"); VARY("io0 out 8-c"); VARY("io0 in 10-18"); VARY("io0 out 10-18"); }

static void scenario(void)
{
    static uint32_t init, words[8];
    static struct chn_attr attr = { 1 << 20, 0, 0x2000, 0x2000 };
    static struct stream_buf sb;
    static struct direct_in in;
    static struct direct_out out;

    DO("CreateDev dev 1", L(MI_JPD_CreateDev)(1, &init), NULL, 0);
    DO("CreateDev", L(MI_JPD_CreateDev)(0, &init), NULL, 0);
    DO("CreateDev again", L(MI_JPD_CreateDev)(0, &init), NULL, 0);
    DO("DestroyDev dev 1", L(MI_JPD_DestroyDev)(1), NULL, 0);
    DO("CreateChn dev 1", L(MI_JPD_CreateChn)(1, C, &attr), NULL, 0);
    DO("CreateChn chn 16", L(MI_JPD_CreateChn)(0, 16, &attr), NULL, 0);
    DO("CreateChn NULL", L(MI_JPD_CreateChn)(0, C, NULL), NULL, 0);
    DO("CreateChn", L(MI_JPD_CreateChn)(0, C, &attr), NULL, 0);
    DO("CreateChn again", L(MI_JPD_CreateChn)(0, C, &attr), NULL, 0);
    memset(words, 0, sizeof words);
    DO("GetChnAttr", L(MI_JPD_GetChnAttr)(0, C, words), words, 24);
    DO("GetChnAttr NULL", L(MI_JPD_GetChnAttr)(0, C, NULL), NULL, 0);
    DO("GetChnAttr chn 16", L(MI_JPD_GetChnAttr)(0, 16, words), NULL, 0);
    DO("GetStreamBuf not started", L(MI_JPD_GetStreamBuf)(0, C, jpeg_len, &sb, 100), NULL, 0);
    DO("StartChn dev 1", L(MI_JPD_StartChn)(1, C), NULL, 0);
    DO("StartChn chn 16", L(MI_JPD_StartChn)(0, 16), NULL, 0);
    DO("StartChn", L(MI_JPD_StartChn)(0, C), NULL, 0);
    DO("ResetChn started", L(MI_JPD_ResetChn)(0, C), NULL, 0);
    DO("GetStreamBuf NULL", L(MI_JPD_GetStreamBuf)(0, C, jpeg_len, NULL, 100), NULL, 0);
    DO("GetStreamBuf chn 16", L(MI_JPD_GetStreamBuf)(0, 16, jpeg_len, &sb, 100), NULL, 0);

    /* the ring path: the picture written through the address the reservation gives, then committed */
    memset(&sb, 0, sizeof sb);
    DO("GetStreamBuf", L(MI_JPD_GetStreamBuf)(0, C, jpeg_len, &sb, 1000), &sb, sizeof sb);
    vary_reservation();
    VARY("io0 out 8-c"), VARY("io1 in 0-4"), VARY("io1 out 0-4"), VARY("io1 out 8-10"), VARY("io2"), VARY("io3 out 18-20");
    if (sb.head_va && sb.head_len >= jpeg_len)
        memcpy(sb.head_va, jpeg, jpeg_len);
    sb.content_len = jpeg_len;
    DO("PutStreamBuf", L(MI_JPD_PutStreamBuf)(0, C, &sb), NULL, 0);
    vary_commit();
    usleep(200 * 1000);
    memset(words, 0, sizeof words);
    DO("GetChnStatus after decode", L(MI_JPD_GetChnStatus)(0, C, words), words, 28);
    DO("GetStreamBuf again", L(MI_JPD_GetStreamBuf)(0, C, jpeg_len, &sb, 1000), &sb, sizeof sb);
    vary_reservation(), VARY("io0 out 18-20");
    DO("DropStreamBuf", L(MI_JPD_DropStreamBuf)(0, C, &sb), NULL, 0);
    vary_commit();
    DO("PutStreamBuf NULL", L(MI_JPD_PutStreamBuf)(0, C, NULL), NULL, 0);
    DO("DropStreamBuf chn 16", L(MI_JPD_DropStreamBuf)(0, 16, &sb), NULL, 0);
    DO("GetStreamBuf too big", L(MI_JPD_GetStreamBuf)(0, C, 2 << 20, &sb, 50), NULL, 0);
    {
        /* with no wait asked, the answer BUF_FULL is not held back by 30 ms: 1 held back, 0 not, 2 another answer */
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int full = L(MI_JPD_GetStreamBuf)(0, C, 2 << 20, &sb, 0);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long us = (t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000;
        static uint32_t slow;
        slow = (unsigned)full != 0xA020200F ? 2 : us >= 25000;
        NOTE("GetStreamBuf BUF_FULL with no wait is held back 30 ms (1) or not (0)", &slow, 4);
    }
    DO("GetChnStatus NULL", L(MI_JPD_GetChnStatus)(0, C, NULL), NULL, 0);
    DO("GetChnAttr after decode", L(MI_JPD_GetChnAttr)(0, C, words), words, 24);

    /* the direct path: the picture from the tester's memory into the tester's buffer */
    in = (struct direct_in){ jpeg, 0, jpeg_len };
    memset(words, 0, sizeof words);
    DO("QueryStreamInfo", L(MI_JPD_QueryStreamInfo)(0, C, &in, words), words, 20);
    DO("QueryStreamInfo in NULL", L(MI_JPD_QueryStreamInfo)(0, C, NULL, words), NULL, 0);
    DO("QueryStreamInfo out NULL", L(MI_JPD_QueryStreamInfo)(0, C, &in, NULL), NULL, 0);
    out = (struct direct_out){ 0, words[3], words[4], { OUT_W * 2, 0 }, { frame_phys, 0 } };
    out.height = OUT_H;
    memset(frame_va, 0, OUT_SIZE);
    DO("DirectBufDecode", L(MI_JPD_DirectBufDecode)(0, C, &in, &out), NULL, 0);
    uint32_t h = sum(frame_va, OUT_SIZE);
    NOTE("DirectBufDecode frame", &h, 4);
    DO("DirectBufDecode out NULL", L(MI_JPD_DirectBufDecode)(0, C, &in, NULL), NULL, 0);
    DO("DirectBufDecode dev 1", L(MI_JPD_DirectBufDecode)(1, C, &in, &out), NULL, 0);
    memset(words, 0, sizeof words);
    DO("GetChnStatus", L(MI_JPD_GetChnStatus)(0, C, words), words, 28);

    DO("StopChn chn 16", L(MI_JPD_StopChn)(0, 16), NULL, 0);
    DO("StopChn", L(MI_JPD_StopChn)(0, C), NULL, 0);
    DO("StopChn again", L(MI_JPD_StopChn)(0, C), NULL, 0);
    DO("ResetChn", L(MI_JPD_ResetChn)(0, C), NULL, 0);
    DO("ResetChn dev 1", L(MI_JPD_ResetChn)(1, C), NULL, 0);
    DO("DestroyChn chn 16", L(MI_JPD_DestroyChn)(0, 16), NULL, 0);
    DO("DestroyChn", L(MI_JPD_DestroyChn)(0, C), NULL, 0);
    VARY("io0");
    DO("DestroyChn again", L(MI_JPD_DestroyChn)(0, C), NULL, 0);
    VARY("io0");                        /* the mapping left from before is unmapped again: its address */
    DO("GetChnStatus destroyed", L(MI_JPD_GetChnStatus)(0, C, words), NULL, 0);
    FAKE(0);
    DO("DestroyDev", L(MI_JPD_DestroyDev)(0), NULL, 0);
    FAKE(0xA0202009);
    DO("DestroyDev not inited", L(MI_JPD_DestroyDev)(0), NULL, 0);
}

int main(int argc, char **argv)
{
    int fd = argc > 3 ? open(argv[3], O_RDONLY) : -1;
    jpeg_len = fd < 0 ? 0 : read(fd, jpeg, sizeof jpeg);
    if (fd < 0 || jpeg_len == 0 || jpeg_len == sizeof jpeg) {
        printf("usage: jpdlib <the vendor's libmi_jpd.so> <ours> <a JPEG up to 1 MiB>\n");
        return 2;
    }
    static uint32_t init;
    int made = MI_JPD_CreateDev(0, &init);
    if (made != 0 && made != (int)0xA0202009) {
        printf("CreateDev: %08x\n", made);
        return 2;
    }
    if (MI_SYS_MMA_Alloc(0, NULL, OUT_SIZE, &frame_phys) || MI_SYS_Mmap(frame_phys, OUT_SIZE, &frame_va, 0)) {
        printf("no memory for the frame\n");
        return 2;
    }
    int rc = pair_main(argc, argv, scenario);
    if (argc > 2 && (pair_lib = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL))) {
        int null_init = L(MI_JPD_CreateDev)(0, NULL);
        printf("decided CreateDev NULL: %s\n", (unsigned)null_init == 0xA0202006u ? "ok" : "WRONG");
    }
    MI_SYS_Munmap(frame_va, OUT_SIZE);
    MI_SYS_MMA_Free(0, frame_phys);
    return rc;
}
