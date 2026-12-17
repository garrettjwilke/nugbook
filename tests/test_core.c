#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bookio.h"
#include "epub.h"
#include "layout.h"

static void test_epub_via_io(const struct book_io *io, const char *mode)
{
	struct epub_book book;
	struct epub_chapter ch;
	struct chapter_layout lay;
	int i, ch1 = -1;
	int found_bold = 0, found_italic = 0, found_heading = 0;

	epub_init(&book);
	epub_chapter_init(&ch);
	layout_init(&lay);

	assert(epub_open(&book, io) == 0);
	printf("[%s] Opened: \"%s\" by %s (%d chapters, %u bytes raw)\n",
	       mode, book.title, book.author, book.nchapters, book.total_uncomp);

	assert(strcmp(book.title, "Project Hail Mary") == 0);
	assert(strcmp(book.author, "Andy Weir") == 0);
	assert(book.nchapters >= 30);

	/* Load and wrap every single chapter to verify inflate + parser + wrap */
	for (i = 0; i < book.nchapters; i++) {
		int err = epub_load_chapter(&book, i, &ch);
		assert(err == 0);
		assert(ch.len > 0);
		assert(layout_wrap(&lay, &ch, 70) == 0);
		assert(lay.nlines > 0);
		if (strcmp(book.chapters[i].label, "Chapter 1") == 0)
			ch1 = i;
	}
	assert(ch1 >= 0);

	/* Detailed checks on Chapter 1 */
	assert(epub_load_chapter(&book, ch1, &ch) == 0);
	assert(strstr(ch.text, "Chapter 1") != NULL);
	assert(strstr(ch.text, "What's two plus two?") != NULL);
	assert(strstr(ch.text, "Leave me alone") != NULL);
	assert(strstr(ch.text, "--") != NULL); /* em-dash transliterated */

	for (uint32_t k = 0; k < ch.len; k++) {
		unsigned char c = (unsigned char)ch.text[k];
		/* Every character must be printable ASCII or control marker */
		assert((c >= 32 && c < 127) || c == CH_PARA || c == CH_BR || c == CH_HR);
		if (ch.style[k] & STY_BOLD) found_bold = 1;
		if (ch.style[k] & STY_ITALIC) found_italic = 1;
		if (ch.style[k] & STY_HEADING) found_heading = 1;
	}
	assert(found_bold && found_italic && found_heading);

	/* Resize / offset preservation test */
	assert(layout_wrap(&lay, &ch, 70) == 0);
	int mid_line = lay.nlines / 2;
	uint32_t mid_off = layout_offset_for_line(&lay, mid_line);
	assert(mid_off > 0 && mid_off < ch.len);

	assert(layout_wrap(&lay, &ch, 44) == 0);
	int narrow_line = layout_line_for_offset(&lay, mid_off);
	uint32_t narrow_off = layout_offset_for_line(&lay, narrow_line);
	assert(narrow_off <= mid_off);
	assert(mid_off - narrow_off <= 44);

	printf("[%s] All %d chapters verified (Ch1: %u chars, %d lines @44 cols)\n",
	       mode, book.nchapters, ch.len, lay.nlines);

	layout_free(&lay);
	epub_chapter_free(&ch);
	epub_close(&book);
}

/* Simulate a fragmented HFS disk image with 3 non-contiguous block extents */
static void test_fragmented_extents(const char *epub_path)
{
	int fd = open(epub_path, O_RDONLY);
	assert(fd >= 0);
	off_t fsize = lseek(fd, 0, SEEK_END);
	assert(fsize > 4096);
	lseek(fd, 0, SEEK_SET);

	uint32_t total_blks = (uint32_t)((fsize + 511) / 512);
	unsigned char *raw = (unsigned char *)calloc(total_blks, 512);
	assert(raw != NULL);
	assert(read(fd, raw, (size_t)fsize) == fsize);
	close(fd);

	/* Split into 3 extents placed in reverse order with gaps in a fake disk file */
	uint32_t c0 = total_blks / 3;
	uint32_t c1 = total_blks / 3;
	uint32_t c2 = total_blks - c0 - c1;
	uint32_t starts[3] = { c1 + c2 + 10, c2 + 4, 2 };
	uint32_t counts[3] = { c0, c1, c2 };
	uint32_t disk_blks = starts[0] + counts[0] + 4;

	unsigned char *disk = (unsigned char *)calloc(disk_blks, 512);
	assert(disk != NULL);
	memcpy(disk + starts[0] * 512, raw, c0 * 512);
	memcpy(disk + starts[1] * 512, raw + c0 * 512, c1 * 512);
	memcpy(disk + starts[2] * 512, raw + (c0 + c1) * 512, c2 * 512);

	const char *tmp_dev = "/tmp/nugbook_fake_hfs.bin";
	int dfd = open(tmp_dev, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	assert(dfd >= 0);
	assert(write(dfd, disk, (size_t)disk_blks * 512) == (ssize_t)((size_t)disk_blks * 512));
	close(dfd);

	struct book_io io;
	bookio_init(&io);
	assert(bookio_open_extents(&io, tmp_dev, (uint32_t)fsize, starts, counts, 3) == 0);
	test_epub_via_io(&io, "HFS-extents");
	bookio_close(&io);

	unlink(tmp_dev);
	free(disk);
	free(raw);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/tmp/phm_trimmed.epub";
	struct book_io io;

	bookio_init(&io);
	assert(bookio_open_file(&io, path) == 0);
	test_epub_via_io(&io, "file-deflate");
	bookio_close(&io);

	test_fragmented_extents(path);

	if (argc > 2) {
		bookio_init(&io);
		assert(bookio_open_file(&io, argv[2]) == 0);
		test_epub_via_io(&io, "file-store");
		bookio_close(&io);
	}

	printf("ALL CORE TESTS PASSED!\n");
	return 0;
}
