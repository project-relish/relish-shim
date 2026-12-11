/* GPT slot flags for the shim (2026-11-30): see gpt.h. Freestanding: no libc. */
#include "gpt.h"

uint32_t gpt_crc32(const uint8_t *p, uint32_t n)
{
	uint32_t c = 0xffffffffu;
	for (uint32_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
	}
	return ~c;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static int name_is(const uint8_t *e, const char *want)
{
	for (int c = 0; c < 36; c++) {
		uint8_t lo = e[56 + 2 * c], hi = e[57 + 2 * c];
		if (hi || lo != (uint8_t)want[c])
			return 0;
		if (!lo)
			return 1;
	}
	return 0;
}

uint64_t gpt_last_attrs;	/* the entry's attributes before the last gpt_set_flags() */

static int gpt_set_flags(uint8_t *hdr, uint8_t *ents, const char *name, uint64_t set, uint64_t clear, uint32_t *index)
{
	if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ')
		return -1;
	uint32_t hsz = rd32(hdr + 12), nent = rd32(hdr + 80), esz = rd32(hdr + 84);
	if (hsz < 92 || hsz > 512 || esz != 128 || !nent || nent > 128)
		return -1;
	uint32_t hcrc = rd32(hdr + 16);
	wr32(hdr + 16, 0);
	uint32_t want_h = gpt_crc32(hdr, hsz);
	wr32(hdr + 16, hcrc);
	if (want_h != hcrc)
		return -1;			/* a header we do not understand: never write */
	if (gpt_crc32(ents, nent * esz) != rd32(hdr + 88))
		return -2;
	for (uint32_t i = 0; i < nent; i++) {
		uint8_t *e = ents + i * esz;
		if (!rd64(e + 32) || !name_is(e, name))
			continue;
		uint64_t a = rd64(e + 48), b = (a | set) & ~clear;
		*index = i;
		gpt_last_attrs = a;
		if (a == b)
			return 0;
		wr64(e + 48, b);
		wr32(hdr + 88, gpt_crc32(ents, nent * esz));
		wr32(hdr + 16, 0);
		wr32(hdr + 16, gpt_crc32(hdr, hsz));
		return 1;
	}
	return -3;
}

int gpt_mark_successful(uint8_t *hdr, uint8_t *ents, const char *name, uint32_t *index)
{
	return gpt_set_flags(hdr, ents, name, GPT_ATT_SUCCESSFUL, GPT_ATT_UNBOOTABLE, index);
}

int gpt_mark_fallback(uint8_t *hdr, uint8_t *ents, const char *name, uint32_t *index)
{
	return gpt_set_flags(hdr, ents, name, GPT_ATT_UNBOOTABLE, GPT_ATT_SUCCESSFUL | GPT_ATT_RETRY, index);
}
