/*
 * NugBook: an EPUB ebook reader for Nugget Linux (nugdesk).
 *
 * - Starts on a Library (main page) listing all .epub books from /root/books,
 *   /root, HFS (@0:Books), /tmp, and recent bookmarks, showing saved progress.
 * - Double-click a book to resume where you left off; closing a book returns
 *   to the Library.
 * - Classic Mac mouse interaction in the reading view: I-beam cursor, click
 *   and drag (or double-click word) to select text, Edit > Copy (Cmd-C) to
 *   /tmp/.clipboard, persistent Highlights (Cmd-H), and Bookmarks (Cmd-B /
 *   Cmd-L). Page turning is via keyboard, scrollbar, or Go menu.
 */
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

#define MACPLUSFB_PAGE _IOW('F', 0x90, int)
#define MACPLUSFB_ALT  _IOR('F', 0x92, unsigned long)
#define FS_W           512
#define FS_H           342
#define FS_STRIDE_W    32 /* 512 / 16 words per row */

#include "nugapp.h"
#include "font6x10.h"
#include "font6x13.h"
#include "font7x14.h"
#include "font8x16.h"

#include "bookio.h"
#include "epub.h"
#include "epubtrim.h"
#include "layout.h"

/* ---- Fonts ---- */

struct font_info {
	const unsigned char *bits;
	int w, h;
	const char *label;
};

static const struct font_info fonts[4] = {
	{ font6x10, 6, 10, "Small (6 x 10)" },
	{ font6x13, 6, 13, "Medium (6 x 13)" },
	{ font7x14, 7, 14, "Large (7 x 14)" },
	{ font8x16, 8, 16, "Larger (8 x 16)" },
};

static int cur_font = 1; /* Medium 6x13 default */
static int dark_mode = 0;
static int pref_fullscreen = 0;
static int in_fullscreen = 0;
static int standalone = 0;
static int fbfd = -1;
static unsigned short *fs_fb = NULL;

/* ---- Menu IDs ---- */

enum {
	M_OPEN = 1,
	M_LIBRARY,
	M_REMOVE_LIB,
	M_INFO,
	M_NEXT_PG,
	M_PREV_PG,
	M_NEXT_CH,
	M_PREV_CH,
	M_TOC,
	M_BEGIN,
	M_ADD_BM,
	M_HIGHLIGHT,
	M_UNHIGHLIGHT,
	M_NOTES,
	M_FONT0,
	M_FONT1,
	M_FONT2,
	M_FONT3,
	M_DARK,
	M_FULLSCREEN,
};

/* ---- String / number helpers (no stdio) ---- */

static char *scat(char *dst, const char *src)
{
	while (*dst) dst++;
	while ((*dst++ = *src++) != 0)
		;
	return dst - 1;
}

static void fmt_uint(char *out, unsigned long v)
{
	char tmp[16];
	int n = 0, i;

	if (v == 0) {
		out[0] = '0';
		out[1] = '\0';
		return;
	}
	while (v > 0 && n < 15) {
		tmp[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	for (i = 0; i < n; i++)
		out[i] = tmp[n - 1 - i];
	out[n] = '\0';
}

static unsigned long parse_ulong(const char *s, const char **endp)
{
	unsigned long v = 0;

	while (*s == ' ' || *s == '\t') s++;
	while (*s >= '0' && *s <= '9') {
		v = v * 10u + (unsigned long)(*s - '0');
		s++;
	}
	if (endp)
		*endp = s;
	return v;
}

static int strcasecmp_ascii(const char *a, const char *b)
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

static int ends_with_ci(const char *s, const char *suf)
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

static int is_word_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '\'' || c == '-';
}

static void make_display_name(char *out, size_t cap, const char *loc)
{
	const char *base = loc;
	const char *p;
	size_t len;

	for (p = loc; *p; p++) {
		if (*p == '/' || *p == ':')
			base = p + 1;
	}
	len = strlen(base);
	if (len > 5 && ends_with_ci(base, ".epub"))
		len -= 5;
	if (len >= cap)
		len = cap - 1;
	memcpy(out, base, len);
	out[len] = '\0';
	if (len > 4 && ends_with_ci(out, "_opt")) {
		len -= 4;
		out[len] = '\0';
	}
	for (len = 0; out[len]; len++) {
		if (out[len] == '_')
			out[len] = ' ';
	}
}

/* ---- View & reader state ---- */

enum { VIEW_LIBRARY, VIEW_READ };
static int view_mode = VIEW_LIBRARY;

static struct book_io bio;
static struct epub_book book;
static struct epub_chapter chap;
static struct chapter_layout lay;

static int book_loaded = 0;
static char book_loc[160];
static int cur_ch = 0;
static int top_line = 0;
static char status_err[64];

/* Text selection in VIEW_READ (chapter byte offsets; sel_a == sel_b => none) */
static int sel_active = 0;
static int sel_dragging = 0;
static uint32_t sel_anchor = 0;
static uint32_t sel_prev = 0;
static uint32_t sel_a = 0, sel_b = 0;

/* Main window geometry */
#define SB_W       15
#define STATUS_H   18
#define LIB_HDR_H  28
#define LIB_ROW_H  16
#define MX         8
#define MY         6
#define LINE_GAP   3
#define BACK_BTN_W 66

static int lib_win = -1;
static int win = -1; /* book reading window (-1 when no book open) */
static int bwin = -1; /* "Please Wait" busy indicator window */
static int lib_ww = 460, lib_wh = 280;
static int ww = 460, wh = 290;
static int norm_ww = 460, norm_wh = 290; /* last non-maximized book window size */
static int cols = 60, rows = 15;

/* Offscreen 1-bit page bitmap (allocated on heap) */
static unsigned short *page_bm = NULL;
static int page_bm_bytes = 0;

/* Scrollbar drag state */
static int sb_dragging = 0;

/* ---- Persistent reading progress, bookmarks & highlights ---- */

#define MAX_BMARKS     24
#define MAX_NOTES      64
#define CFG_DIR_ROOT   "/root/.config"
#define CFG_DIR_APP    "/root/.config/nugbook"
#define CFG_PREFS      "/root/.config/nugbook/prefs"
#define CFG_LIBRARY    "/root/.config/nugbook/library"
#define CFG_NOTES      "/root/.config/nugbook/notes"
#define LEGACY_PREFS   "/root/.nugbook"
#define PREFS_TMP      "/tmp/.nugbook-prefs"
#define PREFS_HFS      "@0:NugPrefs:NugBook"
#define CLIP_PATH      "/tmp/.clipboard"

struct bmark {
	char loc[160];
	char title[64];
	int ch;
	int pct;
	uint32_t off;
};

struct note_entry {
	char loc[160];
	int ch;
	uint32_t off;
	uint32_t end_off; /* > off => highlight; == off => bookmark */
	char snippet[40];
};

static struct bmark *bmarks = NULL;
static int nbmarks = 0;

static struct note_entry *notes = NULL;
static int nnotes = 0;

/* Library list (explicitly added books from /root/.config/nugbook/library) */
#define MAX_LIB    64
struct lib_item {
	char loc[160];
	char name[64];
	uint32_t size;
	dev_t dev;
	ino_t ino;
	char has_stat;
	char source; /* 'h' Home, 'p' HFS, 'r' RAM */
};
static struct lib_item *lib_items = NULL;
static int nlib = 0;
static int lib_sel = -1;
static int lib_top = 0;

static void bmark_remove_loc(const char *loc)
{
	int i;

	if (!bmarks || !loc)
		return;
	for (i = 0; i < nbmarks; ) {
		if (strcasecmp_ascii(bmarks[i].loc, loc) == 0) {
			if (i + 1 < nbmarks)
				memmove(&bmarks[i], &bmarks[i + 1], sizeof(struct bmark) * (size_t)(nbmarks - i - 1));
			nbmarks--;
		} else {
			i++;
		}
	}
}

static int home_mounted(void)
{
	struct stat sr, sh;

	return stat("/", &sr) == 0 && stat("/root", &sh) == 0 &&
	       sr.st_dev != sh.st_dev && access("/root", W_OK) == 0;
}

static int use_linux_cfg(void)
{
	return home_mounted() || (standalone && access("/root", W_OK) == 0);
}

static int calc_book_pct(void)
{
	uint32_t done = 0;
	int i, pct;

	if (!book_loaded || !book.total_uncomp)
		return 0;
	for (i = 0; i < cur_ch; i++)
		done += book.chapters[i].uncomp_size;
	if (lay.nlines > 0) {
		int vis = top_line + rows;
		if (vis > lay.nlines) vis = lay.nlines;
		done += (uint32_t)(((unsigned long)vis * book.chapters[cur_ch].uncomp_size) /
				   (unsigned long)lay.nlines);
	}
	pct = (int)(((unsigned long)done * 100u) / book.total_uncomp);
	if (pct > 100) pct = 100;
	return pct;
}

static void bmark_record(const char *loc, const char *title, int ch, uint32_t off, int pct)
{
	int i;

	if (!loc || !loc[0])
		return;
	if (!bmarks) {
		bmarks = (struct bmark *)calloc(MAX_BMARKS, sizeof(struct bmark));
		if (!bmarks)
			return;
	}
	for (i = 0; i < nbmarks; i++) {
		if (strcasecmp_ascii(bmarks[i].loc, loc) == 0) {
			struct bmark cur = bmarks[i];
			strncpy(cur.loc, loc, sizeof(cur.loc) - 1);
			cur.loc[sizeof(cur.loc) - 1] = '\0';
			cur.ch = ch;
			cur.off = off;
			cur.pct = pct;
			if (title && title[0]) {
				strncpy(cur.title, title, sizeof(cur.title) - 1);
				cur.title[sizeof(cur.title) - 1] = '\0';
			}
			memmove(&bmarks[1], &bmarks[0], sizeof(struct bmark) * (size_t)i);
			bmarks[0] = cur;
			return;
		}
	}
	if (nbmarks < MAX_BMARKS)
		nbmarks++;
	if (nbmarks > 1)
		memmove(&bmarks[1], &bmarks[0], sizeof(struct bmark) * (size_t)(nbmarks - 1));
	memset(&bmarks[0], 0, sizeof(bmarks[0]));
	strncpy(bmarks[0].loc, loc, sizeof(bmarks[0].loc) - 1);
	if (title && title[0])
		strncpy(bmarks[0].title, title, sizeof(bmarks[0].title) - 1);
	bmarks[0].ch = ch;
	bmarks[0].off = off;
	bmarks[0].pct = pct;
}

static const struct bmark *bmark_lookup(const char *loc)
{
	int i;

	if (!bmarks || !loc || !loc[0])
		return NULL;
	for (i = 0; i < nbmarks; i++) {
		if (strcasecmp_ascii(bmarks[i].loc, loc) == 0)
			return &bmarks[i];
	}
	return NULL;
}

static void note_add(const char *loc, int ch, uint32_t off, uint32_t end_off, const char *snip)
{
	if (!notes) {
		notes = (struct note_entry *)calloc(MAX_NOTES, sizeof(struct note_entry));
		if (!notes)
			return;
	}
	if (nnotes >= MAX_NOTES)
		return;
	memset(&notes[nnotes], 0, sizeof(notes[nnotes]));
	strncpy(notes[nnotes].loc, loc, sizeof(notes[0].loc) - 1);
	notes[nnotes].ch = ch;
	notes[nnotes].off = off;
	notes[nnotes].end_off = end_off;
	strncpy(notes[nnotes].snippet, snip, sizeof(notes[0].snippet) - 1);
	nnotes++;
}

static void note_delete_idx(int idx)
{
	if (!notes || idx < 0 || idx >= nnotes)
		return;
	if (idx + 1 < nnotes)
		memmove(&notes[idx], &notes[idx + 1], sizeof(struct note_entry) * (size_t)(nnotes - idx - 1));
	nnotes--;
}

static void sanitize_snippet(char *dst, size_t cap, const char *src, uint32_t len)
{
	size_t n = 0;
	uint32_t i;

	for (i = 0; i < len && n + 1 < cap; i++) {
		char c = src[i];
		if (c == CH_PARA || c == CH_BR || c == CH_HR || c == '\t')
			c = ' ';
		if (c == ' ' && (n == 0 || dst[n - 1] == ' '))
			continue;
		if (c >= 32 && c < 127)
			dst[n++] = c;
	}
	while (n > 0 && dst[n - 1] == ' ')
		n--;
	dst[n] = '\0';
}

static int has_selection(void)
{
	return view_mode == VIEW_READ && book_loaded && sel_active && sel_a < sel_b;
}

static int offset_is_highlighted(int ch_idx, uint32_t off)
{
	int i;

	if (!notes)
		return 0;
	for (i = 0; i < nnotes; i++) {
		if (notes[i].end_off > notes[i].off &&
		    notes[i].ch == ch_idx &&
		    off >= notes[i].off && off < notes[i].end_off &&
		    strcasecmp_ascii(notes[i].loc, book_loc) == 0)
			return 1;
	}
	return 0;
}

static int find_overlapping_highlight(int ch_idx, uint32_t a, uint32_t b)
{
	int i;

	if (!notes)
		return -1;
	for (i = 0; i < nnotes; i++) {
		if (notes[i].end_off > notes[i].off &&
		    notes[i].ch == ch_idx &&
		    strcasecmp_ascii(notes[i].loc, book_loc) == 0) {
			if (b > a) {
				if (notes[i].off < b && notes[i].end_off > a)
					return i;
			} else {
				if (a >= notes[i].off && a < notes[i].end_off)
					return i;
			}
		}
	}
	return -1;
}

/* ---- Prefs load / save ---- */

static void prefs_parse(const char *buf, long n)
{
	const char *p = buf, *end = buf + n;

	while (p < end) {
		const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
		const char *lend = nl ? nl : end;

		if (lend - p > 5 && memcmp(p, "font=", 5) == 0) {
			int f = (int)parse_ulong(p + 5, NULL);
			if (f >= 0 && f < 4) cur_font = f;
		} else if (lend - p > 5 && memcmp(p, "dark=", 5) == 0) {
			dark_mode = parse_ulong(p + 5, NULL) ? 1 : 0;
		} else if (lend - p > 11 && memcmp(p, "fullscreen=", 11) == 0) {
			pref_fullscreen = parse_ulong(p + 11, NULL) ? 1 : 0;
		} else if (lend - p > 3 && memcmp(p, "bm=", 3) == 0) {
			/* bm=ch\toff\tpct\tloc\ttitle */
			const char *q = p + 3;
			int ch = (int)parse_ulong(q, &q);
			uint32_t off = 0;
			int pct = 0;
			char loc[160], ttl[64];
			loc[0] = ttl[0] = '\0';
			if (q < lend && *q == '\t') { q++; off = (uint32_t)parse_ulong(q, &q); }
			if (q < lend && *q == '\t') { q++; pct = (int)parse_ulong(q, &q); }
			if (q < lend && *q == '\t') {
				const char *t2;
				size_t l;
				q++;
				t2 = (const char *)memchr(q, '\t', (size_t)(lend - q));
				l = (size_t)((t2 ? t2 : lend) - q);
				if (l >= sizeof(loc)) l = sizeof(loc) - 1;
				memcpy(loc, q, l);
				loc[l] = '\0';
				if (t2) {
					size_t tl = (size_t)(lend - (t2 + 1));
					if (tl >= sizeof(ttl)) tl = sizeof(ttl) - 1;
					memcpy(ttl, t2 + 1, tl);
					ttl[tl] = '\0';
				}
				if (!bmarks)
					bmarks = (struct bmark *)calloc(MAX_BMARKS, sizeof(struct bmark));
				if (bmarks && nbmarks < MAX_BMARKS && loc[0]) {
					strncpy(bmarks[nbmarks].loc, loc, sizeof(bmarks[0].loc) - 1);
					strncpy(bmarks[nbmarks].title, ttl, sizeof(bmarks[0].title) - 1);
					bmarks[nbmarks].ch = ch;
					bmarks[nbmarks].off = off;
					bmarks[nbmarks].pct = pct;
					nbmarks++;
				}
			}
		} else if (lend - p > 5 && memcmp(p, "note=", 5) == 0) {
			/* note=ch\toff\tend_off\tloc\tsnippet */
			const char *q = p + 5;
			int ch = (int)parse_ulong(q, &q);
			uint32_t off = 0, eoff = 0;
			char loc[160], snip[40];
			loc[0] = snip[0] = '\0';
			if (q < lend && *q == '\t') { q++; off = (uint32_t)parse_ulong(q, &q); }
			if (q < lend && *q == '\t') { q++; eoff = (uint32_t)parse_ulong(q, &q); }
			if (q < lend && *q == '\t') {
				const char *t2;
				size_t l;
				q++;
				t2 = (const char *)memchr(q, '\t', (size_t)(lend - q));
				l = (size_t)((t2 ? t2 : lend) - q);
				if (l >= sizeof(loc)) l = sizeof(loc) - 1;
				memcpy(loc, q, l);
				loc[l] = '\0';
				if (t2) {
					size_t sl = (size_t)(lend - (t2 + 1));
					if (sl >= sizeof(snip)) sl = sizeof(snip) - 1;
					memcpy(snip, t2 + 1, sl);
					snip[sl] = '\0';
				}
				if (loc[0])
					note_add(loc, ch, off, eoff, snip);
			}
		}
		p = nl ? nl + 1 : end;
	}
}

static void load_cfg_file(const char *path)
{
	int fd = open(path, O_RDONLY);
	char *buf;
	long n;

	if (fd < 0)
		return;
	buf = (char *)malloc(8192);
	if (buf) {
		n = read(fd, buf, 8191);
		if (n > 0) {
			buf[n] = '\0';
			prefs_parse(buf, n);
		}
		free(buf);
	}
	close(fd);
}

static void write_cfg_file(const char *path, const char *data, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, data, len);
		close(fd);
	}
}

static void prefs_load(void)
{
	if (use_linux_cfg()) {
		if (access(CFG_PREFS, F_OK) == 0 || access(CFG_LIBRARY, F_OK) == 0 ||
		    access(CFG_NOTES, F_OK) == 0) {
			load_cfg_file(CFG_PREFS);
			load_cfg_file(CFG_LIBRARY);
			load_cfg_file(CFG_NOTES);
			return;
		}
		if (access(LEGACY_PREFS, F_OK) == 0) {
			load_cfg_file(LEGACY_PREFS);
			return;
		}
	}
	if (standalone)
		return;
	if (nug_disk("c\t" PREFS_HFS "\t" PREFS_TMP, NULL, NULL) == 0) {
		load_cfg_file(PREFS_TMP);
		unlink(PREFS_TMP);
	}
}

static void prefs_save(void)
{
	char *buf, *p;
	char num[16];
	int i;
	int use_home = use_linux_cfg();

	if (book_loaded)
		bmark_record(book_loc, book.title, cur_ch,
			     layout_offset_for_line(&lay, top_line), calc_book_pct());

	if (!use_home && standalone)
		return;

	buf = (char *)malloc(8192);
	if (!buf)
		return;

	if (use_home) {
		mkdir(CFG_DIR_ROOT, 0755);
		mkdir(CFG_DIR_APP, 0755);

		/* 1. prefs */
		buf[0] = '\0';
		p = buf;
		p = scat(p, "font="); fmt_uint(num, (unsigned long)cur_font); p = scat(p, num);
		p = scat(p, "\ndark="); p = scat(p, dark_mode ? "1\n" : "0\n");
		p = scat(p, "fullscreen="); p = scat(p, pref_fullscreen ? "1\n" : "0\n");
		write_cfg_file(CFG_PREFS, buf, (size_t)(p - buf));

		/* 2. library (explicitly added books + reading progress) */
		buf[0] = '\0';
		p = buf;
		for (i = 0; i < nbmarks && (p - buf) < 7900; i++) {
			p = scat(p, "bm=");
			fmt_uint(num, (unsigned long)bmarks[i].ch); p = scat(p, num); p = scat(p, "\t");
			fmt_uint(num, (unsigned long)bmarks[i].off); p = scat(p, num); p = scat(p, "\t");
			fmt_uint(num, (unsigned long)bmarks[i].pct); p = scat(p, num); p = scat(p, "\t");
			p = scat(p, bmarks[i].loc); p = scat(p, "\t");
			p = scat(p, bmarks[i].title); p = scat(p, "\n");
		}
		write_cfg_file(CFG_LIBRARY, buf, (size_t)(p - buf));

		/* 3. notes (bookmarks & highlights) */
		buf[0] = '\0';
		p = buf;
		for (i = 0; i < nnotes && (p - buf) < 7950; i++) {
			p = scat(p, "note=");
			fmt_uint(num, (unsigned long)notes[i].ch); p = scat(p, num); p = scat(p, "\t");
			fmt_uint(num, (unsigned long)notes[i].off); p = scat(p, num); p = scat(p, "\t");
			fmt_uint(num, (unsigned long)notes[i].end_off); p = scat(p, num); p = scat(p, "\t");
			p = scat(p, notes[i].loc); p = scat(p, "\t");
			p = scat(p, notes[i].snippet); p = scat(p, "\n");
		}
		write_cfg_file(CFG_NOTES, buf, (size_t)(p - buf));
		free(buf);
		return;
	}

	/* HFS fallback (@0:NugPrefs:NugBook) */
	buf[0] = '\0';
	p = buf;
	p = scat(p, "font="); fmt_uint(num, (unsigned long)cur_font); p = scat(p, num);
	p = scat(p, "\ndark="); p = scat(p, dark_mode ? "1\n" : "0\n");
	p = scat(p, "fullscreen="); p = scat(p, pref_fullscreen ? "1\n" : "0\n");
	for (i = 0; i < nbmarks && (p - buf) < 4000; i++) {
		p = scat(p, "bm=");
		fmt_uint(num, (unsigned long)bmarks[i].ch); p = scat(p, num); p = scat(p, "\t");
		fmt_uint(num, (unsigned long)bmarks[i].off); p = scat(p, num); p = scat(p, "\t");
		fmt_uint(num, (unsigned long)bmarks[i].pct); p = scat(p, num); p = scat(p, "\t");
		p = scat(p, bmarks[i].loc); p = scat(p, "\t");
		p = scat(p, bmarks[i].title); p = scat(p, "\n");
	}
	for (i = 0; i < nnotes && (p - buf) < 7900; i++) {
		p = scat(p, "note=");
		fmt_uint(num, (unsigned long)notes[i].ch); p = scat(p, num); p = scat(p, "\t");
		fmt_uint(num, (unsigned long)notes[i].off); p = scat(p, num); p = scat(p, "\t");
		fmt_uint(num, (unsigned long)notes[i].end_off); p = scat(p, num); p = scat(p, "\t");
		p = scat(p, notes[i].loc); p = scat(p, "\t");
		p = scat(p, notes[i].snippet); p = scat(p, "\n");
	}
	write_cfg_file(PREFS_TMP, buf, (size_t)(p - buf));
	nug_disk("k\t@0:NugPrefs", NULL, NULL);
	nug_disk("x\t" PREFS_HFS, NULL, NULL);
	nug_disk("c\t" PREFS_TMP "\t" PREFS_HFS, NULL, NULL);
	nug_disk("f\t@0", NULL, NULL);
	unlink(PREFS_TMP);
	free(buf);
}

