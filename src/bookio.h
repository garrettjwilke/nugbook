#ifndef NUGBOOK_BOOKIO_H
#define NUGBOOK_BOOKIO_H

#include <stddef.h>
#include <stdint.h>

#define BOOKIO_MAX_RUNS 64

struct book_io {
	int fd;
	uint32_t size;
	int nruns; /* 0 => plain file on fd; >0 => 512-byte block extents on raw dev fd */
	uint32_t run_start[BOOKIO_MAX_RUNS];
	uint32_t run_count[BOOKIO_MAX_RUNS];
	unsigned char *cache;
	uint32_t cache_off;
	uint32_t cache_len;
	uint32_t cache_cap;
};

void bookio_init(struct book_io *io);
int bookio_open_file(struct book_io *io, const char *path);
/* Load the whole file into RAM when it fits in budget bytes. Returns 1 if cached. */
int bookio_cache_all(struct book_io *io, uint32_t budget);
/* Grow the read cache when extra RAM is available. */
int bookio_set_cache(struct book_io *io, uint32_t cache_bytes);
int bookio_open_extents(struct book_io *io, const char *dev_path,
			uint32_t file_size,
			const uint32_t *starts, const uint32_t *counts, int nruns);
void bookio_close(struct book_io *io);

/* Read up to len bytes at byte offset off. Returns bytes read (>= 0) or -1 on error. */
long bookio_read(const struct book_io *io, uint32_t off, void *buf, size_t len);

#endif
