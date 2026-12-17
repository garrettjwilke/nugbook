#include "epubtrim.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- Small helpers (no stdio) ---- */

static int ends_ci(const char *s, const char *suf)
{
	size_t sl = strlen(s), fl = strlen(suf), i;

	if (sl < fl)
		return 0;
	s += sl - fl;
	for (i = 0; i < fl; i++) {
		unsigned char a = (unsigned char)s[i];
		unsigned char b = (unsigned char)suf[i];
		if (a >= 'A' && a <= 'Z') a += 32;
		if (b >= 'A' && b <= 'Z') b += 32;
		if (a != b)
			return 0;
	}
	return 1;
}

static int ci_cmp(const char *a, const char *b)
{
	while (*a && *b) {
		unsigned char ca = (unsigned char)*a++;
		unsigned char cb = (unsigned char)*b++;
		if (ca >= 'A' && ca <= 'Z') ca += 32;
		if (cb >= 'A' && cb <= 'Z') cb += 32;
		if (ca != cb)
			return (int)ca - (int)cb;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void wr16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)(v & 0xffu);
	p[1] = (unsigned char)((v >> 8) & 0xffu);
}

static void wr32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v & 0xffu);
	p[1] = (unsigned char)((v >> 8) & 0xffu);
	p[2] = (unsigned char)((v >> 16) & 0xffu);
	p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static void fmt_u32(char *out, uint32_t v)
{
	char tmp[16];
	int n = 0, i;
	if (v == 0) { out[0] = '0'; out[1] = '\0'; return; }
	while (v > 0 && n < 15) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
	for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
	out[n] = '\0';
}

static void fmt_ch_name(char *out, int num)
{
	out[0] = 'c'; out[1] = 'h';
	out[2] = (char)('0' + ((num / 100) % 10));
	out[3] = (char)('0' + ((num / 10) % 10));
	out[4] = (char)('0' + (num % 10));
	memcpy(out + 5, ".xhtml", 7);
}

/* Fast table-driven IEEE 802.3 CRC-32 (1 KB table built on heap during conversion) */
static void crc32_init_table(uint32_t *tab)
{
	uint32_t i;
	int b;
	for (i = 0; i < 256u; i++) {
		uint32_t c = i;
		for (b = 0; b < 8; b++)
			c = (c & 1u) ? ((c >> 1) ^ 0xedb88320u) : (c >> 1);
		tab[i] = c;
	}
}