/* ---- HFS disk helpers ---- */

static char disk_ans[260];
static char hfs_vol[32];

static void got_disk(const char *line, void *ctx)
{
	(void)ctx;
	strncpy(disk_ans, line, sizeof(disk_ans) - 1);
	disk_ans[sizeof(disk_ans) - 1] = '\0';
}

static int disk_ok(void)
{
	return disk_ans[0] && strncmp(disk_ans + 1, "\tok", 3) == 0;
}

static const char *get_hfs_vol(void)
{
	static int asked = 0;

	if (!asked) {
		asked = 1;
		disk_ans[0] = '\0';
		if (nug_disk(access("/dev/profile", F_OK) ? "n\t@0" : "m\t0", got_disk, NULL) == 0 && disk_ok()) {
			int i, k;
			for (i = 0, k = 0; disk_ans[i] && k < 2; i++)
				k += disk_ans[i] == '\t';
			for (k = 0; disk_ans[i] && disk_ans[i] != '\t' && k < 31; i++)
				hfs_vol[k++] = disk_ans[i];
			hfs_vol[k] = '\0';
		}
	}
	return hfs_vol;
}

static uint32_t ext_starts[BOOKIO_MAX_RUNS];
static uint32_t ext_counts[BOOKIO_MAX_RUNS];
static int ext_nruns;
static char ext_dev[48];
static uint32_t ext_fsize;

static void extent_k(const char *line, void *ctx)
{
	(void)ctx;
	if (line[0] == 'e' && line[1] == '\t' && ext_nruns < BOOKIO_MAX_RUNS) {
		const char *q = line + 2;
		ext_starts[ext_nruns] = (uint32_t)parse_ulong(q, &q);
		ext_counts[ext_nruns] = (*q == '\t') ? (uint32_t)parse_ulong(q + 1, NULL) : 0;
		ext_nruns++;
	} else if (strncmp(line, "p\tok\t", 5) == 0) {
		const char *p = line + 5;
		int i = 0;
		while (*p && *p != '\t' && i < (int)sizeof(ext_dev) - 1)
			ext_dev[i++] = *p++;
		ext_dev[i] = '\0';
		if (*p == '\t')
			ext_fsize = (uint32_t)parse_ulong(p + 1, NULL);
	}
}

static int open_book_io(const char *loc, uint32_t known_size)
{
	if (loc[0] == '/')
		return bookio_open_file(&bio, loc);
	if (standalone)
		return -1;

	{
		char req[200];
		ext_nruns = 0;
		ext_dev[0] = '\0';
		ext_fsize = known_size;
		req[0] = '\0';
		scat(scat(req, "p\t"), loc);
		nug_disk(req, extent_k, NULL);
		if (ext_dev[0] && ext_nruns > 0) {
			uint32_t sz = known_size ? known_size : ext_fsize;
			return bookio_open_extents(&bio, ext_dev, sz, ext_starts, ext_counts, ext_nruns);
		}
	}
	return -1;
}

/* ---- Explicit Library (only books added/imported by the user) ---- */

static void lib_add(const char *loc, uint32_t sz, char src)
{
	int i;
	const struct bmark *bm;
	struct stat st;
	int have_st = 0;

	if (!loc || !loc[0])
		return;
	if (!lib_items) {
		lib_items = (struct lib_item *)malloc(sizeof(struct lib_item) * MAX_LIB);
		if (!lib_items)
			return;
	}
	if (nlib >= MAX_LIB || strlen(loc) >= sizeof(lib_items[0].loc))
		return;
	if (loc[0] == '/' && stat(loc, &st) == 0)
		have_st = 1;
	for (i = 0; i < nlib; i++) {
		if (strcasecmp_ascii(lib_items[i].loc, loc) == 0)
			return;
		if (have_st && lib_items[i].has_stat &&
		    lib_items[i].dev == st.st_dev && lib_items[i].ino == st.st_ino)
			return;
	}
	memset(&lib_items[nlib], 0, sizeof(lib_items[0]));
	strcpy(lib_items[nlib].loc, loc);
	bm = bmark_lookup(loc);
	if (bm && bm->title[0])
		strncpy(lib_items[nlib].name, bm->title, sizeof(lib_items[0].name) - 1);
	else
		make_display_name(lib_items[nlib].name, sizeof(lib_items[0].name), loc);
	lib_items[nlib].size = sz;
	lib_items[nlib].source = src;
	if (have_st) {
		lib_items[nlib].dev = st.st_dev;
		lib_items[nlib].ino = st.st_ino;
		lib_items[nlib].has_stat = 1;
	}
	nlib++;
}

static void lib_refresh(void)
{
	int i;

	nlib = 0;
	lib_top = 0;

	for (i = 0; i < nbmarks; i++) {
		const char *l = bmarks[i].loc;
		if (l[0] == '/') {
			struct stat st;
			if (stat(l, &st) == 0 && S_ISREG(st.st_mode))
				lib_add(l, (uint32_t)st.st_size, strncmp(l, "/tmp/", 5) == 0 ? 'r' : 'h');
		} else if (!standalone) {
			lib_add(l, 0, 'p');
		}
	}

	if (nlib == 0)
		lib_sel = -1;
	else if (lib_sel < 0 || lib_sel >= nlib)
		lib_sel = 0;
}

static int lib_visible_rows(void)
{
	int r = (lib_wh - LIB_HDR_H - STATUS_H - 4) / LIB_ROW_H;
	return r < 1 ? 1 : r;
}

/* ---- Metrics, pointer areas, menus ---- */

static void update_pointer_areas(void)
{
	if (standalone || win < 0)
		return;
	if (view_mode == VIEW_READ && book_loaded) {
		short a[5];
		a[0] = (short)MX;
		a[1] = (short)MY;
		a[2] = (short)(ww - SB_W - MX);
		a[3] = (short)(wh - STATUS_H - MY);
		a[4] = NUG_PTR_IBEAM;
		nug_pointer_areas(win, a, 1);
	} else {
		nug_pointer_areas(win, NULL, 0);
	}
}

static void update_metrics(void)
{
	int fw = fonts[cur_font].w;
	int fh = fonts[cur_font].h + LINE_GAP;
	int vw, vh;

	if (in_fullscreen) {
		vw = FS_W - 20;
		vh = FS_H - 16 - 16; /* top 8px + bottom 8px + 16px footer */
	} else {
		vw = ww - SB_W - 2 * MX;
		vh = wh - STATUS_H - 2 * MY;
	}
	cols = vw / fw;
	if (cols < 12) cols = 12;
	rows = vh / fh;
	if (rows < 3) rows = 3;
}

static void rewrap_keep_pos(void)
{
	uint32_t off = book_loaded ? layout_offset_for_line(&lay, top_line) : 0;

	update_metrics();
	if (!book_loaded)
		return;
	layout_wrap(&lay, &chap, cols);
	top_line = layout_line_for_offset(&lay, off);
	if (top_line > lay.nlines - rows)
		top_line = lay.nlines - rows;
	if (top_line < 0)
		top_line = 0;
}

static void update_title(void)
{
	char t[100];

	if (!standalone && win >= 0 && book_loaded && book.title[0]) {
		t[0] = '\0';
		scat(scat(t, "NugBook: "), book.title);
		nug_title(win, t);
	}
}

static void update_menus(void)
{
	int reading = (view_mode == VIEW_READ && book_loaded);
	int sel = has_selection();
	int i;

	if (standalone)
		return;

	nug_item_enable(M_LIBRARY, reading);
	nug_item_enable(M_REMOVE_LIB, view_mode == VIEW_LIBRARY && lib_sel >= 0 && lib_sel < nlib);
	nug_item_enable(M_INFO, reading);
	nug_item_enable(NUG_MCOPY, sel);

	nug_item_enable(M_NEXT_PG, reading);
	nug_item_enable(M_PREV_PG, reading);
	nug_item_enable(M_NEXT_CH, reading && cur_ch + 1 < book.nchapters);
	nug_item_enable(M_PREV_CH, reading && cur_ch > 0);
	nug_item_enable(M_TOC, reading);
	nug_item_enable(M_BEGIN, reading);

	nug_item_enable(M_ADD_BM, reading);
	nug_item_enable(M_HIGHLIGHT, sel);
	nug_item_enable(M_UNHIGHLIGHT, reading && sel &&
			find_overlapping_highlight(cur_ch, sel_a, sel_b) >= 0);
	nug_item_enable(M_NOTES, reading);

	for (i = 0; i < 4; i++)
		nug_item_check(M_FONT0 + i, cur_font == i);
	nug_item_check(M_DARK, dark_mode);
	nug_item_enable(M_FULLSCREEN, reading);
	nug_item_check(M_FULLSCREEN, pref_fullscreen);
}

static void clear_selection(void)
{
	sel_active = 0;
	sel_dragging = 0;
	sel_a = sel_b = 0;
	update_menus();
}

static void draw_fullscreen_page(const char *flash_msg);
static void fs_busy_banner(const char *msg);
enum { SA_LIBRARY, SA_READ, SA_OPEN, SA_TOC, SA_NOTES, SA_INFO, SA_CONVERT };
static int sa_view = SA_LIBRARY;
static int sa_need_convert = 0;

static int bwin_w = 260;

static void busy_show(const char *what, const char *name)
{
	struct nug_event ev;
	char msg[84];
	int bw;

	if (in_fullscreen) {
		msg[0] = '\0';
		scat(msg, what);
		if (name && name[0]) {
			size_t cur = strlen(msg);
			size_t avail = sizeof(msg) - cur - 5;
			size_t nl = strlen(name);
			if (nl > avail) nl = avail;
			memcpy(msg + cur, name, nl);
			msg[cur + nl] = '\0';
		}
		scat(msg, "...");
		if (view_mode == VIEW_READ && book_loaded && (!standalone || sa_view == SA_READ))
			draw_fullscreen_page(msg);
		else
			fs_busy_banner(msg);
		return;
	}
	if (standalone || bwin >= 0)
		return;
	msg[0] = '\0';
	scat(msg, what);
	if (name && name[0]) {
		size_t cur = strlen(msg);
		size_t avail = sizeof(msg) - cur - 5;
		size_t nl = strlen(name);
		if (nl > avail) nl = avail;
		memcpy(msg + cur, name, nl);
		msg[cur + nl] = '\0';
	}
	scat(msg, "...");
	bw = nug_text_w(NUG_SYSTEM, msg, (int)strlen(msg)) + 48;
	if (bw < 240) bw = 240;
	if (bw > nug_screen_w - 24) bw = nug_screen_w - 24;
	bwin_w = bw;
	bwin = nug_window(bw, 44, 0, "Please Wait");
	if (bwin < 0)
		return;
	nug_fill(bwin, 0, 0, bw, 44, NUG_WHITE);
	nug_text(bwin, (bw - nug_text_w(NUG_SYSTEM, msg, (int)strlen(msg))) / 2,
		 (44 - nug_font_h(NUG_SYSTEM)) / 2,
		 NUG_SYSTEM, NUG_TEXT_BLACK, msg, (int)strlen(msg));
	nug_sync();
	while (nug_event(&ev, 2000) > 0 && !(ev.type == NUG_DONE && ev.x == 2))
		;
}

static void busy_update(const char *msg)
{
	struct nug_event ev;
	int bw = bwin_w;

	if (in_fullscreen) {
		if (view_mode == VIEW_READ && book_loaded && (!standalone || sa_view == SA_READ))
			draw_fullscreen_page(msg);
		else
			fs_busy_banner(msg);
		return;
	}
	if (standalone || bwin < 0)
		return;
	nug_fill(bwin, 0, 0, bw, 44, NUG_WHITE);
	nug_text(bwin, (bw - nug_text_w(NUG_SYSTEM, msg, (int)strlen(msg))) / 2,
		 (44 - nug_font_h(NUG_SYSTEM)) / 2,
		 NUG_SYSTEM, NUG_TEXT_BLACK, msg, (int)strlen(msg));
	nug_sync();
	while (nug_event(&ev, 1000) > 0 && !(ev.type == NUG_DONE && ev.x == 2))
		;
}

static void busy_end(void)
{
	if (bwin >= 0) {
		nug_close(bwin);
		bwin = -1;
	}
}

static int load_chapter_at(int ch_idx, uint32_t target_off)
{
	int own_busy = 0;

	if (!book_loaded || ch_idx < 0 || ch_idx >= book.nchapters)
		return -1;
	if (in_fullscreen || bwin < 0) {
		own_busy = 1;
		busy_show("Loading ", book.chapters[ch_idx].label);
	}
	if (epub_load_chapter(&book, ch_idx, &chap) != 0) {
		if (own_busy) busy_end();
		strcpy(status_err, "Could not decompress chapter");
		return -1;
	}
	status_err[0] = '\0';
	cur_ch = ch_idx;
	clear_selection();
	update_metrics();
	layout_wrap(&lay, &chap, cols);
	top_line = layout_line_for_offset(&lay, target_off);
	if (top_line > lay.nlines - rows)
		top_line = lay.nlines - rows;
	if (top_line < 0)
		top_line = 0;
	if (own_busy) busy_end();
	update_menus();
	return 0;
}

static void close_book_to_library(void)
{
	if (book_loaded) {
		bmark_record(book_loc, book.title, cur_ch,
			     layout_offset_for_line(&lay, top_line), calc_book_pct());
		prefs_save();
	}
	epub_close(&book);
	bookio_close(&bio);
	book_loaded = 0;
	clear_selection();
	if (win >= 0) {
		nug_close(win);
		win = -1;
	}
	view_mode = VIEW_LIBRARY;
	lib_refresh();
	update_menus();
}

static int find_next_toc_ch(int from);
static int find_prev_toc_ch(int from);

static int run_fullscreen_reading(void);
static void open_dlg(int kind);
static char conv_src_loc[160];
static char save_name[48];

static int open_book(const char *loc, uint32_t known_size)
{
	const struct bmark *bm;
	int saved_ch = 0;
	uint32_t saved_off = 0;
	char disp[48];

	if (book_loaded)
		bmark_record(book_loc, book.title, cur_ch,
			     layout_offset_for_line(&lay, top_line), calc_book_pct());

	bm = bmark_lookup(loc);
	if (bm && bm->title[0]) {
		strncpy(disp, bm->title, sizeof(disp) - 1);
		disp[sizeof(disp) - 1] = '\0';
	} else {
		make_display_name(disp, sizeof(disp), loc);
	}
	busy_show("Opening ", disp);

	epub_close(&book);
	bookio_close(&bio);
	book_loaded = 0;
	clear_selection();
	status_err[0] = '\0';

	if (open_book_io(loc, known_size) != 0) {
		busy_end();
		strcpy(status_err, "Cannot open file");
		view_mode = VIEW_LIBRARY;
		update_title();
		update_pointer_areas();
		update_menus();
		return -1;
	}
	if (epub_open(&book, &bio) != 0) {
		busy_end();
		bookio_close(&bio);
		strcpy(status_err, "Not a valid EPUB");
		view_mode = VIEW_LIBRARY;
		update_title();
		update_pointer_areas();
		update_menus();
		return -1;
	}

	/* Check if this EPUB needs optimization (images, fonts, CSS, huge chapters) */
	if (epub_needs_optimize(&book)) {
		size_t i;
		busy_end();
		strncpy(conv_src_loc, loc, sizeof(conv_src_loc) - 1);
		conv_src_loc[sizeof(conv_src_loc) - 1] = '\0';
		/* Suggest clean filename <name>_opt.epub */
		make_display_name(save_name, sizeof(save_name) - 10, loc);
		for (i = 0; save_name[i]; i++) {
			if (save_name[i] == ' ' || save_name[i] == '/' || save_name[i] == ':')
				save_name[i] = '_';
		}
		if (!save_name[0]) strcpy(save_name, "book");
		scat(save_name, "_opt.epub");
		if (standalone) {
			sa_need_convert = 1;
			return 0;
		}
		open_dlg(5); /* DLG_CONVERT */
		return 0;
	}

	strncpy(book_loc, loc, sizeof(book_loc) - 1);
	book_loc[sizeof(book_loc) - 1] = '\0';
	book_loaded = 1;
	view_mode = VIEW_READ;

	bm = bmark_lookup(book_loc);
	if (bm) {
		saved_ch = bm->ch;
		saved_off = bm->off;
		if (saved_ch < 0 || saved_ch >= book.nchapters) {
			saved_ch = 0;
			saved_off = 0;
		}
	}
	if (load_chapter_at(saved_ch, saved_off) != 0)
		load_chapter_at(0, 0);

	busy_end();

	if (standalone) {
		bmark_record(book_loc, book.title, cur_ch,
			     layout_offset_for_line(&lay, top_line), calc_book_pct());
		prefs_save();
		return 0;
	}

	if (pref_fullscreen) {
		update_menus();
		if (run_fullscreen_reading()) {
			prefs_save();
			if (win >= 0) nug_close(win);
			if (lib_win >= 0) nug_close(lib_win);
			_exit(0);
		}
		return 0;
	}

	if (win < 0) {
		ww = norm_ww;
		wh = norm_wh;
		win = nug_window(ww, wh, NUG_GROW | NUG_REDRAWS, "NugBook");
		if (win >= 0)
			nug_min_size(win, 240, 150);
	}

	bmark_record(book_loc, book.title, cur_ch,
		     layout_offset_for_line(&lay, top_line), calc_book_pct());
	update_title();
	update_pointer_areas();
	update_menus();
	return 0;
}

/* ---- Selection, Copy, Highlights, Bookmarks ---- */

static int line_start_col(const struct wrap_line *wl)
{
	if (wl->flags & LINE_QUOTE)
		return 2;
	if ((wl->flags & LINE_HEADING) && wl->len < (uint16_t)cols)
		return (cols - (int)wl->len) / 2;
	return 0;
}

/* Map window (x, y) to chapter byte offset. Returns 1 if inside valid text area. */
static int nugbook_row_bounds(int row, int *c_start, int *c_end, void *ctx)
{
	int li = top_line + row;
	const struct wrap_line *wl;

	(void)ctx;
	if (row < 0 || row >= rows || li < 0 || li >= lay.nlines)
		return 0;
	wl = &lay.lines[li];
	if (wl->flags & (LINE_BLANK | LINE_HR))
		return 0;
	*c_start = line_start_col(wl);
	*c_end = *c_start + (int)wl->len;
	return 1;
}

static void offset_to_rc(uint32_t off, int *r_out, int *c_out)
{
	int r;

	for (r = 0; r < rows; r++) {
		int li = top_line + r;
		const struct wrap_line *wl;
		int scol;

		if (li >= lay.nlines)
			break;
		wl = &lay.lines[li];
		if (wl->flags & (LINE_BLANK | LINE_HR))
			continue;
		scol = line_start_col(wl);
		if (off < wl->off) {
			*r_out = r;
			*c_out = scol;
			return;
		}
		if (off <= wl->off + wl->len) {
			*r_out = r;
			*c_out = scol + (int)(off - wl->off);
			return;
		}
	}
	*r_out = rows > 0 ? rows - 1 : 0;
	*c_out = cols;
}

static void hilite_offset_delta(uint32_t a, uint32_t b)
{
	int r0, c0, r1, c1;
	int fw = fonts[cur_font].w;
	int fh = fonts[cur_font].h;
	int step_y = fh + LINE_GAP;

	if (a == b || win < 0)
		return;
	offset_to_rc(a, &r0, &c0);
	offset_to_rc(b, &r1, &c1);
	nug_hilite_span(win, MX, MY, fw, fh, step_y, r0, c0, r1, c1, cols,
			nugbook_row_bounds, NULL);
}

static int xy_to_offset(int x, int y, uint32_t *off_out)
{
	int fw = fonts[cur_font].w;
	int step_y = fonts[cur_font].h + LINE_GAP;
	int row, li, col, scol;
	const struct wrap_line *wl;

	if (!book_loaded || lay.nlines == 0)
		return 0;
	row = (y - MY) / step_y;
	if (row < 0) row = 0;
	if (row >= rows) row = rows - 1;
	li = top_line + row;
	if (li >= lay.nlines)
		li = lay.nlines - 1;

	/* Skip blank/HR lines toward nearest text line */
	while (li < lay.nlines && (lay.lines[li].flags & (LINE_BLANK | LINE_HR)))
		li++;
	if (li >= lay.nlines) {
		li = top_line + row;
		if (li >= lay.nlines) li = lay.nlines - 1;
		while (li > 0 && (lay.lines[li].flags & (LINE_BLANK | LINE_HR)))
			li--;
	}
	wl = &lay.lines[li];
	if (wl->flags & (LINE_BLANK | LINE_HR))
		return 0;

	scol = line_start_col(wl);
	col = (x - MX) / fw - scol;
	if (col < 0) col = 0;
	if (col > (int)wl->len) col = (int)wl->len;
	*off_out = wl->off + (uint32_t)col;
	return 1;
}

