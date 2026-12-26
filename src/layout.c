#include "layout.h"

#include <stdlib.h>
#include <string.h>

void layout_init(struct chapter_layout *L)
{
	memset(L, 0, sizeof(*L));
}

void layout_free(struct chapter_layout *L)
{
	free(L->lines);
	L->lines = NULL;
	L->nlines = 0;
	L->cap = 0;
	L->cols = 0;
}

static int push_line(struct chapter_layout *L, uint32_t off, uint16_t len, uint8_t flags)
{
	if (L->nlines >= L->cap) {
		int ncap = L->cap ? L->cap * 2 : 512;
		struct wrap_line *nl = (struct wrap_line *)realloc(
			L->lines, sizeof(struct wrap_line) * (size_t)ncap);
		if (!nl)
			return -1;
		L->lines = nl;
		L->cap = ncap;
	}
	L->lines[L->nlines].off = off;
	L->lines[L->nlines].len = len;
	L->lines[L->nlines].flags = flags;
	L->lines[L->nlines].pad = 0;
	L->nlines++;
	return 0;
}

static int char_units(void *ctx, const char *text, uint32_t off, uint8_t flags)
{
	(void)ctx;
	(void)text;
	(void)off;
	(void)flags;
	return 1;
}

static int layout_wrap_units(struct chapter_layout *L, const struct epub_chapter *ch,
			     int max_units, int quote_cut, layout_measure_fn measure, void *ctx)
{
	uint32_t p = 0;

	L->nlines = 0;
	L->cols = max_units;

	if (!ch || !ch->text || ch->len == 0)
		return 0;
	if (!measure)
		measure = char_units;

	while (p < ch->len) {
		char c = ch->text[p];

		if (c == CH_PARA) {
			if (L->nlines > 0 && !(L->lines[L->nlines - 1].flags & LINE_BLANK)) {
				if (push_line(L, p, 0, LINE_BLANK) != 0)
					return -1;
			}
			p++;
			continue;
		}
		if (c == CH_BR) {
			p++;
			continue;
		}
		if (c == CH_HR) {
			if (L->nlines > 0 && !(L->lines[L->nlines - 1].flags & LINE_BLANK)) {
				if (push_line(L, p, 0, LINE_BLANK) != 0)
					return -1;
			}
			if (push_line(L, p, 0, LINE_HR) != 0)
				return -1;
			if (push_line(L, p, 0, LINE_BLANK) != 0)
				return -1;
			p++;
			continue;
		}
		if (c == ' ') {
			p++;
			continue;
		}

		{
			uint8_t flags = 0;
			int max_w = max_units;
			uint32_t start = p;
			uint32_t last_space = 0;
			int has_space = 0;
			int w = 0;

			if (ch->style && (ch->style[start] & STY_HEADING))
				flags |= LINE_HEADING;
			if (ch->style && (ch->style[start] & STY_QUOTE)) {
				flags |= LINE_QUOTE;
				if (max_units > quote_cut)
					max_w = max_units - quote_cut;
			}

			while (p < ch->len) {
				char ch_c = ch->text[p];
				int cw;

				if (ch_c == CH_PARA || ch_c == CH_BR || ch_c == CH_HR)
					break;
				if (ch_c == ' ') {
					last_space = p;
					has_space = 1;
				}
				cw = measure(ctx, ch->text, p, flags);
				if (cw < 1)
					cw = 1;
				if (w > 0 && w + cw > max_w) {
					if (has_space && last_space > start)
						p = last_space;
					break;
				}
				p++;
				w += cw;
			}

			{
				uint32_t end = p;
				while (end > start && ch->text[end - 1] == ' ')
					end--;
				if (end == start && p < ch->len &&
				    ch->text[p] != CH_PARA && ch->text[p] != CH_BR &&
				    ch->text[p] != CH_HR) {
					end = start + 1;
					p = end;
				}
				if (push_line(L, start, (uint16_t)(end - start), flags) != 0)
					return -1;
			}

			if (p < ch->len && ch->text[p] == ' ')
				p++;
		}
	}

	while (L->nlines > 0 && (L->lines[L->nlines - 1].flags & LINE_BLANK))
		L->nlines--;

	return 0;
}

int layout_wrap(struct chapter_layout *L, const struct epub_chapter *ch, int cols)
{
	if (cols < 10)
		cols = 10;
	return layout_wrap_units(L, ch, cols, 4, char_units, NULL);
}

int layout_wrap_px(struct chapter_layout *L, const struct epub_chapter *ch,
		   int max_px, layout_measure_fn measure, void *ctx)
{
	if (max_px < 24)
		max_px = 24;
	return layout_wrap_units(L, ch, max_px, 16, measure, ctx);
}

int layout_line_for_offset(const struct chapter_layout *L, uint32_t off)
{
	int lo = 0, hi, mid;

	if (!L || L->nlines == 0)
		return 0;
	hi = L->nlines - 1;
	while (lo < hi) {
		mid = lo + (hi - lo + 1) / 2;
		if (L->lines[mid].off <= off)
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

uint32_t layout_offset_for_line(const struct chapter_layout *L, int line_idx)
{
	if (!L || L->nlines == 0)
		return 0;
	if (line_idx < 0)
		line_idx = 0;
	if (line_idx >= L->nlines)
		line_idx = L->nlines - 1;
	return L->lines[line_idx].off;
}
