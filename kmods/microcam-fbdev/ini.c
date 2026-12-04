// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * fbdev.ini reading: "[section]" lines open a section, "key = value" lines inside it, '#' or ';' starts a comment. The
 * text is read in place; a section is the text from its header to the next one. A NULL section has no keys.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include "ini.h"

static const char *line_end(const char *s)
{
	while (*s && *s != '\n')
		s++;
	return s;
}

static const char *skip_blank(const char *s, const char *end)
{
	while (s < end && (*s == ' ' || *s == '\t'))
		s++;
	return s;
}

/* what a value loses at both its ends: blanks and double quotes */
static bool value_pad(char c)
{
	return c == '"' || isspace(c);
}

/* the line after a section header, or NULL when name is not the header */
static const char *header_body(const char *s, const char *e, const char *name)
{
	const char *b = skip_blank(s, e);
	size_t len = name ? strlen(name) : 0;

	if (*b != '[' || (name && (strncmp(b + 1, name, len) || b[1 + len] != ']')))
		return NULL;
	return *e ? e + 1 : e;
}

/* the body of the first section in text headed name, or of the first section at all with name NULL; NULL when none */
const char *ini_section(const char *text, const char *name)
{
	const char *s, *body;

	for (s = text; s && *s; s = *line_end(s) ? line_end(s) + 1 : NULL) {
		body = header_body(s, line_end(s), name);
		if (body)
			return body;
	}
	return NULL;
}

int ini_count(const char *text, const char *name)
{
	const char *sec;
	int n = 0;

	for (sec = ini_section(text, name); sec; sec = ini_section(sec, name))
		n++;
	return n;
}

/* a key's value inside a section, copied into buf; false when the section has no such key */
bool ini_get(const char *sec, const char *key, char *buf, size_t size)
{
	size_t len = strlen(key);
	const char *s;

	if (!sec)
		return false;
	for (s = sec; *s; s = *line_end(s) ? line_end(s) + 1 : line_end(s)) {
		const char *e = line_end(s), *k = skip_blank(s, e), *v, *ve;

		if (*k == '[')
			break;
		if (strncmp(k, key, len))
			continue;
		v = skip_blank(k + len, e);
		if (*v != '=')
			continue;
		v = skip_blank(v + 1, e);
		for (ve = v; ve < e && *ve != '#' && *ve != ';'; ve++)
			;
		while (v < ve && value_pad(*v))
			v++;
		while (ve > v && value_pad(ve[-1]))
			ve--;
		if ((size_t)(ve - v) >= size)
			ve = v + size - 1;
		memcpy(buf, v, ve - v);
		buf[ve - v] = 0;
		return true;
	}
	return false;
}

/* a number key: absent reads as 0, present and not a decimal number of that width fails */
int ini_u8(const char *sec, const char *key, u8 *v)
{
	char buf[24];

	*v = 0;
	return ini_get(sec, key, buf, sizeof(buf)) ? kstrtou8(buf, 10, v) : 0;
}

int ini_u16(const char *sec, const char *key, u16 *v)
{
	char buf[24];

	*v = 0;
	return ini_get(sec, key, buf, sizeof(buf)) ? kstrtou16(buf, 10, v) : 0;
}

int ini_u32(const char *sec, const char *key, u32 *v)
{
	char buf[24];

	*v = 0;
	return ini_get(sec, key, buf, sizeof(buf)) ? kstrtouint(buf, 10, v) : 0;
}

void ini_str(const char *sec, const char *key, char *buf, size_t size)
{
	if (!ini_get(sec, key, buf, size))
		buf[0] = 0;
}