static void select_word_at(uint32_t off)
{
	uint32_t a = off, b = off;

	if (!chap.text || chap.len == 0)
		return;
	if (a >= chap.len) a = chap.len - 1;
	if (!is_word_char(chap.text[a])) {
		sel_active = 0;
		sel_a = sel_b = 0;
		return;
	}
	while (a > 0 && is_word_char(chap.text[a - 1]))
		a--;
	b = a;
	while (b < chap.len && is_word_char(chap.text[b]))
		b++;
	sel_active = 1;
	sel_a = a;
	sel_b = b;
}

static void copy_selection_to_clipboard(void)
{
	int fd;
	uint32_t i;
	char *tmp;
	size_t n = 0;

	if (!has_selection())
		return;
	tmp = (char *)malloc((size_t)(sel_b - sel_a) + 2u);
	if (!tmp)
		return;
	for (i = sel_a; i < sel_b; i++) {
		char c = chap.text[i];
		if (c == CH_PARA || c == CH_BR)
			tmp[n++] = '\n';
		else if (c >= 32 && c < 127)
			tmp[n++] = c;
	}
	fd = open(CLIP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, tmp, n);
		close(fd);
	}
	free(tmp);
}

static void do_add_bookmark(void)
{
	uint32_t off;
	char snip[40];

	if (!book_loaded)
		return;
	if (has_selection()) {
		off = sel_a;
		sanitize_snippet(snip, sizeof(snip), chap.text + sel_a, sel_b - sel_a);
	} else {
		off = layout_offset_for_line(&lay, top_line);
		sanitize_snippet(snip, sizeof(snip), chap.text + off,
				 chap.len > off ? (chap.len - off > 48 ? 48 : chap.len - off) : 0);
	}
	if (!snip[0])
		strncpy(snip, book.chapters[cur_ch].label, sizeof(snip) - 1);
	note_add(book_loc, cur_ch, off, off, snip);
	prefs_save();
	if (!standalone)
		nug_beep();
}

static void do_highlight_selection(void)
{
	char snip[40];

	if (!has_selection())
		return;
	sanitize_snippet(snip, sizeof(snip), chap.text + sel_a, sel_b - sel_a);
	if (!snip[0])
		strcpy(snip, "(highlight)");
	note_add(book_loc, cur_ch, sel_a, sel_b, snip);
	clear_selection();
	prefs_save();
}

static void do_remove_highlight(void)
{
	int idx;

	if (!has_selection())
		return;
	while ((idx = find_overlapping_highlight(cur_ch, sel_a, sel_b)) >= 0)
		note_delete_idx(idx);
	clear_selection();
	prefs_save();
}

/* ---- 1-bit Bitmap Text Rendering ---- */

static void draw_glyph_into(unsigned short *bm, int stride_words,
			    int px, int py, unsigned char ch_c,
			    unsigned char sty, int fi, int selected, int highlighted)
{
	const unsigned char *glyph;
	int fw = fonts[fi].w;
	int fh = fonts[fi].h;
	int r, half = fh >> 1;
	int bold = (sty & (STY_BOLD | STY_HEADING)) != 0;
	int italic = (sty & STY_ITALIC) != 0;
	unsigned int cell_mask = ((1u << fw) - 1u) << (8 - fw);

	glyph = (ch_c >= 32 && ch_c <= 126) ? (fonts[fi].bits + (ch_c - 32) * fh) : NULL;

	for (r = 0; r < fh; r++) {
		unsigned int g = glyph ? glyph[r] : 0u;
		int bit_off, word_idx;
		unsigned long mask;

		if (g) {
			if (bold) g |= (g >> 1);
			if (italic && r < half) g >>= 1;
		}
		if (selected)
			g = (~g) & cell_mask;
		if (!g)
			continue;

		word_idx = px >> 4;
		bit_off = px & 15;
		mask = (unsigned long)g << (24 - bit_off);
		bm[(py + r) * stride_words + word_idx] |= (unsigned short)(mask >> 16);
		if (bit_off > 8)
			bm[(py + r) * stride_words + word_idx + 1] |= (unsigned short)(mask & 0xffffu);
	}

	/* Saved highlight: crisp 2px dotted/solid underline beneath the text */
	if (highlighted && !selected) {
		int u;
		for (u = 0; u < 2; u++) {
			unsigned int pat = (u == 0) ? (cell_mask & 0xAAu) : cell_mask;
			int word_idx = px >> 4;
			int bit_off = px & 15;
			unsigned long mask = (unsigned long)pat << (24 - bit_off);
			bm[(py + fh + u) * stride_words + word_idx] |= (unsigned short)(mask >> 16);
			if (bit_off > 8)
				bm[(py + fh + u) * stride_words + word_idx + 1] |= (unsigned short)(mask & 0xffffu);
		}
	}
}

static void draw_button(int w, int x0, int y0, int x1, int y1, const char *label, int def)
{
	int tw = nug_text_w(NUG_SYSTEM, label, (int)strlen(label));
	int fh = nug_font_h(NUG_SYSTEM);

	nug_fill(w, x0, y0, x1, y1, NUG_WHITE);
	nug_frame(w, x0, y0, x1, y1);
	if (def)
		nug_frame(w, x0 - 2, y0 - 2, x1 + 2, y1 + 2);
	nug_text(w, x0 + (x1 - x0 - tw) / 2, y0 + (y1 - y0 - fh) / 2,
		 NUG_SYSTEM, NUG_TEXT_BLACK, label, (int)strlen(label));
}

static void draw_small_btn(int w, int x0, int y0, int x1, int y1, const char *label)
{
	int tw = nug_text_w(NUG_MONO, label, (int)strlen(label));
	int fh = nug_font_h(NUG_MONO);

	nug_fill(w, x0, y0, x1, y1, NUG_WHITE);
	nug_frame(w, x0, y0, x1, y1);
	nug_text(w, x0 + (x1 - x0 - tw) / 2, y0 + (y1 - y0 - fh) / 2,
		 NUG_MONO, NUG_TEXT_BLACK, label, (int)strlen(label));
}

/* ---- Scrollbar (shared by Library and Reading views) ---- */

static void sb_params(int for_lib, int *y0_out, int *y1_out, int *total_out, int *vis_out, int *top_out)
{
	if (for_lib) {
		*y0_out = LIB_HDR_H;
		*y1_out = lib_wh - STATUS_H;
		*total_out = nlib;
		*vis_out = lib_visible_rows();
		*top_out = lib_top;
	} else {
		*y0_out = 0;
		*y1_out = wh - STATUS_H;
		*total_out = book_loaded ? lay.nlines : 0;
		*vis_out = rows;
		*top_out = top_line;
	}
}

static void sb_thumb_geom(int for_lib, int *ty0, int *ty1)
{
	int sy0, sy1, total, vis, top;
	int track_y0, track_y1, track_h, max_top, th;

	sb_params(for_lib, &sy0, &sy1, &total, &vis, &top);
	track_y0 = sy0 + SB_W;
	track_y1 = sy1 - SB_W;
	track_h = track_y1 - track_y0;
	max_top = total - vis;

	if (track_h < 16 || max_top <= 0) {
		*ty0 = track_y0;
		*ty1 = track_y1;
		return;
	}
	th = (int)(((long)vis * track_h) / total);
	if (th < 14) th = 14;
	if (th > track_h) th = track_h;
	*ty0 = track_y0 + (int)(((long)top * (track_h - th)) / max_top);
	*ty1 = *ty0 + th;
}

static void draw_scrollbar(int w, int for_lib, int cur_w)
{
	int sy0, sy1, total, vis, top;
	int x0 = cur_w - SB_W;
	int ty0, ty1;

	sb_params(for_lib, &sy0, &sy1, &total, &vis, &top);
	nug_fill(w, x0, sy0, cur_w, sy1, NUG_GRAY);
	nug_fill(w, x0, sy0, x0 + 1, sy1, NUG_BLACK);

	/* Up arrow box */
	nug_fill(w, x0 + 1, sy0, cur_w, sy0 + SB_W, NUG_WHITE);
	nug_frame(w, x0, sy0, cur_w, sy0 + SB_W);
	nug_fill(w, x0 + 7, sy0 + 4, x0 + 8, sy0 + 5, NUG_BLACK);
	nug_fill(w, x0 + 6, sy0 + 5, x0 + 9, sy0 + 6, NUG_BLACK);
	nug_fill(w, x0 + 5, sy0 + 6, x0 + 10, sy0 + 7, NUG_BLACK);
	nug_fill(w, x0 + 4, sy0 + 7, x0 + 11, sy0 + 8, NUG_BLACK);
	nug_fill(w, x0 + 6, sy0 + 8, x0 + 9, sy0 + 11, NUG_BLACK);

	/* Down arrow box */
	nug_fill(w, x0 + 1, sy1 - SB_W, cur_w, sy1, NUG_WHITE);
	nug_frame(w, x0, sy1 - SB_W, cur_w, sy1);
	nug_fill(w, x0 + 6, sy1 - 11, x0 + 9, sy1 - 8, NUG_BLACK);
	nug_fill(w, x0 + 4, sy1 - 8, x0 + 11, sy1 - 7, NUG_BLACK);
	nug_fill(w, x0 + 5, sy1 - 7, x0 + 10, sy1 - 6, NUG_BLACK);
	nug_fill(w, x0 + 6, sy1 - 6, x0 + 9, sy1 - 5, NUG_BLACK);
	nug_fill(w, x0 + 7, sy1 - 5, x0 + 8, sy1 - 4, NUG_BLACK);

	if (total > vis) {
		sb_thumb_geom(for_lib, &ty0, &ty1);
		nug_fill(w, x0 + 1, ty0, cur_w - 1, ty1, NUG_WHITE);
		nug_frame(w, x0 + 1, ty0, cur_w - 1, ty1);
	}
}

/* ---- Library (Main Page) drawing ---- */

static void draw_library(void)
{
	int vis = lib_visible_rows();
	int y0 = LIB_HDR_H;
	int y1 = lib_wh - STATUS_H;
	int i;

	if (lib_win < 0)
		return;

	/* Header bar */
	nug_fill(lib_win, 0, 0, lib_ww, LIB_HDR_H, NUG_WHITE);
	nug_fill(lib_win, 0, LIB_HDR_H - 1, lib_ww, LIB_HDR_H, NUG_BLACK);
	nug_text(lib_win, 10, 7, NUG_SYSTEM, NUG_TEXT_BLACK, "Library", 7);

	draw_small_btn(lib_win, lib_ww - 214, 5, lib_ww - 156, 22, "Remove");
	draw_small_btn(lib_win, lib_ww - 150, 5, lib_ww - 68, 22, "Add Book...");
	draw_small_btn(lib_win, lib_ww - 62, 5, lib_ww - 8, 22, "Read");

	/* Book list area */
	nug_fill(lib_win, 0, y0, lib_ww - SB_W, y1, NUG_WHITE);

	if (nlib == 0) {
		const char *m1 = status_err[0] ? status_err : "Your library is empty.";
		const char *m2 = "Click Add Book... (or press Cmd-O) to add an EPUB.";
		int cy = y0 + (y1 - y0) / 2 - 14;
		nug_text(lib_win, 14, cy, NUG_MONO, NUG_TEXT_BLACK, m1, (int)strlen(m1));
		nug_text(lib_win, 14, cy + 18, NUG_MONO, NUG_TEXT_BLACK, m2, (int)strlen(m2));
	} else {
		for (i = 0; i < vis; i++) {
			int idx = lib_top + i;
			int ry = y0 + 2 + i * LIB_ROW_H;
			int sel = (idx == lib_sel);
			const struct bmark *bm;
			char right[32], num[16];
			int rw, max_nw, nlen;

			if (idx >= nlib)
				break;
			nug_fill(lib_win, 0, ry, lib_ww - SB_W, ry + LIB_ROW_H, sel ? NUG_BLACK : NUG_WHITE);

			bm = bmark_lookup(lib_items[idx].loc);
			right[0] = '\0';
			if (bm) {
				scat(right, "Ch ");
				fmt_uint(num, (unsigned long)(bm->ch + 1));
				scat(right, num);
				scat(right, " (");
				fmt_uint(num, (unsigned long)bm->pct);
				scat(right, num);
				scat(right, "%)");
			} else {
				scat(right, "New");
			}
			rw = nug_text_w(NUG_MONO, right, (int)strlen(right));
			max_nw = lib_ww - SB_W - rw - 24;
			nlen = (int)strlen(lib_items[idx].name);
			while (nlen > 0 && nug_text_w(NUG_SYSTEM, lib_items[idx].name, nlen) > max_nw)
				nlen--;
			nug_text(lib_win, 10, ry + 1, NUG_SYSTEM,
				 sel ? NUG_TEXT_WHITE : NUG_TEXT_BLACK,
				 lib_items[idx].name, nlen);
			if (lib_ww - SB_W - rw - 8 > 10)
				nug_text(lib_win, lib_ww - SB_W - rw - 8, ry + 2, NUG_MONO,
					 sel ? NUG_TEXT_WHITE : NUG_TEXT_BLACK,
					 right, (int)strlen(right));
		}
	}

	draw_scrollbar(lib_win, 1, lib_ww);

	/* Bottom status bar */
	{
		char s[80], num[16];
		nug_fill(lib_win, 0, y1, lib_ww, lib_wh, NUG_WHITE);
		nug_fill(lib_win, 0, y1, lib_ww, y1 + 1, NUG_BLACK);
		s[0] = '\0';
		if (status_err[0]) {
			scat(s, status_err);
		} else {
			fmt_uint(num, (unsigned long)nlib);
			scat(s, num);
			scat(s, nlib == 1 ? " book" : " books");
			scat(s, "  |  Double-click to read  |  Cmd-O to add");
		}
		nug_text(lib_win, 8, y1 + 3, NUG_MONO, NUG_TEXT_BLACK, s,
			 (int)(strlen(s) > (size_t)((lib_ww - 24) / 6) ? (size_t)((lib_ww - 24) / 6) : strlen(s)));
	}
}

/* ---- Reading view drawing ---- */

static void draw_page_rows(int r_start, int r_count)
{
	int fw = fonts[cur_font].w;
	int fh = fonts[cur_font].h;
	int step_y = fh + LINE_GAP;
	int bw = cols * fw;
	int bh = r_count * step_y;
	int stride_w = (bw + 15) >> 4;
	int need = stride_w * bh * 2;
	int r;

	if (r_count <= 0)
		return;
	if (need > page_bm_bytes) {
		free(page_bm);
		page_bm = (unsigned short *)malloc((size_t)need);
		page_bm_bytes = page_bm ? need : 0;
	}
	if (!page_bm)
		return;
	memset(page_bm, 0, (size_t)need);

	for (r = 0; r < r_count; r++) {
		int li = top_line + r_start + r;
		int py = r * step_y;

		if (li >= lay.nlines)
			break;
		{
			const struct wrap_line *wl = &lay.lines[li];

			if (wl->flags & LINE_BLANK)
				continue;

			if (wl->flags & LINE_HR) {
				int ry = py + (fh >> 1);
				int x0 = bw / 4, x1 = (bw * 3) / 4, x;
				for (x = x0; x < x1; x++)
					page_bm[ry * stride_w + (x >> 4)] |= (unsigned short)(0x8000u >> (x & 15));
				continue;
			}

			{
				int scol = line_start_col(wl);
				int i;

				for (i = 0; i < (int)wl->len; i++) {
					uint32_t idx = wl->off + (uint32_t)i;
					int px = (scol + i) * fw;
					int is_sel = (sel_active && idx >= sel_a && idx < sel_b);
					int is_hl = offset_is_highlighted(cur_ch, idx);

					draw_glyph_into(page_bm, stride_w, px, py,
							(unsigned char)chap.text[idx],
							chap.style[idx], cur_font, is_sel, is_hl);
				}

				if (wl->flags & LINE_HEADING) {
					int ry = py + fh;
					int x0 = scol * fw;
					int x1 = (scol + (int)wl->len) * fw;
					int x;
					if (ry < bh) {
						for (x = x0; x < x1 && x < bw; x++)
							page_bm[ry * stride_w + (x >> 4)] |= (unsigned short)(0x8000u >> (x & 15));
					}
				}
			}
		}
	}

	if (dark_mode) {
		int nwords = stride_w * bh;
		int i;
		for (i = 0; i < nwords; i++)
			page_bm[i] ^= 0xffffu;
	}

	nug_bits(win, MX, MY + r_start * step_y, bw, bh, page_bm, NUG_COPY);
}

static void draw_page_body(void)
{
	int fw = fonts[cur_font].w;
	int fh = fonts[cur_font].h;
	int step_y = fh + LINE_GAP;
	int bw = cols * fw;
	int bh = rows * step_y;
	int bg_pat = dark_mode ? NUG_BLACK : NUG_WHITE;

	nug_fill(win, 0, 0, ww - SB_W, MY, bg_pat);
	nug_fill(win, 0, MY, MX, wh - STATUS_H, bg_pat);
	nug_fill(win, MX + bw, MY, ww - SB_W, wh - STATUS_H, bg_pat);
	nug_fill(win, MX, MY + bh, MX + bw, wh - STATUS_H, bg_pat);

	draw_page_rows(0, rows);
}

static void draw_read_status(void)
{
	int y0 = wh - STATUS_H;
	char left[96], right[48], num[16];
	int rw, max_lw, lx;

	nug_fill(win, 0, y0, ww, wh, NUG_WHITE);
	nug_fill(win, 0, y0, ww, y0 + 1, NUG_BLACK);

	/* "< Library" button */
	draw_small_btn(win, 4, y0 + 2, 4 + BACK_BTN_W, wh - 2, "< Library");
	lx = 4 + BACK_BTN_W + 8;

	left[0] = '\0';
	scat(left, "Ch ");
	fmt_uint(num, (unsigned long)book.chapters[cur_ch].disp_num);
	scat(left, num);
	scat(left, "/");
	fmt_uint(num, (unsigned long)(book.ntoc ? book.ntoc : book.nchapters));
	scat(left, num);
	scat(left, ": ");
	scat(left, book.chapters[cur_ch].label);

	{
		int npages = (lay.nlines + rows - 1) / rows;
		int cur_pg = (top_line / rows) + 1;
		int pct = calc_book_pct();

		if (npages < 1) npages = 1;
		if (cur_pg > npages) cur_pg = npages;

		right[0] = '\0';
		scat(right, "Pg ");
		fmt_uint(num, (unsigned long)cur_pg);
		scat(right, num);
		scat(right, "/");
		fmt_uint(num, (unsigned long)npages);
		scat(right, num);
		scat(right, " (");
		fmt_uint(num, (unsigned long)pct);
		scat(right, num);
		scat(right, "%)");
	}

	rw = nug_text_w(NUG_MONO, right, (int)strlen(right));
	max_lw = ww - 22 - rw - lx - 8;
	if (max_lw > 24) {
		int llen = (int)strlen(left);
		while (llen > 0 && nug_text_w(NUG_MONO, left, llen) > max_lw)
			llen--;
		nug_text(win, lx, y0 + 3, NUG_MONO, NUG_TEXT_BLACK, left, llen);
	}
	if (ww - 20 - rw > lx)
		nug_text(win, ww - 20 - rw, y0 + 3, NUG_MONO, NUG_TEXT_BLACK, right, (int)strlen(right));
}

static void draw_main(void)
{
	if (view_mode == VIEW_LIBRARY) {
		draw_library();
	} else if (win >= 0 && book_loaded) {
		draw_page_body();
		draw_scrollbar(win, 0, ww);
		draw_read_status();
	}
}

/* ---- True Fullscreen Reading (/dev/fb0 alternate page, 512x342) ---- */

/* Classic Mac 16x16 Arrow and I-beam cursors (1 = black, mask = opaque) */
static const unsigned short cur_arrow_bits[16] = {
	0x8000, 0xc000, 0xe000, 0xf000, 0xf800, 0xfc00, 0xfe00, 0xff00,
	0xff80, 0xfc00, 0xec00, 0x8600, 0x0600, 0x0300, 0x0300, 0x0000
};
static const unsigned short cur_arrow_mask[16] = {
	0xc000, 0xe000, 0xf000, 0xf800, 0xfc00, 0xfe00, 0xff00, 0xff80,
	0xffc0, 0xffe0, 0xfe00, 0xff00, 0xcf00, 0x0780, 0x0780, 0x0300
};
static const unsigned short cur_ibeam_bits[16] = {
	0x71c0, 0x1900, 0x0800, 0x0800, 0x0800, 0x0800, 0x0800, 0x0800,
	0x0800, 0x0800, 0x0800, 0x0800, 0x0800, 0x1900, 0x71c0, 0x0000
};
static const unsigned short cur_ibeam_mask[16] = {
	0xfbe0, 0x7f80, 0x3e00, 0x1c00, 0x1c00, 0x1c00, 0x1c00, 0x1c00,
	0x1c00, 0x1c00, 0x1c00, 0x1c00, 0x3e00, 0x7f80, 0xfbe0, 0x71c0
};

static int fs_mx = 256, fs_my = 171;
static int fs_cur_shown = 0;
static int fs_cur_x = 0, fs_cur_y = 0;
static unsigned short fs_cur_save[16][2];

static void fs_cur_hide(void)
{
	int r, wx;

	if (!fs_cur_shown || !fs_fb)
		return;
	wx = fs_cur_x >> 4;
	for (r = 0; r < 16; r++) {
		int y = fs_cur_y + r;
		if (y < 0 || y >= FS_H)
			continue;
		if (wx >= 0 && wx < FS_STRIDE_W)
			fs_fb[y * FS_STRIDE_W + wx] = fs_cur_save[r][0];
		if (wx + 1 >= 0 && wx + 1 < FS_STRIDE_W)
			fs_fb[y * FS_STRIDE_W + wx + 1] = fs_cur_save[r][1];
	}
	fs_cur_shown = 0;
}

