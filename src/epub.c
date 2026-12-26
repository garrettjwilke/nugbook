#include "epub.h"

#include <stdlib.h>
#include <string.h>

/* ---- small string / XML helpers (zero stdio) ---- */

static void copy_str(char *dst, size_t cap, const char *src, size_t len)
{
	if (cap == 0)
		return;
	if (len >= cap)
		len = cap - 1;
	memcpy(dst, src, len);
	dst[len] = '\0';
}

static int ascii_strncasecmp(const char *a, const char *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		unsigned char ca = (unsigned char)a[i];
		unsigned char cb = (unsigned char)b[i];
		if (ca >= 'A' && ca <= 'Z') ca += 32;
		if (cb >= 'A' && cb <= 'Z') cb += 32;
		if (ca != cb)
			return (int)ca - (int)cb;
		if (ca == 0)
			return 0;
	}
	return 0;
}

static const char *find_ci(const char *hay, const char *end, const char *needle)
{
	size_t nlen = strlen(needle);
	unsigned char first, first_alt;
	const char *p;

	if (nlen == 0)
		return hay;
	first = (unsigned char)needle[0];
	first_alt = first;
	if (first >= 'A' && first <= 'Z')
		first = (unsigned char)(first + 32);
	else if (first >= 'a' && first <= 'z')
		first_alt = (unsigned char)(first - 32);
	for (p = hay; p + nlen <= end; p++) {
		unsigned char c = (unsigned char)*p;
		if (c != first && c != first_alt)
			continue;
		if (ascii_strncasecmp(p, needle, nlen) == 0)
			return p;
	}
	return NULL;
}

