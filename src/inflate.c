#include "inflate.h"

#include <string.h>

/*
 * Compact, zero-malloc RFC 1951 raw DEFLATE decompressor.
 * Follows the canonical Huffman algorithm (similar to Mark Adler's puff).
 */

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30
#define MAXCODES (MAXLCODES + MAXDCODES)
#define FIXLCODES 288

struct huff {
	short count[MAXBITS + 1];
	short symbol[FIXLCODES];
};

struct inf_state {
	const unsigned char *in;
	size_t in_len;
	size_t in_pos;

	unsigned char *out;
	size_t out_cap;
	size_t out_pos;

	unsigned long bitbuf;
	int bitcnt;
};

static int bits(struct inf_state *s, int need)
{
	unsigned long val = s->bitbuf;

	while (s->bitcnt < need) {
		if (s->in_pos >= s->in_len)
			return -1;
		val |= (unsigned long)s->in[s->in_pos++] << s->bitcnt;
		s->bitcnt += 8;
	}
	s->bitbuf = val >> need;
	s->bitcnt -= need;
	return (int)(val & ((1UL << need) - 1UL));
}

static int construct(struct huff *h, const short *length, int n)
{
	int symbol, len, left;
	short offs[MAXBITS + 1];

	for (len = 0; len <= MAXBITS; len++)
		h->count[len] = 0;
	for (symbol = 0; symbol < n; symbol++)
		h->count[length[symbol]]++;
	if (h->count[0] == n)
		return 0;

	left = 1;
	for (len = 1; len <= MAXBITS; len++) {
		left <<= 1;
		left -= h->count[len];
		if (left < 0)
			return -1;
	}

	offs[1] = 0;
	for (len = 1; len < MAXBITS; len++)
		offs[len + 1] = offs[len] + h->count[len];

	for (symbol = 0; symbol < n; symbol++) {
		if (length[symbol] != 0)
			h->symbol[offs[length[symbol]]++] = (short)symbol;
	}
	return left;
}

static int decode(struct inf_state *s, const struct huff *h)
{
	int len, code = 0, first = 0, index = 0;

	for (len = 1; len <= MAXBITS; len++) {
		int b = bits(s, 1);
		int count;

		if (b < 0)
			return -1;
		code |= b;
		count = h->count[len];
		if (code - count < first)
			return h->symbol[index + (code - first)];
		index += count;
		first += count;
		first <<= 1;
		code <<= 1;
	}
	return -1;
}

static int stored(struct inf_state *s)
{
	unsigned int len, nlen;

	s->bitbuf = 0;
	s->bitcnt = 0;
	if (s->in_pos + 4 > s->in_len)
		return -1;
	len = (unsigned int)s->in[s->in_pos] | ((unsigned int)s->in[s->in_pos + 1] << 8);
	nlen = (unsigned int)s->in[s->in_pos + 2] | ((unsigned int)s->in[s->in_pos + 3] << 8);
	s->in_pos += 4;
	if (len != (~nlen & 0xffffu))
		return -2;
	if (s->in_pos + len > s->in_len)
		return -3;
	if (s->out_pos + len > s->out_cap)
		return -4;
	memcpy(s->out + s->out_pos, s->in + s->in_pos, len);
	s->in_pos += len;
	s->out_pos += len;
	return 0;
}

static int codes(struct inf_state *s, const struct huff *lencode, const struct huff *distcode)
{
	static const short lens[29] = {
		3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
		35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
	};
	static const short lext[29] = {
		0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
		3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
	};
	static const short dists[30] = {
		1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
		257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
		8193, 12289, 16385, 24577
	};
	static const short dext[30] = {
		0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
		7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
	};

	for (;;) {
		int symbol = decode(s, lencode);
		if (symbol < 0)
			return -1;
		if (symbol < 256) {
			if (s->out_pos >= s->out_cap)
				return -2;
			s->out[s->out_pos++] = (unsigned char)symbol;
		} else if (symbol == 256) {
			return 0;
		} else {
			int len, dist, extra;
			size_t i;

			symbol -= 257;
			if (symbol >= 29)
				return -3;
			extra = bits(s, lext[symbol]);
			if (extra < 0)
				return -4;
			len = lens[symbol] + extra;

			symbol = decode(s, distcode);
			if (symbol < 0 || symbol >= 30)
				return -5;
			extra = bits(s, dext[symbol]);
			if (extra < 0)
				return -6;
			dist = dists[symbol] + extra;
			if ((size_t)dist > s->out_pos)
				return -7;
			if (s->out_pos + (size_t)len > s->out_cap)
				return -8;
			for (i = 0; i < (size_t)len; i++) {
				s->out[s->out_pos] = s->out[s->out_pos - (size_t)dist];
				s->out_pos++;
			}
		}
	}
}