static void fs_cur_show(void)
{
	int is_ibeam = (view_mode == VIEW_READ && (!standalone || sa_view == SA_READ) && fs_my < FS_H - 16);
	const unsigned short *bits = is_ibeam ? cur_ibeam_bits : cur_arrow_bits;
	const unsigned short *mask = is_ibeam ? cur_ibeam_mask : cur_arrow_mask;
	int hx = is_ibeam ? 4 : 0;
	int hy = is_ibeam ? 7 : 0;
	int x = fs_mx - hx;
	int y0 = fs_my - hy;
	int wx, sh, r;

	if (!fs_fb)
		return;
	if (x < 0) x = 0;
	if (y0 < 0) y0 = 0;
	fs_cur_x = x;
	fs_cur_y = y0;
	wx = x >> 4;
	sh = x & 15;

	for (r = 0; r < 16; r++) {
		int y = y0 + r;
		unsigned long b, m;

		if (y < 0 || y >= FS_H)
			continue;
		fs_cur_save[r][0] = (wx < FS_STRIDE_W) ? fs_fb[y * FS_STRIDE_W + wx] : 0;
		fs_cur_save[r][1] = (wx + 1 < FS_STRIDE_W) ? fs_fb[y * FS_STRIDE_W + wx + 1] : 0;

		b = (unsigned long)bits[r] << (16 - sh);
		m = (unsigned long)mask[r] << (16 - sh);
		if (dark_mode)
			b = (~b) & m;

		if (wx < FS_STRIDE_W) {
			unsigned short w0 = fs_cur_save[r][0];
			w0 = (unsigned short)((w0 & ~(unsigned short)(m >> 16)) | (unsigned short)(b >> 16));
			fs_fb[y * FS_STRIDE_W + wx] = w0;
		}
		if (wx + 1 < FS_STRIDE_W) {
			unsigned short w1 = fs_cur_save[r][1];
			w1 = (unsigned short)((w1 & ~(unsigned short)(m & 0xffffu)) | (unsigned short)(b & 0xffffu));
			fs_fb[y * FS_STRIDE_W + wx + 1] = w1;
		}
	}
	fs_cur_shown = 1;
}

static int fs_xy_to_offset(int x, int y, uint32_t *off_out)
{
	int fw = fonts[cur_font].w;
	int step_y = fonts[cur_font].h + LINE_GAP;
	int mx = (FS_W - cols * fw) / 2;
	int my = 8;
	int row, li, col, scol;
	const struct wrap_line *wl;

	if (mx < 8) mx = 8;
	if (!book_loaded || lay.nlines == 0)
		return 0;
	row = (y - my) / step_y;
	if (row < 0) row = 0;
	if (row >= rows) row = rows - 1;
	li = top_line + row;
	if (li >= lay.nlines)
		li = lay.nlines - 1;

	while (li < lay.nlines && (lay.lines[li].flags & (LINE_BLANK | LINE_HR)))
		li++;
	if (li >= lay.nlines) {
		li = top_line + row;
		if (li >= lay.nlines) li = lay.nlines - 1;
		while (li > 0 && (lay.lines[li].flags & (LINE_BLANK | LINE_HR)))
			li--;
	}
	wl = &lay.lines[li];
	if (wl->flags & (LINE_BLANK | LINE_HR))
		return 0;

	scol = line_start_col(wl);
	col = (x - mx) / fw - scol;
	if (col < 0) col = 0;
	if (col > (int)wl->len) col = (int)wl->len;
	*off_out = wl->off + (uint32_t)col;
	return 1;
}

static void fs_xor_cell(int px, int py, int fw, int fh)
{
	unsigned int cell_mask = ((1u << fw) - 1u) << (8 - fw);
	int word_idx = px >> 4;
	int bit_off = px & 15;
	unsigned long mask = (unsigned long)cell_mask << (24 - bit_off);
	unsigned short m0 = (unsigned short)(mask >> 16);
	unsigned short m1 = (unsigned short)(mask & 0xffffu);
	int r;

	if (!fs_fb)
		return;
	for (r = 0; r < fh; r++) {
		int y = py + r;
		if (y < 0 || y >= FS_H - 16)
			break;
		if (word_idx >= 0 && word_idx < FS_STRIDE_W)
			fs_fb[y * FS_STRIDE_W + word_idx] ^= m0;
		if (bit_off > 8 && word_idx + 1 < FS_STRIDE_W)
			fs_fb[y * FS_STRIDE_W + word_idx + 1] ^= m1;
	}
}

/* Incrementally update fullscreen selection by XORing only changed character cells */
static void fs_apply_selection(int new_active, uint32_t new_a, uint32_t new_b)
{
	int old_active = sel_active;
	uint32_t old_a = sel_a, old_b = sel_b;
	int fw = fonts[cur_font].w;
	int fh = fonts[cur_font].h;
	int step_y = fh + LINE_GAP;
	int mx = (FS_W - cols * fw) / 2;
	int my = 8;
	int foot_y = FS_H - 16;
	int r, i;

	if (mx < 8) mx = 8;
	if (!new_active || new_a >= new_b) {
		new_active = 0;
		new_a = new_b = 0;
	}
	if (!old_active || old_a >= old_b) {
		old_active = 0;
		old_a = old_b = 0;
	}
	sel_active = new_active;
	sel_a = new_a;
	sel_b = new_b;

	if (old_active == new_active && old_a == new_a && old_b == new_b)
		return;

	fs_cur_hide();
	for (r = 0; r < rows; r++) {
		int li = top_line + r;
		int py = my + r * step_y;
		const struct wrap_line *wl;
		int scol;

		if (li >= lay.nlines || py + fh >= foot_y)
			break;
		wl = &lay.lines[li];
		if (wl->flags & (LINE_BLANK | LINE_HR))
			continue;
		scol = line_start_col(wl);
		for (i = 0; i < (int)wl->len; i++) {
			uint32_t idx = wl->off + (uint32_t)i;
			int was = (old_active && idx >= old_a && idx < old_b);
			int now = (new_active && idx >= new_a && idx < new_b);
			if (was != now) {
				int px = mx + (scol + i) * fw;
				if (px + fw <= FS_W - 4)
					fs_xor_cell(px, py, fw, fh);
			}
		}
	}
	fs_cur_show();
}

static void draw_fs_str(unsigned short *fb, int x, int y, const char *s, int max_chars)
{
	int i;

	for (i = 0; s[i] && i < max_chars; i++) {
		int px = x + i * 6;
		if (px + 6 > FS_W)
			break;
		draw_glyph_into(fb, FS_STRIDE_W, px, y, (unsigned char)s[i], 0, 1, 0, 0);
	}
}

static void draw_fullscreen_page(const char *flash_msg)
{
	int fw = fonts[cur_font].w;
	int fh = fonts[cur_font].h;
	int step_y = fh + LINE_GAP;
	int mx = (FS_W - cols * fw) / 2;
	int my = 8;
	int r, i;
	int foot_y = FS_H - 16;

	if (!fs_fb || !book_loaded)
		return;
	if (mx < 8) mx = 8;

	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	for (r = 0; r < rows; r++) {
		int li = top_line + r;
		int py = my + r * step_y;

		if (li >= lay.nlines || py + fh >= foot_y)
			break;
		{
			const struct wrap_line *wl = &lay.lines[li];

			if (wl->flags & LINE_BLANK)
				continue;

			if (wl->flags & LINE_HR) {
				int ry = py + (fh >> 1);
				int x0 = FS_W / 4, x1 = (FS_W * 3) / 4, x;
				for (x = x0; x < x1; x++)
					fs_fb[ry * FS_STRIDE_W + (x >> 4)] |= (unsigned short)(0x8000u >> (x & 15));
				continue;
			}

			{
				int scol = line_start_col(wl);
				for (i = 0; i < (int)wl->len; i++) {
					uint32_t idx = wl->off + (uint32_t)i;
					int px = mx + (scol + i) * fw;
					int is_sel = (sel_active && idx >= sel_a && idx < sel_b);
					int is_hl = offset_is_highlighted(cur_ch, idx);

					if (px + fw > FS_W - 4)
						break;
					draw_glyph_into(fs_fb, FS_STRIDE_W, px, py,
							(unsigned char)chap.text[idx],
							chap.style[idx], cur_font, is_sel, is_hl);
				}

				if (wl->flags & LINE_HEADING) {
					int ry = py + fh;
					int x0 = mx + scol * fw;
					int x1 = mx + (scol + (int)wl->len) * fw;
					int x;
					if (ry < foot_y - 2) {
						for (x = x0; x < x1 && x < FS_W - 4; x++)
							fs_fb[ry * FS_STRIDE_W + (x >> 4)] |= (unsigned short)(0x8000u >> (x & 15));
					}
				}
			}
		}
	}

	/* Thin separator rule above footer */
	for (i = 0; i < FS_STRIDE_W; i++)
		fs_fb[foot_y * FS_STRIDE_W + i] = 0xffffu;

	/* Footer text: [Library]  Ch X/Y: Title ... Pg A/B (Z%)  [Window] */
	{
		char left[80], right[48], num[16];
		int npages = (lay.nlines + rows - 1) / rows;
		int cur_pg = (top_line / rows) + 1;
		int pct = calc_book_pct();
		int rlen, rx;

		if (npages < 1) npages = 1;
		if (cur_pg > npages) cur_pg = npages;

		draw_fs_str(fs_fb, 4, foot_y + 2, "[Library]", 9);

		left[0] = '\0';
		if (flash_msg && flash_msg[0]) {
			scat(left, flash_msg);
		} else {
			scat(left, "Ch ");
			fmt_uint(num, (unsigned long)book.chapters[cur_ch].disp_num); scat(left, num);
			scat(left, "/");
			fmt_uint(num, (unsigned long)(book.ntoc ? book.ntoc : book.nchapters)); scat(left, num);
			scat(left, ": ");
			scat(left, book.chapters[cur_ch].label);
		}

		right[0] = '\0';
		scat(right, "Pg ");
		fmt_uint(num, (unsigned long)cur_pg); scat(right, num);
		scat(right, "/");
		fmt_uint(num, (unsigned long)npages); scat(right, num);
		scat(right, " (");
		fmt_uint(num, (unsigned long)pct); scat(right, num);
		scat(right, standalone ? "%) [Quit]" : "%) [Window]");

		rlen = (int)strlen(right);
		rx = FS_W - 4 - rlen * 6;
		draw_fs_str(fs_fb, 66, foot_y + 2, left, (rx - 74) / 6);
		if (rx > 66)
			draw_fs_str(fs_fb, rx, foot_y + 2, right, rlen);
	}

	if (dark_mode) {
		int total_w = FS_STRIDE_W * FS_H;
		for (i = 0; i < total_w; i++)
			fs_fb[i] ^= 0xffffu;
	}

	fs_cur_show();
}

static void fs_scroll_lines(int delta)
{
	int max_top = lay.nlines - rows;

	if (max_top < 0) max_top = 0;
	if (delta > 0 && top_line >= max_top) {
		if (cur_ch + 1 < book.nchapters) {
			load_chapter_at(cur_ch + 1, 0);
			draw_fullscreen_page(NULL);
		}
		return;
	}
	if (delta < 0 && top_line <= 0) {
		if (cur_ch > 0) {
			load_chapter_at(cur_ch - 1, 0);
			top_line = lay.nlines - rows;
			if (top_line < 0) top_line = 0;
			draw_fullscreen_page(NULL);
		}
		return;
	}
	top_line += delta;
	if (top_line < 0) top_line = 0;
	if (top_line > max_top) top_line = max_top;
	draw_fullscreen_page(NULL);
}

/* Ensure we have an un-zoomed book window at norm_ww x norm_wh (draws into full_shadow if fullscreen) */
static void reset_window_unzoomed(void)
{
	int old_win = win;
	int nw;

	if (win >= 0 && ww < nug_screen_w)
		return;
	ww = norm_ww;
	wh = norm_wh;
	nw = nug_window(ww, wh, NUG_GROW | NUG_REDRAWS, "NugBook");
	if (nw >= 0) {
		nug_min_size(nw, 240, 150);
		win = nw;
		if (old_win >= 0)
			nug_close(old_win);
		update_title();
		update_pointer_areas();
	}
}

/*
 * Enter true fullscreen reading on /dev/fb0 alternate page with live mouse cursor,
 * text selection, copy, highlights, bookmarks, and clickable footer.
 * Returns 1 if the app should quit (desktop closed), 0 otherwise.
 */
static int find_next_toc_ch(int from);
static int find_prev_toc_ch(int from);

static int run_fullscreen_reading(void)
{
	struct fb_fix_screeninfo fix;
	unsigned long alt = 0;
	int kfd = -1;
	int quit_app = 0;
	int to_library = 0;
	int prev_down = 0;
	int click_ticks = 999;
	int last_cx = -100, last_cy = -100;
	struct pollfd pfds[2];

	if (view_mode != VIEW_READ || !book_loaded)
		return 0;

	if (fbfd < 0)
		fbfd = open("/dev/fb0", O_RDWR);
	if (fbfd < 0 || ioctl(fbfd, FBIOGET_FSCREENINFO, &fix) != 0 ||
	    ioctl(fbfd, MACPLUSFB_ALT, &alt) != 0 || !alt)
		return 0;

	if (!nug_fullscreen(1))
		return 0;

	in_fullscreen = 1;
	fs_fb = (unsigned short *)alt;
	fs_cur_shown = 0;
	/* Seed nug_mouse baseline */
	{
		int d1, d2, d3, d4;
		nug_mouse(&d1, &d2, &d3, &d4);
		prev_down = d3;
	}
	rewrap_keep_pos();
	draw_fullscreen_page(NULL);
	ioctl(fbfd, MACPLUSFB_PAGE, 1);

	kfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
	if (kfd >= 0)
		ioctl(kfd, EVIOCGRAB, 1);

	for (;;) {
		int nfds = 0;
		int dx = 0, dy = 0, mdown = 0, mpress = 0;

		pfds[nfds].fd = nug_fd();
		pfds[nfds].events = POLLIN;
		nfds++;
		if (kfd >= 0) {
			pfds[nfds].fd = kfd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}

		(void)poll(pfds, (nfds_t)nfds, 16);
		if (click_ticks < 999)
			click_ticks++;

		/* Poll mouse cursor & button via nug_mouse() */
		if (nug_mouse(&dx, &dy, &mdown, &mpress)) {
			int moved = (dx != 0 || dy != 0);

			if (moved) {
				fs_cur_hide();
				fs_mx += dx;
				fs_my += dy;
				if (fs_mx < 0) fs_mx = 0;
				if (fs_mx >= FS_W) fs_mx = FS_W - 1;
				if (fs_my < 0) fs_my = 0;
				if (fs_my >= FS_H) fs_my = FS_H - 1;

				if (sel_dragging && fs_my < FS_H - 16) {
					uint32_t off = 0;
					if (fs_xy_to_offset(fs_mx, fs_my, &off)) {
						uint32_t na = off < sel_anchor ? off : sel_anchor;
						uint32_t nb = off < sel_anchor ? sel_anchor : off;
						fs_apply_selection(na < nb, na, nb);
					}
				}
				fs_cur_show();
			}

			if ((mdown && !prev_down) || mpress > 0) {
				if (fs_my >= FS_H - 16) {
					/* Footer buttons: [Library] on left, [Window] on right */
					if (fs_mx < 64) {
						to_library = 1;
						goto leave;
					}
					if (fs_mx > FS_W - 58) {
						pref_fullscreen = 0;
						goto leave;
					}
				} else {
					uint32_t off = 0;
					int dbl = (click_ticks <= 22 &&
						   fs_mx - last_cx >= -4 && fs_mx - last_cx <= 4 &&
						   fs_my - last_cy >= -4 && fs_my - last_cy <= 4);
					click_ticks = 0;
					last_cx = fs_mx;
					last_cy = fs_my;
					if (fs_xy_to_offset(fs_mx, fs_my, &off)) {
						if (dbl) {
							uint32_t wa = off, wb = off;
							if (chap.text && chap.len > 0) {
								if (wa >= chap.len) wa = chap.len - 1;
								if (is_word_char(chap.text[wa])) {
									while (wa > 0 && is_word_char(chap.text[wa - 1])) wa--;
									wb = wa;
									while (wb < chap.len && is_word_char(chap.text[wb])) wb++;
								}
							}
							fs_apply_selection(wa < wb, wa, wb);
							sel_dragging = 0;
						} else {
							sel_anchor = off;
							fs_apply_selection(0, 0, 0);
							sel_dragging = 1;
						}
					}
				}
			} else if (!mdown && prev_down) {
				if (sel_dragging) {
					sel_dragging = 0;
					if (sel_a == sel_b)
						fs_apply_selection(0, 0, 0);
				}
			}
			prev_down = mdown;
		}

		/* Desktop events (e.g. Quit) */
		if (pfds[0].revents & POLLIN) {
			struct nug_event ev;
			int r;
			while ((r = nug_event(&ev, 0)) > 0) {
				if (ev.type == NUG_CLOSED && ev.x != 1) {
					quit_app = 1;
					goto leave;
				}
			}
			if (r < 0) {
				quit_app = 1;
				goto leave;
			}
		}

		/* Direct keyboard events */
		if (kfd >= 0 && nfds > 1 && (pfds[1].revents & POLLIN)) {
			struct input_event iev[16];
			ssize_t n = read(kfd, iev, sizeof(iev));
			int i, cnt = (int)(n / (ssize_t)sizeof(iev[0]));

			for (i = 0; i < cnt; i++) {
				if (iev[i].type != EV_KEY || (iev[i].value != 1 && iev[i].value != 2))
					continue;
				switch (iev[i].code) {
				case KEY_ESC:
				case KEY_F:
					pref_fullscreen = 0;
					goto leave;
				case KEY_Q:
				case KEY_W:
					to_library = 1;
					goto leave;
				case KEY_SPACE:
				case KEY_RIGHT:
				case KEY_PAGEDOWN:
				case KEY_J:
					clear_selection();
					fs_scroll_lines(rows > 2 ? rows - 1 : 1);
					break;
				case KEY_BACKSPACE:
				case KEY_LEFT:
				case KEY_PAGEUP:
				case KEY_K:
					clear_selection();
					fs_scroll_lines(-(rows > 2 ? rows - 1 : 1));
					break;
				case KEY_DOWN:
					fs_scroll_lines(1);
					break;
				case KEY_UP:
					fs_scroll_lines(-1);
					break;
				case KEY_RIGHTBRACE:
				case KEY_N: {
					int nxt = find_next_toc_ch(cur_ch);
					if (nxt >= 0) {
						load_chapter_at(nxt, 0);
						draw_fullscreen_page(NULL);
					}
					break;
				}
				case KEY_LEFTBRACE:
				case KEY_P: {
					int prv = find_prev_toc_ch(cur_ch);
					if (prv >= 0) {
						load_chapter_at(prv, 0);
						draw_fullscreen_page(NULL);
					}
					break;
				}
				case KEY_D:
					dark_mode = !dark_mode;
					prefs_save();
					draw_fullscreen_page(NULL);
					break;
				case KEY_C:
					if (has_selection()) {
						copy_selection_to_clipboard();
						draw_fullscreen_page("Copied to clipboard");
					}
					break;
				case KEY_H:
					if (has_selection()) {
						do_highlight_selection();
						draw_fullscreen_page("Highlighted!");
					}
					break;
				case KEY_U:
					if (has_selection()) {
						do_remove_highlight();
						draw_fullscreen_page("Highlight removed");
					}
					break;
				case KEY_B:
					do_add_bookmark();
					draw_fullscreen_page("Bookmarked!");
					break;
				case KEY_1: case KEY_2: case KEY_3: case KEY_4:
					cur_font = (int)(iev[i].code - KEY_1);
					rewrap_keep_pos();
					prefs_save();
					draw_fullscreen_page(NULL);
					break;
				}
			}
		}
	}

leave:
	fs_cur_hide();
	if (kfd >= 0) {
		ioctl(kfd, EVIOCGRAB, 0);
		close(kfd);
	}
	in_fullscreen = 0;
	fs_fb = NULL;
	prefs_save();

	/* Pre-render the exact current page (or updated Library) into nugdesk's
	 * offscreen full_shadow BEFORE flipping back to page 0: zero flash! */
	if (!quit_app) {
		struct nug_event sev;

		if (to_library) {
			close_book_to_library();
			draw_library();
		} else {
			reset_window_unzoomed();
			rewrap_keep_pos();
			update_menus();
			draw_main();
		}
		nug_sync();
		while (nug_event(&sev, 1500) > 0 && !(sev.type == NUG_DONE && sev.x == 2)) {
			if (sev.type == NUG_CLOSED && sev.win == lib_win)
				quit_app = 1;
		}
	}

	ioctl(fbfd, MACPLUSFB_PAGE, 0);
	nug_fullscreen(0);

	return quit_app ? 1 : 0;
}

/* ---- Navigation ---- */

static void scroll_lines(int delta)
{
	int max_top;

	if (view_mode == VIEW_LIBRARY) {
		int vis = lib_visible_rows();
		max_top = nlib - vis;
		if (max_top < 0) max_top = 0;
		lib_top += delta;
		if (lib_top < 0) lib_top = 0;
		if (lib_top > max_top) lib_top = max_top;
		draw_main();
		return;
	}

	if (!book_loaded)
		return;
	max_top = lay.nlines - rows;
	if (max_top < 0) max_top = 0;

	if (delta > 0 && top_line >= max_top) {
		if (cur_ch + 1 < book.nchapters) {
			load_chapter_at(cur_ch + 1, 0);
			draw_main();
		}
		return;
	}
	if (delta < 0 && top_line <= 0) {
		if (cur_ch > 0) {
			load_chapter_at(cur_ch - 1, 0);
			top_line = lay.nlines - rows;
			if (top_line < 0) top_line = 0;
			draw_main();
		}
		return;
	}

	{
		int old_top = top_line;
		int d;

		top_line += delta;
		if (top_line < 0) top_line = 0;
		if (top_line > max_top) top_line = max_top;
		d = top_line - old_top;
		if (d == 0)
			return;
		if (win >= 0 && d > -rows && d < rows) {
			int step_y = fonts[cur_font].h + LINE_GAP;
			int bw = cols * fonts[cur_font].w;
			int bh = rows * step_y;

			nug_scroll(win, MX, MY, MX + bw, MY + bh, 0, -d * step_y);
			if (d > 0)
				draw_page_rows(rows - d, d);
			else
				draw_page_rows(0, -d);
			draw_scrollbar(win, 0, ww);
			draw_read_status();
			return;
		}
	}
	draw_main();
}

