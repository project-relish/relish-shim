/*
 * Raw DEFLATE decoder (RFC 1951), after Mark Adler's puff.c (zlib licence): canonical Huffman decoding one bit
 * at a time, small and table-free apart from the RFC's constant base/extra-bit arrays. Speed is not the point:
 * it runs once per boot, before XNU. 2026-12-11, for RELISHZ1 payloads (loader.c).
 */
#include "inflate.h"

#define MAXBITS 15

struct bits {
	const uint8_t *p, *end;
	uint32_t buf;
	int n;
	int err;
};

struct huff {
	uint16_t count[MAXBITS + 1];	/* codes of each length */
	uint16_t sym[288];		/* symbols ordered by code */
};

static uint32_t getbits(struct bits *b, int need)
{
	while (b->n < need) {
		if (b->p >= b->end) {
			b->err = 1;
			return 0;
		}
		b->buf |= (uint32_t)*b->p++ << b->n;
		b->n += 8;
	}
	uint32_t v = b->buf & ((1u << need) - 1);
	b->buf >>= need;
	b->n -= need;
	return v;
}

static void build(struct huff *h, const uint8_t *len, int n)
{
	uint16_t offs[MAXBITS + 1];
	for (int i = 0; i <= MAXBITS; i++)
		h->count[i] = 0;
	for (int i = 0; i < n; i++)
		h->count[len[i]]++;
	offs[1] = 0;
	for (int i = 1; i < MAXBITS; i++)
		offs[i + 1] = offs[i] + h->count[i];
	for (int i = 0; i < n; i++)
		if (len[i])
			h->sym[offs[len[i]]++] = (uint16_t)i;
}

static int decode(struct bits *b, const struct huff *h)
{
	int code = 0, first = 0, index = 0;
	for (int len = 1; len <= MAXBITS; len++) {
		code |= (int)getbits(b, 1);
		int count = h->count[len];
		if (code - count < first)
			return h->sym[index + (code - first)];
		index += count;
		first += count;
		first <<= 1;
		code <<= 1;
	}
	return -1;
}

static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83,
				   99, 115, 131, 163, 195, 227, 258};
static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5,
				 0};
static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
				   1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11,
				 12, 12, 13, 13};
static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

struct out {
	uint8_t *start, *p, *end;
};

static int codes(struct bits *b, struct out *o, const struct huff *lc, const struct huff *dc)
{
	for (;;) {
		int sym = decode(b, lc);
		if (sym < 0 || b->err)
			return -1;
		if (sym < 256) {
			if (o->p >= o->end)
				return -1;
			*o->p++ = (uint8_t)sym;
		} else if (sym == 256) {
			return 0;
		} else {
			sym -= 257;
			if (sym >= 29)
				return -1;
			uint64_t len = lbase[sym] + getbits(b, lext[sym]);
			int ds = decode(b, dc);
			if (ds < 0 || ds >= 30 || b->err)
				return -1;
			uint64_t dist = dbase[ds] + getbits(b, dext[ds]);
			if (b->err || dist > (uint64_t)(o->p - o->start) || len > (uint64_t)(o->end - o->p))
				return -1;
			const uint8_t *from = o->p - dist;
			while (len--)
				*o->p++ = *from++;
		}
	}
}

int64_t inflate_raw(uint8_t *out, uint64_t outmax, const uint8_t *in, uint64_t inlen)
{
	struct bits b = {in, in + inlen, 0, 0, 0};
	struct out o = {out, out, out + outmax};
	struct huff lc, dc;
	uint8_t lengths[320];
	int last;
	do {
		last = (int)getbits(&b, 1);
		int type = (int)getbits(&b, 2);
		if (b.err)
			return -1;
		if (type == 0) {
			/* stored: drop the rest of the current byte, then LEN, NLEN and the bytes */
			b.buf = 0;
			b.n = 0;
			if (b.end - b.p < 4)
				return -1;
			uint32_t len = b.p[0] | (uint32_t)b.p[1] << 8;
			uint32_t nlen = b.p[2] | (uint32_t)b.p[3] << 8;
			b.p += 4;
			if (len != (~nlen & 0xffff) || (uint64_t)(b.end - b.p) < len || (uint64_t)(o.end - o.p) < len)
				return -1;
			while (len--)
				*o.p++ = *b.p++;
		} else if (type == 1) {
			int i = 0;
			for (; i < 144; i++)
				lengths[i] = 8;
			for (; i < 256; i++)
				lengths[i] = 9;
			for (; i < 280; i++)
				lengths[i] = 7;
			for (; i < 288; i++)
				lengths[i] = 8;
			build(&lc, lengths, 288);
			for (i = 0; i < 30; i++)
				lengths[i] = 5;
			build(&dc, lengths, 30);
			if (codes(&b, &o, &lc, &dc))
				return -1;
		} else if (type == 2) {
			int nlen = (int)getbits(&b, 5) + 257;
			int ndist = (int)getbits(&b, 5) + 1;
			int ncode = (int)getbits(&b, 4) + 4;
			if (b.err || nlen > 286 || ndist > 30)
				return -1;
			for (int i = 0; i < 19; i++)
				lengths[i] = 0;
			for (int i = 0; i < ncode; i++)
				lengths[order[i]] = (uint8_t)getbits(&b, 3);
			build(&lc, lengths, 19);
			int idx = 0;
			while (idx < nlen + ndist) {
				int sym = decode(&b, &lc);
				if (sym < 0 || b.err)
					return -1;
				if (sym < 16) {
					lengths[idx++] = (uint8_t)sym;
				} else {
					uint8_t len = 0;
					int rep;
					if (sym == 16) {
						if (idx == 0)
							return -1;
						len = lengths[idx - 1];
						rep = 3 + (int)getbits(&b, 2);
					} else if (sym == 17) {
						rep = 3 + (int)getbits(&b, 3);
					} else {
						rep = 11 + (int)getbits(&b, 7);
					}
					if (b.err || idx + rep > nlen + ndist)
						return -1;
					while (rep--)
						lengths[idx++] = len;
				}
			}
			if (lengths[256] == 0)
				return -1;
			build(&lc, lengths, nlen);
			build(&dc, lengths + nlen, ndist);
			if (codes(&b, &o, &lc, &dc))
				return -1;
		} else {
			return -1;
		}
	} while (!last);
	return (int64_t)(o.p - o.start);
}
