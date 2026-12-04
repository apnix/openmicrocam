/* libcus3a: services for customer algorithms — fewer AE blocks, DMA buffers, waiting for a frame. */
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>
#include "cus3a.h"

/* Averages the {R, G, B, Y} blocks of an inX x inY grid down to outX x outY. The sums are 32-bit (the vendor's were
 * 16-bit and wrapped above 257 blocks of 255); the block
 * indices are 8-bit, as the callers of this interface get them. */
int CUS3A_AeAvgDownSample(const uint8_t *in, uint8_t *out, unsigned in_x, unsigned in_y, unsigned out_x,
                          unsigned out_y)
{
    if (out_x > in_x || out_y > in_y)
        return -1;
    for (uint8_t j = 0; j < out_y; j++) {
        unsigned y0 = j * in_y / out_y, y1 = (j + 1) * in_y / out_y;
        for (uint8_t i = 0; i < out_x; i++) {
            unsigned x0 = i * in_x / out_x, x1 = (i + 1) * in_x / out_x;
            int n = (int)((x1 - x0) * (y1 - y0));
            for (int ch = 0; ch < 4; ch++) {
                uint32_t sum = 0;
                for (uint8_t y = y0; y < y1; y++)
                    for (uint8_t x = x0; x < x1; x++)
                        sum += in[(y * in_x + x) * 4 + ch];
                out[(j * out_x + i) * 4 + ch] = (uint8_t)((sum + n / 2) / n);
            }
        }
    }
    return 0;
}

int MI_SYS_MMA_Alloc(uint16_t soc, const char *heap, uint32_t size, uint64_t *phys);
int MI_SYS_MMA_Free(uint16_t soc, uint64_t phys);
int MI_SYS_Mmap(uint64_t phys, uint32_t size, void **va, int cached);
int MI_SYS_Munmap(void *va, uint32_t size);

void *pAllocDmaBuffer(const char *name, uint32_t size, uint32_t *phys, uint32_t *miu, int cached)
{
    (void)name;
    uint64_t addr = 0;
    void *va = NULL;
    if (MI_SYS_MMA_Alloc(0, NULL, size, &addr))
        return NULL;
    *phys = *miu = (uint32_t)addr;
    if (MI_SYS_Mmap(addr, size, &va, cached)) {
        MI_SYS_MMA_Free(0, addr);
        return NULL;
    }
    return va;
}

int FreeDmaBuffer(const char *name, uint32_t miu, void *va, uint32_t size)
{
    (void)name;
    MI_SYS_Munmap(va, size);
    MI_SYS_MMA_Free(0, miu);
    return 0;
}

int Cus3AOpenIspFrameSync(int *fd)
{
    *fd = open("/dev/isp_fe", O_RDWR);
    return *fd < 0 ? -1 : 0;
}

int Cus3ACloseIspFrameSync(int fd)
{
    close(fd);
    return 0;
}

/* The channels with a new frame as a bit mask; 0 on a timeout. */
uint32_t Cus3AWaitIspFrameSync(int fd, int timeout_ms)
{
    uint32_t cmd[5] = { 0, 0, 0, 0, 0 }, ev[5] = { 0, 0, 0, 0, 0 };
    if (write(fd, cmd, sizeof cmd) < 0) { /* poll reports a bad descriptor */ }
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, timeout_ms) > 0 && p.revents && read(fd, ev, sizeof ev) < 0)
        ev[0] = 0;
    return ev[0];
}