static void page_next(void) { scroll_lines(rows > 2 ? rows - 1 : 1); }
static void page_prev(void) { scroll_lines(-(rows > 2 ? rows - 1 : 1)); }

static int find_next_toc_ch(int from)
{
	int i;
	for (i = from + 1; i < book.nchapters; i++)
		if (book.chapters[i].in_toc)
			return i;
	return -1;
}

static int find_prev_toc_ch(int from)
{
	int i;
	for (i = from - 1; i >= 0; i--)
		if (book.chapters[i].in_toc)
			return i;
	return -1;
}

static void next_chapter(void)
{
	if (view_mode == VIEW_READ && book_loaded) {
		int nxt = find_next_toc_ch(cur_ch);
		if (nxt >= 0) {
			load_chapter_at(nxt, 0);
			draw_main();
		}
	}
}

static void prev_chapter(void)
{
	if (view_mode == VIEW_READ && book_loaded) {
		int prv = find_prev_toc_ch(cur_ch);
		if (prv >= 0) {
			load_chapter_at(prv, 0);
			draw_main();
		}
	}
}

/* ---- Dialogs: Open Book, Table of Contents, Notes (Bookmarks & Highlights), Book Info ---- */

#define DLG_W  340
#define DLG_H  216
#define DLG_LY 34
#define DLG_LH 14
#define DLG_NL 9

enum { DLG_NONE, DLG_OPEN, DLG_TOC, DLG_NOTES, DLG_INFO, DLG_CONVERT, DLG_SAVE_OPT };

static int dwin = -1;
static int dkind = DLG_NONE;
static int dsel = -1, dtop = 0;

/* Filtered indices into notes[] for current book (for DLG_NOTES) */
static int note_map[MAX_NOTES];
static int nnote_map = 0;

/* Filtered indices into book.chapters[] for real TOC entries (for DLG_TOC) */
static int toc_map[EPUB_MAX_CHAPTERS];
static int ntoc_map = 0;

static void rebuild_toc_map(void)
{
	int i;

	ntoc_map = 0;
	if (!book_loaded)
		return;
	for (i = 0; i < book.nchapters && ntoc_map < EPUB_MAX_CHAPTERS; i++) {
		if (book.chapters[i].in_toc)
			toc_map[ntoc_map++] = i;
	}
}

static void rebuild_note_map(void)
{
	int i;

	nnote_map = 0;
	if (!notes || !book_loaded)
		return;
	for (i = 0; i < nnotes; i++) {
		if (strcasecmp_ascii(notes[i].loc, book_loc) == 0)
			note_map[nnote_map++] = i;
	}
	if (nnote_map == 0)
		dsel = -1;
	else if (dsel < 0 || dsel >= nnote_map)
		dsel = 0;
}

/* Open dialog state */
#define MAX_DNAMES 64
struct dentry {
	char name[48];
	uint32_t size;
	char kind; /* 0 = epub, 1 = dir, 2 = up ("..") */
};
static struct dentry *dentries = NULL;
static int ndentries = 0;
static char dvol = 'h';
static char ddir[96];

static void dentry_add(const char *name, char kind, uint32_t sz)
{
	int i, j;

	if (!dentries || ndentries >= MAX_DNAMES)
		return;
	if (kind == 0 && !ends_with_ci(name, ".epub"))
		return;
	if (strlen(name) >= sizeof(dentries[0].name))
		return;

	for (i = 0; i < ndentries &&
	     (dentries[i].kind > kind ||
	      (dentries[i].kind == kind && strcmp(dentries[i].name, name) < 0)); i++)
		;
	for (j = ndentries; j > i; j--)
		dentries[j] = dentries[j - 1];
	strcpy(dentries[i].name, name);
	dentries[i].kind = kind;
	dentries[i].size = sz;
	ndentries++;
}

static void hfs_listed(const char *line, void *ctx)
{
	int i, k;
	char isdir;
	uint32_t sz = 0;

	(void)ctx;
	if (line[0] != 'e' || line[1] != '\t')
		return;
	isdir = (line[2] == 'd');
	for (i = 0, k = 0; line[i] && k < 4; i++)
		k += (line[i] == '\t');
	if (k == 4 && !isdir)
		sz = (uint32_t)parse_ulong(line + i, NULL);
	for (; line[i] && k < 5; i++)
		k += (line[i] == '\t');
	if (k == 5 && line[i])
		dentry_add(line + i, isdir ? 1 : 0, sz);
}

static void open_list_refresh(void)
{
	ndentries = 0;
	dsel = -1;
	dtop = 0;

	if (!dentries) {
		dentries = (struct dentry *)malloc(sizeof(struct dentry) * MAX_DNAMES);
		if (!dentries)
			return;
	}

	if (dvol == 'h' || dvol == 'r') {
		static char gbuf[512];
		char dirp[140];
		int fd, n, i;

		dirp[0] = '\0';
		if (dvol == 'h') {
			scat(dirp, "/root");
			if (ddir[0]) {
				size_t dl;
				scat(scat(dirp, "/"), ddir);
				dl = strlen(dirp);
				if (dl > 0 && dirp[dl - 1] == '/')
					dirp[dl - 1] = '\0';
				dentry_add("..", 2, 0);
			}
		} else {
			scat(dirp, "/tmp");
		}
		fd = open(dirp, O_RDONLY | O_DIRECTORY);
		while (fd >= 0 && (n = (int)syscall(SYS_getdents64, fd, gbuf, sizeof(gbuf))) > 0) {
			for (i = 0; i < n; ) {
				unsigned short rl = *(unsigned short *)(gbuf + i + 16);
				unsigned char dt = (unsigned char)gbuf[i + 18];
				const char *nm = gbuf + i + 19;

				if (nm[0] != '.') {
					int isdir = (dt == 4);
					char full[200];
					struct stat st;

					full[0] = '\0';
					scat(scat(scat(full, dirp), "/"), nm);
					if (stat(full, &st) == 0) {
						if (S_ISDIR(st.st_mode)) isdir = 1;
						dentry_add(nm, (dvol == 'h' && isdir) ? 1 : 0, (uint32_t)st.st_size);
					} else {
						dentry_add(nm, (dvol == 'h' && isdir) ? 1 : 0, 0);
					}
				}
				i += rl;
			}
		}
		if (fd >= 0)
			close(fd);
	} else {
		char req[160];
		const char *v = get_hfs_vol();
		if (v[0]) {
			if (ddir[0])
				dentry_add("..", 2, 0);
			req[0] = '\0';
			scat(scat(scat(scat(req, "l\t@0"), v), ":"), ddir);
			nug_disk(req, hfs_listed, NULL);
		}
	}

	if (ndentries > 0)
		dsel = 0;
}

static int dlg_total_items(void)
{
	if (dkind == DLG_OPEN || dkind == DLG_SAVE_OPT) return ndentries;
	if (dkind == DLG_TOC) return ntoc_map;
	if (dkind == DLG_NOTES) return nnote_map;
	return 0;
}

static int trim_progress_cb(int done, int total, int part, void *ctx)
{
	char msg[56], num[16];
	(void)ctx;
	msg[0] = '\0';
	scat(msg, "Converting ");
	fmt_uint(num, (unsigned long)done); scat(msg, num);
	scat(msg, "/");
	fmt_uint(num, (unsigned long)total); scat(msg, num);
	if (part > 1) {
		scat(msg, " (pt ");
		fmt_uint(num, (unsigned long)part); scat(msg, num);
		scat(msg, ")");
	}
	scat(msg, "...");
	busy_update(msg);
	return 0;
}

static void do_convert_and_open(const char *dst_path)
{
	char saved_title[EPUB_TITLE_LEN];
	int err;

	strncpy(saved_title, book.title, sizeof(saved_title) - 1);
	saved_title[sizeof(saved_title) - 1] = '\0';

	busy_show("Converting ", saved_title);
	err = epub_trim_to_file(&book, dst_path, trim_progress_cb, NULL);
	busy_end();

	epub_close(&book);
	bookio_close(&bio);

	if (err != 0) {
		status_err[0] = '\0';
		scat(scat(status_err, "Convert failed: "), epub_trim_strerror(err));
		view_mode = VIEW_LIBRARY;
		draw_library();
		return;
	}

	/* Add newly converted EPUB to Library with its real title and open it */
	bmark_record(dst_path, saved_title, 0, 0, 0);
	prefs_save();
	lib_refresh();
	draw_library();
	open_book(dst_path, 0);
	draw_main();
}

static void draw_dlg(void)
{
	int i;

	if (dwin < 0)
		return;
	nug_fill(dwin, 0, 0, DLG_W, DLG_H, NUG_WHITE);

	if (dkind == DLG_INFO) {
		char buf[96], num[16];
		int y = 14;
		nug_text(dwin, 14, y, NUG_SYSTEM, NUG_TEXT_BLACK, book.title, (int)strlen(book.title));
		y += 22;
		buf[0] = '\0'; scat(scat(buf, "Author: "), book.author);
		nug_text(dwin, 14, y, NUG_MONO, NUG_TEXT_BLACK, buf, (int)strlen(buf));
		y += 18;
		buf[0] = '\0'; scat(buf, "Chapters: "); fmt_uint(num, (unsigned long)(book.ntoc ? book.ntoc : book.nchapters)); scat(buf, num);
		nug_text(dwin, 14, y, NUG_MONO, NUG_TEXT_BLACK, buf, (int)strlen(buf));
		y += 18;
		buf[0] = '\0'; scat(scat(buf, "Current: "), book.chapters[cur_ch].label);
		nug_text(dwin, 14, y, NUG_MONO, NUG_TEXT_BLACK, buf, (int)strlen(buf));
		y += 18;
		buf[0] = '\0'; scat(buf, "File size: "); fmt_uint(num, (unsigned long)(bio.size / 1024u)); scat(scat(buf, num), " KB");
		nug_text(dwin, 14, y, NUG_MONO, NUG_TEXT_BLACK, buf, (int)strlen(buf));
		y += 18;
		buf[0] = '\0'; scat(scat(buf, "Location: "), book_loc);
		nug_text(dwin, 14, y, NUG_MONO, NUG_TEXT_BLACK, buf,
			 (int)(strlen(buf) > 50 ? 50 : strlen(buf)));

		draw_button(dwin, DLG_W - 76, DLG_H - 34, DLG_W - 14, DLG_H - 12, "OK", 1);
		return;
	}

	if (dkind == DLG_CONVERT) {
		const char *l1 = "This EPUB needs to be optimized for NugBook.";
		const char *l2 = "Would you like to convert this EPUB?";
		nug_text(dwin, 16, 22, NUG_SYSTEM, NUG_TEXT_BLACK, l1, (int)strlen(l1));
		nug_text(dwin, 16, 44, NUG_SYSTEM, NUG_TEXT_BLACK, l2, (int)strlen(l2));
		if (book.title[0]) {
			char sub[64];
			sub[0] = '\0';
			scat(scat(sub, "Book: "), book.title);
			nug_text(dwin, 16, 72, NUG_MONO, NUG_TEXT_BLACK, sub,
				 (int)(strlen(sub) > 50 ? 50 : strlen(sub)));
		}
		draw_button(dwin, DLG_W - 150, 108, DLG_W - 86, 130, "No", 0);
		draw_button(dwin, DLG_W - 76, 108, DLG_W - 12, 130, "Yes", 1);
		return;
	}

	if (dkind == DLG_OPEN || dkind == DLG_SAVE_OPT) {
		int bx = 10;
		if (home_mounted()) {
			nug_fill(dwin, bx, 8, bx + 64, 26, dvol == 'h' ? NUG_BLACK : NUG_WHITE);
			nug_frame(dwin, bx, 8, bx + 64, 26);
			nug_text(dwin, bx + 12, 10, NUG_SYSTEM, dvol == 'h' ? NUG_TEXT_WHITE : NUG_TEXT_BLACK, "Home", 4);
			bx += 68;
		}
		if (dkind == DLG_OPEN && get_hfs_vol()[0]) {
			const char *vn = get_hfs_vol();
			int vw = nug_text_w(NUG_SYSTEM, vn, (int)strlen(vn)) + 14;
			if (vw < 60) vw = 60;
			if (vw > 120) vw = 120;
			nug_fill(dwin, bx, 8, bx + vw, 26, dvol == 'p' ? NUG_BLACK : NUG_WHITE);
			nug_frame(dwin, bx, 8, bx + vw, 26);
			nug_text(dwin, bx + 7, 10, NUG_SYSTEM, dvol == 'p' ? NUG_TEXT_WHITE : NUG_TEXT_BLACK, vn, (int)strlen(vn));
			bx += vw + 4;
		}
		nug_fill(dwin, bx, 8, bx + 52, 26, dvol == 'r' ? NUG_BLACK : NUG_WHITE);
		nug_frame(dwin, bx, 8, bx + 52, 26);
		nug_text(dwin, bx + 10, 10, NUG_SYSTEM, dvol == 'r' ? NUG_TEXT_WHITE : NUG_TEXT_BLACK, "RAM", 3);
		if (dkind == DLG_SAVE_OPT) {
			char curp[48];
			curp[0] = '\0';
			scat(curp, dvol == 'h' ? "/root/" : "/tmp/");
			if (dvol == 'h') scat(curp, ddir);
			nug_text(dwin, bx + 60, 11, NUG_MONO, NUG_TEXT_BLACK, curp,
				 (int)(strlen(curp) > 28 ? 28 : strlen(curp)));
		}
	} else if (dkind == DLG_TOC) {
		nug_text(dwin, 10, 10, NUG_SYSTEM, NUG_TEXT_BLACK, "Table of Contents:", 18);
	} else if (dkind == DLG_NOTES) {
		nug_text(dwin, 10, 10, NUG_SYSTEM, NUG_TEXT_BLACK, "Bookmarks & Highlights:", 23);
	}

	/* Scrollable list */
	{
		int lx0 = 10, lx1 = DLG_W - 26;
		int nl = (dkind == DLG_SAVE_OPT) ? 7 : DLG_NL;
		int ly0 = DLG_LY, ly1 = DLG_LY + nl * DLG_LH + 2;
		int total = dlg_total_items();

		nug_frame(dwin, lx0, ly0, lx1, ly1);

		for (i = 0; i < nl; i++) {
			int idx = dtop + i;
			int ry = ly0 + 1 + i * DLG_LH;
			int sel = (idx == dsel);
			char line[64], num[12];

			if (idx >= total)
				break;
			nug_fill(dwin, lx0 + 1, ry, lx1 - 1, ry + DLG_LH, sel ? NUG_BLACK : NUG_WHITE);
			line[0] = '\0';
			if (dkind == DLG_OPEN || dkind == DLG_SAVE_OPT) {
				if (dentries[idx].kind == 2) scat(line, "[..] (Up)");
				else if (dentries[idx].kind == 1) scat(scat(scat(line, "["), dentries[idx].name), "]");
				else scat(line, dentries[idx].name);
			} else if (dkind == DLG_TOC) {
				scat(line, book.chapters[toc_map[idx]].label);
			} else if (dkind == DLG_NOTES) {
				const struct note_entry *ne = &notes[note_map[idx]];
				scat(line, ne->end_off > ne->off ? "[HL] Ch" : "[BM] Ch");
				fmt_uint(num, (unsigned long)(ne->ch + 1));
				scat(line, num);
				scat(line, ": ");
				scat(line, ne->snippet);
			}
			nug_text(dwin, lx0 + 5, ry + 1, NUG_MONO,
				 sel ? NUG_TEXT_WHITE : NUG_TEXT_BLACK,
				 line, (int)(strlen(line) > 48 ? 48 : strlen(line)));
		}

		if (total == 0) {
			const char *none = (dkind == DLG_NOTES) ? "(no bookmarks or highlights yet)" :
					   "(no .epub files here)";
			nug_text(dwin, lx0 + 8, ly0 + 8, NUG_MONO, NUG_TEXT_BLACK, none, (int)strlen(none));
		}

		nug_fill(dwin, lx1, ly0, lx1 + 16, ly1, NUG_GRAY);
		nug_frame(dwin, lx1, ly0, lx1 + 16, ly1);
		nug_fill(dwin, lx1 + 1, ly0 + 1, lx1 + 15, ly0 + 15, NUG_WHITE);
		nug_frame(dwin, lx1, ly0, lx1 + 16, ly0 + 16);
		nug_text(dwin, lx1 + 5, ly0 + 2, NUG_MONO, NUG_TEXT_BLACK, "^", 1);
		nug_fill(dwin, lx1 + 1, ly1 - 15, lx1 + 15, ly1 - 1, NUG_WHITE);
		nug_frame(dwin, lx1, ly1 - 16, lx1 + 16, ly1);
		nug_text(dwin, lx1 + 5, ly1 - 14, NUG_MONO, NUG_TEXT_BLACK, "v", 1);
	}

	if (dkind == DLG_SAVE_OPT) {
		int fy = DLG_LY + 7 * DLG_LH + 12;
		nug_text(dwin, 10, fy + 3, NUG_SYSTEM, NUG_TEXT_BLACK, "Save as:", 8);
		nug_fill(dwin, 74, fy, DLG_W - 12, fy + 18, NUG_WHITE);
		nug_frame(dwin, 74, fy, DLG_W - 12, fy + 18);
		nug_text(dwin, 78, fy + 3, NUG_MONO, NUG_TEXT_BLACK, save_name,
			 (int)(strlen(save_name) > 40 ? 40 : strlen(save_name)));
		/* Caret */
		{
			int cx = 78 + (int)(strlen(save_name) > 40 ? 40 : strlen(save_name)) * 6;
			if (cx < DLG_W - 15)
				nug_fill(dwin, cx, fy + 2, cx + 2, fy + 16, NUG_BLACK);
		}
	}

	if (dkind == DLG_NOTES)
		draw_button(dwin, 10, DLG_H - 34, 78, DLG_H - 12, "Delete", 0);
	draw_button(dwin, DLG_W - 150, DLG_H - 34, DLG_W - 86, DLG_H - 12, "Cancel", 0);
	draw_button(dwin, DLG_W - 76, DLG_H - 34, DLG_W - 12, DLG_H - 12,
		    dkind == DLG_OPEN ? "Open" : dkind == DLG_SAVE_OPT ? "Save" : "Go", 1);
}

static void close_dlg(void)
{
	if (dwin >= 0) {
		nug_close(dwin);
		dwin = -1;
	}
	dkind = DLG_NONE;
}

static void open_dlg(int kind)
{
	const char *title = kind == DLG_OPEN     ? "Open Book" :
			    kind == DLG_TOC      ? "Table of Contents" :
			    kind == DLG_NOTES    ? "Bookmarks & Highlights" :
			    kind == DLG_CONVERT  ? "Optimize EPUB" :
			    kind == DLG_SAVE_OPT ? "Save Optimized EPUB" : "Book Info";
	int dh = (kind == DLG_CONVERT) ? 142 : DLG_H;

	close_dlg();
	dkind = kind;
	if (kind == DLG_OPEN) {
		dvol = home_mounted() ? 'h' : (get_hfs_vol()[0] ? 'p' : 'r');
		ddir[0] = '\0';
		open_list_refresh();
	} else if (kind == DLG_SAVE_OPT) {
		struct stat st;
		dvol = home_mounted() ? 'h' : 'r';
		ddir[0] = '\0';
		if (dvol == 'h' && stat("/root/books", &st) == 0 && S_ISDIR(st.st_mode))
			strcpy(ddir, "books/");
		open_list_refresh();
	} else if (kind == DLG_TOC) {
		int i;
		rebuild_toc_map();
		dsel = 0;
		for (i = 0; i < ntoc_map; i++) {
			if (toc_map[i] <= cur_ch)
				dsel = i;
		}
		dtop = dsel > 3 ? dsel - 3 : 0;
		if (dtop > ntoc_map - DLG_NL)
			dtop = ntoc_map - DLG_NL;
		if (dtop < 0) dtop = 0;
	} else if (kind == DLG_NOTES) {
		dsel = 0;
		dtop = 0;
		rebuild_note_map();
	}
	dwin = nug_window(DLG_W, dh, NUG_REDRAWS, title);
}

static void cancel_convert_if_needed(void)
{
	if (dkind == DLG_CONVERT || dkind == DLG_SAVE_OPT) {
		epub_close(&book);
		bookio_close(&bio);
		book_loaded = 0;
		view_mode = VIEW_LIBRARY;
	}
}