static int fixed(struct inf_state *s)
{
	struct huff lencode, distcode;
	short lengths[FIXLCODES];
	int i;

	for (i = 0; i < 144; i++) lengths[i] = 8;
	for (; i < 256; i++) lengths[i] = 9;
	for (; i < 280; i++) lengths[i] = 7;
	for (; i < FIXLCODES; i++) lengths[i] = 8;
	construct(&lencode, lengths, FIXLCODES);

	for (i = 0; i < MAXDCODES; i++) lengths[i] = 5;
	construct(&distcode, lengths, MAXDCODES);

	return codes(s, &lencode, &distcode);
}

static int dynamic(struct inf_state *s)
{
	static const short order[19] = {
		16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
	};
	struct huff lencode, distcode;
	short lengths[MAXCODES];
	int nlen, ndist, ncode, index, err;

	nlen = bits(s, 5);
	ndist = bits(s, 5);
	ncode = bits(s, 4);
	if (nlen < 0 || ndist < 0 || ncode < 0)
		return -1;
	nlen += 257;
	ndist += 1;
	ncode += 4;
	if (nlen > MAXLCODES || ndist > MAXDCODES)
		return -2;

	for (index = 0; index < ncode; index++) {
		int v = bits(s, 3);
		if (v < 0)
			return -3;
		lengths[order[index]] = (short)v;
	}
	for (; index < 19; index++)
		lengths[order[index]] = 0;

	err = construct(&lencode, lengths, 19);
	if (err != 0)
		return -4;

	index = 0;
	while (index < nlen + ndist) {
		int symbol = decode(s, &lencode);
		int len, rep;

		if (symbol < 0)
			return -5;
		if (symbol < 16) {
			lengths[index++] = (short)symbol;
		} else {
			len = 0;
			if (symbol == 16) {
				if (index == 0)
					return -6;
				len = lengths[index - 1];
				rep = bits(s, 2);
				if (rep < 0) return -7;
				rep += 3;
			} else if (symbol == 17) {
				rep = bits(s, 3);
				if (rep < 0) return -7;
				rep += 3;
			} else {
				rep = bits(s, 7);
				if (rep < 0) return -7;
				rep += 11;
			}
			if (index + rep > nlen + ndist)
				return -8;
			while (rep--)
				lengths[index++] = (short)len;
		}
	}

	if (lengths[256] == 0)
		return -9;

	err = construct(&lencode, lengths, nlen);
	if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1))
		return -10;
	err = construct(&distcode, lengths + nlen, ndist);
	if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1))
		return -11;

	return codes(s, &lencode, &distcode);
}

int nug_inflate(const unsigned char *src, size_t src_len,
		unsigned char *dst, size_t dst_cap, size_t *out_len)
{
	struct inf_state s;
	int last, type, err = 0;

	s.in = src;
	s.in_len = src_len;
	s.in_pos = 0;
	s.out = dst;
	s.out_cap = dst_cap;
	s.out_pos = 0;
	s.bitbuf = 0;
	s.bitcnt = 0;

	do {
		last = bits(&s, 1);
		type = bits(&s, 2);
		if (last < 0 || type < 0)
			return -1;
		if (type == 0)
			err = stored(&s);
		else if (type == 1)
			err = fixed(&s);
		else if (type == 2)
			err = dynamic(&s);
		else
			err = -99;
		if (err != 0)
			return err;
	} while (!last);

	if (out_len)
		*out_len = s.out_pos;
	return 0;
}
