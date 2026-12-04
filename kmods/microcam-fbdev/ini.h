/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_FBDEV_INI_H
#define MICROCAM_FBDEV_INI_H
#include <linux/types.h>

const char *ini_section(const char *text, const char *name);
int ini_count(const char *text, const char *name);
bool ini_get(const char *sec, const char *key, char *buf, size_t size);
int ini_u8(const char *sec, const char *key, u8 *v);
int ini_u16(const char *sec, const char *key, u16 *v);
int ini_u32(const char *sec, const char *key, u32 *v);
void ini_str(const char *sec, const char *key, char *buf, size_t size);

#endif
