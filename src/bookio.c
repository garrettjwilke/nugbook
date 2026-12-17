#include "bookio.h"

#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

void bookio_close(struct book_io *io)
{
	if (io->fd >= 0)
		close(io->fd);
	io->fd = -1;
	io->size = 0;
	io->nruns = 0;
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