static void dlg_activate_selection(void)
{
	if (dkind == DLG_INFO) {
		close_dlg();
		return;
	}
	if (dkind == DLG_CONVERT) {
		open_dlg(DLG_SAVE_OPT);
		return;
	}
	if (dkind == DLG_SAVE_OPT) {
		char dst[160];
		if (!save_name[0])
			return;
		if (!ends_with_ci(save_name, ".epub") && strlen(save_name) + 5 < sizeof(save_name))
			scat(save_name, ".epub");
		dst[0] = '\0';
		if (dvol == 'h')
			scat(scat(scat(dst, "/root/"), ddir), save_name);
		else
			scat(scat(dst, "/tmp/"), save_name);
		close_dlg();
		do_convert_and_open(dst);
		return;
	}
	if (dkind == DLG_TOC) {
		if (dsel >= 0 && dsel < ntoc_map) {
			int ch = toc_map[dsel];
			close_dlg();
			load_chapter_at(ch, 0);
			draw_main();
		}
		return;
	}
	if (dkind == DLG_NOTES) {
		if (dsel >= 0 && dsel < nnote_map) {
			struct note_entry ne = notes[note_map[dsel]];
			close_dlg();
			load_chapter_at(ne.ch, ne.off);
			draw_main();
		}
		return;
	}
	if (dkind == DLG_OPEN && dsel >= 0 && dsel < ndentries) {
		struct dentry e = dentries[dsel];
		if (e.kind == 2) {
			char sep = (dvol == 'p') ? ':' : '/';
			size_t l = strlen(ddir);
			if (l > 0 && ddir[l - 1] == sep) ddir[--l] = '\0';
			while (l > 0 && ddir[l - 1] != sep) ddir[--l] = '\0';
			open_list_refresh();
			draw_dlg();
		} else if (e.kind == 1) {
			char sep = (dvol == 'p') ? ':' : '/';
			size_t l = strlen(ddir);
			if (l + strlen(e.name) + 2 < sizeof(ddir)) {
				scat(ddir, e.name);
				l = strlen(ddir);
				ddir[l] = sep;
				ddir[l + 1] = '\0';
			}
			open_list_refresh();
			draw_dlg();
		} else {
			char loc[160];
			loc[0] = '\0';
			if (dvol == 'h')
				scat(scat(scat(loc, "/root/"), ddir), e.name);
			else if (dvol == 'r')
				scat(scat(loc, "/tmp/"), e.name);
			else
				scat(scat(scat(scat(scat(loc, "@0"), get_hfs_vol()), ":"), ddir), e.name);
			close_dlg();
			open_book(loc, e.size);
			draw_main();
		}
	}
}

static void handle_dlg_event(const struct nug_event *e)
{
	int total = dlg_total_items();

	if (e->type == NUG_CLOSED) {
		cancel_convert_if_needed();
		close_dlg();
		return;
	}
	if (e->type == NUG_EXPOSE) {
		nug_clip(dwin, e->x, e->y, e->x1, e->y1);
		draw_dlg();
		nug_clip_off();
		return;
	}
	if (e->type == NUG_KEY && e->n > 0) {
		if (e->key[0] == '\r' || e->key[0] == '\n') {
			dlg_activate_selection();
		} else if (e->key[0] == 27 && e->n == 1) {
			cancel_convert_if_needed();
			close_dlg();
		} else if (dkind == DLG_SAVE_OPT && (e->key[0] == '\b' || e->key[0] == 127)) {
			size_t l = strlen(save_name);
			if (l > 0) {
				save_name[l - 1] = '\0';
				draw_dlg();
			}
		} else if (dkind == DLG_SAVE_OPT && e->n == 1 &&
			   (unsigned char)e->key[0] >= 32 && (unsigned char)e->key[0] < 127 &&
			   e->key[0] != '/' && e->key[0] != ':') {
			size_t l = strlen(save_name);
			if (l + 1 < sizeof(save_name)) {
				save_name[l] = e->key[0];
				save_name[l + 1] = '\0';
				draw_dlg();
			}
		} else if (e->n == 3 && e->key[0] == 27 && e->key[1] == '[') {
			int nl = (dkind == DLG_SAVE_OPT) ? 7 : DLG_NL;
			if (e->key[2] == 'A' && dsel > 0) {
				dsel--;
				if (dsel < dtop) dtop = dsel;
				draw_dlg();
			} else if (e->key[2] == 'B' && dsel + 1 < total) {
				dsel++;
				if (dsel >= dtop + nl) dtop = dsel - nl + 1;
				draw_dlg();
			}
		}
		return;
	}
	if (e->type == NUG_DOWN) {
		int x = e->x, y = e->y;

		if (dkind == DLG_CONVERT) {
			if (y >= 106 && y <= 132) {
				if (x >= DLG_W - 78 && x <= DLG_W - 10) {
					open_dlg(DLG_SAVE_OPT);
				} else if (x >= DLG_W - 152 && x <= DLG_W - 84) {
					cancel_convert_if_needed();
					close_dlg();
				}
			}
			return;
		}

		if (y >= DLG_H - 36 && y <= DLG_H - 10) {
			if (x >= DLG_W - 78 && x <= DLG_W - 10) {
				dlg_activate_selection();
				return;
			}
			if (dkind != DLG_INFO && x >= DLG_W - 152 && x <= DLG_W - 84) {
				cancel_convert_if_needed();
				close_dlg();
				return;
			}
			if (dkind == DLG_NOTES && x >= 8 && x <= 80 && dsel >= 0 && dsel < nnote_map) {
				note_delete_idx(note_map[dsel]);
				prefs_save();
				rebuild_note_map();
				draw_dlg();
				draw_main();
				return;
			}
		}
		if (dkind == DLG_INFO)
			return;

		if ((dkind == DLG_OPEN || dkind == DLG_SAVE_OPT) && y >= 8 && y <= 26) {
			int bx = 10;
			if (home_mounted()) {
				if (x >= bx && x < bx + 64) {
					dvol = 'h'; ddir[0] = '\0';
					open_list_refresh(); draw_dlg(); return;
				}
				bx += 68;
			}
			if (dkind == DLG_OPEN && get_hfs_vol()[0]) {
				const char *vn = get_hfs_vol();
				int vw = nug_text_w(NUG_SYSTEM, vn, (int)strlen(vn)) + 14;
				if (vw < 60) vw = 60;
				if (vw > 120) vw = 120;
				if (x >= bx && x < bx + vw) {
					dvol = 'p'; ddir[0] = '\0';
					open_list_refresh(); draw_dlg(); return;
				}
				bx += vw + 4;
			}
			if (x >= bx && x < bx + 52) {
				dvol = 'r'; ddir[0] = '\0';
				open_list_refresh(); draw_dlg(); return;
			}
		}

		{
			int lx0 = 10, lx1 = DLG_W - 26;
			int nl = (dkind == DLG_SAVE_OPT) ? 7 : DLG_NL;
			int ly0 = DLG_LY, ly1 = DLG_LY + nl * DLG_LH + 2;

			if (x >= lx0 && x < lx1 && y >= ly0 && y < ly1) {
				int idx = dtop + (y - ly0 - 1) / DLG_LH;
				if (idx >= 0 && idx < total) {
					dsel = idx;
					if (dkind == DLG_SAVE_OPT) {
						/* Double-click folder to navigate into it */
						if (e->clicks >= 2 && dentries[idx].kind != 0) {
							struct dentry de = dentries[idx];
							if (de.kind == 2) {
								size_t l = strlen(ddir);
								if (l > 0 && ddir[l - 1] == '/') ddir[--l] = '\0';
								while (l > 0 && ddir[l - 1] != '/') ddir[--l] = '\0';
							} else if (de.kind == 1 && strlen(ddir) + strlen(de.name) + 2 < sizeof(ddir)) {
								size_t l;
								scat(ddir, de.name);
								l = strlen(ddir);
								ddir[l] = '/';
								ddir[l + 1] = '\0';
							}
							open_list_refresh();
						}
						draw_dlg();
					} else if (e->clicks >= 2) {
						dlg_activate_selection();
					} else {
						draw_dlg();
					}
				}
				return;
			}
			if (x >= lx1 && x < lx1 + 16 && y >= ly0 && y < ly1) {
				if (y < ly0 + 16) {
					if (dtop > 0) { dtop--; draw_dlg(); }
				} else if (y >= ly1 - 16) {
					if (dtop + nl < total) { dtop++; draw_dlg(); }
				} else if (y < (ly0 + ly1) / 2) {
					dtop -= nl - 1;
					if (dtop < 0) dtop = 0;
					draw_dlg();
				} else {
					dtop += nl - 1;
					if (dtop > total - nl) dtop = total - nl;
					if (dtop < 0) dtop = 0;
					draw_dlg();
				}
			}
		}
	}
}

/* ---- Main window events ---- */

static void handle_sb_click(int for_lib, int y, int drag)
{
	int sy0, sy1, total, vis, top;
	int max_top, ty0, ty1;

	sb_params(for_lib, &sy0, &sy1, &total, &vis, &top);
	max_top = total - vis;
	if (max_top <= 0)
		return;

	if (drag) {
		int track_y0 = sy0 + SB_W;
		int track_y1 = sy1 - SB_W;
		int track_h = track_y1 - track_y0;
		int nt;

		if (track_h <= 0)
			return;
		nt = (int)(((long)(y - track_y0) * max_top) / track_h);
		if (nt < 0) nt = 0;
		if (nt > max_top) nt = max_top;
		if (for_lib) {
			if (nt != lib_top) { lib_top = nt; draw_library(); }
		} else {
			if (nt != top_line) { top_line = nt; draw_main(); }
		}
		return;
	}

	if (y < sy0 + SB_W) {
		scroll_lines(-1);
	} else if (y >= sy1 - SB_W) {
		scroll_lines(1);
	} else {
		sb_thumb_geom(for_lib, &ty0, &ty1);
		if (y < ty0)
			scroll_lines(-(vis > 2 ? vis - 1 : 1));
		else if (y >= ty1)
			scroll_lines(vis > 2 ? vis - 1 : 1);
		else
			sb_dragging = for_lib ? 2 : 1;
	}
}

static void lib_open_selected(void)
{
	if (lib_sel >= 0 && lib_sel < nlib) {
		char loc[160];
		uint32_t sz = lib_items[lib_sel].size;
		strcpy(loc, lib_items[lib_sel].loc);
		open_book(loc, sz);
		draw_main();
	}
}

static void lib_remove_selected(void)
{
	if (view_mode != VIEW_LIBRARY || lib_sel < 0 || lib_sel >= nlib)
		return;
	bmark_remove_loc(lib_items[lib_sel].loc);
	prefs_save();
	lib_refresh();
	update_menus();
	draw_library();
}

static void handle_menu(int id)
{
	switch (id) {
	case M_OPEN:
		open_dlg(DLG_OPEN);
		break;
	case M_LIBRARY:
		if (view_mode == VIEW_READ) {
			close_book_to_library();
			draw_main();
		}
		break;
	case M_REMOVE_LIB:
		lib_remove_selected();
		break;
	case M_INFO:
		if (view_mode == VIEW_READ && book_loaded)
			open_dlg(DLG_INFO);
		break;
	case NUG_MCOPY:
		copy_selection_to_clipboard();
		break;
	case M_NEXT_PG:
		page_next();
		break;
	case M_PREV_PG:
		page_prev();
		break;
	case M_NEXT_CH:
		next_chapter();
		break;
	case M_PREV_CH:
		prev_chapter();
		break;
	case M_TOC:
		if (view_mode == VIEW_READ && book_loaded)
			open_dlg(DLG_TOC);
		break;
	case M_BEGIN:
		if (view_mode == VIEW_READ && book_loaded) {
			load_chapter_at(0, 0);
			draw_main();
		}
		break;
	case M_ADD_BM:
		do_add_bookmark();
		break;
	case M_HIGHLIGHT:
		do_highlight_selection();
		draw_main();
		break;
	case M_UNHIGHLIGHT:
		do_remove_highlight();
		draw_main();
		break;
	case M_NOTES:
		if (view_mode == VIEW_READ && book_loaded)
			open_dlg(DLG_NOTES);
		break;
	case M_FONT0: case M_FONT1: case M_FONT2: case M_FONT3:
		cur_font = id - M_FONT0;
		rewrap_keep_pos();
		update_menus();
		draw_main();
		break;
	case M_DARK:
		dark_mode = !dark_mode;
		prefs_save();
		update_menus();
		draw_main();
		break;
	case M_FULLSCREEN:
		if (view_mode == VIEW_READ && book_loaded) {
			pref_fullscreen = 1;
			prefs_save();
			if (run_fullscreen_reading()) {
				prefs_save();
				nug_close(win);
				_exit(0);
			}
		}
		break;
	}
}

static void handle_key(const char *k, int n)
{
	if (view_mode == VIEW_LIBRARY) {
		if (n == 3 && k[0] == 27 && k[1] == '[') {
			int vis = lib_visible_rows();
			if (k[2] == 'A' && lib_sel > 0) {
				lib_sel--;
				if (lib_sel < lib_top) lib_top = lib_sel;
				draw_main();
			} else if (k[2] == 'B' && lib_sel + 1 < nlib) {
				lib_sel++;
				if (lib_sel >= lib_top + vis) lib_top = lib_sel - vis + 1;
				draw_main();
			}
			return;
		}
		if (n > 0 && (k[0] == '\r' || k[0] == '\n'))
			lib_open_selected();
		else if (n > 0 && (k[0] == '\b' || k[0] == 127))
			lib_remove_selected();
		else if (n > 0 && (k[0] == 'o' || k[0] == 'O'))
			open_dlg(DLG_OPEN);
		else if (n > 0 && (k[0] == 'r' || k[0] == 'R')) {
			lib_refresh();
			update_menus();
			draw_main();
		}
		return;
	}

	/* Reading view keys */
	if (n == 3 && k[0] == 27 && k[1] == '[') {
		if (k[2] == 'A') scroll_lines(-1);
		else if (k[2] == 'B') scroll_lines(1);
		else if (k[2] == 'C') page_next();
		else if (k[2] == 'D') page_prev();
		return;
	}
	if (n == 4 && k[0] == 27 && k[1] == '[' && k[3] == '~') {
		if (k[2] == '5') page_prev();
		else if (k[2] == '6') page_next();
		return;
	}
	if (n <= 0)
		return;
	switch (k[0]) {
	case ' ': case 'j': case 'f':
		page_next();
		break;
	case '\b': case 127: case 'k': case 'b':
		page_prev();
		break;
	case ']': case 'n':
		next_chapter();
		break;
	case '[': case 'p':
		prev_chapter();
		break;
	case 't': case 'T':
		if (book_loaded) open_dlg(DLG_TOC);
		break;
	case 'd': case 'D':
		dark_mode = !dark_mode;
		update_menus();
		draw_main();
		break;
	case '1': case '2': case '3': case '4':
		cur_font = k[0] - '1';
		rewrap_keep_pos();
		update_menus();
		draw_main();
		break;
	case 27: /* Escape: clear selection if active */
		if (has_selection()) {
			clear_selection();
			draw_main();
		}
		break;
	}
}

static void setup_menus(void)
{
	int m_go, m_notes, m_view;

	nug_item(NUG_FILE, "Add Book...", M_OPEN, 'O');
	nug_item(NUG_FILE, "Back to Library", M_LIBRARY, 0);
	nug_item(NUG_FILE, "Remove from Library", M_REMOVE_LIB, 0);
	nug_item(NUG_FILE, "Book Info...", M_INFO, 'I');
	nug_item(NUG_FILE, "-", 0, 0);

	m_go = nug_menu("Go");
	nug_item(m_go, "Next Page", M_NEXT_PG, 0);
	nug_item(m_go, "Previous Page", M_PREV_PG, 0);
	nug_item(m_go, "-", 0, 0);
	nug_item(m_go, "Next Chapter", M_NEXT_CH, 0);
	nug_item(m_go, "Previous Chapter", M_PREV_CH, 0);
	nug_item(m_go, "Table of Contents...", M_TOC, 'T');
	nug_item(m_go, "-", 0, 0);
	nug_item(m_go, "Beginning of Book", M_BEGIN, 0);

	m_notes = nug_menu("Notes");
	nug_item(m_notes, "Add Bookmark", M_ADD_BM, 'B');
	nug_item(m_notes, "Highlight Selection", M_HIGHLIGHT, 'H');
	nug_item(m_notes, "Remove Highlight", M_UNHIGHLIGHT, 0);
	nug_item(m_notes, "-", 0, 0);
	nug_item(m_notes, "Bookmarks & Highlights...", M_NOTES, 'L');

	m_view = nug_menu("View");
	nug_item(m_view, fonts[0].label, M_FONT0, 0);
	nug_item(m_view, fonts[1].label, M_FONT1, 0);
	nug_item(m_view, fonts[2].label, M_FONT2, 0);
	nug_item(m_view, fonts[3].label, M_FONT3, 0);
	nug_item(m_view, "-", 0, 0);
	nug_item(m_view, "Dark Mode", M_DARK, 'D');
	nug_item(m_view, "Full Screen", M_FULLSCREEN, 'F');

	nug_about(
		"NugBook\n"
		"\n"
		"An EPUB ebook reader for Nugget Linux.\n"
		"Library bookshelf, text selection & copy,\n"
		"persistent highlights, bookmarks, and 4 fonts."
	);
	nug_help("NugBook",
		"NugBook Help\n"
		"\n"
		"Library (Main Page):\n"
		"  Lists .epub books in /root/books, /root,\n"
		"  HFS Books, and recent books. Double-click\n"
		"  a book to resume where you left off.\n"
		"  Closing a book (Cmd-W or < Library) returns\n"
		"  to the Library.\n"
		"\n"
		"Mouse in Reading View:\n"
		"  Drag to select text (double-click a word)\n"
		"  Cmd-C       Copy selection to clipboard\n"
		"  Cmd-H       Highlight selected text\n"
		"  Cmd-B       Add bookmark at current spot\n"
		"  Cmd-L       Bookmarks & Highlights list\n"
		"\n"
		"Reading Keys:\n"
		"  Space / Right / j   Next page\n"
		"  Backspace / Left / k  Previous page\n"
		"  Up / Down           Scroll one line\n"
		"  [ / ]               Previous / Next chapter\n"
		"  t (or Cmd-T)        Table of Contents\n"
		"  d (or Cmd-D)        Toggle Dark Mode\n"
		"  1 - 4               Switch font size"
	);
}

/* ---- Standalone Fullscreen Mode (no nugdesk, Linux paths only) ---- */

static volatile sig_atomic_t sa_sig_quit = 0;
static int sa_prev_view = SA_LIBRARY;
static char sa_open_dir[160];
static char sa_conv_dst[160];

static void sa_on_sig(int sig)
{
	(void)sig;
	sa_sig_quit = 1;
}

static void fs_fill_rect(int x0, int y0, int x1, int y1, int black)
{
	int y, x;

	if (!fs_fb)
		return;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > FS_W) x1 = FS_W;
	if (y1 > FS_H) y1 = FS_H;
	for (y = y0; y < y1; y++) {
		unsigned short *row = fs_fb + y * FS_STRIDE_W;
		for (x = x0; x < x1; x++) {
			unsigned short m = (unsigned short)(0x8000u >> (x & 15));
			if (black)
				row[x >> 4] |= m;
			else
				row[x >> 4] &= (unsigned short)~m;
		}
	}
}

static void fs_invert_rect(int x0, int y0, int x1, int y1)
{
	int y, x;

	if (!fs_fb)
		return;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > FS_W) x1 = FS_W;
	if (y1 > FS_H) y1 = FS_H;
	for (y = y0; y < y1; y++) {
		unsigned short *row = fs_fb + y * FS_STRIDE_W;
		for (x = x0; x < x1; x++)
			row[x >> 4] ^= (unsigned short)(0x8000u >> (x & 15));
	}
}

static void fs_frame_rect(int x0, int y0, int x1, int y1)
{
	fs_fill_rect(x0, y0, x1, y0 + 1, 1);
	fs_fill_rect(x0, y1 - 1, x1, y1, 1);
	fs_fill_rect(x0, y0, x0 + 1, y1, 1);
	fs_fill_rect(x1 - 1, y0, x1, y1, 1);
}

static void fs_draw_str_f(int x, int y, const char *s, int max_chars, int bold)
{
	int i;

	if (!fs_fb || !s)
		return;
	for (i = 0; s[i] && i < max_chars; i++) {
		int px = x + i * 6;
		if (px + 6 > FS_W)
			break;
		draw_glyph_into(fs_fb, FS_STRIDE_W, px, y, (unsigned char)s[i],
				bold ? STY_BOLD : 0, 1, 0, 0);
	}
}

static void fs_draw_btn(int x0, int y0, int x1, int y1, const char *label, int def)
{
	int len = (int)strlen(label);
	int tw = len * 6;
	int tx = x0 + (x1 - x0 - tw) / 2;
	int ty = y0 + (y1 - y0 - 13) / 2;

	fs_fill_rect(x0, y0, x1, y1, 0);
	fs_frame_rect(x0, y0, x1, y1);
	if (def)
		fs_frame_rect(x0 - 2, y0 - 2, x1 + 2, y1 + 2);
	if (tx < x0 + 2) tx = x0 + 2;
	fs_draw_str_f(tx, ty, label, (x1 - x0 - 4) / 6, def);
}

static void fs_busy_banner(const char *msg)
{
	int bw = 360, bh = 44;
	int x0 = (FS_W - bw) / 2;
	int y0 = (FS_H - bh) / 2;
	int len, tx;

	if (!fs_fb)
		return;
	fs_cur_hide();
	fs_fill_rect(x0 - 2, y0 - 2, x0 + bw + 2, y0 + bh + 2, 0);
	fs_frame_rect(x0 - 2, y0 - 2, x0 + bw + 2, y0 + bh + 2);
	fs_frame_rect(x0, y0, x0 + bw, y0 + bh);
	len = (int)strlen(msg);
	if (len > (bw - 16) / 6) len = (bw - 16) / 6;
	tx = x0 + (bw - len * 6) / 2;
	fs_draw_str_f(tx, y0 + (bh - 13) / 2, msg, len, 1);
	if (dark_mode)
		fs_invert_rect(x0 - 2, y0 - 2, x0 + bw + 2, y0 + bh + 2);
	fs_cur_show();
}

static void fs_apply_dark_and_cursor(void)
{
	if (dark_mode) {
		int i, total_w = FS_STRIDE_W * FS_H;
		for (i = 0; i < total_w; i++)
			fs_fb[i] ^= 0xffffu;
	}
	fs_cur_show();
}

#define SA_HDR_H   26
#define SA_FOOT_Y  (FS_H - 16)
#define SA_ROW_H   16
#define SA_VIS     18 /* (326 - 28) / 16 = 18 */

