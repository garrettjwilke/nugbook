#include "inflate.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Compact RFC 1951 raw DEFLATE decompressor.
 * Supports both in-memory (nug_inflate) and low-RAM 32 KB sliding-window
 * streaming (nug_inflate_stream).
 */

#define MAXBITS   15
#define MAXLCODES 286
#define MAXDCODES 30
#define MAXCODES  (MAXLCODES + MAXDCODES)
#define FIXLCODES 288
#define WIN_SIZE  32768u
#define WIN_MASK  32767u
#define IN_CHUNK  16384u
#define FASTBITS  12
#define FASTSIZE  (1 << FASTBITS)
#define FASTMASK  (FASTSIZE - 1)

struct huff {
	short count[MAXBITS + 1];
	short symbol[FIXLCODES];
	unsigned short look[FASTSIZE]; /* 0 = miss; else (len << 9) | symbol */
};

static struct huff g_lencode;
static struct huff g_distcode;

struct inf_state {
	/* Input (either direct buffer or streaming callback) */
	const unsigned char *in;
	size_t in_len;
	size_t in_pos;
	inf_read_fn read_cb;
	unsigned char *in_buf;

	/* Output (either direct buffer or 32 KB ring window + callback) */
	unsigned char *out;
	size_t out_cap;
	size_t out_pos;
	inf_write_fn write_cb;
	unsigned char *win;
	size_t win_pos;
	size_t win_flushed;
	size_t total_out;

	void *ctx;

	uint32_t bitbuf;
	int bitcnt;
};

#if defined(__m68k__) || defined(__mc68000__)
struct crisp_inf_fast {
	const unsigned char *in;
	uint32_t in_len;
	uint32_t in_pos;
	unsigned char *out;
	uint32_t out_cap;
	uint32_t out_pos;
	uint32_t bitbuf;
	int32_t bitcnt;
	const unsigned short *ltab;
	const unsigned short *dtab;
	const short *lcount;
	const short *lsym;
	const short *dcount;
	const short *dsym;
};
extern int crisp_inflate_codes(struct crisp_inf_fast *s);
#endif

static int next_byte(struct inf_state *s)
{
	if (s->in_pos >= s->in_len) {
		if (!s->read_cb)
			return -1;
		{
			long got = s->read_cb(s->in_buf, IN_CHUNK, s->ctx);
			if (got <= 0)
				return -1;
			s->in = s->in_buf;
			s->in_len = (size_t)got;
			s->in_pos = 0;
		}
	}
	return (int)s->in[s->in_pos++];
}

static void fill_bits(struct inf_state *s, int need)
{
	if (!s->read_cb) {
		while (s->bitcnt < need && s->in_pos < s->in_len) {
			s->bitbuf |= (uint32_t)s->in[s->in_pos++] << s->bitcnt;
			s->bitcnt += 8;
		}
		while (s->bitcnt <= 24 && s->in_pos < s->in_len) {
			s->bitbuf |= (uint32_t)s->in[s->in_pos++] << s->bitcnt;
			s->bitcnt += 8;
		}
		return;
	}
	while (s->bitcnt < need) {
		int b = next_byte(s);
		if (b < 0)
			return;
		s->bitbuf |= (uint32_t)b << s->bitcnt;
		s->bitcnt += 8;
	}
}

static int bits(struct inf_state *s, int need)
{
	uint32_t val;

	if (need == 0)
		return 0;
	if (s->bitcnt < need)
		fill_bits(s, need);
	if (s->bitcnt < need)
		return -1;
	val = s->bitbuf;
	s->bitbuf = val >> need;
	s->bitcnt -= need;
	return (int)(val & ((1u << need) - 1u));
}

static int peek_bits(struct inf_state *s, int need)
{
	if (s->bitcnt < need)
		fill_bits(s, need);
	if (s->bitcnt < need)
		return -1;
	return (int)(s->bitbuf & ((1u << need) - 1u));
}

static void drop_bits(struct inf_state *s, int need)
{
	s->bitbuf >>= need;
	s->bitcnt -= need;
}

static unsigned revbits(unsigned v, int n)
{
	unsigned r = 0;
	while (n--) {
		r = (r << 1) | (v & 1u);
		v >>= 1;
	}
	return r;
}

static int flush_window(struct inf_state *s)
{
	if (!s->write_cb || s->win_pos == s->win_flushed)
		return 0;
	if (s->win_pos > s->win_flushed) {
		if (s->write_cb(s->win + s->win_flushed, s->win_pos - s->win_flushed, s->ctx) != 0)
			return -1;
	} else {
		if (s->write_cb(s->win + s->win_flushed, WIN_SIZE - s->win_flushed, s->ctx) != 0)
			return -1;
		if (s->win_pos > 0 && s->write_cb(s->win, s->win_pos, s->ctx) != 0)
			return -1;
	}
	s->win_flushed = s->win_pos;
	return 0;
}

