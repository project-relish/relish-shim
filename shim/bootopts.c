/* Image settings and boot options (bootopts.h), 2026-12-11. No allocation: the text is copied into a static buffer
 * and split in place; every pointer is computed at run time (the shim runs unrelocated). */
#include "bootopts.h"

static char text[8192];

static int starts(const char *s, const char *p)
{
	while (*p)
		if (*s++ != *p++)
			return 0;
	return 1;
}

/* Split at the next `sep` (replaced by NUL); returns the rest, or 0 when there is none. */
static char *cut(char *s, char sep)
{
	for (; *s; s++)
		if (*s == sep) {
			*s = 0;
			return s + 1;
		}
	return 0;
}

void bootopts_parse(struct bootopts *b, const char *src, uint64_t n)
{
	b->present = src != 0;
	b->android = 1;
	b->title_ios = b->title_macos = b->detail_ios = b->detail_macos = b->recovery = 0;
	b->nopt = 0;
	b->hash = 0;
	if (!src)
		return;
	if (n > sizeof(text) - 1)
		n = sizeof(text) - 1;
	for (uint64_t i = 0; i < n; i++)
		text[i] = src[i] == '\r' ? '\n' : src[i];
	text[n] = 0;
	uint32_t h = 2166136261u;
	char *line = text;
	while (line) {
		char *next = cut(line, '\n');
		if (starts(line, "android="))
			b->android = line[8] != '0';
		else if (starts(line, "title.ios="))
			b->title_ios = line + 10;
		else if (starts(line, "title.macos="))
			b->title_macos = line + 12;
		else if (starts(line, "detail.ios="))
			b->detail_ios = line + 11;
		else if (starts(line, "detail.macos="))
			b->detail_macos = line + 13;
		else if (starts(line, "recovery=") && line[9])
			b->recovery = line + 9;
		else if (starts(line, "opt=") && b->nopt < BOOTOPT_MAX) {
			char *id = line + 4, *label = cut(id, '|'), *os = label ? cut(label, '|') : 0;
			char *def = os ? cut(os, '|') : 0, *words = def ? cut(def, '|') : 0;
			if (words) {
				struct bootopt *o = &b->opt[b->nopt++];
				o->id = id;
				o->label = label;
				o->words = words;
				o->def = def[0] == '1';
				o->osmask = 0;
				for (char *p = os; *p; p++) {
					if (starts(p, "ios"))
						o->osmask |= BOOTOPT_IOS;
					if (starts(p, "macos"))
						o->osmask |= BOOTOPT_MACOS;
				}
				for (const char *p = id; *p; p++)
					h = (h ^ (uint8_t)*p) * 16777619u;
				h = (h ^ '|') * 16777619u;
			}
		}
		line = next;
	}
	b->hash = (uint16_t)(h ^ (h >> 16));
}

uint32_t bootopts_defaults(const struct bootopts *b)
{
	uint32_t m = 0;
	for (int i = 0; i < b->nopt; i++)
		if (b->opt[i].def)
			m |= 1u << i;
	return m;
}

void bootopts_words(const struct bootopts *b, uint32_t mask, unsigned os, char *out, int outlen)
{
	int o = 0;
	for (int i = 0; i < b->nopt; i++) {
		if (!(mask & (1u << i)) || !(b->opt[i].osmask & os))
			continue;
		if (o > 0 && o < outlen - 1)
			out[o++] = ' ';
		for (const char *w = b->opt[i].words; *w && o < outlen - 1; w++)
			out[o++] = *w;
	}
	out[o] = 0;
}