static void sa_open_refresh(void)
{
	static char gbuf[512];
	int fd, n, i;

	ndentries = 0;
	dsel = -1;
	dtop = 0;

	if (!dentries) {
		dentries = (struct dentry *)malloc(sizeof(struct dentry) * MAX_DNAMES);
		if (!dentries)
			return;
	}
	if (!sa_open_dir[0])
		strcpy(sa_open_dir, "/");

	if (strcmp(sa_open_dir, "/") != 0)
		dentry_add("..", 2, 0);

	fd = open(sa_open_dir, O_RDONLY | O_DIRECTORY);
	while (fd >= 0 && (n = (int)syscall(SYS_getdents64, fd, gbuf, sizeof(gbuf))) > 0) {
		for (i = 0; i < n; ) {
			unsigned short rl = *(unsigned short *)(gbuf + i + 16);
			unsigned char dt = (unsigned char)gbuf[i + 18];
			const char *nm = gbuf + i + 19;

			if (nm[0] != '.') {
				int isdir = (dt == 4);
				char full[240];
				struct stat st;

				full[0] = '\0';
				scat(full, sa_open_dir);
				if (strcmp(sa_open_dir, "/") != 0)
					scat(full, "/");
				scat(full, nm);
				if (stat(full, &st) == 0) {
					if (S_ISDIR(st.st_mode)) isdir = 1;
					dentry_add(nm, isdir ? 1 : 0, (uint32_t)st.st_size);
				} else {
					dentry_add(nm, isdir ? 1 : 0, 0);
				}
			}
			i += rl;
		}
	}
	if (fd >= 0)
		close(fd);
	if (ndentries > 0)
		dsel = 0;
}

static void sa_init_open_dir(void)
{
	if (access("/root/Books", R_OK | X_OK) == 0)
		strcpy(sa_open_dir, "/root/Books");
	else if (access("/root/books", R_OK | X_OK) == 0)
		strcpy(sa_open_dir, "/root/books");
	else if (access("/root", R_OK | X_OK) == 0)
		strcpy(sa_open_dir, "/root");
	else if (!getcwd(sa_open_dir, sizeof(sa_open_dir)))
		strcpy(sa_open_dir, "/");
}

static void sa_prepare_conv_dst(void)
{
	const char *slash = strrchr(conv_src_loc, '/');
	size_t dlen = slash ? (size_t)(slash - conv_src_loc + 1) : 0;

	sa_conv_dst[0] = '\0';
	if (dlen > 0 && dlen + strlen(save_name) + 1 < sizeof(sa_conv_dst)) {
		char dir[160];
		memcpy(dir, conv_src_loc, dlen);
		dir[dlen] = '\0';
		if (access(dir, W_OK) == 0) {
			scat(sa_conv_dst, dir);
			scat(sa_conv_dst, save_name);
			return;
		}
	}
	if (access("/root", W_OK) == 0)
		scat(scat(sa_conv_dst, "/root/"), save_name);
	else
		scat(scat(sa_conv_dst, "/tmp/"), save_name);
}

static void sa_draw_library(void)
{
	int i;

	if (!fs_fb)
		return;
	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	/* Header bar */
	fs_draw_str_f(8, 6, "NugBook - Library", 20, 1);
	fs_draw_btn(290, 3, 360, 22, "Open...", 0);
	fs_draw_btn(366, 3, 436, 22, "Remove", 0);
	fs_draw_btn(442, 3, 506, 22, "Quit", 0);
	fs_fill_rect(0, SA_HDR_H - 1, FS_W, SA_HDR_H, 1);

	if (nlib == 0) {
		fs_draw_str_f(16, 120, "No books in your Library yet.", 60, 1);
		fs_draw_str_f(16, 140, "Press O or click [Open...] to browse for .epub files.", 75, 0);
	} else {
		for (i = 0; i < SA_VIS; i++) {
			int idx = lib_top + i;
			int ry = SA_HDR_H + 2 + i * SA_ROW_H;
			const struct bmark *bm;
			char right[16], num[16];
			int rlen;

			if (idx >= nlib)
				break;
			right[0] = '\0';
			bm = bmark_lookup(lib_items[idx].loc);
			if (bm) {
				fmt_uint(num, (unsigned long)bm->pct);
				scat(scat(right, num), "%");
			}
			rlen = (int)strlen(right);
			fs_draw_str_f(10, ry + 1, lib_items[idx].name,
				      (FS_W - 28 - rlen * 6) / 6, 0);
			if (rlen > 0)
				fs_draw_str_f(FS_W - 10 - rlen * 6, ry + 1, right, rlen, 0);
			if (idx == lib_sel)
				fs_invert_rect(2, ry, FS_W - 2, ry + SA_ROW_H);
		}
	}

	/* Footer */
	fs_fill_rect(0, SA_FOOT_Y, FS_W, SA_FOOT_Y + 1, 1);
	if (status_err[0]) {
		fs_draw_str_f(6, SA_FOOT_Y + 2, status_err, 82, 1);
	} else {
		fs_draw_str_f(6, SA_FOOT_Y + 2,
			      "Enter:Open  O:Browse  Del:Remove  D:Dark  Q:Quit", 82, 0);
	}

	fs_apply_dark_and_cursor();
}

static void sa_draw_open(void)
{
	int i;
	const char *pdisp;

	if (!fs_fb)
		return;
	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	/* Header with Linux directory tabs */
	fs_draw_btn(6, 3, 56, 22, "Home", strncmp(sa_open_dir, "/root", 5) == 0);
	fs_draw_btn(62, 3, 112, 22, "/tmp", strncmp(sa_open_dir, "/tmp", 4) == 0);
	fs_draw_btn(118, 3, 152, 22, "/", strcmp(sa_open_dir, "/") == 0);

	pdisp = sa_open_dir;
	if (strlen(pdisp) > 44)
		pdisp = sa_open_dir + strlen(sa_open_dir) - 44;
	fs_draw_str_f(160, 6, pdisp, 45, 0);
	fs_draw_btn(442, 3, 506, 22, "Cancel", 0);
	fs_fill_rect(0, SA_HDR_H - 1, FS_W, SA_HDR_H, 1);

	if (ndentries == 0) {
		fs_draw_str_f(16, 120, "(No .epub files or folders here)", 60, 0);
	} else {
		for (i = 0; i < SA_VIS; i++) {
			int idx = dtop + i;
			int ry = SA_HDR_H + 2 + i * SA_ROW_H;
			char line[80], right[20], num[16];
			int rlen;

			if (idx >= ndentries)
				break;
			line[0] = '\0';
			right[0] = '\0';
			if (dentries[idx].kind == 2) {
				scat(line, ".. (Up)");
			} else if (dentries[idx].kind == 1) {
				scat(scat(scat(line, "["), dentries[idx].name), "/]");
			} else {
				scat(line, dentries[idx].name);
				if (dentries[idx].size > 0) {
					unsigned long kb = (dentries[idx].size + 1023u) / 1024u;
					fmt_uint(num, kb);
					scat(scat(right, num), " KB");
				}
			}
			rlen = (int)strlen(right);
			fs_draw_str_f(10, ry + 1, line, (FS_W - 28 - rlen * 6) / 6,
				      dentries[idx].kind != 0);
			if (rlen > 0)
				fs_draw_str_f(FS_W - 10 - rlen * 6, ry + 1, right, rlen, 0);
			if (idx == dsel)
				fs_invert_rect(2, ry, FS_W - 2, ry + SA_ROW_H);
		}
	}

	fs_fill_rect(0, SA_FOOT_Y, FS_W, SA_FOOT_Y + 1, 1);
	fs_draw_str_f(6, SA_FOOT_Y + 2,
		      "Up/Dn:Select  Enter:Open  Bksp:Up  Tab:Home/tmp  Esc:Cancel", 82, 0);

	fs_apply_dark_and_cursor();
}

static void sa_draw_toc(void)
{
	int i;

	if (!fs_fb)
		return;
	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	fs_draw_str_f(8, 6, "Table of Contents", 30, 1);
	fs_draw_btn(442, 3, 506, 22, "Back", 0);
	fs_fill_rect(0, SA_HDR_H - 1, FS_W, SA_HDR_H, 1);

	for (i = 0; i < SA_VIS; i++) {
		int idx = dtop + i;
		int ry = SA_HDR_H + 2 + i * SA_ROW_H;
		int ch;
		char line[84], num[16];

		if (idx >= ntoc_map)
			break;
		ch = toc_map[idx];
		line[0] = '\0';
		fmt_uint(num, (unsigned long)book.chapters[ch].disp_num);
		scat(scat(scat(line, num), ". "), book.chapters[ch].label);
		fs_draw_str_f(10, ry + 1, line, 80, ch == cur_ch);
		if (idx == dsel)
			fs_invert_rect(2, ry, FS_W - 2, ry + SA_ROW_H);
	}

	fs_fill_rect(0, SA_FOOT_Y, FS_W, SA_FOOT_Y + 1, 1);
	fs_draw_str_f(6, SA_FOOT_Y + 2, "Up/Dn:Select  Enter:Go to Chapter  Esc:Back", 82, 0);

	fs_apply_dark_and_cursor();
}

static void sa_draw_notes(void)
{
	int i;

	if (!fs_fb)
		return;
	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	fs_draw_str_f(8, 6, "Bookmarks & Highlights", 32, 1);
	fs_draw_btn(366, 3, 436, 22, "Delete", 0);
	fs_draw_btn(442, 3, 506, 22, "Back", 0);
	fs_fill_rect(0, SA_HDR_H - 1, FS_W, SA_HDR_H, 1);

	if (nnote_map == 0) {
		fs_draw_str_f(16, 120, "No bookmarks or highlights for this book yet.", 64, 0);
		fs_draw_str_f(16, 140, "Press B to bookmark, or select text and press H to highlight.", 75, 0);
	} else {
		for (i = 0; i < SA_VIS; i++) {
			int idx = dtop + i;
			int ry = SA_HDR_H + 2 + i * SA_ROW_H;
			const struct note_entry *ne;
			char line[84], num[16];

			if (idx >= nnote_map)
				break;
			ne = &notes[note_map[idx]];
			line[0] = '\0';
			scat(line, ne->end_off > ne->off ? "[H] Ch " : "[B] Ch ");
			fmt_uint(num, (unsigned long)(ne->ch < book.nchapters ?
						      book.chapters[ne->ch].disp_num : ne->ch + 1));
			scat(scat(scat(line, num), ": "), ne->snippet);
			fs_draw_str_f(10, ry + 1, line, 80, 0);
			if (idx == dsel)
				fs_invert_rect(2, ry, FS_W - 2, ry + SA_ROW_H);
		}
	}

	fs_fill_rect(0, SA_FOOT_Y, FS_W, SA_FOOT_Y + 1, 1);
	fs_draw_str_f(6, SA_FOOT_Y + 2, "Enter:Jump  Del:Delete  Esc:Back", 82, 0);

	fs_apply_dark_and_cursor();
}

static void sa_draw_info(void)
{
	int x0 = 46, y0 = 64, x1 = FS_W - 46, y1 = FS_H - 64;
	char buf[96], num[16];
	int y = y0 + 18;

	if (!fs_fb)
		return;
	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	fs_frame_rect(x0 - 2, y0 - 2, x1 + 2, y1 + 2);
	fs_frame_rect(x0, y0, x1, y1);

	fs_draw_str_f(x0 + 16, y, book.title[0] ? book.title : "(Untitled)", 64, 1);
	y += 24;
	buf[0] = '\0'; scat(scat(buf, "Author:   "), book.author[0] ? book.author : "(Unknown)");
	fs_draw_str_f(x0 + 16, y, buf, 64, 0);
	y += 20;
	buf[0] = '\0'; scat(buf, "Chapters: ");
	fmt_uint(num, (unsigned long)(book.ntoc ? book.ntoc : book.nchapters));
	scat(buf, num);
	fs_draw_str_f(x0 + 16, y, buf, 64, 0);
	y += 20;
	buf[0] = '\0'; scat(buf, "Text:     ");
	fmt_uint(num, (unsigned long)((book.total_uncomp + 1023u) / 1024u));
	scat(scat(buf, num), " KB");
	fs_draw_str_f(x0 + 16, y, buf, 64, 0);
	y += 20;
	buf[0] = '\0'; scat(scat(buf, "File:     "), book_loc);
	fs_draw_str_f(x0 + 16, y, buf, 64, 0);

	fs_draw_btn(x1 - 84, y1 - 32, x1 - 14, y1 - 10, "Close", 1);

	fs_apply_dark_and_cursor();
}

static void sa_draw_convert(void)
{
	int x0 = 36, y0 = 84, x1 = FS_W - 36, y1 = FS_H - 84;
	char buf[96];

	if (!fs_fb)
		return;
	fs_cur_shown = 0;
	memset(fs_fb, 0, (size_t)FS_STRIDE_W * FS_H * 2u);

	fs_frame_rect(x0 - 2, y0 - 2, x1 + 2, y1 + 2);
	fs_frame_rect(x0, y0, x1, y1);

	fs_draw_str_f(x0 + 16, y0 + 16, "Optimize EPUB for NugBook?", 66, 1);
	fs_draw_str_f(x0 + 16, y0 + 40,
		      "This EPUB contains images, fonts, CSS, or large chapters.", 66, 0);
	fs_draw_str_f(x0 + 16, y0 + 58,
		      "NugBook can create a fast, trimmed copy:", 66, 0);
	buf[0] = '\0';
	scat(buf, sa_conv_dst);
	fs_draw_str_f(x0 + 16, y0 + 80, buf, 66, 1);

	fs_draw_btn(x1 - 180, y1 - 34, x1 - 104, y1 - 12, "Cancel", 0);
	fs_draw_btn(x1 - 94, y1 - 34, x1 - 14, y1 - 12, "Optimize", 1);

	fs_apply_dark_and_cursor();
}

static void sa_redraw(void)
{
	switch (sa_view) {
	case SA_LIBRARY: sa_draw_library(); break;
	case SA_READ:    draw_fullscreen_page(NULL); break;
	case SA_OPEN:    sa_draw_open(); break;
	case SA_TOC:     sa_draw_toc(); break;
	case SA_NOTES:   sa_draw_notes(); break;
	case SA_INFO:    sa_draw_info(); break;
	case SA_CONVERT: sa_draw_convert(); break;
	}
}

static void sa_open_book_path(const char *path, uint32_t sz)
{
	sa_need_convert = 0;
	status_err[0] = '\0';
	if (open_book(path, sz) != 0) {
		sa_view = SA_LIBRARY;
		lib_refresh();
		sa_redraw();
		return;
	}
	if (sa_need_convert) {
		sa_prepare_conv_dst();
		sa_view = SA_CONVERT;
		sa_redraw();
		return;
	}
	sa_view = SA_READ;
	rewrap_keep_pos();
	sa_redraw();
}

static void sa_do_convert(void)
{
	char saved_title[EPUB_TITLE_LEN];
	int err;

	strncpy(saved_title, book.title, sizeof(saved_title) - 1);
	saved_title[sizeof(saved_title) - 1] = '\0';

	busy_show("Converting ", saved_title);
	err = epub_trim_to_file(&book, sa_conv_dst, trim_progress_cb, NULL);
	busy_end();

	epub_close(&book);
	bookio_close(&bio);
	sa_need_convert = 0;

	if (err != 0) {
		status_err[0] = '\0';
		scat(scat(status_err, "Convert failed: "), epub_trim_strerror(err));
		sa_view = SA_LIBRARY;
		lib_refresh();
		sa_redraw();
		return;
	}

	bmark_record(sa_conv_dst, saved_title, 0, 0, 0);
	prefs_save();
	lib_refresh();
	sa_open_book_path(sa_conv_dst, 0);
}

static void sa_open_activate(void)
{
	struct dentry e;

	if (dsel < 0 || dsel >= ndentries)
		return;
	e = dentries[dsel];
	if (e.kind == 2) {
		char *sl = strrchr(sa_open_dir, '/');
		if (!sl || sl == sa_open_dir)
			strcpy(sa_open_dir, "/");
		else
			*sl = '\0';
		sa_open_refresh();
		sa_redraw();
	} else if (e.kind == 1) {
		size_t l = strlen(sa_open_dir);
		if (l + strlen(e.name) + 2 < sizeof(sa_open_dir)) {
			if (strcmp(sa_open_dir, "/") != 0)
				scat(sa_open_dir, "/");
			scat(sa_open_dir, e.name);
		}
		sa_open_refresh();
		sa_redraw();
	} else {
		char full[240];
		full[0] = '\0';
		scat(full, sa_open_dir);
		if (strcmp(sa_open_dir, "/") != 0)
			scat(full, "/");
		scat(full, e.name);
		sa_open_book_path(full, e.size);
	}
}

