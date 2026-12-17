#ifndef NUGBOOK_EPUB_H
#define NUGBOOK_EPUB_H

#include "zipread.h"
#include <stddef.h>
#include <stdint.h>

#define EPUB_MAX_CHAPTERS 200
#define EPUB_TITLE_LEN    80
#define EPUB_AUTHOR_LEN   64
#define EPUB_LABEL_LEN    64

/* Per-character style flags in struct epub_chapter.style[] */
#define STY_BOLD    0x01
#define STY_ITALIC  0x02
#define STY_HEADING 0x04
#define STY_QUOTE   0x08

/* Control characters stored in epub_chapter.text[] */
#define CH_PARA '\n'  /* paragraph break (blank line between paragraphs) */
#define CH_BR   '\r'  /* soft line break within a paragraph */
#define CH_HR   '\x0c' /* horizontal rule / scene break */

struct epub_toc_item {
	char path[ZIP_MAX_NAME];
	char label[EPUB_LABEL_LEN];
	uint32_t uncomp_size;
	uint8_t in_toc;    /* 1 = real TOC chapter, 0 = internal continuation chunk */
	uint16_t disp_num; /* 1-based real chapter number for status bar */
};

struct epub_book {
	struct zip_file zip;
	char title[EPUB_TITLE_LEN];
	char author[EPUB_AUTHOR_LEN];
	struct epub_toc_item *chapters;
	int nchapters;
	int ntoc;          /* count of real in_toc chapters */
	uint32_t total_uncomp;
};

struct epub_chapter {
	char *text;
	unsigned char *style;
	uint32_t len;
	uint32_t cap;
};

void epub_init(struct epub_book *b);
int epub_open(struct epub_book *b, const struct book_io *io);
void epub_close(struct epub_book *b);

void epub_chapter_init(struct epub_chapter *ch);
void epub_chapter_free(struct epub_chapter *ch);

/* Decompress and parse chapter idx into ch (reusing/growing ch's heap buffers). */
int epub_load_chapter(const struct epub_book *b, int idx, struct epub_chapter *ch);

#endif
