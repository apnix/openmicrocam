// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * A small JSON reader for the view configurations. It accepts what the vendor's module accepts (stack §4.3, §4.4):
 * text after the first value is ignored, keys are found without regard to case (the first match wins), an object's
 * members count and index like an array's items, and numbers are read by the module's own decimal reader, whose
 * digits are summed in doubles (lib §8.2) — so a value such as 0.1 lands on the same double, and its float, as there.
 */
#include "gen.h"

enum { J_NULL, J_FALSE, J_TRUE, J_NUM, J_STR, J_ARR, J_OBJ };

struct json {
	u8 type;
	char *key;		/* in an object */
	char *str;
	char num[64];		/* a number's characters, read when asked for (no floating point while parsing) */
	struct json *first, *next;
};

#define DEPTH_MAX	1000

static const char *skip(const char *p)
{
	while (*p && (u8)*p <= ' ')
		p++;
	return p;
}

static void *node(void)
{
	return gen_alloc(sizeof(struct json));
}

void json_free(struct json *j)
{
	struct json *n;

	while (j) {
		n = j->next;
		json_free(j->first);
		gen_free(j->key);
		gen_free(j->str);
		gen_free(j);
		j = n;
	}
}

/* a number's characters; one the decimal reader would refuse is no number (an 'e' without its exponent) */
static const char *number(const char *p, struct json *j)
{
	const char *q;
	u32 n = 0;

	while (n < sizeof(j->num) - 1 && ((*p >= '0' && *p <= '9') || *p == '+' || *p == '-' || *p == 'e' ||
					  *p == 'E' || *p == '.'))
		j->num[n++] = *p++;
	j->num[n] = 0;
	for (q = j->num; *q && (*q | 0x20) != 'e'; q++)
		;
	if (*q && !(q[1] == '-' || q[1] == '+' || (q[1] >= '0' && q[1] <= '9')) && j->num[0] != '-')
		return NULL;
	j->type = J_NUM;
	return p;
}

static u32 hex4(const char *p)
{
	u32 v = 0, i;

	for (i = 0; i < 4; i++) {
		char c = p[i];

		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= (u32)(c - '0');
		else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f')
			v |= (u32)((c | 0x20) - 'a' + 10);
		else
			return ~0u;
	}
	return v;
}

/* a string after its opening quote; *out gets it unescaped (a \u escape becomes UTF-8) */
static const char *string(const char *p, char **out)
{
	const char *q = p;
	char *s, *d;
	u32 n = 0, u;

	while (*q && *q != '"') {
		if (*q == '\\') {
			if (!q[1])
				return NULL;
			q++;
		}
		q++;
		n++;
	}
	if (*q != '"')
		return NULL;
	s = d = gen_alloc(n * 4 + 1);
	if (!s)
		return NULL;
	while (p < q) {
		if (*p != '\\') {
			*d++ = *p++;
			continue;
		}
		p++;
		switch (*p) {
		case 'b': *d++ = '\b'; break;
		case 'f': *d++ = '\f'; break;
		case 'n': *d++ = '\n'; break;
		case 'r': *d++ = '\r'; break;
		case 't': *d++ = '\t'; break;
		case '"': case '\\': case '/': *d++ = *p; break;
		case 'u':
			u = hex4(p + 1);
			if (u == ~0u)
				goto bad;
			p += 4;
			if (u < 0x80) {
				*d++ = (char)u;
			} else if (u < 0x800) {
				*d++ = (char)(0xc0 | u >> 6);
				*d++ = (char)(0x80 | (u & 0x3f));
			} else {
				*d++ = (char)(0xe0 | u >> 12);
				*d++ = (char)(0x80 | ((u >> 6) & 0x3f));
				*d++ = (char)(0x80 | (u & 0x3f));
			}
			break;
		default:
			goto bad;
		}
		p++;
	}
	*d = 0;
	*out = s;
	return q + 1;
bad:
	gen_free(s);
	return NULL;
}

static const char *value(const char *p, struct json *j, u32 depth);

/* the items of an array or the members of an object, up to its closing bracket */
static const char *members(const char *p, struct json *j, bool obj, u32 depth)
{
	struct json **link = &j->first, *c;

	if (depth >= DEPTH_MAX)
		return NULL;
	p = skip(p);
	if (*p == (obj ? '}' : ']'))
		return p + 1;
	for (;;) {
		c = node();
		if (!c)
			return NULL;
		*link = c;
		link = &c->next;
		if (obj) {
			p = skip(p);
			if (*p != '"')
				return NULL;
			p = string(p + 1, &c->key);
			if (!p)
				return NULL;
			p = skip(p);
			if (*p != ':')
				return NULL;
			p++;
		}
		p = value(skip(p), c, depth + 1);
		if (!p)
			return NULL;
		p = skip(p);
		if (*p == ',') {
			p++;
			continue;
		}
		if (*p != (obj ? '}' : ']'))
			return NULL;
		return p + 1;
	}
}