static uint32_t crc32_calc(const uint32_t *tab, const unsigned char *data, size_t len)
{
	uint32_t crc = 0xffffffffu;
	size_t i;
	for (i = 0; i < len; i++)
		crc = tab[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
	return crc ^ 0xffffffffu;
}

const char *epub_trim_strerror(int err)
{
	switch (err) {
	case 0:   return "OK";
	case -1:  return "Invalid book";
	case -2:  return "Cannot create output file";
	case -3:  return "Out of memory";
	case -4:
	case -5:
	case -7:
	case -9:
	case -10:
	case -11: return "Disk write error";
	case -8:  return "No readable chapters found";
	default:  return "Conversion error";
	}
}

/* ---- Detection: does this EPUB need optimization? ---- */

int epub_needs_optimize(const struct epub_book *b)
{
	int i;

	if (!b || !b->zip.entries)
		return 0;
	for (i = 0; i < b->zip.count; i++) {
		const char *n = b->zip.entries[i].name;
		if (ends_ci(n, ".jpg") || ends_ci(n, ".jpeg") ||
		    ends_ci(n, ".png") || ends_ci(n, ".gif") ||
		    ends_ci(n, ".webp") || ends_ci(n, ".svg") ||
		    ends_ci(n, ".otf") || ends_ci(n, ".ttf") ||
		    ends_ci(n, ".woff") || ends_ci(n, ".woff2") ||
		    ends_ci(n, ".css") || ends_ci(n, ".mp3") ||
		    ends_ci(n, ".mp4") || ends_ci(n, ".js"))
			return 1;
	}
	for (i = 0; i < b->nchapters; i++) {
		if (b->chapters[i].uncomp_size > 57344u)
			return 1;
	}
	return 0;
}

/* ---- Minimal ZIP STORE writer ---- */

#define OUT_MAX_ENTRIES 320

struct out_zentry {
	char name[32];
	uint32_t crc;
	uint32_t size;
	uint32_t local_off;
};

struct out_zip {
	int fd;
	uint32_t pos;
	struct out_zentry *entries;
	uint32_t *crc_tab;
	int count;
};

static int oz_write_all(int fd, const void *buf, size_t len)
{
	const unsigned char *p = (const unsigned char *)buf;
	while (len > 0) {
		ssize_t w = write(fd, p, len);
		if (w <= 0)
			return -1;
		p += w;
		len -= (size_t)w;
	}
	return 0;
}

static int oz_add(struct out_zip *oz, const char *name, const void *data, size_t len)
{
	unsigned char lhdr[30];
	size_t nlen = strlen(name);
	uint32_t crc;
	struct out_zentry *e;

	if (oz->count >= OUT_MAX_ENTRIES || nlen >= 32)
		return -1;
	crc = crc32_calc(oz->crc_tab, (const unsigned char *)data, len);
	memset(lhdr, 0, sizeof(lhdr));
	lhdr[0] = 0x50; lhdr[1] = 0x4b; lhdr[2] = 0x03; lhdr[3] = 0x04;
	wr16(lhdr + 4, 20);
	wr16(lhdr + 8, 0); /* STORE */
	wr32(lhdr + 14, crc);
	wr32(lhdr + 18, (uint32_t)len);
	wr32(lhdr + 22, (uint32_t)len);
	wr16(lhdr + 26, (uint16_t)nlen);

	e = &oz->entries[oz->count++];
	memcpy(e->name, name, nlen + 1);
	e->crc = crc;
	e->size = (uint32_t)len;
	e->local_off = oz->pos;

	if (oz_write_all(oz->fd, lhdr, 30) != 0) return -1;
	if (oz_write_all(oz->fd, name, nlen) != 0) return -1;
	if (len > 0 && oz_write_all(oz->fd, data, len) != 0) return -1;
	oz->pos += 30u + (uint32_t)nlen + (uint32_t)len;
	return 0;
}

static int oz_finish(struct out_zip *oz)
{
	uint32_t cd_start = oz->pos;
	uint32_t cd_size = 0;
	unsigned char chdr[46];
	unsigned char eocd[22];
	int i;

	for (i = 0; i < oz->count; i++) {
		const struct out_zentry *e = &oz->entries[i];
		size_t nlen = strlen(e->name);

		memset(chdr, 0, sizeof(chdr));
		chdr[0] = 0x50; chdr[1] = 0x4b; chdr[2] = 0x01; chdr[3] = 0x02;
		wr16(chdr + 4, 20);
		wr16(chdr + 6, 20);
		wr16(chdr + 10, 0);
		wr32(chdr + 16, e->crc);
		wr32(chdr + 20, e->size);
		wr32(chdr + 24, e->size);
		wr16(chdr + 28, (uint16_t)nlen);
		wr32(chdr + 42, e->local_off);

		if (oz_write_all(oz->fd, chdr, 46) != 0) return -1;
		if (oz_write_all(oz->fd, e->name, nlen) != 0) return -1;
		cd_size += 46u + (uint32_t)nlen;
	}

	memset(eocd, 0, sizeof(eocd));
	eocd[0] = 0x50; eocd[1] = 0x4b; eocd[2] = 0x05; eocd[3] = 0x06;
	wr16(eocd + 8, (uint16_t)oz->count);
	wr16(eocd + 10, (uint16_t)oz->count);
	wr32(eocd + 12, cd_size);
	wr32(eocd + 16, cd_start);

	return oz_write_all(oz->fd, eocd, 22);
}

/* ---- Fixed-buffer helpers ---- */

struct fbuf {
	char *data;
	size_t len;
	size_t cap;
};

static void fb_put(struct fbuf *b, char c)
{
	if (b->len + 1 < b->cap) {
		b->data[b->len++] = c;
		b->data[b->len] = '\0';
	}
}

static void fb_puts(struct fbuf *b, const char *s)
{
	size_t l = strlen(s);
	if (b->len + l < b->cap) {
		memcpy(b->data + b->len, s, l);
		b->len += l;
		b->data[b->len] = '\0';
	}
}

static void fb_put_xml(struct fbuf *b, const char *s, size_t len)
{
	size_t i;
	for (i = 0; i < len; i++) {
		char c = s[i];
		if (c == '&') fb_puts(b, "&amp;");
		else if (c == '<') fb_puts(b, "&lt;");
		else if (c == '>') fb_puts(b, "&gt;");
		else if (c == '"') fb_puts(b, "&quot;");
		else fb_put(b, c);
	}
}

static int get_attr_val(const char *tag, const char *end, const char *attr,
			char *out, size_t cap)
{
	size_t alen = strlen(attr);
	const char *p = tag;

	while (p + alen + 2 < end) {
		if ((p == tag || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r')) {
			size_t i;
			int match = 1;
			for (i = 0; i < alen; i++) {
				unsigned char a = (unsigned char)p[i];
				unsigned char b = (unsigned char)attr[i];
				if (a >= 'A' && a <= 'Z') a += 32;
				if (b >= 'A' && b <= 'Z') b += 32;
				if (a != b) { match = 0; break; }
			}
			if (match) {
				const char *q = p + alen;
				char quote;
				const char *vs, *ve;
				size_t vl;
				while (q < end && (*q == ' ' || *q == '\t')) q++;
				if (q >= end || *q != '=') { p++; continue; }
				q++;
				while (q < end && (*q == ' ' || *q == '\t')) q++;
				if (q >= end || (*q != '"' && *q != '\'')) return -1;
				quote = *q++;
				vs = q;
				while (q < end && *q != quote) q++;
				ve = q;
				vl = (size_t)(ve - vs);
				if (vl >= cap) vl = cap - 1;
				memcpy(out, vs, vl);
				out[vl] = '\0';
				return (int)vl;
			}
		}
		p++;
	}
	return -1;
}

/* ---- Streaming XHTML Cleaner (zero large allocations!) ---- */

#define CHUNK_CAP   47104u /* 46 KB fixed chunk buffer */
#define CHUNK_FLUSH 43008u /* flush chunk to ZIP once > 42 KB */
#define BLOCK_CAP   16384u /* max single paragraph buffer */

struct out_ch_meta {
	char fname[16];
	char label[EPUB_LABEL_LEN];
	uint8_t in_toc; /* 1 = real source chapter start; 0 = internal continuation chunk */
};

struct stream_cleaner {
	struct out_zip *oz;
	struct out_ch_meta *metas;
	int *nmetas;
	const char *ch_label;
	uint8_t ch_in_toc;
	int ch_idx, ch_total;
	int part;
	epub_trim_progress_fn progress;
	void *prog_ctx;
	int write_err;

	struct fbuf chunk; /* accumulated cleaned blocks for current output XHTML */
	struct fbuf cur;   /* current paragraph/heading inner XHTML */

	int in_tag;
	char tagbuf[256];
	size_t taglen;

	char cur_tag[12];
	int cur_has_text;
	int cur_bold, cur_italic;
	int bold_depth, italic_depth, heading_depth, quote_depth, skip_depth;
	int saw_body, in_body;
	char heading_tag[4];
};

static int sc_emit_chunk(struct stream_cleaner *sc)
{
	char full_label[EPUB_LABEL_LEN];
	char fname[16];
	char hdr[256];
	static const char ftr[] = "</body></html>\n";
	size_t hlen, flen = sizeof(ftr) - 1;
	int err;

	if (sc->chunk.len == 0 || *sc->nmetas >= EPUB_MAX_CHAPTERS) {
		sc->chunk.len = 0;
		return 0;
	}

	full_label[0] = '\0';
	strncpy(full_label, sc->ch_label, sizeof(full_label) - 12);
	full_label[sizeof(full_label) - 12] = '\0';
	if (sc->part > 1) {
		char num[12];
		size_t l = strlen(full_label);
		memcpy(full_label + l, " (Pt ", 6);
		fmt_u32(num, (uint32_t)sc->part);
		strcat(full_label, num);
		strcat(full_label, ")");
	}

	if (sc->part > 1 && sc->progress)
		sc->progress(sc->ch_idx, sc->ch_total, sc->part, sc->prog_ctx);

	fmt_ch_name(fname, *sc->nmetas + 1);

	/* Build tiny XML header in hdr[] */
	{
		struct fbuf hb;
		hb.data = hdr;
		hb.len = 0;
		hb.cap = sizeof(hdr);
		hb.data[0] = '\0';
		fb_puts(&hb, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
			     "<html xmlns=\"http://www.w3.org/1999/xhtml\">\n"
			     "<head><title>");
		fb_put_xml(&hb, full_label, strlen(full_label));
		fb_puts(&hb, "</title></head>\n<body>\n");
		hlen = hb.len;
	}

	/* Shift body right by hlen in-place inside sc->chunk (which has 512 bytes headroom) */
	if (sc->chunk.len + hlen + flen < sc->chunk.cap) {
		memmove(sc->chunk.data + hlen, sc->chunk.data, sc->chunk.len);
		memcpy(sc->chunk.data, hdr, hlen);
		memcpy(sc->chunk.data + hlen + sc->chunk.len, ftr, flen);
		err = oz_add(sc->oz, fname, sc->chunk.data, hlen + sc->chunk.len + flen);
	} else {
		err = -1;
	}

	sc->chunk.len = 0;
	sc->chunk.data[0] = '\0';
	if (err != 0) {
		sc->write_err = -7;
		return -1;
	}

	strcpy(sc->metas[*sc->nmetas].fname, fname);
	strcpy(sc->metas[*sc->nmetas].label, sc->ch_label);
	sc->metas[*sc->nmetas].in_toc = (sc->part == 1 && sc->ch_in_toc) ? 1 : 0;
	(*sc->nmetas)++;
	sc->part++;
	return 0;
}

static void sc_close_inline(struct stream_cleaner *sc)
{
	if (sc->cur_italic) { fb_puts(&sc->cur, "</i>"); sc->cur_italic = 0; }
	if (sc->cur_bold) { fb_puts(&sc->cur, "</b>"); sc->cur_bold = 0; }
}

static void sc_sync_inline(struct stream_cleaner *sc)
{
	int wb = sc->bold_depth > 0;
	int wi = sc->italic_depth > 0;
	if (wb == sc->cur_bold && wi == sc->cur_italic)
		return;
	sc_close_inline(sc);
	if (wb) { fb_puts(&sc->cur, "<b>"); sc->cur_bold = 1; }
	if (wi) { fb_puts(&sc->cur, "<i>"); sc->cur_italic = 1; }
}

static void sc_flush_block(struct stream_cleaner *sc)
{
	if (sc->cur.len == 0 || !sc->cur_has_text) {
		sc->cur.len = 0;
		sc->cur_tag[0] = '\0';
		sc->cur_has_text = 0;
		sc->cur_bold = sc->cur_italic = 0;
		return;
	}
	sc_close_inline(sc);
	while (sc->cur.len > 0 && sc->cur.data[sc->cur.len - 1] == ' ')
		sc->cur.len--;
	sc->cur.data[sc->cur.len] = '\0';

	if (sc->cur.len > 0) {
		const char *tag = sc->cur_tag[0] ? sc->cur_tag : (sc->quote_depth > 0 ? "blockquote" : "p");
		size_t need = sc->cur.len + strlen(tag) * 2 + 8;

		if (sc->chunk.len > 0 && sc->chunk.len + need > CHUNK_FLUSH)
			sc_emit_chunk(sc);

		fb_put(&sc->chunk, '<'); fb_puts(&sc->chunk, tag); fb_put(&sc->chunk, '>');
		fb_puts(&sc->chunk, sc->cur.data);
		fb_puts(&sc->chunk, "</"); fb_puts(&sc->chunk, tag); fb_puts(&sc->chunk, ">\n");

		if (sc->chunk.len >= CHUNK_FLUSH)
			sc_emit_chunk(sc);
	}
	sc->cur.len = 0;
	sc->cur_tag[0] = '\0';
	sc->cur_has_text = 0;
}

static void sc_append_char(struct stream_cleaner *sc, unsigned char c, int escape_xml)
{
	if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
		if (sc->cur.len == 0 || sc->cur.data[sc->cur.len - 1] == ' ')
			return;
		if (sc->cur.len >= BLOCK_CAP - 512u) {
			sc_flush_block(sc);
			return;
		}
		fb_put(&sc->cur, ' ');
		return;
	}
	if (c < 32)
		return;
	if (!sc->cur_tag[0]) {
		if (sc->heading_depth > 0) strcpy(sc->cur_tag, sc->heading_tag);
		else if (sc->quote_depth > 0) strcpy(sc->cur_tag, "blockquote");
		else strcpy(sc->cur_tag, "p");
	}
	sc_sync_inline(sc);
	if (escape_xml)
		fb_put_xml(&sc->cur, (const char *)&c, 1);
	else
		fb_put(&sc->cur, (char)c);
	sc->cur_has_text = 1;
	if (sc->cur.len >= BLOCK_CAP - 128u)
		sc_flush_block(sc);
}

static void sc_process_tag(struct stream_cleaner *sc)
{
	const char *p = sc->tagbuf;
	const char *end = sc->tagbuf + sc->taglen;
	int closing = 0, self_close = 0;
	const char *ts, *te;
	char tn[16];
	size_t tl, i;

	if (end <= p)
		return;
	if (end[-1] == '/') self_close = 1;
	ts = p;
	if (ts < end && (*ts == '?' || *ts == '!'))
		return;
	if (ts < end && *ts == '/') { closing = 1; ts++; }
	te = ts;
	while (te < end && *te != ' ' && *te != '\t' && *te != '\r' && *te != '\n' && *te != '/')
		te++;
	tl = (size_t)(te - ts);
	if (tl >= sizeof(tn)) tl = sizeof(tn) - 1;
	for (i = 0; i < tl; i++) {
		char c = ts[i];
		if (c >= 'A' && c <= 'Z') c += 32;
		tn[i] = c;
	}
	tn[tl] = '\0';

	if (strcmp(tn, "body") == 0) {
		if (closing) sc_flush_block(sc);
		sc->saw_body = 1;
		sc->in_body = !closing;
	} else if (strcmp(tn, "head") == 0 || strcmp(tn, "script") == 0 ||
		   strcmp(tn, "style") == 0 || strcmp(tn, "svg") == 0 ||
		   strcmp(tn, "audio") == 0 || strcmp(tn, "video") == 0 ||
		   strcmp(tn, "nav") == 0) {
		if (!closing && !self_close) sc->skip_depth++;
		else if (closing && sc->skip_depth > 0) sc->skip_depth--;
	} else if (sc->skip_depth == 0) {
		if (tl == 2 && tn[0] == 'h' && tn[1] >= '1' && tn[1] <= '6') {
			sc_flush_block(sc);
			if (!closing) {
				sc->heading_depth++;
				sc->heading_tag[0] = 'h';
				sc->heading_tag[1] = tn[1] <= '3' ? tn[1] : '3';
				sc->heading_tag[2] = '\0';
				strcpy(sc->cur_tag, sc->heading_tag);
			} else if (sc->heading_depth > 0) {
				sc->heading_depth--;
			}
		} else if (strcmp(tn, "blockquote") == 0) {
			sc_flush_block(sc);
			if (!closing) sc->quote_depth++;
			else if (sc->quote_depth > 0) sc->quote_depth--;
		} else if (strcmp(tn, "li") == 0) {
			sc_flush_block(sc);
			if (!closing) strcpy(sc->cur_tag, "li");
		} else if (strcmp(tn, "p") == 0 || strcmp(tn, "div") == 0 ||
			   strcmp(tn, "pre") == 0 || strcmp(tn, "tr") == 0) {
			sc_flush_block(sc);
		} else if (strcmp(tn, "hr") == 0) {
			sc_flush_block(sc);
			fb_puts(&sc->chunk, "<hr/>\n");
		} else if (strcmp(tn, "br") == 0) {
			if (sc->cur_has_text) {
				if (sc->cur.len >= 2048u) {
					sc_flush_block(sc);
				} else {
					sc_close_inline(sc);
					fb_puts(&sc->cur, "<br/>");
				}
			}
		} else if (strcmp(tn, "b") == 0 || strcmp(tn, "strong") == 0) {
			if (!closing && !self_close) sc->bold_depth++;
			else if (closing && sc->bold_depth > 0) sc->bold_depth--;
		} else if (strcmp(tn, "i") == 0 || strcmp(tn, "em") == 0 || strcmp(tn, "cite") == 0) {
			if (!closing && !self_close) sc->italic_depth++;
			else if (closing && sc->italic_depth > 0) sc->italic_depth--;
		} else if (strcmp(tn, "img") == 0 && !closing && sc->heading_depth > 0) {
			char alt[64];
			if (get_attr_val(p, end, "alt", alt, sizeof(alt)) > 0) {
				if (ci_cmp(alt, "image") != 0 && ci_cmp(alt, "cover") != 0 &&
				    ci_cmp(alt, "logo") != 0 && ci_cmp(alt, "illustration") != 0) {
					size_t k;
					for (k = 0; alt[k]; k++)
						sc_append_char(sc, (unsigned char)alt[k], 1);
				}
			}
		}
	}
}

static int sc_feed_cb(const unsigned char *buf, size_t len, void *ctx)
{
	struct stream_cleaner *sc = (struct stream_cleaner *)ctx;
	size_t i;

	if (sc->write_err)
		return -1;

	for (i = 0; i < len; i++) {
		unsigned char c = buf[i];
		if (sc->in_tag) {
			if (c == '>') {
				sc->tagbuf[sc->taglen] = '\0';
				sc_process_tag(sc);
				sc->in_tag = 0;
				sc->taglen = 0;
				if (sc->write_err)
					return -1;
			} else if (sc->taglen + 1 < sizeof(sc->tagbuf)) {
				sc->tagbuf[sc->taglen++] = (char)c;
			}
		} else if (c == '<') {
			sc->in_tag = 1;
			sc->taglen = 0;
		} else if (sc->skip_depth == 0 && (!sc->saw_body || sc->in_body)) {
			sc_append_char(sc, c, 0);
		}
	}
	return sc->write_err ? -1 : 0;
}

/* ---- Main EPUB trimmer ---- */

int epub_trim_to_file(const struct epub_book *b, const char *out_path,
		      epub_trim_progress_fn progress, void *ctx)
{
	struct out_zip oz;
	struct out_ch_meta *metas = NULL;
	struct stream_cleaner sc;
	char *chunk_mem = NULL;
	char *cur_mem = NULL;
	int nmetas = 0;
	int i, err = 0;

	if (!b || !out_path || b->nchapters <= 0)
		return -1;

	memset(&oz, 0, sizeof(oz));
	oz.fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (oz.fd < 0)
		return -2;

	oz.entries = (struct out_zentry *)calloc(OUT_MAX_ENTRIES, sizeof(struct out_zentry));
	oz.crc_tab = (uint32_t *)malloc(256u * sizeof(uint32_t));
	metas = (struct out_ch_meta *)calloc(EPUB_MAX_CHAPTERS, sizeof(struct out_ch_meta));
	chunk_mem = (char *)malloc(CHUNK_CAP);
	cur_mem = (char *)malloc(BLOCK_CAP);

	if (!oz.entries || !oz.crc_tab || !metas || !chunk_mem || !cur_mem) {
		err = -3;
		goto fail;
	}
	crc32_init_table(oz.crc_tab);

	/* 1. mimetype (must be first, uncompressed) */
	if (oz_add(&oz, "mimetype", "application/epub+zip", 20) != 0) {
		err = -4; goto fail;
	}

	/* 2. META-INF/container.xml */
	{
		static const char cxml[] =
			"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
			"<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">\n"
			"  <rootfiles>\n"
			"    <rootfile full-path=\"content.opf\" media-type=\"application/oebps-package+xml\"/>\n"
			"  </rootfiles>\n"
			"</container>\n";
		if (oz_add(&oz, "META-INF/container.xml", cxml, sizeof(cxml) - 1) != 0) {
			err = -5; goto fail;
		}
	}

	/* 3. Stream each spine chapter directly into fixed 46 KB output chunks */
	for (i = 0; i < b->nchapters; i++) {
		int zidx = zip_find(&b->zip, b->chapters[i].path);

		if (progress)
			progress(i + 1, b->nchapters, 1, ctx);

		if (zidx < 0 || b->zip.entries[zidx].uncomp_size == 0)
			continue;

		memset(&sc, 0, sizeof(sc));
		sc.oz = &oz;
		sc.metas = metas;
		sc.nmetas = &nmetas;
		sc.ch_label = b->chapters[i].label;
		sc.ch_in_toc = b->chapters[i].in_toc;
		sc.ch_idx = i + 1;
		sc.ch_total = b->nchapters;
		sc.part = 1;
		sc.progress = progress;
		sc.prog_ctx = ctx;
		sc.chunk.data = chunk_mem;
		sc.chunk.cap = CHUNK_CAP;
		sc.chunk.data[0] = '\0';
		sc.cur.data = cur_mem;
		sc.cur.cap = BLOCK_CAP;
		sc.cur.data[0] = '\0';
		strcpy(sc.heading_tag, "h1");

		if (zip_extract_stream(&b->zip, zidx, sc_feed_cb, &sc) != 0) {
			if (sc.write_err) { err = sc.write_err; goto fail; }
			continue;
		}
		sc_flush_block(&sc);
		sc_emit_chunk(&sc);
		if (sc.write_err) { err = sc.write_err; goto fail; }
	}

	if (nmetas == 0) {
		err = -8;
		goto fail;
	}

	/* 4. content.opf (reusing chunk_mem — zero extra malloc!) */
	{
		struct fbuf opf;
		char num[16];
		opf.data = chunk_mem;
		opf.len = 0;
		opf.cap = CHUNK_CAP;
		opf.data[0] = '\0';
		fb_puts(&opf,
			"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
			"<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"2.0\" unique-identifier=\"uid\">\n"
			"  <metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">\n"
			"    <dc:title>");
		fb_put_xml(&opf, b->title, strlen(b->title));
		fb_puts(&opf, "</dc:title>\n    <dc:creator>");
		fb_put_xml(&opf, b->author, strlen(b->author));
		fb_puts(&opf,
			"</dc:creator>\n"
			"    <dc:language>en</dc:language>\n"
			"    <dc:identifier id=\"uid\">urn:uuid:nugbook-opt</dc:identifier>\n"
			"  </metadata>\n"
			"  <manifest>\n"
			"    <item id=\"ncx\" href=\"toc.ncx\" media-type=\"application/x-dtbncx+xml\"/>\n");
		for (i = 0; i < nmetas; i++) {
			fmt_u32(num, (uint32_t)(i + 1));
			fb_puts(&opf, "    <item id=\"c"); fb_puts(&opf, num);
			fb_puts(&opf, "\" href=\""); fb_puts(&opf, metas[i].fname);
			fb_puts(&opf, "\" media-type=\"application/xhtml+xml\"/>\n");
		}
		fb_puts(&opf, "  </manifest>\n  <spine toc=\"ncx\">\n");
		for (i = 0; i < nmetas; i++) {
			fmt_u32(num, (uint32_t)(i + 1));
			fb_puts(&opf, "    <itemref idref=\"c"); fb_puts(&opf, num); fb_puts(&opf, "\"/>\n");
		}
		fb_puts(&opf, "  </spine>\n</package>\n");
		if (oz_add(&oz, "content.opf", opf.data, opf.len) != 0) {
			err = -9; goto fail;
		}
	}

	/* 5. toc.ncx (reusing chunk_mem — only emit real source chapters, never internal split chunks!) */
	{
		struct fbuf ncx;
		char num[16];
		int order = 0;
		ncx.data = chunk_mem;
		ncx.len = 0;
		ncx.cap = CHUNK_CAP;
		ncx.data[0] = '\0';
		fb_puts(&ncx,
			"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
			"<ncx xmlns=\"http://www.daisy.org/z3986/2005/ncx/\" version=\"2005-1\">\n"
			"  <head><meta name=\"dtb:uid\" content=\"urn:uuid:nugbook-opt\"/>"
			"<meta name=\"dtb:depth\" content=\"1\"/></head>\n"
			"  <docTitle><text>");
		fb_put_xml(&ncx, b->title, strlen(b->title));
		fb_puts(&ncx, "</text></docTitle>\n  <navMap>\n");
		for (i = 0; i < nmetas; i++) {
			if (!metas[i].in_toc)
				continue;
			order++;
			fmt_u32(num, (uint32_t)order);
			fb_puts(&ncx, "    <navPoint id=\"np"); fb_puts(&ncx, num);
			fb_puts(&ncx, "\" playOrder=\""); fb_puts(&ncx, num);
			fb_puts(&ncx, "\"><navLabel><text>");
			fb_put_xml(&ncx, metas[i].label, strlen(metas[i].label));
			fb_puts(&ncx, "</text></navLabel><content src=\"");
			fb_puts(&ncx, metas[i].fname);
			fb_puts(&ncx, "\"/></navPoint>\n");
		}
		fb_puts(&ncx, "  </navMap>\n</ncx>\n");
		if (oz_add(&oz, "toc.ncx", ncx.data, ncx.len) != 0) {
			err = -10; goto fail;
		}
	}

	/* 6. Central Directory + EOCD */
	if (oz_finish(&oz) != 0) {
		err = -11;
		goto fail;
	}

	close(oz.fd);
	free(cur_mem);
	free(chunk_mem);
	free(metas);
	free(oz.crc_tab);
	free(oz.entries);
	return 0;

fail:
	if (oz.fd >= 0) close(oz.fd);
	unlink(out_path);
	free(cur_mem);
	free(chunk_mem);
	free(metas);
	free(oz.crc_tab);
	free(oz.entries);
	return err;
}