static int put_byte(struct inf_state *s, unsigned char c)
{
	if (s->write_cb) {
		s->win[s->win_pos] = c;
		s->win_pos = (s->win_pos + 1u) & WIN_MASK;
		s->total_out++;
		if (s->win_pos == s->win_flushed) {
			/* Ring buffer full (32 KB produced since last flush): flush all */
			if (s->write_cb(s->win + s->win_flushed, WIN_SIZE - s->win_flushed, s->ctx) != 0)
				return -1;
			if (s->win_pos > 0 && s->write_cb(s->win, s->win_pos, s->ctx) != 0)
				return -1;
			s->win_flushed = s->win_pos;
		}
		return 0;
	}
	if (s->out_pos >= s->out_cap)
		return -2;
	s->out[s->out_pos++] = c;
	return 0;
}

static int copy_match(struct inf_state *s, int dist, int len)
{
	int i;

	if (s->write_cb) {
		if ((size_t)dist > s->total_out || (size_t)dist > WIN_SIZE)
			return -7;
		if (dist == 1) {
			unsigned char c = s->win[(s->win_pos - 1u) & WIN_MASK];
			for (i = 0; i < len; i++) {
				if (put_byte(s, c) != 0)
					return -8;
			}
			return 0;
		}
		for (i = 0; i < len; i++) {
			unsigned char c = s->win[(s->win_pos - (size_t)dist) & WIN_MASK];
			if (put_byte(s, c) != 0)
				return -8;
		}
		return 0;
	}

	if ((size_t)dist > s->out_pos)
		return -7;
	if (s->out_pos + (size_t)len > s->out_cap)
		return -8;
	if (dist >= len) {
		memcpy(s->out + s->out_pos, s->out + s->out_pos - (size_t)dist, (size_t)len);
		s->out_pos += (size_t)len;
	} else if (dist == 1) {
		memset(s->out + s->out_pos, s->out[s->out_pos - 1], (size_t)len);
		s->out_pos += (size_t)len;
	} else {
		for (i = 0; i < len; i++) {
			s->out[s->out_pos] = s->out[s->out_pos - (size_t)dist];
			s->out_pos++;
		}
	}
	return 0;
}

static int construct(struct huff *h, const short *length, int n)
{
	int symbol, len, left;
	short offs[MAXBITS + 1];

	for (len = 0; len <= MAXBITS; len++)
		h->count[len] = 0;
	for (symbol = 0; symbol < n; symbol++)
		h->count[length[symbol]]++;
	if (h->count[0] == n) {
		memset(h->look, 0, sizeof(h->look));
		return 0;
	}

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

	memset(h->look, 0, sizeof(h->look));
	{
		int code = 0;
		int idx = 0;
		for (len = 1; len <= MAXBITS; len++) {
			int k;
			for (k = 0; k < h->count[len]; k++) {
				int sym = h->symbol[idx++];
				if (len <= FASTBITS) {
					unsigned rev = revbits((unsigned)code, len);
					unsigned fill = 1u << (FASTBITS - len);
					unsigned f;
					unsigned short packed = (unsigned short)((len << 9) | sym);
					for (f = 0; f < fill; f++) {
						unsigned slot = rev | (f << len);
						h->look[slot] = packed;
					}
				}
				code++;
			}
			code <<= 1;
		}
	}
	return left;
}

