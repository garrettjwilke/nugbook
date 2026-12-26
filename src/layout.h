#ifndef NUGBOOK_LAYOUT_H
#define NUGBOOK_LAYOUT_H

#include "epub.h"
#include <stdint.h>

#define LINE_HEADING 0x01
#define LINE_QUOTE   0x02
#define LINE_HR      0x04
#define LINE_BLANK   0x08

struct wrap_line {
	uint32_t off;
	uint16_t len;
	uint8_t flags;
	uint8_t pad;
};

struct chapter_layout {
	struct wrap_line *lines;
	int nlines;
	int cap;
	int cols;
};

void layout_init(struct chapter_layout *L);
void layout_free(struct chapter_layout *L);

/* Wrap chapter ch into L for a viewport of cols characters wide. Returns 0 on success. */
int layout_wrap(struct chapter_layout *L, const struct epub_chapter *ch, int cols);

typedef int (*layout_measure_fn)(void *ctx, const char *text, uint32_t off, uint8_t flags);

/* Wrap using pixel widths from measure(). max_px is the content width in pixels. */
int layout_wrap_px(struct chapter_layout *L, const struct epub_chapter *ch,
		   int max_px, layout_measure_fn measure, void *ctx);

/* Find the line index corresponding to byte offset off in the chapter. */
int layout_line_for_offset(const struct chapter_layout *L, uint32_t off);

/* Get the chapter byte offset of line index line_idx. */
uint32_t layout_offset_for_line(const struct chapter_layout *L, int line_idx);

#endif
