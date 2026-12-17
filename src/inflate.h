#ifndef NUGBOOK_INFLATE_H
#define NUGBOOK_INFLATE_H

#include <stddef.h>

/*
 * Decompress raw RFC 1951 DEFLATE data (as stored in ZIP method 8).
 * Zero dynamic allocation; strictly bounds-checked.
 * Returns 0 on success (writing actual length to *out_len), negative on error.
 */
int nug_inflate(const unsigned char *src, size_t src_len,
		unsigned char *dst, size_t dst_cap, size_t *out_len);

#endif