static int run_standalone(int argc, char **argv)
{
	struct fb_fix_screeninfo fix;
	unsigned long alt = 0;
	int used_alt = 0;
	size_t mapped_len = 0;
	int vt_fd = -1;
	struct termios saved_term;
	int have_term = 0;
	int kfd = -1;
	int mfd = -1;
	int prev_down = 0;
	int click_ticks = 999;
	int last_cx = -100, last_cy = -100;
	int quit = 0;

	fbfd = open("/dev/fb0", O_RDWR);
	if (fbfd < 0 || ioctl(fbfd, FBIOGET_FSCREENINFO, &fix) != 0) {
		static const char err[] = "nugbook: cannot open /dev/fb0\n";
		(void)write(2, err, sizeof(err) - 1);
		if (fbfd >= 0) { close(fbfd); fbfd = -1; }
		return 1;
	}

	if (ioctl(fbfd, MACPLUSFB_ALT, &alt) == 0 && alt) {
		fs_fb = (unsigned short *)alt;
		used_alt = 1;
	} else {
		void *m = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
		if (m == MAP_FAILED) {
			static const char err[] = "nugbook: cannot map /dev/fb0\n";
			(void)write(2, err, sizeof(err) - 1);
			close(fbfd);
			fbfd = -1;
			return 1;
		}
		fs_fb = (unsigned short *)m;
		mapped_len = fix.smem_len;
	}

	if (isatty(0) && tcgetattr(0, &saved_term) == 0) {
		struct termios raw = saved_term;
		have_term = 1;
		cfmakeraw(&raw);
		tcsetattr(0, TCSANOW, &raw);
	}
	vt_fd = open("/dev/tty0", O_RDWR);
	if (vt_fd >= 0)
		ioctl(vt_fd, KDSETMODE, KD_GRAPHICS);

	{
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = sa_on_sig;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
	}

	bookio_init(&bio);
	epub_init(&book);
	epub_chapter_init(&chap);
	layout_init(&lay);

	in_fullscreen = 1;
	prefs_load();
	update_metrics();
	lib_refresh();
	sa_init_open_dir();

	/* Open /dev/input/mice so the kernel enables mouse polling (mouse_open) */
	mfd = open("/dev/input/mice", O_RDONLY | O_NONBLOCK);

	/* Seed kernel mouse baseline */
	{
		int d1, d2, d3, d4;
		nug_mouse(&d1, &d2, &d3, &d4);
		prev_down = d3;
	}

	if (used_alt)
		ioctl(fbfd, MACPLUSFB_PAGE, 1);

	kfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
	if (kfd >= 0)
		ioctl(kfd, EVIOCGRAB, 1);

	if (argc > 1 && argv[1][0]) {
		char argpath[240];
		if (argv[1][0] == '/') {
			strncpy(argpath, argv[1], sizeof(argpath) - 1);
			argpath[sizeof(argpath) - 1] = '\0';
		} else {
			char cwd[160];
			argpath[0] = '\0';
			if (getcwd(cwd, sizeof(cwd))) {
				scat(argpath, cwd);
				if (strcmp(cwd, "/") != 0)
					scat(argpath, "/");
			}
			scat(argpath, argv[1]);
		}
		sa_open_book_path(argpath, 0);
	} else {
		sa_view = SA_LIBRARY;
		sa_redraw();
	}

	while (!quit && !sa_sig_quit) {
		struct pollfd pfds[2];
		int nfds = 0, ki = -1, mi = -1;
		int dx = 0, dy = 0, mdown = 0, mpress = 0;

		if (kfd >= 0) {
			ki = nfds;
			pfds[nfds].fd = kfd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}
		if (mfd >= 0) {
			mi = nfds;
			pfds[nfds].fd = mfd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}
		if (nfds > 0)
			(void)poll(pfds, (nfds_t)nfds, 16);
		else
			(void)poll(NULL, 0, 16);

		if (mi >= 0 && (pfds[mi].revents & POLLIN)) {
			char mbuf[64];
			while (read(mfd, mbuf, sizeof(mbuf)) > 0)
				;
		}
		if (click_ticks < 999)
			click_ticks++;

		/* Mouse handling */
		if (nug_mouse(&dx, &dy, &mdown, &mpress)) {
			int moved = (dx != 0 || dy != 0);

			if (moved) {
				fs_cur_hide();
				fs_mx += dx;
				fs_my += dy;
				if (fs_mx < 0) fs_mx = 0;
				if (fs_mx >= FS_W) fs_mx = FS_W - 1;
				if (fs_my < 0) fs_my = 0;
				if (fs_my >= FS_H) fs_my = FS_H - 1;

				if (sa_view == SA_READ && sel_dragging && fs_my < SA_FOOT_Y) {
					uint32_t off = 0;
					if (fs_xy_to_offset(fs_mx, fs_my, &off)) {
						uint32_t na = off < sel_anchor ? off : sel_anchor;
						uint32_t nb = off < sel_anchor ? sel_anchor : off;
						fs_apply_selection(na < nb, na, nb);
					}
				}
				fs_cur_show();
			}

			if ((mdown && !prev_down) || mpress > 0) {
				int dbl = (click_ticks <= 22 &&
					   fs_mx - last_cx >= -4 && fs_mx - last_cx <= 4 &&
					   fs_my - last_cy >= -4 && fs_my - last_cy <= 4);
				click_ticks = 0;
				last_cx = fs_mx;
				last_cy = fs_my;

				if (sa_view == SA_READ) {
					if (fs_my >= SA_FOOT_Y) {
						if (fs_mx < 64) {
							close_book_to_library();
							sa_view = SA_LIBRARY;
							sa_redraw();
						} else if (fs_mx > FS_W - 48) {
							quit = 1;
						}
					} else {
						uint32_t off = 0;
						if (fs_xy_to_offset(fs_mx, fs_my, &off)) {
							if (dbl) {
								uint32_t wa = off, wb = off;
								if (chap.text && chap.len > 0) {
									if (wa >= chap.len) wa = chap.len - 1;
									if (is_word_char(chap.text[wa])) {
										while (wa > 0 && is_word_char(chap.text[wa - 1])) wa--;
										wb = wa;
										while (wb < chap.len && is_word_char(chap.text[wb])) wb++;
									}
								}
								fs_apply_selection(wa < wb, wa, wb);
								sel_dragging = 0;
							} else {
								sel_anchor = off;
								fs_apply_selection(0, 0, 0);
								sel_dragging = 1;
							}
						}
					}
				} else if (sa_view == SA_LIBRARY) {
					if (fs_my < SA_HDR_H) {
						if (fs_mx >= 290 && fs_mx <= 360) {
							sa_prev_view = SA_LIBRARY;
							sa_open_refresh();
							sa_view = SA_OPEN;
							sa_redraw();
						} else if (fs_mx >= 366 && fs_mx <= 436) {
							if (lib_sel >= 0 && lib_sel < nlib) {
								bmark_remove_loc(lib_items[lib_sel].loc);
								prefs_save();
								lib_refresh();
								sa_redraw();
							}
						} else if (fs_mx >= 442 && fs_mx <= 506) {
							quit = 1;
						}
					} else if (fs_my >= SA_HDR_H + 2 && fs_my < SA_FOOT_Y) {
						int idx = lib_top + (fs_my - SA_HDR_H - 2) / SA_ROW_H;
						if (idx >= 0 && idx < nlib) {
							lib_sel = idx;
							if (dbl)
								sa_open_book_path(lib_items[idx].loc, lib_items[idx].size);
							else
								sa_redraw();
						}
					}
				} else if (sa_view == SA_OPEN) {
					if (fs_my < SA_HDR_H) {
						if (fs_mx >= 6 && fs_mx <= 56) {
							strcpy(sa_open_dir, "/root");
							sa_open_refresh();
							sa_redraw();
						} else if (fs_mx >= 62 && fs_mx <= 112) {
							strcpy(sa_open_dir, "/tmp");
							sa_open_refresh();
							sa_redraw();
						} else if (fs_mx >= 118 && fs_mx <= 152) {
							strcpy(sa_open_dir, "/");
							sa_open_refresh();
							sa_redraw();
						} else if (fs_mx >= 442 && fs_mx <= 506) {
							sa_view = sa_prev_view;
							sa_redraw();
						}
					} else if (fs_my >= SA_HDR_H + 2 && fs_my < SA_FOOT_Y) {
						int idx = dtop + (fs_my - SA_HDR_H - 2) / SA_ROW_H;
						if (idx >= 0 && idx < ndentries) {
							dsel = idx;
							if (dbl)
								sa_open_activate();
							else
								sa_redraw();
						}
					}
				} else if (sa_view == SA_TOC) {
					if (fs_my < SA_HDR_H && fs_mx >= 442 && fs_mx <= 506) {
						sa_view = SA_READ;
						sa_redraw();
					} else if (fs_my >= SA_HDR_H + 2 && fs_my < SA_FOOT_Y) {
						int idx = dtop + (fs_my - SA_HDR_H - 2) / SA_ROW_H;
						if (idx >= 0 && idx < ntoc_map) {
							dsel = idx;
							if (dbl) {
								int ch = toc_map[idx];
								sa_view = SA_READ;
								load_chapter_at(ch, 0);
								sa_redraw();
							} else {
								sa_redraw();
							}
						}
					}
				} else if (sa_view == SA_NOTES) {
					if (fs_my < SA_HDR_H) {
						if (fs_mx >= 366 && fs_mx <= 436 && dsel >= 0 && dsel < nnote_map) {
							note_delete_idx(note_map[dsel]);
							prefs_save();
							rebuild_note_map();
							sa_redraw();
						} else if (fs_mx >= 442 && fs_mx <= 506) {
							sa_view = SA_READ;
							sa_redraw();
						}
					} else if (fs_my >= SA_HDR_H + 2 && fs_my < SA_FOOT_Y) {
						int idx = dtop + (fs_my - SA_HDR_H - 2) / SA_ROW_H;
						if (idx >= 0 && idx < nnote_map) {
							dsel = idx;
							if (dbl) {
								struct note_entry ne = notes[note_map[idx]];
								sa_view = SA_READ;
								load_chapter_at(ne.ch, ne.off);
								sa_redraw();
							} else {
								sa_redraw();
							}
						}
					}
				} else if (sa_view == SA_INFO) {
					sa_view = SA_READ;
					sa_redraw();
				} else if (sa_view == SA_CONVERT) {
					int x1 = FS_W - 36, y1 = FS_H - 84;
					if (fs_my >= y1 - 34 && fs_my <= y1 - 12) {
						if (fs_mx >= x1 - 94 && fs_mx <= x1 - 14) {
							sa_do_convert();
						} else if (fs_mx >= x1 - 180 && fs_mx <= x1 - 104) {
							epub_close(&book);
							bookio_close(&bio);
							book_loaded = 0;
							sa_need_convert = 0;
							sa_view = SA_LIBRARY;
							sa_redraw();
						}
					}
				}
			} else if (!mdown && prev_down) {
				if (sa_view == SA_READ && sel_dragging) {
					sel_dragging = 0;
					if (sel_a == sel_b)
						fs_apply_selection(0, 0, 0);
				}
			}
			prev_down = mdown;
		}

		/* Keyboard handling */
		if (ki >= 0 && (pfds[ki].revents & POLLIN)) {
			struct input_event iev[16];
			ssize_t n = read(kfd, iev, sizeof(iev));
			int i, cnt = (int)(n / (ssize_t)sizeof(iev[0]));

			for (i = 0; i < cnt && !quit; i++) {
				unsigned short code = iev[i].code;
				if (iev[i].type != EV_KEY || (iev[i].value != 1 && iev[i].value != 2))
					continue;

				if (sa_view == SA_READ) {
					switch (code) {
					case KEY_Q:
					case KEY_ESC:
						quit = 1;
						break;
					case KEY_W:
						close_book_to_library();
						sa_view = SA_LIBRARY;
						sa_redraw();
						break;
					case KEY_SPACE:
					case KEY_RIGHT:
					case KEY_PAGEDOWN:
					case KEY_J:
						clear_selection();
						fs_scroll_lines(rows > 2 ? rows - 1 : 1);
						break;
					case KEY_BACKSPACE:
					case KEY_LEFT:
					case KEY_PAGEUP:
					case KEY_K:
						clear_selection();
						fs_scroll_lines(-(rows > 2 ? rows - 1 : 1));
						break;
					case KEY_DOWN:
						fs_scroll_lines(1);
						break;
					case KEY_UP:
						fs_scroll_lines(-1);
						break;
					case KEY_RIGHTBRACE:
					case KEY_N: {
						int nxt = find_next_toc_ch(cur_ch);
						if (nxt >= 0) {
							load_chapter_at(nxt, 0);
							draw_fullscreen_page(NULL);
						}
						break;
					}
					case KEY_LEFTBRACE:
					case KEY_P: {
						int prv = find_prev_toc_ch(cur_ch);
						if (prv >= 0) {
							load_chapter_at(prv, 0);
							draw_fullscreen_page(NULL);
						}
						break;
					}
					case KEY_D:
						dark_mode = !dark_mode;
						prefs_save();
						draw_fullscreen_page(NULL);
						break;
					case KEY_C:
						if (has_selection()) {
							copy_selection_to_clipboard();
							draw_fullscreen_page("Copied to clipboard");
						}
						break;
					case KEY_H:
						if (has_selection()) {
							do_highlight_selection();
							draw_fullscreen_page("Highlighted!");
						}
						break;
					case KEY_U:
						if (has_selection()) {
							do_remove_highlight();
							draw_fullscreen_page("Highlight removed");
						}
						break;
					case KEY_B:
						do_add_bookmark();
						draw_fullscreen_page("Bookmarked!");
						break;
					case KEY_T: {
						int j;
						rebuild_toc_map();
						dsel = 0;
						for (j = 0; j < ntoc_map; j++) {
							if (toc_map[j] <= cur_ch)
								dsel = j;
						}
						dtop = dsel - SA_VIS / 2;
						if (dtop < 0) dtop = 0;
						sa_view = SA_TOC;
						sa_redraw();
						break;
					}
					case KEY_L:
						dsel = 0;
						dtop = 0;
						rebuild_note_map();
						sa_view = SA_NOTES;
						sa_redraw();
						break;
					case KEY_I:
						sa_view = SA_INFO;
						sa_redraw();
						break;
					case KEY_O:
						sa_prev_view = SA_READ;
						sa_open_refresh();
						sa_view = SA_OPEN;
						sa_redraw();
						break;
					case KEY_1: case KEY_2: case KEY_3: case KEY_4:
						cur_font = (int)(code - KEY_1);
						rewrap_keep_pos();
						prefs_save();
						draw_fullscreen_page(NULL);
						break;
					}
				} else if (sa_view == SA_LIBRARY) {
					switch (code) {
					case KEY_Q:
					case KEY_ESC:
						quit = 1;
						break;
					case KEY_UP:
					case KEY_K:
						if (lib_sel > 0) {
							lib_sel--;
							if (lib_sel < lib_top) lib_top = lib_sel;
							sa_redraw();
						}
						break;
					case KEY_DOWN:
					case KEY_J:
						if (lib_sel + 1 < nlib) {
							lib_sel++;
							if (lib_sel >= lib_top + SA_VIS) lib_top = lib_sel - SA_VIS + 1;
							sa_redraw();
						}
						break;
					case KEY_ENTER:
					case KEY_SPACE:
						if (lib_sel >= 0 && lib_sel < nlib)
							sa_open_book_path(lib_items[lib_sel].loc, lib_items[lib_sel].size);
						break;
					case KEY_O:
						sa_prev_view = SA_LIBRARY;
						sa_open_refresh();
						sa_view = SA_OPEN;
						sa_redraw();
						break;
					case KEY_BACKSPACE:
					case KEY_DELETE:
						if (lib_sel >= 0 && lib_sel < nlib) {
							bmark_remove_loc(lib_items[lib_sel].loc);
							prefs_save();
							lib_refresh();
							sa_redraw();
						}
						break;
					case KEY_D:
						dark_mode = !dark_mode;
						prefs_save();
						sa_redraw();
						break;
					}
				} else if (sa_view == SA_OPEN) {
					switch (code) {
					case KEY_ESC:
					case KEY_Q:
						sa_view = sa_prev_view;
						sa_redraw();
						break;
					case KEY_UP:
					case KEY_K:
						if (dsel > 0) {
							dsel--;
							if (dsel < dtop) dtop = dsel;
							sa_redraw();
						}
						break;
					case KEY_DOWN:
					case KEY_J:
						if (dsel + 1 < ndentries) {
							dsel++;
							if (dsel >= dtop + SA_VIS) dtop = dsel - SA_VIS + 1;
							sa_redraw();
						}
						break;
					case KEY_ENTER:
					case KEY_RIGHT:
						sa_open_activate();
						break;
					case KEY_BACKSPACE:
					case KEY_LEFT:
						if (strcmp(sa_open_dir, "/") != 0) {
							char *sl = strrchr(sa_open_dir, '/');
							if (!sl || sl == sa_open_dir)
								strcpy(sa_open_dir, "/");
							else
								*sl = '\0';
							sa_open_refresh();
							sa_redraw();
						}
						break;
					case KEY_TAB:
						if (strncmp(sa_open_dir, "/root", 5) == 0)
							strcpy(sa_open_dir, "/tmp");
						else if (strncmp(sa_open_dir, "/tmp", 4) == 0)
							strcpy(sa_open_dir, "/");
						else
							strcpy(sa_open_dir, "/root");
						sa_open_refresh();
						sa_redraw();
						break;
					}
				} else if (sa_view == SA_TOC) {
					switch (code) {
					case KEY_ESC:
					case KEY_T:
					case KEY_Q:
						sa_view = SA_READ;
						sa_redraw();
						break;
					case KEY_UP:
					case KEY_K:
						if (dsel > 0) {
							dsel--;
							if (dsel < dtop) dtop = dsel;
							sa_redraw();
						}
						break;
					case KEY_DOWN:
					case KEY_J:
						if (dsel + 1 < ntoc_map) {
							dsel++;
							if (dsel >= dtop + SA_VIS) dtop = dsel - SA_VIS + 1;
							sa_redraw();
						}
						break;
					case KEY_ENTER:
					case KEY_SPACE:
						if (dsel >= 0 && dsel < ntoc_map) {
							int ch = toc_map[dsel];
							sa_view = SA_READ;
							load_chapter_at(ch, 0);
							sa_redraw();
						}
						break;
					}
				} else if (sa_view == SA_NOTES) {
					switch (code) {
					case KEY_ESC:
					case KEY_L:
					case KEY_Q:
						sa_view = SA_READ;
						sa_redraw();
						break;
					case KEY_UP:
					case KEY_K:
						if (dsel > 0) {
							dsel--;
							if (dsel < dtop) dtop = dsel;
							sa_redraw();
						}
						break;
					case KEY_DOWN:
					case KEY_J:
						if (dsel + 1 < nnote_map) {
							dsel++;
							if (dsel >= dtop + SA_VIS) dtop = dsel - SA_VIS + 1;
							sa_redraw();
						}
						break;
					case KEY_ENTER:
					case KEY_SPACE:
						if (dsel >= 0 && dsel < nnote_map) {
							struct note_entry ne = notes[note_map[dsel]];
							sa_view = SA_READ;
							load_chapter_at(ne.ch, ne.off);
							sa_redraw();
						}
						break;
					case KEY_BACKSPACE:
					case KEY_DELETE:
						if (dsel >= 0 && dsel < nnote_map) {
							note_delete_idx(note_map[dsel]);
							prefs_save();
							rebuild_note_map();
							sa_redraw();
						}
						break;
					}
				} else if (sa_view == SA_INFO) {
					sa_view = SA_READ;
					sa_redraw();
				} else if (sa_view == SA_CONVERT) {
					if (code == KEY_ENTER || code == KEY_SPACE || code == KEY_Y) {
						sa_do_convert();
					} else if (code == KEY_ESC || code == KEY_Q || code == KEY_N) {
						epub_close(&book);
						bookio_close(&bio);
						book_loaded = 0;
						sa_need_convert = 0;
						sa_view = SA_LIBRARY;
						sa_redraw();
					}
				}
			}
		}
	}

	fs_cur_hide();
	prefs_save();
	if (kfd >= 0) {
		ioctl(kfd, EVIOCGRAB, 0);
		close(kfd);
	}
	if (mfd >= 0)
		close(mfd);
	if (used_alt)
		ioctl(fbfd, MACPLUSFB_PAGE, 0);
	else if (fs_fb && mapped_len)
		munmap(fs_fb, mapped_len);
	fs_fb = NULL;
	in_fullscreen = 0;

	if (vt_fd >= 0) {
		ioctl(vt_fd, KDSETMODE, KD_TEXT);
		close(vt_fd);
	}
	if (have_term)
		tcsetattr(0, TCSANOW, &saved_term);
	if (fbfd >= 0) {
		close(fbfd);
		fbfd = -1;
	}

	epub_chapter_free(&chap);
	layout_free(&lay);
	epub_close(&book);
	bookio_close(&bio);
	return 0;
}

int main(int argc, char **argv)
{
	struct nug_event e;

	if (nug_init() < 0) {
		standalone = 1;
		return run_standalone(argc, argv);
	}

	bookio_init(&bio);
	epub_init(&book);
	epub_chapter_init(&chap);
	layout_init(&lay);

	prefs_load();
	setup_menus();

	ww = nug_screen_w - 32;
	if (ww > 560) ww = 560;
	wh = nug_screen_h - 46;
	if (wh > 310) wh = 310;
	norm_ww = ww;
	norm_wh = wh;
	lib_ww = ww;
	lib_wh = wh;
	update_metrics();

	/* Always keep the Library window open; closing it quits NugBook.
	 * Opening a book opens a separate reading window (`win`); closing `win`
	 * returns to the Library, whereas Quit (Cmd-Q) closes both and exits. */
	lib_win = nug_window(lib_ww, lib_wh, NUG_GROW | NUG_REDRAWS, "NugBook - Library");
	if (lib_win < 0)
		return 1;
	nug_min_size(lib_win, 240, 150);

	lib_refresh();
	if (argc > 1 && argv[1][0]) {
		open_book(argv[1], 0);
	} else {
		view_mode = VIEW_LIBRARY;
		update_menus();
	}

	while (nug_event(&e, -1) >= 0) {
		if (e.type == NUG_MENU) {
			handle_menu(e.x);
			continue;
		}
		if (e.win == dwin && dwin >= 0) {
			handle_dlg_event(&e);
			continue;
		}
		if (e.win == lib_win && lib_win >= 0) {
			switch (e.type) {
			case NUG_CLOSED:
				lib_win = -1;
				goto done;
			case NUG_EXPOSE:
				nug_clip(lib_win, e.x, e.y, e.x1, e.y1);
				draw_library();
				nug_clip_off();
				break;
			case NUG_SIZE:
				lib_ww = e.x;
				lib_wh = e.y;
				draw_library();
				break;
			case NUG_KEY:
				view_mode = VIEW_LIBRARY;
				handle_key(e.key, e.n);
				break;
			case NUG_DOWN:
				view_mode = VIEW_LIBRARY;
				update_menus();
				if (e.y < LIB_HDR_H) {
					if (e.x >= lib_ww - 214 && e.x <= lib_ww - 156) {
						lib_remove_selected();
					} else if (e.x >= lib_ww - 150 && e.x <= lib_ww - 68) {
						open_dlg(DLG_OPEN);
					} else if (e.x >= lib_ww - 62 && e.x <= lib_ww - 8) {
						lib_open_selected();
					}
					break;
				}
				if (e.y < lib_wh - STATUS_H) {
					if (e.x >= lib_ww - SB_W) {
						handle_sb_click(1, e.y, 0);
					} else {
						int idx = lib_top + (e.y - LIB_HDR_H - 2) / LIB_ROW_H;
						if (idx >= 0 && idx < nlib) {
							lib_sel = idx;
							update_menus();
							if (e.clicks >= 2)
								lib_open_selected();
							else
								draw_library();
						}
					}
				}
				break;
			case NUG_DRAG:
				if (sb_dragging == 2 && !nug_queued())
					handle_sb_click(1, e.y, 1);
				break;
			case NUG_UP:
				sb_dragging = 0;
				break;
			}
			continue;
		}
		if (e.win != win || win < 0)
			continue;

		switch (e.type) {
		case NUG_CLOSED:
			/* Book window closed (Cmd-W or close box): return to Library */
			win = -1;
			close_book_to_library();
			draw_library();
			break;
		case NUG_EXPOSE:
			nug_clip(win, e.x, e.y, e.x1, e.y1);
			draw_main();
			nug_clip_off();
			break;
		case NUG_SIZE:
			ww = e.x;
			wh = e.y;
			/* Maximize (full screen width) -> go straight into true fullscreen
			 * without painting the intermediate resized window! */
			if (view_mode == VIEW_READ && book_loaded && e.x >= nug_screen_w) {
				pref_fullscreen = 1;
				prefs_save();
				if (run_fullscreen_reading())
					goto done;
				break;
			}
			norm_ww = ww;
			norm_wh = wh;
			rewrap_keep_pos();
			update_pointer_areas();
			draw_main();
			break;
		case NUG_KEY:
			view_mode = VIEW_READ;
			handle_key(e.key, e.n);
			break;
		case NUG_DOWN:
			view_mode = VIEW_READ;
			update_menus();
			if (e.y >= wh - STATUS_H) {
				if (e.x >= 4 && e.x <= 4 + BACK_BTN_W) {
					close_book_to_library();
					draw_library();
				}
				break;
			}
			if (e.x >= ww - SB_W) {
				handle_sb_click(0, e.y, 0);
				break;
			}
			{
				uint32_t off = 0;
				if (xy_to_offset(e.x, e.y, &off)) {
					if (sel_active && sel_a < sel_b)
						hilite_offset_delta(sel_a, sel_b);
					if (e.clicks >= 2) {
						select_word_at(off);
						sel_dragging = 0;
						if (sel_active && sel_a < sel_b)
							hilite_offset_delta(sel_a, sel_b);
						update_menus();
					} else {
						sel_anchor = off;
						sel_prev = off;
						sel_a = sel_b = off;
						sel_active = 1;
						sel_dragging = 1;
					}
				}
			}
			break;
		case NUG_DRAG:
			if (sb_dragging == 1) {
				if (!nug_queued())
					handle_sb_click(0, e.y, 1);
			} else if (sel_dragging && view_mode == VIEW_READ) {
				if (!nug_queued()) {
					uint32_t off = 0;
					if (xy_to_offset(e.x, e.y, &off) && off != sel_prev) {
						hilite_offset_delta(sel_prev, off);
						sel_prev = off;
						if (off < sel_anchor) {
							sel_a = off;
							sel_b = sel_anchor;
						} else {
							sel_a = sel_anchor;
							sel_b = off;
						}
					}
				}
			}
			break;
		case NUG_UP:
			sb_dragging = 0;
			if (sel_dragging) {
				sel_dragging = 0;
				if (sel_a == sel_b)
					sel_active = 0;
				update_menus();
			}
			break;
		}
	}

done:
	prefs_save();
	if (fbfd >= 0)
		close(fbfd);
	close_dlg();
	if (win >= 0) nug_close(win);
	if (lib_win >= 0) nug_close(lib_win);
	free(page_bm);
	free(dentries);
	free(bmarks);
	free(notes);
	free(lib_items);
	layout_free(&lay);
	epub_chapter_free(&chap);
	epub_close(&book);
	bookio_close(&bio);
	return 0;
}
