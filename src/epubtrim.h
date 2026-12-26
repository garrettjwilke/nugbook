#ifndef NUGBOOK_EPUBTRIM_H
#define NUGBOOK_EPUBTRIM_H

#include "bookio.h"
#include "epub.h"

/*
 * Returns 1 if the opened EPUB contains bloat (images, fonts, CSS, scripts,
 * oversized chapters > 56 KB) and should be converted; 0 if already
 * clean/trimmed.
 */
int epub_needs_optimize(const struct epub_book *b);

/*
 * Fast path: inspect only the ZIP directory of an EPUB on disk.
 * Returns 1 if conversion is needed, 0 if the book is already converted,
 * or negative if the file is not a readable EPUB.
 */
int epub_file_needs_optimize(const char *path);

/*
 * Progress callback invoked during conversion:
 * ch_done / ch_total (1-based), part (1, 2, ... for split chapters).
 * part 0 means the chapter finished. Negative part values are packaging
 * stages: -1 content.opf, -2 toc.ncx, -3 ZIP directory.
 * Return 0 to continue, or nonzero to cancel conversion.
 */
#define EPUB_TRIM_STAGE_OPF  (-1)
#define EPUB_TRIM_STAGE_NCX  (-2)
#define EPUB_TRIM_STAGE_ZIP  (-3)
typedef int (*epub_trim_progress_fn)(int ch_done, int ch_total, int part, void *ctx);

/*
 * Human-readable error description for negative return codes from epub_trim_to_file().
 */
const char *epub_trim_strerror(int err);

/*
 * Stream-convert an opened EPUB (b) into a minimal, valid EPUB 2 file at
 * out_path (Linux filesystem path, e.g. /root/books/title.epub).
 * Uses streaming inflate (32 KB window) + fixed 48 KB output chunk buffer
 * so even 300+ KB single-file chapters convert cleanly on a 4 MB Mac SE.
 *
 * Returns 0 on success, negative on error.
 */
int epub_trim_to_file(const struct epub_book *b, const char *out_path,
		      epub_trim_progress_fn progress, void *ctx);

#endif
