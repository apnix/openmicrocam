/* libispalgo: the IQ file as the algorithms read it. */
#ifndef IQCFG_H
#define IQCFG_H

#include <stdint.h>

#define IQ_ITEMS 1072

struct iq_item { uint16_t entry, value; };
extern const struct iq_item iq_items[IQ_ITEMS];

struct iq_cfg;

/* Copies item e's value (its bytes as stored) to dst; nothing without a file. */
void iq_get(const struct iq_cfg *cfg, unsigned e, void *dst);

#endif
