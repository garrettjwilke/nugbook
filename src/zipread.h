#ifndef NUGBOOK_ZIPREAD_H
#define NUGBOOK_ZIPREAD_H

#include "bookio.h"
#include <stddef.h>
#include <stdint.h>

#define ZIP_MAX_ENTRIES 512
#define ZIP_MAX_NAME    96

struct zip_entry {
	char name[ZIP_MAX_NAME];
	uint16_t method;
	uint32_t comp_size;
	uint32_t uncomp_size;
	uint32_t local_off;
};

struct zip_file {
	const struct book_io *io;
	struct zip_entry *entries;
	int count;
	unsigned char **pref; /* optional RAM copies of compressed entry payloads */
};

void zip_init(struct zip_file *z);
int zip_open(struct zip_file *z, const struct book_io *io);
void zip_close(struct zip_file *z);

/* Find entry by exact path (case-sensitive, then case-insensitive fallback). Returns -1 if not found. */
int zip_find(const struct zip_file *z, const char *path);

/* Extract entry idx into out_buf (size out_cap). Returns 0 on success, negative on error. */
int zip_extract(const struct zip_file *z, int idx,
		unsigned char *out_buf, size_t out_cap, size_t *out_len);

/* Same as zip_extract, but reuse work_buf for compressed bytes when it is large enough. */
int zip_extract_reuse(const struct zip_file *z, int idx,
		      unsigned char *out_buf, size_t out_cap, size_t *out_len,
		      unsigned char *work_buf, size_t work_cap);

/* Stream-extract entry idx via callback (uses only ~36 KB RAM even for huge entries). */
typedef int (*zip_write_fn)(const unsigned char *buf, size_t len, void *ctx);
int zip_extract_stream(const struct zip_file *z, int idx, zip_write_fn write_cb, void *ctx);

/* Prefetch compressed payloads for the given entry indices into RAM. */
int zip_prefetch(struct zip_file *z, const int *idxs, int n, uint32_t budget);
void zip_prefetch_clear(struct zip_file *z);

#endif
