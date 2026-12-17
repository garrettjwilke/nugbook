#ifndef NUGBOOK_INFLATE_H
#define NUGBOOK_INFLATE_H

#include <stddef.h>

/*
 * Decompress raw RFC 1951 DEFLATE data (as stored in ZIP method 8) into a
 * contiguous buffer. Zero dynamic allocation; strictly bounds-checked.
 * Returns 0 on success (writing actual length to *out_len), negative on error.
 */
int nug_inflate(const unsigned char *src, size_t src_len,
		unsigned char *dst, size_t dst_cap, size_t *out_len);

/*
 * Streaming RFC 1951 DEFLATE decompressor using only a 32 KB sliding window
 * (plus a 4 KB input buffer). Ideal for decompressing large chapters on 4 MB
 * no-MMU 68k systems without allocating the full uncompressed chapter in RAM.
 *
 * read_cb(buf, max_len, ctx) returns bytes read (>0), 0 on EOF, <0 on error.
 * write_cb(buf, len, ctx) returns 0 on success, <0 on error.
 */
typedef long (*inf_read_fn)(unsigned char *buf, size_t max_len, void *ctx);
typedef int (*inf_write_fn)(const unsigned char *buf, size_t len, void *ctx);

int nug_inflate_stream(inf_read_fn read_cb, inf_write_fn write_cb, void *ctx);

#endif
