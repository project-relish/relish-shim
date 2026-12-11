/* host test: gcc -O2 -o out/gpt_test gpt_test.c gpt.c && out/gpt_test */
#include <stdio.h>
#include <string.h>
#include "gpt.h"
static uint8_t hdr[4096], ents[128 * 128];
static void name(uint8_t *e, const char *s) { for (int i = 0; s[i]; i++) e[56 + 2 * i] = (uint8_t)s[i]; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
int main(void)
{
	memcpy(hdr, "EFI PART", 8);
	put32(hdr + 8, 0x10000); put32(hdr + 12, 92); put32(hdr + 80, 64); put32(hdr + 84, 128);
	for (int i = 0; i < 3; i++) { uint8_t *e = ents + i * 128; e[0] = 1; e[32] = (uint8_t)(10 + i); e[40] = (uint8_t)(20 + i); }
	name(ents, "boot_a"); name(ents + 128, "boot_b"); name(ents + 256, "boot_bx");
	uint64_t a = (3ull << 48) | (1ull << 50) | (2ull << 51) | (1ull << 55);	/* active, retry 2, unbootable */
	memcpy(ents + 128 + 48, &a, 8);
	put32(hdr + 88, gpt_crc32(ents, 64 * 128)); put32(hdr + 16, gpt_crc32(hdr, 92));
	uint32_t idx = 99;
	int r = gpt_mark_successful(hdr, ents, "boot_b", &idx);
	uint64_t b; memcpy(&b, ents + 128 + 48, 8);
	uint32_t h = 0, h0; memcpy(&h0, hdr + 16, 4); put32(hdr + 16, 0); h = gpt_crc32(hdr, 92); put32(hdr + 16, h0);
	uint32_t ec; memcpy(&ec, hdr + 88, 4);
	printf("r=%d idx=%u attrs %016llx -> %016llx hdrcrc %s entcrc %s\n", r, idx, (unsigned long long)a, (unsigned long long)b,
	       h == h0 ? "ok" : "BAD", ec == gpt_crc32(ents, 64 * 128) ? "ok" : "BAD");
	printf("again: %d; other entries untouched: %d; corrupt crc refused: ", gpt_mark_successful(hdr, ents, "boot_b", &idx),
	       ents[48] == 0 && ents[256 + 48] == 0);
	ents[5] ^= 1; printf("%d; missing: ", gpt_mark_successful(hdr, ents, "boot_b", &idx)); ents[5] ^= 1;
	printf("%d\n", gpt_mark_successful(hdr, ents, "boot_c", &idx));
	/* known vector: CRC32("123456789") = cbf43926 */
	printf("crc check %08x\n", gpt_crc32((const uint8_t *)"123456789", 9));
	/* the other way: successful boot_b -> unbootable, not successful, retry 0; priority and active kept */
	int f = gpt_mark_fallback(hdr, ents, "boot_b", &idx);
	uint64_t c; memcpy(&c, ents + 128 + 48, 8);
	memcpy(&h0, hdr + 16, 4); put32(hdr + 16, 0); h = gpt_crc32(hdr, 92); put32(hdr + 16, h0);
	memcpy(&ec, hdr + 88, 4);
	uint64_t want_c = (3ull << 48) | (1ull << 50) | (1ull << 55);
	printf("fallback r=%d attrs %016llx (want %016llx) hdrcrc %s entcrc %s again %d\n", f, (unsigned long long)c,
	       (unsigned long long)want_c, h == h0 ? "ok" : "BAD", ec == gpt_crc32(ents, 64 * 128) ? "ok" : "BAD",
	       gpt_mark_fallback(hdr, ents, "boot_b", &idx));
	int s2 = gpt_mark_successful(hdr, ents, "boot_b", &idx);
	uint64_t d; memcpy(&d, ents + 128 + 48, 8);
	printf("successful again r=%d attrs %016llx\n", s2, (unsigned long long)d);
	return !(r == 1 && b == ((a | (1ull << 54)) & ~(1ull << 55)) && f == 1 && c == want_c && s2 == 1 &&
		 d == ((3ull << 48) | (1ull << 50) | (1ull << 54)));
}
