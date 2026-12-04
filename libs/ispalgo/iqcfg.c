/* libispalgo: loading the IQ file. The file is a checksum word, a zero word and then every item in enum order, each
 * as {u32 enum; value}; only the item table says where an item is. */
#include <stdlib.h>
#include <string.h>
#include "iqcfg.h"
#include "ispalgo.h"

struct iq_cfg {
    uint32_t size;
    uint32_t at[IQ_ITEMS];          /* where each item's entry starts in data */
    uint8_t  data[];
};

static uint32_t layout(uint32_t *at)
{
    uint32_t pos = 0;
    for (unsigned e = 0; e < IQ_ITEMS; e++) {
        at[e] = pos;
        pos += iq_items[e].entry;
    }
    return pos;
}

/* 0 when the file's checksum (the sum of the data's words) holds; the handle is kept either way. */
int IspLoadIqCfg(void **handle, const void *file, unsigned size)
{
    uint32_t at[IQ_ITEMS], need = layout(at);
    struct iq_cfg *cfg = calloc(1, sizeof *cfg + need);
    *handle = cfg;
    if (!cfg)
        return -1;
    cfg->size = need;
    memcpy(cfg->at, at, sizeof at);
    if (size < need)
        return -1;
    const uint8_t *f = file;
    memcpy(cfg->data, f + 8, size - 8 < need ? size - 8 : need);
    uint32_t sum = 0, w;
    for (uint32_t i = 0; i + 4 <= need; i += 4) {
        memcpy(&w, cfg->data + i, 4);
        sum += w;
    }
    memcpy(&w, f, 4);
    return sum == w ? 0 : -1;
}

void IspFreeIqCfg(void **handle)
{
    free(*handle);
    *handle = NULL;
}

void iq_get(const struct iq_cfg *cfg, unsigned e, void *dst)
{
    if (cfg && e < IQ_ITEMS)
        memcpy(dst, cfg->data + cfg->at[e] + 4, iq_items[e].value);
}

const char sstar_mi_so_version_string[] = "OpenMicroCam libispalgo 1";

const char *IspAlgoVerInfo(void) { return sstar_mi_so_version_string; }
