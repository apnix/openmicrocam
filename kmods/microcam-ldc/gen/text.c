// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * A view's configuration from the text options (lib §10): "-<letters> <values>", each option found by the next '-'
 * and read by a small scanner that knows decimal integers, literal characters and the count of characters read.
 * Values out of their range are kept as given; the result is GEN_OK unless the input width is not a multiple of 32
 * or the input height is odd (0x22E). Integers only: no floating point. The text is read up to `len` and a little
 * past it, as the vendor's scanner does: the caller pads it with zeros (GEN_TEXT_PAD).
 */
#include "gen.h"

/* one "%d": an optional '-', one optional space, then the digits — the first character counted as a digit whatever
 * it is; false when the value starts with anything else */
static bool scan_int(const char *s, u32 *i, s32 *v)
{
	bool neg = false;
	u32 acc = 0;

	if (s[*i] == '-') {
		neg = true;
		*i += s[*i + 1] == ' ' ? 2 : 1;
	} else if (s[*i] == ' ') {
		(*i)++;
	} else if ((u8)(s[*i] - '0') >= 10) {
		return false;
	}
	do
		acc = acc * 10 + (u32)(u8)s[*i] - '0';
	while ((u8)(s[++*i] - '0') < 10);
	*v = (s32)(neg ? 0u - acc : acc);
	return true;
}

/* the scanner over a format of "%d", "%n" and literal characters: the number of values read. A '-' with neither a
 * digit nor a space after it skips its value and the format character after it; "%n" ends the scan. */
static int scan(const char *s, const char *fmt, s32 **v, s32 *used)
{
	u32 i = 0, k = 0;
	int n = 0;

	while (*fmt) {
		if (fmt[0] == '%' && fmt[1] == 'd') {
			if (s[i] == '-' && (u8)(s[i + 1] - '0') >= 10 && s[i + 1] != ' ') {
				k++;
				fmt += 3;
				if (!fmt[-1])
					break;
				continue;
			}
			if (!scan_int(s, &i, v[k++]))
				return n;
			n++;
			fmt += 2;
		} else if (*fmt == s[i]) {
			i++;
			fmt++;
		} else {
			if (fmt[0] == '%' && fmt[1] == 'n')
				*used = (s32)i;
			return n;
		}
	}
	return n;
}

static s32 quot(s32 a, s32 b)
{
	return !b ? 0 : b == -1 ? (s32)(0u - (u32)a) : a / b;
}

#define V(...)	((s32 *[]){ __VA_ARGS__ })

/* a path token after its option: up to the next space or tab, appended to what the option already holds */
static u32 path(const char *s, u32 len, u32 p, struct gen_cfg *c, u32 k)
{
	u32 n = c->path_len[k];

	while (p < len && s[p] != ' ' && s[p] != '\t' && n < GEN_PATH - 1)
		c->path[k][n++] = s[p++];
	c->path[k][n] = 0;
	c->path_len[k] = n;
	return p;
}