static const char *value(const char *p, struct json *j, u32 depth)
{
	if (!strncmp(p, "null", 4)) {
		j->type = J_NULL;
		return p + 4;
	}
	if (!strncmp(p, "false", 5)) {
		j->type = J_FALSE;
		return p + 5;
	}
	if (!strncmp(p, "true", 4)) {
		j->type = J_TRUE;
		return p + 4;
	}
	if (*p == '"') {
		j->type = J_STR;
		return string(p + 1, &j->str);
	}
	if (*p == '-' || (*p >= '0' && *p <= '9'))
		return number(p, j);
	if (*p == '[') {
		j->type = J_ARR;
		return members(p + 1, j, false, depth);
	}
	if (*p == '{') {
		j->type = J_OBJ;
		return members(p + 1, j, true, depth);
	}
	return NULL;
}

struct json *json_parse(const char *text)
{
	struct json *j;
	const char *p = text;

	if (!p)
		return NULL;
	if ((u8)p[0] == 0xef && (u8)p[1] == 0xbb && (u8)p[2] == 0xbf)
		p += 3;
	j = node();
	if (!j)
		return NULL;
	if (!value(skip(p), j, 0)) {
		json_free(j);
		return NULL;
	}
	return j;
}

static int lower(int c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

struct json *json_get(struct json *o, const char *key)
{
	struct json *c;
	const char *a, *b;

	if (!o || !key)
		return NULL;
	for (c = o->first; c; c = c->next) {
		if (!c->key)
			continue;
		for (a = c->key, b = key; *a && lower((u8)*a) == lower((u8)*b); a++, b++)
			;
		if (lower((u8)*a) == lower((u8)*b))
			return c;
	}
	return NULL;
}

u32 json_count(struct json *o)
{
	struct json *c;
	u32 n = 0;

	for (c = o ? o->first : NULL; c; c = c->next)
		n++;
	return n;
}

struct json *json_item(struct json *o, u32 i)
{
	struct json *c;

	for (c = o ? o->first : NULL; c && i; c = c->next)
		i--;
	return c;
}

/* a number's characters, or NULL for anything else */
const char *json_text(struct json *n)
{
	return n && n->type == J_NUM ? n->num : NULL;
}

/* a multi-view view must lie inside the screen, in a mode that can share one (lib §8.2) */
static bool view_fits(const struct gen_cfg *c, s32 sw, s32 sh)
{
	switch (c->mode) {
	case 2: case 4: case 5: case 6: case 7: case 10: case 11:
		break;
	default:
		return false;
	}
	return sw >= 1 && c->out_x >= 0 && c->out_x < sw && c->out_y < sh && c->out_x + c->out_w <= sw &&
	       c->out_y + c->out_h <= sh;
}

static s32 top_int(struct json *j, const char *key, bool *ok)
{
	s32 v = 0;

	gen_fpu(1);
	*ok = json_number(json_get(j, key), &v, NULL);
	gen_fpu(0);
	return v;
}

/* the views a one-view configuration (JSON, text or text file) makes, by its mode (stack §5.3): four for the
 * 4-region modes, two for the 2-panorama ones, none for map2bin and perspective, one for the rest */
static u32 view_count(s32 mode)
{
	switch (mode) {
	case 0: case 1:
		return 4;
	case 3: case 8:
		return 2;
	case 2: case 4: case 5: case 6: case 7: case 9: case 10: case 11:
		return 1;
	default:
		return 0;
	}
}

/* what the stock front end sets in view i before its table is made: the view's index; RSC's region, one slice of
 * the output; and, for a configuration given as text (not as a text file), the view's position for its mode.
 * No floating point here: the float constants are stored as their bits. */
static void view_preset(struct gen_cfg *c, u32 i, u32 kind)
{
	c->view = (s32)i;
	if (kind == CFG_TEXT) {
		c->tilt = 60;
		c->zoom = 150.0f;
		switch (c->mode) {
		case 0: case 1: case 7:
			c->pan = c->rotate = c->out_rot = 0;
			c->tilt = c->mode == 0 ? -50 : 50;
			break;
		case 2:
			c->pan = c->tilt = c->rotate = c->out_rot = 0;
			break;
		case 3: case 4: case 8: case 10:
			c->r_in = 10;
			c->r_out = 550;
			c->th_start = 0;
			c->th_end = 360;
			break;
		case 5: case 11:
			c->zoom_h = c->zoom_v = 100.0f;
			c->pan = c->tilt = 0;
			if (c->mode == 5)
				c->fc = 1.0f;
			break;
		case 9:
			c->pan = c->tilt = c->rotate = c->out_rot = 0;
			c->zoom = 135.0f;
			break;
		}
	}
	if (c->mode == 9)
		cfg_strip(c, i, 1);
}

/* RSC's strip i of `strips` (0 counts as 1): the output's rows over the strips, plus one, made even, laid from the top
 * and each written over the rows it covers */
void cfg_strip(struct gen_cfg *c, u32 i, u32 strips)
{
	s32 h = (c->out_h / (s32)(strips ? strips : 1) + 1) & ~1;

	c->rsc[0] = 0;
	c->rsc[1] = h * (s32)i;
	c->rsc[2] = c->out_w;
	c->rsc[3] = h;
	c->out_x = 0;
	c->out_y = h * (s32)i;
}

/* DIS's views 0 … strips − 1 as RSC strips of one output. Where the height is not a whole number of those strips the
 * last one is made to end on the output's last row: as laid, it would run past the output or leave rows below it
 * unwritten. A last strip that would start below the output: -1. */
int cfg_strips(struct gen_cfg *v, u32 strips)
{
	struct gen_cfg *last = &v[strips - 1];
	u32 i;

	for (i = 0; i < strips; i++)
		cfg_strip(&v[i], i, strips);
	if (last->rsc[1] >= last->out_h)
		return -1;
	last->rsc[3] = last->out_h - last->rsc[1];
	return 0;
}

/* view i of a one-view configuration: its base as it stands now — the generator's set-up clamps the base in place,
 * as the stock module's does its one parameter record — with the view's presets */
void cfg_view(struct gen_views *out, u32 i)
{
	out->v[i] = out->base;
	view_preset(&out->v[i], i, out->kind);
}

/* the configuration buffer (`size` bytes, then a NUL and GEN_TEXT_PAD more zeros) in the stock module's order of
 * forms (stack §4.3): multi-view JSON, JSON, text of fewer than 0x800 bytes with its NUL, the path of a text file;
 * CFG_NONE for anything else */
int cfg_read(const char *buf, u32 size, struct gen_views *out)
{
	struct json *j = json_parse(buf), *vc = NULL, *item;
	s32 us = -1, upd, sw, sh;
	u32 n = 0, i;
	bool ok, num = false;
	char *file;
	u8 *data;

	out->kind = CFG_NONE;
	out->n = 0;
	if (j) {
		us = top_int(j, "update_screen", &num);
		vc = json_get(j, "views_config");
		n = json_count(vc);
	}
	if (j && num && (us == 0 || us == 1) && vc && n >= 1) {
		ok = n <= GEN_JSON_VIEWS;
		sw = top_int(j, "screen_width", &num);
		sh = top_int(j, "screen_height", &num);
		for (i = 0; ok && i < n; i++) {
			item = json_item(vc, i);
			memset(&out->v[i], 0, sizeof(out->v[i]));
			gen_fpu(1);
			ok = !cfg_from_json(item, &out->v[i]);
			gen_fpu(0);
			upd = top_int(item, "update_view", &num);
			ok = ok && num && (upd == 0 || upd == 1);
			out->update[i] = (s8)upd;
			if (ok) {
				out->v[i].screen_w = sw;
				out->v[i].screen_h = sh;
			}
			ok = ok && view_fits(&out->v[i], sw, sh);
			out->v[i].view = (s32)i;
		}
		if (ok) {
			out->kind = CFG_MULTI;
			out->n = n;
			out->update_screen = us;
		}
	} else if (j && json_count(j) >= 1) {
		n = json_count(j);
		ok = true;
		for (i = 0; ok && i < n; i++) {
			memset(&out->v[0], 0, sizeof(out->v[0]));
			gen_fpu(1);
			ok = !cfg_from_json(json_item(j, i), &out->v[0]);
			gen_fpu(0);
		}
		if (ok) {
			memset(&out->v[0], 0, sizeof(out->v[0]));
			gen_fpu(1);
			cfg_from_json(json_item(j, 0), &out->v[0]);
			gen_fpu(0);
			out->v[0].out_x = out->v[0].out_y = 0;
			out->kind = CFG_JSON;
		}
	}
	json_free(j);
	if (out->kind == CFG_NONE) {
		memset(&out->v[0], 0, sizeof(out->v[0]));
		if (size + 1 < 0x800 && cfg_text(buf, size + 1, &out->v[0]) == GEN_OK)
			out->kind = CFG_TEXT;
	}
	if (out->kind == CFG_NONE) {
		data = gen_read_file(buf, &n);
		file = data && n ? gen_alloc(n + 1 + GEN_TEXT_PAD) : NULL;
		if (file) {
			memcpy(file, data, n);
			memset(&out->v[0], 0, sizeof(out->v[0]));
			if (cfg_text(file, (u32)strnlen(file, n), &out->v[0]) == GEN_OK)
				out->kind = CFG_FILE;
		}
		gen_free(file);
		gen_free(data);
	}
	if (out->kind == CFG_JSON || out->kind == CFG_TEXT || out->kind == CFG_FILE) {
		out->base = out->v[0];
		out->n = view_count(out->v[0].mode);
	}
	return out->kind;
}
