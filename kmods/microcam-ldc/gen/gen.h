/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The table generator of microcam_ldc: from a view's configuration (JSON or the text options) and an optional lens
 * calibration to the table the LDC engine runs on. Plain C with floating point: the kernel calls it between
 * kernel_neon_begin and kernel_neon_end, the host tester links it as it is. The stitch overlap's mix (blend.c), plain
 * integer C that the tester links too, is declared here with it.
 * The vendor's generator and its table: docs/firmware/components/ldc-2-eptz-lib.md («lib»), ldc-1-stack.md («stack»).
 */
#ifndef MICROCAM_LDC_GEN_H
#define MICROCAM_LDC_GEN_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/string.h>
#include <linux/math64.h>
#else
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stddef.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
/* the kernel's 64-by-32 division, cut toward zero as C's */
static inline s64 div_s64(s64 a, s32 b) { return a / b; }
#endif

#define ARRAY_LEN(a)	(sizeof(a) / sizeof((a)[0]))

/* what the host gives the generator: zeroed memory, a file's contents, a log line */
void *gen_alloc(u32 size);
void gen_free(void *p);
u8 *gen_read_file(const char *path, u32 *size);
void gen_log(const char *fmt, ...);
/* floating point on (1) and off (0): the generator uses it only between the two, and neither sleeps nor
 * allocates there (the kernel's kernel_neon_begin / kernel_neon_end) */
void gen_fpu(int on);

/* ---- numbers (num.c) ---- */
typedef s64 fx;			/* 32.32 */
#define FX_ONE		(1LL << 32)
#define FX_THIRD	0x55555555LL
fx fx_mul(fx a, fx b);
fx fx_inv(fx v);
fx fx_sin(fx x);
fx fx_cos(fx x);
fx fx_tan(fx x);
fx fx_atan(fx x);
fx fx_atan2(fx y, fx x);
fx fx_sqrt(fx x);
fx fx_from_double(double d);
double fx_to_double(fx v);
float f_sin(float a);
float f_cos(float a);
float f_tan(float a);
float f_sqrt(float a);
float f_atan2(float y, float x);
s32 q15_of(float f);
s32 int_of(float f);
float q15_float(s32 q);
#define Q15(i)		((s32)((u32)(i) << 15))

/* the product, a half added toward its sign, then shifted down (a negative one rounds toward −∞ below −½) */
static inline s32 q15_mul(s32 a, s32 b)
{
	s64 p = (s64)a * b;

	return (s32)((p < 0 ? p - 0x4000 : p + 0x4000) >> 15);
}

/* a / b in Q15, half of b added toward the quotient's sign, then cut toward zero */
static inline s32 q15_div(s32 a, s32 b)
{
	s64 n = (s64)a * 32768;
	s32 hb = b / 2;

	return (s32)div_s64((a >= 0) == (b >= 0) ? n + hb : n - hb, b);
}

/* half away from zero: a value already biased by ±0x4000, cut toward zero */
static inline s32 q15_to_qn(s32 q)
{
	return q < 0 ? -(-q >> 15) : q >> 15;
}
static inline s32 q15_int(s32 q) { return q >> 15; }

/* ---- a view's configuration: the JSON keys and the text options fill it (stack §4.4, lib §10) ---- */
#define GEN_PATH	0x400
struct gen_cfg {
	s32 mode;			/* ldc_mode */
	s32 in_w, in_h, out_w, out_h;
	s32 xc, yc, radius;		/* the lens centre and radius on the input */
	s32 grid_w, grid_h;
	s32 pan_lo, pan_hi, tilt_lo, tilt_hi, zoom_lo, zoom_hi, rot_lo, rot_hi, rad_lo, rad_hi;
	s32 hw_mode;
	s32 xc_off, yc_off;
	s32 frames;
	s32 eis_split;
	s32 table_w;
	s32 xbits, ybits;
	s32 fov_out;
	s32 map_w, map_h;
	s32 square[4];
	s32 stereo[7];
	s32 blend_pct;
	s32 off_x, off_y;		/* output_offset */
	s32 x_ratio, y_ratio;		/* x_resize_ratio, y_resize_ratio */
	s32 calib_type;
	s32 crop;
	s32 table_mode;
	s32 screen_w, screen_h, out_x, out_y;
	s32 pixel_size;
	s32 view;
	s32 pan, tilt, rotate;
	float zoom, zoom_h, zoom_v, fc;
	s32 out_rot;
	s32 r_in, r_out, th_start, th_end;
	s32 debug;
	s32 distort;
	s32 rsc[4];			/* x, y, w, h */
	u32 m33[9];			/* as the JSON reader leaves them: ints, but m6 and m8 float bits */
	float fov_h, fov_v;
	const u8 *calib;		/* the calibration the channel was given, or NULL */
	u32 calib_size;
	char path[9][GEN_PATH];		/* the text options' file paths (-i -o -b -g, -bx -by -bp -bq) */
	u32 path_len[9];
};

/* the reader's verdict on a configuration buffer (stack §4.3) */
enum { CFG_NONE = 0, CFG_JSON = 1, CFG_TEXT = 2, CFG_FILE = 3, CFG_MULTI = 4 };
#define GEN_JSON_VIEWS	16
#define GEN_VIEWS	100
struct gen_views {
	u32 kind;
	u32 n;
	struct gen_cfg base;		/* a one-view configuration (JSON, text, text file) as read: its generators
					 * are opened from it, its n views made from it by cfg_view (stack §5.3) */
	s32 update_screen;
	s8 update[GEN_VIEWS];
	struct gen_cfg v[GEN_VIEWS];
};

/* json.c */
struct json;
struct json *json_parse(const char *text);
void json_free(struct json *j);
struct json *json_get(struct json *o, const char *key);
u32 json_count(struct json *o);
struct json *json_item(struct json *o, u32 i);
const char *json_text(struct json *n);	/* a number's characters, or NULL */
bool json_number(struct json *n, s32 *i, double *d);	/* cfg.c: floating point, inside gen_fpu */

/* cfg.c */
int cfg_from_json(struct json *view, struct gen_cfg *c);
int cfg_read(const char *buf, u32 size, struct gen_views *out);
void cfg_view(struct gen_views *out, u32 i);
void cfg_strip(struct gen_cfg *c, u32 i, u32 strips);
int cfg_strips(struct gen_cfg *v, u32 strips);

/* text.c: the text options into a zeroed configuration; the text has GEN_TEXT_PAD zero bytes after `len` */
#define GEN_TEXT_PAD	8
int cfg_text(const char *s, u32 len, struct gen_cfg *c);

/* ---- a view's table (gen.c) ---- */
struct gen;
#define GEN_OK		0x200
struct gen *gen_open(struct gen_cfg *c, int *err);
int gen_table(struct gen *g, struct gen_cfg *c, u8 **table, u32 *size);
void gen_close(struct gen *g);
#define TABLE_HEAD	0x60
#define TABLE_BLOCK	0x16c0

/* ---- the stitch overlap (blend.c) ---- */
bool blend_weights(u8 *a, u32 w, u32 h);
u32 blend_weights_size(u32 w, u32 h);
void blend_frame(u8 *y, u8 *uv, u32 stride, u32 from, u32 to, u32 w, u32 h, const u8 *a);

#endif