/* Extract attribute value from a tag slice [tag, tag_end). Returns length or -1. */
static int get_attr(const char *tag, const char *tag_end, const char *attr,
		    char *out, size_t cap)
{
	size_t alen = strlen(attr);
	const char *p = tag;

	while (p + alen + 2 < tag_end) {
		if ((p == tag || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r') &&
		    ascii_strncasecmp(p, attr, alen) == 0) {
			const char *q = p + alen;
			char quote;
			const char *vstart, *vend;

			while (q < tag_end && (*q == ' ' || *q == '\t')) q++;
			if (q >= tag_end || *q != '=') {
				p++;
				continue;
			}
			q++;
			while (q < tag_end && (*q == ' ' || *q == '\t')) q++;
			if (q >= tag_end || (*q != '"' && *q != '\''))
				return -1;
			quote = *q++;
			vstart = q;
			while (q < tag_end && *q != quote) q++;
			vend = q;
			copy_str(out, cap, vstart, (size_t)(vend - vstart));
			return (int)(vend - vstart);
		}
		p++;
	}
	return -1;
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* Join base_dir (ending with '/' or "") + href (stripping #fragment & URL-decoding %XX), normalizing "../" */
static void join_path(char *out, size_t cap, const char *base_dir, const char *href)
{
	char tmp[ZIP_MAX_NAME * 2];
	const char *hash = strchr(href, '#');
	size_t hlen = hash ? (size_t)(hash - href) : strlen(href);
	size_t blen = strlen(base_dir);
	char *segs[16];
	int nseg = 0, i;
	size_t ti = 0, hi;
	char *p;

	if (blen + hlen + 2 >= sizeof(tmp)) {
		copy_str(out, cap, href, hlen);
		return;
	}
	memcpy(tmp, base_dir, blen);
	ti = blen;
	for (hi = 0; hi < hlen && ti + 1 < sizeof(tmp); hi++) {
		if (href[hi] == '%' && hi + 2 < hlen) {
			int h1 = hex_val(href[hi + 1]);
			int h2 = hex_val(href[hi + 2]);
			if (h1 >= 0 && h2 >= 0) {
				tmp[ti++] = (char)((h1 << 4) | h2);
				hi += 2;
				continue;
			}
		}
		tmp[ti++] = href[hi];
	}
	tmp[ti] = '\0';

	/* Split by '/' and resolve '.' and '..' */
	p = tmp;
	while (*p) {
		char *s;
		while (*p == '/') p++;
		if (!*p) break;
		s = p;
		while (*p && *p != '/') p++;
		if (*p == '/') *p++ = '\0';
		if (strcmp(s, ".") == 0) {
			continue;
		} else if (strcmp(s, "..") == 0) {
			if (nseg > 0) nseg--;
		} else if (nseg < 16) {
			segs[nseg++] = s;
		}
	}

	out[0] = '\0';
	for (i = 0; i < nseg; i++) {
		size_t cur = strlen(out);
		size_t slen = strlen(segs[i]);
		if (i > 0 && cur + 1 < cap) {
			out[cur++] = '/';
			out[cur] = '\0';
		}
		if (cur + slen < cap) {
			memcpy(out + cur, segs[i], slen + 1);
		}
	}
}

/* Decode UTF-8 / numeric codepoint into ASCII string (returns length written to dst[0..7]) */
static int codepoint_to_ascii(uint32_t cp, char *dst)
{
	if (cp >= 32 && cp < 127) {
		dst[0] = (char)cp;
		return 1;
	}
	switch (cp) {
	case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x200A:
		dst[0] = ' '; return 1;
	case 0x2018: case 0x2019: case 0x201A: case 0x201B:
		dst[0] = '\''; return 1;
	case 0x201C: case 0x201D: case 0x201E: case 0x201F:
	case 0x00AB: case 0x00BB:
		dst[0] = '"'; return 1;
	case 0x2013: case 0x2212:
		dst[0] = '-'; return 1;
	case 0x2014: case 0x2015:
		dst[0] = '-'; dst[1] = '-'; return 2;
	case 0x2026:
		dst[0] = '.'; dst[1] = '.'; dst[2] = '.'; return 3;
	case 0x2022: case 0x00B7:
		dst[0] = '*'; return 1;
	case 0x266A: case 0x266B: case 0x266C:
		dst[0] = '~'; return 1;
	case 0x00D7:
		dst[0] = 'x'; return 1;
	case 0x00F7:
		dst[0] = '/'; return 1;
	case 0x00A9:
		dst[0] = '('; dst[1] = 'c'; dst[2] = ')'; return 3;
	case 0x00AE:
		dst[0] = '('; dst[1] = 'R'; dst[2] = ')'; return 3;
	case 0x2122:
		dst[0] = '('; dst[1] = 'T'; dst[2] = 'M'; dst[3] = ')'; return 4;
	case 0x00B0:
		dst[0] = ' '; dst[1] = 'd'; dst[2] = 'e'; dst[3] = 'g'; return 4;
	case 0x00BC:
		dst[0] = '1'; dst[1] = '/'; dst[2] = '4'; return 3;
	case 0x00BD:
		dst[0] = '1'; dst[1] = '/'; dst[2] = '2'; return 3;
	case 0x00BE:
		dst[0] = '3'; dst[1] = '/'; dst[2] = '4'; return 3;
	case 0x200B: case 0xFEFF: case 0x00AD:
		return 0;
	default:
		break;
	}
	/* Basic Latin-1 accented letters */
	if (cp >= 0xC0 && cp <= 0xFF) {
		static const char latin1[65] =
			"AAAAAAECEEEEIIII"
			"DNOOOOOxOUUUUYTs"
			"aaaaaaeceeeeiiii"
			"dnooooo/ouuuuyty";
		dst[0] = latin1[cp - 0xC0];
		return 1;
	}
	return 0;
}

/* Decode one XML/HTML entity starting after '&'. Updates *pp past ';'. */
static int decode_entity(const char **pp, const char *end, char *dst)
{
	const char *p = *pp;
	const char *semi = p;
	size_t len;

	while (semi < end && *semi != ';' && (semi - p) < 12)
		semi++;
	if (semi >= end || *semi != ';') {
		dst[0] = '&';
		return 1;
	}
	len = (size_t)(semi - p);
	*pp = semi + 1;

	if (len >= 2 && p[0] == '#') {
		uint32_t cp = 0;
		size_t i;
		if (p[1] == 'x' || p[1] == 'X') {
			for (i = 2; i < len; i++) {
				char c = p[i];
				cp <<= 4;
				if (c >= '0' && c <= '9') cp |= (uint32_t)(c - '0');
				else if (c >= 'a' && c <= 'f') cp |= (uint32_t)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F') cp |= (uint32_t)(c - 'A' + 10);
			}
		} else {
			for (i = 1; i < len; i++) {
				if (p[i] >= '0' && p[i] <= '9')
					cp = cp * 10u + (uint32_t)(p[i] - '0');
			}
		}
		return codepoint_to_ascii(cp, dst);
	}
	if (len == 3 && memcmp(p, "amp", 3) == 0) { dst[0] = '&'; return 1; }
	if (len == 2 && memcmp(p, "lt", 2) == 0) { dst[0] = '<'; return 1; }
	if (len == 2 && memcmp(p, "gt", 2) == 0) { dst[0] = '>'; return 1; }
	if (len == 4 && memcmp(p, "quot", 4) == 0) { dst[0] = '"'; return 1; }
	if (len == 4 && memcmp(p, "apos", 4) == 0) { dst[0] = '\''; return 1; }
	if (len == 4 && memcmp(p, "nbsp", 4) == 0) { dst[0] = ' '; return 1; }
	if (len == 5 && memcmp(p, "mdash", 5) == 0) { dst[0] = '-'; dst[1] = '-'; return 2; }
	if (len == 5 && memcmp(p, "ndash", 5) == 0) { dst[0] = '-'; return 1; }
	if (len == 6 && memcmp(p, "hellip", 6) == 0) { dst[0] = '.'; dst[1] = '.'; dst[2] = '.'; return 3; }
	if (len == 5 && memcmp(p, "lsquo", 5) == 0) { dst[0] = '\''; return 1; }
	if (len == 5 && memcmp(p, "rsquo", 5) == 0) { dst[0] = '\''; return 1; }
	if (len == 5 && memcmp(p, "ldquo", 5) == 0) { dst[0] = '"'; return 1; }
	if (len == 5 && memcmp(p, "rdquo", 5) == 0) { dst[0] = '"'; return 1; }
	return 0;
}

static void decode_text_to_buf(const char *s, const char *end, char *out, size_t cap)
{
	size_t n = 0;
	const char *p = s;

	while (p < end && n + 4 < cap) {
		unsigned char c = (unsigned char)*p++;
		if (c == '&') {
			char tmp[8];
			int k = decode_entity(&p, end, tmp);
			int i;
			for (i = 0; i < k && n + 1 < cap; i++)
				out[n++] = tmp[i];
		} else if (c >= 0x80) {
			uint32_t cp = 0;
			char tmp[8];
			int k, i;
			if ((c & 0xE0) == 0xC0 && p < end) {
				cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)*p++ & 0x3F);
			} else if ((c & 0xF0) == 0xE0 && p + 1 < end) {
				cp = ((uint32_t)(c & 0x0F) << 12) |
				     (((uint32_t)(unsigned char)p[0] & 0x3F) << 6) |
				     ((unsigned char)p[1] & 0x3F);
				p += 2;
			} else if ((c & 0xF8) == 0xF0 && p + 2 < end) {
				cp = ((uint32_t)(c & 0x07) << 18) |
				     (((uint32_t)(unsigned char)p[0] & 0x3F) << 12) |
				     (((uint32_t)(unsigned char)p[1] & 0x3F) << 6) |
				     ((unsigned char)p[2] & 0x3F);
				p += 3;
			}
			k = codepoint_to_ascii(cp, tmp);
			for (i = 0; i < k && n + 1 < cap; i++)
				out[n++] = tmp[i];
		} else if (c == '\r' || c == '\n' || c == '\t') {
			if (n > 0 && out[n - 1] != ' ')
				out[n++] = ' ';
		} else if (c >= 32 && c < 127) {
			out[n++] = (char)c;
		}
	}
	while (n > 0 && out[n - 1] == ' ')
		n--;
	out[n] = '\0';
}

/* Extract first inner text of <tag ...>TEXT</tag> (ignoring XML namespace prefix) */
static int extract_xml_text(const char *xml, const char *end, const char *local_name,
			    char *out, size_t cap)
{
	const char *p = xml;
	size_t nlen = strlen(local_name);

	while (p < end) {
		const char *lt = (const char *)memchr(p, '<', (size_t)(end - p));
		const char *gt, *name_start, *name_end;
		if (!lt)
			return -1;
		gt = (const char *)memchr(lt + 1, '>', (size_t)(end - (lt + 1)));
		if (!gt)
			return -1;
		p = gt + 1;
		if (lt + 1 >= gt || lt[1] == '/' || lt[1] == '?' || lt[1] == '!')
			continue;
		name_start = lt + 1;
		name_end = name_start;
		while (name_end < gt && *name_end != ' ' && *name_end != '\t' &&
		       *name_end != '\r' && *name_end != '\n' && *name_end != '/')
			name_end++;
		/* Skip namespace prefix like dc: */
		{
			const char *colon = (const char *)memchr(name_start, ':', (size_t)(name_end - name_start));
			if (colon)
				name_start = colon + 1;
		}
		if ((size_t)(name_end - name_start) == nlen &&
		    ascii_strncasecmp(name_start, local_name, nlen) == 0 &&
		    gt[-1] != '/') {
			const char *close = (const char *)memchr(p, '<', (size_t)(end - p));
			if (!close)
				return -1;
			decode_text_to_buf(p, close, out, cap);
			if (out[0])
				return 0;
		}
	}
	return -1;
}

/* ---- epub_book lifecycle ---- */

void epub_init(struct epub_book *b)
{
	memset(b, 0, sizeof(*b));
	zip_init(&b->zip);
}

void epub_close(struct epub_book *b)
{
	free(b->chapters);
	b->chapters = NULL;
	b->nchapters = 0;
	b->total_uncomp = 0;
	b->title[0] = '\0';
	b->author[0] = '\0';
	zip_close(&b->zip);
}

struct mf_item {
	char id[40];
	char href[ZIP_MAX_NAME];
};

static void parse_ncx(struct epub_book *b, const char *ncx_path)
{
	int idx = zip_find(&b->zip, ncx_path);
	unsigned char *buf;
	size_t len = 0;
	char base_dir[ZIP_MAX_NAME];
	const char *slash, *p, *end;

	if (idx < 0 || b->zip.entries[idx].uncomp_size == 0 ||
	    b->zip.entries[idx].uncomp_size > 131072u)
		return;

	buf = (unsigned char *)malloc(b->zip.entries[idx].uncomp_size + 1u);
	if (!buf)
		return;
	if (zip_extract(&b->zip, idx, buf, b->zip.entries[idx].uncomp_size, &len) != 0) {
		free(buf);
		return;
	}
	buf[len] = '\0';

	slash = strrchr(ncx_path, '/');
	if (slash)
		copy_str(base_dir, sizeof(base_dir), ncx_path, (size_t)(slash - ncx_path + 1));
	else
		base_dir[0] = '\0';

	p = (const char *)buf;
	end = p + len;

	while (p < end) {
		const char *np = find_ci(p, end, "<navPoint");
		const char *np_end;
		char label[EPUB_LABEL_LEN];
		char src[ZIP_MAX_NAME];
		char full[ZIP_MAX_NAME];
		const char *ctag;

		if (!np)
			break;
		np_end = find_ci(np + 9, end, "</navPoint>");
		if (!np_end)
			np_end = end;
		p = np + 9;

		label[0] = '\0';
		src[0] = '\0';
		extract_xml_text(np, np_end, "text", label, sizeof(label));
		ctag = find_ci(np, np_end, "<content");
		if (ctag) {
			const char *cgt = (const char *)memchr(ctag, '>', (size_t)(np_end - ctag));
			if (cgt)
				get_attr(ctag, cgt, "src", src, sizeof(src));
		}
		if (label[0] && src[0]) {
			int i;
			join_path(full, sizeof(full), base_dir, src);
			for (i = 0; i < b->nchapters; i++) {
				if (strcmp(b->chapters[i].path, full) == 0 &&
				    !b->chapters[i].in_toc) {
					copy_str(b->chapters[i].label, EPUB_LABEL_LEN, label, strlen(label));
					b->chapters[i].in_toc = 1;
					break;
				}
			}
		}
	}

	free(buf);
}

int epub_open(struct epub_book *b, const struct book_io *io)
{
	int cidx, oidx;
	unsigned char *buf = NULL;
	size_t len = 0;
	char opf_path[ZIP_MAX_NAME];
	char opf_dir[ZIP_MAX_NAME];
	char ncx_id[40];
	char ncx_path[ZIP_MAX_NAME];
	struct mf_item *mf = NULL;
	int nmf = 0;
	const char *p, *end, *slash;

	epub_close(b);
	if (zip_open(&b->zip, io) != 0)
		return -1;

	/* 1. Read META-INF/container.xml */
	cidx = zip_find(&b->zip, "META-INF/container.xml");
	if (cidx < 0 || b->zip.entries[cidx].uncomp_size > 16384u)
		return -2;
	buf = (unsigned char *)malloc(b->zip.entries[cidx].uncomp_size + 1u);
	if (!buf)
		return -3;
	if (zip_extract(&b->zip, cidx, buf, b->zip.entries[cidx].uncomp_size, &len) != 0) {
		free(buf);
		return -4;
	}
	buf[len] = '\0';

	opf_path[0] = '\0';
	{
		const char *rf = (const char *)buf;
		const char *bend = (const char *)buf + len;
		while ((rf = find_ci(rf, bend, "<rootfile")) != NULL) {
			const char *gt = (const char *)memchr(rf, '>', (size_t)(bend - rf));
			if (!gt)
				break;
			if (rf + 9 < gt && (rf[9] == ' ' || rf[9] == '\t' || rf[9] == '\r' || rf[9] == '\n')) {
				if (get_attr(rf, gt, "full-path", opf_path, sizeof(opf_path)) > 0)
					break;
			}
			rf = gt + 1;
		}
	}
	free(buf);
	buf = NULL;
	if (!opf_path[0])
		return -5;

	slash = strrchr(opf_path, '/');
	if (slash)
		copy_str(opf_dir, sizeof(opf_dir), opf_path, (size_t)(slash - opf_path + 1));
	else
		opf_dir[0] = '\0';

	/* 2. Read OPF */
	oidx = zip_find(&b->zip, opf_path);
	if (oidx < 0 || b->zip.entries[oidx].uncomp_size > 131072u)
		return -6;
	buf = (unsigned char *)malloc(b->zip.entries[oidx].uncomp_size + 1u);
	if (!buf)
		return -7;
	if (zip_extract(&b->zip, oidx, buf, b->zip.entries[oidx].uncomp_size, &len) != 0) {
		free(buf);
		return -8;
	}
	buf[len] = '\0';
	p = (const char *)buf;
	end = p + len;

	/* Metadata */
	if (extract_xml_text(p, end, "title", b->title, sizeof(b->title)) != 0)
		copy_str(b->title, sizeof(b->title), "Untitled", 8);
	if (extract_xml_text(p, end, "creator", b->author, sizeof(b->author)) != 0)
		copy_str(b->author, sizeof(b->author), "Unknown", 7);

	/* Manifest items */
	mf = (struct mf_item *)malloc(sizeof(struct mf_item) * ZIP_MAX_ENTRIES);
	b->chapters = (struct epub_toc_item *)malloc(sizeof(struct epub_toc_item) * EPUB_MAX_CHAPTERS);
	if (!mf || !b->chapters) {
		free(mf);
		free(buf);
		epub_close(b);
		return -9;
	}

	ncx_id[0] = '\0';
	ncx_path[0] = '\0';

	while (p < end) {
		const char *lt = (const char *)memchr(p, '<', (size_t)(end - p));
		const char *gt;
		if (!lt)
			break;
		gt = (const char *)memchr(lt + 1, '>', (size_t)(end - (lt + 1)));
		if (!gt)
			break;
		p = gt + 1;

		if (lt + 5 < gt && ascii_strncasecmp(lt + 1, "item ", 5) == 0 && nmf < ZIP_MAX_ENTRIES) {
			char id[40], href[ZIP_MAX_NAME], mtype[48];
			id[0] = href[0] = mtype[0] = '\0';
			get_attr(lt, gt, "id", id, sizeof(id));
			get_attr(lt, gt, "href", href, sizeof(href));
			get_attr(lt, gt, "media-type", mtype, sizeof(mtype));
			if (id[0] && href[0]) {
				copy_str(mf[nmf].id, sizeof(mf[nmf].id), id, strlen(id));
				join_path(mf[nmf].href, sizeof(mf[nmf].href), opf_dir, href);
				if (strstr(mtype, "ncx") && !ncx_path[0])
					copy_str(ncx_path, sizeof(ncx_path), mf[nmf].href, strlen(mf[nmf].href));
				nmf++;
			}
		} else if (lt + 6 < gt && ascii_strncasecmp(lt + 1, "spine", 5) == 0) {
			get_attr(lt, gt, "toc", ncx_id, sizeof(ncx_id));
		} else if (lt + 8 < gt && ascii_strncasecmp(lt + 1, "itemref ", 8) == 0 &&
			   b->nchapters < EPUB_MAX_CHAPTERS) {
			char idref[40];
			idref[0] = '\0';
			if (get_attr(lt, gt, "idref", idref, sizeof(idref)) > 0) {
				int i;
				for (i = 0; i < nmf; i++) {
					if (strcmp(mf[i].id, idref) == 0) {
						int zidx = zip_find(&b->zip, mf[i].href);
						if (zidx >= 0) {
							struct epub_toc_item *ci = &b->chapters[b->nchapters++];
							copy_str(ci->path, sizeof(ci->path), mf[i].href, strlen(mf[i].href));
							ci->label[0] = '\0';
							ci->uncomp_size = b->zip.entries[zidx].uncomp_size;
							ci->in_toc = 0;
							ci->disp_num = 0;
							b->total_uncomp += ci->uncomp_size;
						}
						break;
					}
				}
			}
		}
	}

	if (ncx_id[0] && !ncx_path[0]) {
		int i;
		for (i = 0; i < nmf; i++) {
			if (strcmp(mf[i].id, ncx_id) == 0) {
				copy_str(ncx_path, sizeof(ncx_path), mf[i].href, strlen(mf[i].href));
				break;
			}
		}
	}

	free(mf);
	free(buf);

	if (b->nchapters == 0) {
		epub_close(b);
		return -10;
	}

	/* 3. Parse TOC labels from NCX if present */
	if (ncx_path[0])
		parse_ncx(b, ncx_path);

	/* Count real TOC entries; if none matched, treat every spine item as a TOC entry */
	{
		int i, ntoc = 0;
		for (i = 0; i < b->nchapters; i++)
			if (b->chapters[i].in_toc) ntoc++;

		if (ntoc == 0) {
			for (i = 0; i < b->nchapters; i++) {
				char num[16], rev[12];
				int v = i + 1, k = 0, j;
				b->chapters[i].in_toc = 1;
				memcpy(b->chapters[i].label, "Part ", 5);
				while (v > 0 && k < 10) { rev[k++] = (char)('0' + (v % 10)); v /= 10; }
				for (j = 0; j < k; j++) num[j] = rev[k - 1 - j];
				num[k] = '\0';
				memcpy(b->chapters[i].label + 5, num, (size_t)k + 1);
			}
		} else {
			/* Continuation chunks (in_toc == 0) inherit the preceding real chapter's label */
			const char *prev_label = b->title[0] ? b->title : "Start";
			for (i = 0; i < b->nchapters; i++) {
				if (b->chapters[i].in_toc && b->chapters[i].label[0]) {
					prev_label = b->chapters[i].label;
				} else if (!b->chapters[i].in_toc) {
					copy_str(b->chapters[i].label, EPUB_LABEL_LEN, prev_label, strlen(prev_label));
				}
			}
		}

		/* Assign 1-based display chapter numbers */
		b->ntoc = 0;
		for (i = 0; i < b->nchapters; i++) {
			if (b->chapters[i].in_toc)
				b->ntoc++;
			b->chapters[i].disp_num = (uint16_t)(b->ntoc ? b->ntoc : 1);
		}
	}

	return 0;
}

/* ---- Chapter XHTML parsing ---- */

void epub_chapter_init(struct epub_chapter *ch)
{
	memset(ch, 0, sizeof(*ch));
}

void epub_chapter_free(struct epub_chapter *ch)
{
	free(ch->text);
	free(ch->style);
	ch->text = NULL;
	ch->style = NULL;
	ch->len = 0;
	ch->cap = 0;
}

static int ch_ensure(struct epub_chapter *ch, uint32_t extra)
{
	if (ch->len + extra <= ch->cap)
		return 0;
	{
		uint32_t ncap = ch->cap ? ch->cap : 8192u;
		char *nt;
		unsigned char *ns;

		while (ncap < ch->len + extra)
			ncap += 8192u;
		nt = (char *)realloc(ch->text, ncap);
		if (!nt)
			return -1;
		ch->text = nt;
		ns = (unsigned char *)realloc(ch->style, ncap);
		if (!ns)
			return -1;
		ch->style = ns;
		ch->cap = ncap;
	}
	return 0;
}

static void ch_push(struct epub_chapter *ch, char c, unsigned char sty)
{
	if (ch_ensure(ch, 2) != 0)
		return;
	ch->text[ch->len] = c;
	ch->style[ch->len] = sty;
	ch->len++;
}

static void ch_end_para(struct epub_chapter *ch)
{
	/* Trim trailing spaces */
	while (ch->len > 0 && ch->text[ch->len - 1] == ' ')
		ch->len--;
	if (ch->len > 0 && ch->text[ch->len - 1] != CH_PARA && ch->text[ch->len - 1] != CH_HR)
		ch_push(ch, CH_PARA, 0);
}

int epub_load_chapter(const struct epub_book *b, int idx, struct epub_chapter *ch)
{
	int zidx;
	uint32_t raw_sz;
	unsigned char *raw;
	size_t got_len = 0;
	const char *p, *end;
	int skip_depth = 0;
	int bold = 0, italic = 0, heading = 0, quote = 0;
	int saw_body = 0, in_body = 0;

	if (!b || idx < 0 || idx >= b->nchapters)
		return -1;

	zidx = zip_find(&b->zip, b->chapters[idx].path);
	if (zidx < 0)
		return -2;

	raw_sz = b->zip.entries[zidx].uncomp_size;
	if (raw_sz == 0 || raw_sz > 131072u)
		return -3;

	raw = (unsigned char *)malloc(raw_sz + 1u);
	if (!raw)
		return -4;
	if (zip_extract(&b->zip, zidx, raw, raw_sz, &got_len) != 0) {
		free(raw);
		return -5;
	}
	raw[got_len] = '\0';

	ch->len = 0;
	if (ch_ensure(ch, (uint32_t)(got_len < 4096 ? 4096 : got_len)) != 0) {
		free(raw);
		return -6;
	}

	p = (const char *)raw;
	end = p + got_len;

	while (p < end) {
		if (*p == '<') {
			const char *gt = (const char *)memchr(p + 1, '>', (size_t)(end - (p + 1)));
			int closing = 0;
			const char *tstart, *tend;
			char tname[16];
			size_t tlen;

			if (!gt)
				break;
			tstart = p + 1;
			if (tstart < gt && (*tstart == '?' || *tstart == '!')) {
				p = gt + 1;
				continue;
			}
			if (tstart < gt && *tstart == '/') {
				closing = 1;
				tstart++;
			}
			tend = tstart;
			while (tend < gt && *tend != ' ' && *tend != '\t' &&
			       *tend != '\r' && *tend != '\n' && *tend != '/')
				tend++;
			tlen = (size_t)(tend - tstart);
			if (tlen >= sizeof(tname))
				tlen = sizeof(tname) - 1;
			{
				size_t i;
				for (i = 0; i < tlen; i++) {
					char c = tstart[i];
					if (c >= 'A' && c <= 'Z') c += 32;
					tname[i] = c;
				}
				tname[tlen] = '\0';
			}

			if (strcmp(tname, "body") == 0) {
				saw_body = 1;
				in_body = !closing;
			} else if (strcmp(tname, "head") == 0 || strcmp(tname, "style") == 0 ||
				   strcmp(tname, "script") == 0 || strcmp(tname, "svg") == 0) {
				if (!closing && gt[-1] != '/')
					skip_depth++;
				else if (closing && skip_depth > 0)
					skip_depth--;
			} else if (skip_depth == 0) {
				if (strcmp(tname, "b") == 0 || strcmp(tname, "strong") == 0) {
					if (!closing) bold++;
					else if (bold > 0) bold--;
				} else if (strcmp(tname, "i") == 0 || strcmp(tname, "em") == 0 ||
					   strcmp(tname, "cite") == 0) {
					if (!closing) italic++;
					else if (italic > 0) italic--;
				} else if (tlen == 2 && tname[0] == 'h' && tname[1] >= '1' && tname[1] <= '6') {
					ch_end_para(ch);
					if (!closing) heading++;
					else if (heading > 0) heading--;
				} else if (strcmp(tname, "blockquote") == 0) {
					ch_end_para(ch);
					if (!closing) quote++;
					else if (quote > 0) quote--;
				} else if (strcmp(tname, "p") == 0 || strcmp(tname, "div") == 0 ||
					   strcmp(tname, "li") == 0 || strcmp(tname, "tr") == 0) {
					ch_end_para(ch);
					if (!closing && strcmp(tname, "li") == 0) {
						unsigned char sty = (unsigned char)((quote ? STY_QUOTE : 0));
						ch_push(ch, '*', sty);
						ch_push(ch, ' ', sty);
					}
				} else if (strcmp(tname, "br") == 0) {
					if (ch->len > 0 && ch->text[ch->len - 1] != CH_PARA &&
					    ch->text[ch->len - 1] != CH_BR && ch->text[ch->len - 1] != CH_HR)
						ch_push(ch, CH_BR, 0);
				} else if (strcmp(tname, "hr") == 0) {
					ch_end_para(ch);
					ch_push(ch, CH_HR, 0);
				}
			}

			p = gt + 1;
			continue;
		}

		if (skip_depth > 0 || (saw_body && !in_body)) {
			p++;
			continue;
		}

		{
			unsigned char sty = 0;
			unsigned char c = (unsigned char)*p++;
			char tmp[8];
			int k = 0, i;

			if (bold) sty |= STY_BOLD;
			if (italic) sty |= STY_ITALIC;
			if (heading) sty |= STY_HEADING | STY_BOLD;
			if (quote) sty |= STY_QUOTE;

			if (c == '&') {
				k = decode_entity(&p, end, tmp);
			} else if (c >= 0x80) {
				uint32_t cp = 0;
				if ((c & 0xE0) == 0xC0 && p < end) {
					cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)*p++ & 0x3F);
				} else if ((c & 0xF0) == 0xE0 && p + 1 < end) {
					cp = ((uint32_t)(c & 0x0F) << 12) |
					     (((uint32_t)(unsigned char)p[0] & 0x3F) << 6) |
					     ((unsigned char)p[1] & 0x3F);
					p += 2;
				} else if ((c & 0xF8) == 0xF0 && p + 2 < end) {
					cp = ((uint32_t)(c & 0x07) << 18) |
					     (((uint32_t)(unsigned char)p[0] & 0x3F) << 12) |
					     (((uint32_t)(unsigned char)p[1] & 0x3F) << 6) |
					     ((unsigned char)p[2] & 0x3F);
					p += 3;
				}
				k = codepoint_to_ascii(cp, tmp);
			} else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
				tmp[0] = ' ';
				k = 1;
			} else if (c >= 32 && c < 127) {
				tmp[0] = (char)c;
				k = 1;
			}

			for (i = 0; i < k; i++) {
				char outc = tmp[i];
				if (outc == ' ') {
					/* Collapse consecutive spaces and strip leading spaces after breaks */
					if (ch->len == 0)
						continue;
					{
						char prev = ch->text[ch->len - 1];
						if (prev == ' ' || prev == CH_PARA || prev == CH_BR || prev == CH_HR)
							continue;
					}
				}
				ch_push(ch, outc, sty);
			}
		}
	}

	while (ch->len > 0 && (ch->text[ch->len - 1] == ' ' || ch->text[ch->len - 1] == CH_PARA))
		ch->len--;
	if (ch_ensure(ch, 1) == 0) {
		ch->text[ch->len] = '\0';
		ch->style[ch->len] = 0;
	}

	free(raw);
	return 0;
}