static int decode(struct inf_state *s, const struct huff *h)
{
	int len, code = 0, first = 0, index = 0;
	int peek = peek_bits(s, FASTBITS);

	if (peek >= 0) {
		unsigned short e = h->look[peek];
		if (e != 0) {
			drop_bits(s, e >> 9);
			return e & 511;
		}
	}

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
	int b0, b1, b2, b3;
	unsigned int len, nlen, i;

	/* Prefetched whole bytes must go back before the stored payload. */
	if (!s->read_cb)
		s->in_pos -= (size_t)(s->bitcnt >> 3);
	s->bitbuf = 0;
	s->bitcnt = 0;
	b0 = next_byte(s); b1 = next_byte(s);
	b2 = next_byte(s); b3 = next_byte(s);
	if (b0 < 0 || b1 < 0 || b2 < 0 || b3 < 0)
		return -1;
	len = (unsigned int)b0 | ((unsigned int)b1 << 8);
	nlen = (unsigned int)b2 | ((unsigned int)b3 << 8);
	if (len != (~nlen & 0xffffu))
		return -2;
	if (!s->write_cb) {
		if (s->in_pos + len > s->in_len)
			return -3;
		if (s->out_pos + len > s->out_cap)
			return -4;
		memcpy(s->out + s->out_pos, s->in + s->in_pos, len);
		s->in_pos += len;
		s->out_pos += len;
		return 0;
	}
	for (i = 0; i < len; i++) {
		int b = next_byte(s);
		if (b < 0)
			return -3;
		if (put_byte(s, (unsigned char)b) != 0)
			return -4;
	}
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

#if defined(__m68k__) || defined(__mc68000__)
	if (!s->write_cb && !s->read_cb) {
		struct crisp_inf_fast f;
		int err;
		f.in = s->in;
		f.in_len = (uint32_t)s->in_len;
		f.in_pos = (uint32_t)s->in_pos;
		f.out = s->out;
		f.out_cap = (uint32_t)s->out_cap;
		f.out_pos = (uint32_t)s->out_pos;
		f.bitbuf = s->bitbuf;
		f.bitcnt = s->bitcnt;
		f.ltab = lencode->look;
		f.dtab = distcode->look;
		f.lcount = lencode->count;
		f.lsym = lencode->symbol;
		f.dcount = distcode->count;
		f.dsym = distcode->symbol;
		err = crisp_inflate_codes(&f);
		s->in_pos = f.in_pos;
		s->out_pos = f.out_pos;
		s->bitbuf = f.bitbuf;
		s->bitcnt = f.bitcnt;
		return err;
	}
#endif

	for (;;) {
		int symbol = decode(s, lencode);
		if (symbol < 0)
			return -1;
		if (symbol < 256) {
			if (put_byte(s, (unsigned char)symbol) != 0)
				return -2;
		} else if (symbol == 256) {
			return 0;
		} else {
			int len, dist, extra;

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

			if (copy_match(s, dist, len) != 0)
				return -8;
		}
	}
}

static int fixed(struct inf_state *s)
{
	short lengths[FIXLCODES];
	int i;

	for (i = 0; i < 144; i++) lengths[i] = 8;
	for (; i < 256; i++) lengths[i] = 9;
	for (; i < 280; i++) lengths[i] = 7;
	for (; i < FIXLCODES; i++) lengths[i] = 8;
	construct(&g_lencode, lengths, FIXLCODES);

	for (i = 0; i < MAXDCODES; i++) lengths[i] = 5;
	construct(&g_distcode, lengths, MAXDCODES);

	return codes(s, &g_lencode, &g_distcode);
}

static int dynamic(struct inf_state *s)
{
	static const short order[19] = {
		16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
	};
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

	err = construct(&g_lencode, lengths, 19);
	if (err != 0)
		return -4;

	index = 0;
	while (index < nlen + ndist) {
		int symbol = decode(s, &g_lencode);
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

	err = construct(&g_lencode, lengths, nlen);
	if (err < 0 || (err > 0 && nlen - g_lencode.count[0] != 1))
		return -10;
	err = construct(&g_distcode, lengths + nlen, ndist);
	if (err < 0 || (err > 0 && ndist - g_distcode.count[0] != 1))
		return -11;

	return codes(s, &g_lencode, &g_distcode);
}

static int run_blocks(struct inf_state *s)
{
	int last, type, err = 0;

	do {
		last = bits(s, 1);
		type = bits(s, 2);
		if (last < 0 || type < 0)
			return -1;
		if (type == 0)
			err = stored(s);
		else if (type == 1)
			err = fixed(s);
		else if (type == 2)
			err = dynamic(s);
		else
			err = -99;
		if (err != 0)
			return err;
	} while (!last);

	return 0;
}

int nug_inflate(const unsigned char *src, size_t src_len,
		unsigned char *dst, size_t dst_cap, size_t *out_len)
{
	struct inf_state s;
	int err;

	memset(&s, 0, sizeof(s));
	s.in = src;
	s.in_len = src_len;
	s.out = dst;
	s.out_cap = dst_cap;

	err = run_blocks(&s);
	if (err != 0)
		return err;
	if (out_len)
		*out_len = s.out_pos;
	return 0;
}

int nug_inflate_stream(inf_read_fn read_cb, inf_write_fn write_cb, void *ctx)
{
	struct inf_state s;
	int err;

	memset(&s, 0, sizeof(s));
	s.read_cb = read_cb;
	s.write_cb = write_cb;
	s.ctx = ctx;
	s.in_buf = (unsigned char *)malloc(IN_CHUNK);
	s.win = (unsigned char *)malloc(WIN_SIZE);
	if (!s.in_buf || !s.win) {
		free(s.in_buf);
		free(s.win);
		return -100;
	}

	err = run_blocks(&s);
	if (err == 0)
		err = flush_window(&s);

	free(s.in_buf);
	free(s.win);
	return err;
}
