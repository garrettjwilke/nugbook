#include "bookio.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BOOKIO_CACHE 32768u

void bookio_init(struct book_io *io)
{
	memset(io, 0, sizeof(*io));
	io->fd = -1;
}

int bookio_open_file(struct book_io *io, const char *path)
{
	struct stat st;
	int fd;

	bookio_close(io);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) < 0 || st.st_size < 0) {
		close(fd);
		return -1;
	}
	io->fd = fd;
	io->size = (uint32_t)st.st_size;
	io->nruns = 0;
	io->cache = (unsigned char *)malloc(BOOKIO_CACHE);
	io->cache_cap = io->cache ? BOOKIO_CACHE : 0;
	io->cache_off = 0;
	io->cache_len = 0;
	return 0;
}

int bookio_open_extents(struct book_io *io, const char *dev_path,
			uint32_t file_size,
			const uint32_t *starts, const uint32_t *counts, int nruns)
{
	int fd, i;
	uint32_t total_blocks = 0;

	bookio_close(io);
	if (nruns <= 0 || nruns > BOOKIO_MAX_RUNS)
		return -1;
	fd = open(dev_path, O_RDONLY);
	if (fd < 0)
		return -1;
	io->fd = fd;
	io->nruns = nruns;
	for (i = 0; i < nruns; i++) {
		io->run_start[i] = starts[i];
		io->run_count[i] = counts[i];
		total_blocks += counts[i];
	}
	if (file_size > 0 && file_size <= total_blocks * 512u)
		io->size = file_size;
	else
		io->size = total_blocks * 512u;
	return 0;
}

int bookio_set_cache(struct book_io *io, uint32_t cache_bytes)
{
	unsigned char *buf;

	if (!io || io->fd < 0 || io->nruns != 0 || cache_bytes < BOOKIO_CACHE)
		return -1;
	if (io->cache && io->cache_cap >= cache_bytes)
		return 0;
	buf = (unsigned char *)malloc(cache_bytes);
	if (!buf)
		return -1;
	free(io->cache);
	io->cache = buf;
	io->cache_cap = cache_bytes;
	io->cache_off = 0;
	io->cache_len = 0;
	return 0;
}

int bookio_cache_all(struct book_io *io, uint32_t budget)
{
	unsigned char *buf;
	ssize_t got;

	if (!io || io->fd < 0 || io->nruns != 0 || io->size == 0)
		return 0;
	if (io->size > budget)
		return 0;
	buf = (unsigned char *)malloc(io->size);
	if (!buf)
		return 0;
	got = pread(io->fd, buf, io->size, 0);
	if (got != (ssize_t)io->size) {
		free(buf);
		return 0;
	}
	free(io->cache);
	io->cache = buf;
	io->cache_cap = io->size;
	io->cache_off = 0;
	io->cache_len = io->size;
	return 1;
}

void bookio_close(struct book_io *io)
{
	if (io->fd >= 0)
		close(io->fd);
	free(io->cache);
	io->cache = NULL;
	io->fd = -1;
	io->size = 0;
	io->nruns = 0;
	io->cache_len = 0;
	io->cache_cap = 0;
}

long bookio_read(const struct book_io *io, uint32_t off, void *buf, size_t len)
{
	unsigned char *dst = (unsigned char *)buf;
	size_t total = 0;

	if (io->fd < 0)
		return -1;
	if (off >= io->size || len == 0)
		return 0;
	if (len > io->size - off)
		len = io->size - off;

	if (io->nruns == 0) {
		if (io->cache && io->cache_cap > 0) {
			struct book_io *mut = (struct book_io *)io;
			while (total < len) {
				uint32_t cur = off + (uint32_t)total;
				if (mut->cache_len > 0 && cur >= mut->cache_off &&
				    cur < mut->cache_off + mut->cache_len) {
					uint32_t have = mut->cache_off + mut->cache_len - cur;
					size_t n = len - total;
					if (n > have)
						n = have;
					memcpy(dst + total, mut->cache + (cur - mut->cache_off), n);
					total += n;
					continue;
				}
				{
					uint32_t fill_off = cur;
					size_t want = mut->cache_cap;
					ssize_t got;
					if (fill_off + want > mut->size)
						want = mut->size - fill_off;
					got = pread(mut->fd, mut->cache, want, (off_t)fill_off);
					if (got < 0)
						return -1;
					if (got == 0)
						break;
					mut->cache_off = fill_off;
					mut->cache_len = (uint32_t)got;
				}
			}
			return (long)total;
		}
		while (total < len) {
			ssize_t got = pread(io->fd, dst + total, len - total, (off_t)(off + total));
			if (got < 0)
				return -1;
			if (got == 0)
				break;
			total += (size_t)got;
		}
		return (long)total;
	}

	/* Block-extent mode: map logical byte offset through 512-byte runs */
	while (total < len) {
		uint32_t cur = off + (uint32_t)total;
		uint32_t blk = cur >> 9;
		uint32_t blk_off = cur & 511u;
		uint32_t base = 0;
		int i, found = 0;

		for (i = 0; i < io->nruns; i++) {
			uint32_t cnt = io->run_count[i];
			if (blk < base + cnt) {
				uint32_t in_run = blk - base;
				uint32_t avail_blks = cnt - in_run;
				uint32_t avail_bytes = avail_blks * 512u - blk_off;
				size_t want = len - total;
				off_t dev_off;
				ssize_t got;

				if (want > avail_bytes)
					want = avail_bytes;
				dev_off = (off_t)(io->run_start[i] + in_run) * 512 + (off_t)blk_off;
				got = pread(io->fd, dst + total, want, dev_off);
				if (got < 0)
					return -1;
				if (got == 0)
					return (long)total;
				total += (size_t)got;
				found = 1;
				break;
			}
			base += cnt;
		}
		if (!found)
			break;
	}
	return (long)total;
}