/* the options in s[0 .. len) into c, which starts zeroed */
int cfg_text(const char *s, u32 len, struct gen_cfg *c)
{
	s32 used = 0;
	u32 p = 0, q, k;
	int n;

	if (!s)
		return 0x20c;
	c->hw_mode = -1;
	c->x_ratio = c->y_ratio = 100;
	while (p < len) {
		q = p;
		if (s[p] != '-')
			while (q + 1 < len && s[++q] != '-')
				;
		p = q + 1;
		switch (p < len ? s[p] : 0) {
		case 'a':
			p = q + 3;
			scan(s + p, "%d %d %n", V(&c->rad_lo, &c->rad_hi), &used);
			break;
		case 'b':
			k = s[q + 2] == 'p' ? 7 : s[q + 2] == 'q' ? 8 : s[q + 2] == 'x' ? 5 : s[q + 2] == 'y' ? 6 : 2;
			p = path(s, len, q + (k == 2 ? 3 : 4), c, k);
			continue;
		case 'c':
			if (s[q + 2] == 'o') {
				p = q + 4;
				scan(s + p, "%d %d %d %n", V(&c->xc_off, &c->yc_off, &c->radius), &used);
				c->xc = c->yc = -1;
			} else if (s[q + 2] == 'p') {
				p = q + 4;
				scan(s + p, "%d %n", V(&c->crop), &used);
			} else {
				p = q + 3;
				scan(s + p, "%d %d %d %n", V(&c->xc, &c->yc, &c->radius), &used);
				c->xc_off = c->yc_off = -1;
			}
			break;
		case 'd':
			p = q + 3;
			n = scan(s + p, "%d %d %n", V(&c->grid_w, &c->grid_h), &used);
			if (n == 1)
				c->grid_h = c->grid_w;
			break;
		case 'e':
			p = q + 3;
			scan(s + p, "%d%n", V(&c->eis_split), &used);
			break;
		case 'f':
			p = q + (s[q + 2] == 'v' ? 4 : 3);
			scan(s + p, "%d%n", V(s[q + 2] == 'v' ? &c->fov_out : &c->frames), &used);
			break;
		case 'g':
			p = path(s, len, q + 3, c, 3);
			continue;
		case 'h':
			p = q + 3;
			scan(s + p, "%d%n", V(&c->hw_mode), &used);
			break;
		case 'i':
			if (s[q + 2] == 'r') {
				p = q + 4;
				scan(s + p, "%d %d %n", V(&c->x_ratio, &c->y_ratio), &used);
				break;
			}
			p = path(s, len, q + 3, c, 0);
			continue;
		case 'j':
			p = q + 3;
			scan(s + p, "%d %d%n", V(&c->xbits, &c->ybits), &used);
			break;
		case 'k':
			p = q + 3;
			scan(s + p, "%d%n", V(&c->calib_type), &used);
			break;
		case 'm':
			p = q + 3;
			scan(s + p, "%d%n", V(&c->mode), &used);
			break;
		case 'o':
			if (s[q + 2] == 'f') {
				p = q + 4;
				scan(s + p, "%d %d %n", V(&c->off_x, &c->off_y), &used);
				break;
			}
			p = path(s, len, q + 3, c, 1);
			continue;
		case 'p':
			p = q + 3;
			scan(s + p, "%d %d %n", V(&c->pan_lo, &c->pan_hi), &used);
			break;
		case 'r':
			p = q + 3;
			scan(s + p, "%d %d %n", V(&c->rot_lo, &c->rot_hi), &used);
			break;
		case 's':
			p = q + 4;
			switch (s[q + 2]) {
			case 'i':
				scan(s + p, "%d %d %d %d %n", V(&c->square[0], &c->square[1], &c->square[2], &c->square[3]),
				     &used);
				break;
			case 'l':
				scan(s + p, "%d%n", V(&c->blend_pct), &used);
				break;
			case 'm':
				scan(s + p, "%d %d %n", V(&c->map_w, &c->map_h), &used);
				break;
			case 't':
				scan(s + p, "%d %d %d %d %d %d %n", V(&c->stereo[0], &c->stereo[1], &c->stereo[3],
				     &c->stereo[4], &c->stereo[5], &c->stereo[6]), &used);
				break;
			default:
				p = q + 3;
				scan(s + p, "%d %d %d %d %n", V(&c->in_w, &c->in_h, &c->out_w, &c->out_h), &used);
			}
			break;
		case 't':
			p = q + 3;
			scan(s + p, "%d %d %n", V(&c->tilt_lo, &c->tilt_hi), &used);
			break;
		case 'y':
			p = q + 3;
			scan(s + p, "%d%n", V(&c->table_w), &used);
			break;
		case 'z':
			p = q + 3;
			scan(s + p, "%d %d %n", V(&c->zoom_lo, &c->zoom_hi), &used);
			break;
		default:
			continue;
		}
		p += (u32)used;
	}
	if ((c->in_w & 31) || (c->in_h & 1))
		return 0x22e;
	/* the output rounded up to the grid; a grid of 0 divides as the kernel does (0), so the output becomes 0 */
	if ((u32)c->out_w != (u32)c->grid_w * (u32)quot(c->out_w, c->grid_w) ||
	    (u32)c->out_h != (u32)c->grid_h * (u32)quot(c->out_h, c->grid_h)) {
		c->out_w = (s32)(((u32)c->grid_w - 1 + (u32)c->out_w) & (0u - (u32)c->grid_w));
		c->out_h = (s32)(((u32)c->grid_h - 1 + (u32)c->out_h) & (0u - (u32)c->grid_h));
	}
	if (!c->table_w)
		c->table_w = 256;
	return GEN_OK;
}
