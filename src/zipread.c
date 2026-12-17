#include "zipread.h"
#include "inflate.h"

#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const unsigned char *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static int ascii_strcasecmp(const char *a, const char *b)
{
	while (*a && *b) {
		unsigned char ca = (unsigned char)*a++;
		unsigned char cb = (unsigned char)*b++;
		if (ca >= 'A' && ca <= 'Z') ca += 32;
		if (cb >= 'A' && cb <= 'Z') cb += 32;
		if (ca != cb)
			return (int)ca - (int)cb;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

void zip_init(struct zip_file *z)
{
	memset(z, 0, sizeof(*z));
}

void zip_close(struct zip_file *z)
{
	free(z->entries);
	z->entries = NULL;
	z->count = 0;
	z->io = NULL;
}

int zip_open(struct zip_file *z, const struct book_io *io)
{
	unsigned char tail[1024];
	uint32_t tail_off, tail_len;
	long got;
	int i, eocd = -1;
	uint32_t cd_size, cd_off;
	uint16_t total_entries;
	unsigned char *cd = NULL;
	uint32_t pos = 0;

	zip_close(z);
	if (!io || io->size < 22)
		return -1;
	z->io = io;

	tail_len = io->size < sizeof(tail) ? io->size : (uint32_t)sizeof(tail);
	tail_off = io->size - tail_len;
	got = bookio_read(io, tail_off, tail, tail_len);
	if (got < 22)
		return -2;

	for (i = (int)got - 22; i >= 0; i--) {
		if (tail[i] == 0x50 && tail[i + 1] == 0x4b &&
		    tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
			uint16_t clen = rd16(tail + i + 20);
			if ((uint32_t)i + 22u + clen <= (uint32_t)got) {
				eocd = i;
				break;
			}
		}
	}
	if (eocd < 0)
		return -3;

	total_entries = rd16(tail + eocd + 10);
	cd_size = rd32(tail + eocd + 12);
	cd_off = rd32(tail + eocd + 16);

	if (cd_size == 0 || cd_size > 262144u || cd_off + cd_size > io->size)
		return -4;

	cd = (unsigned char *)malloc(cd_size);
	if (!cd)
		return -5;
	if (bookio_read(io, cd_off, cd, cd_size) != (long)cd_size) {
		free(cd);
		return -6;
	}

	if (total_entries > ZIP_MAX_ENTRIES)
		total_entries = ZIP_MAX_ENTRIES;
	z->entries = (struct zip_entry *)malloc(sizeof(struct zip_entry) * (size_t)(total_entries ? total_entries : 1));
	if (!z->entries) {
		free(cd);
		return -7;
	}

	z->count = 0;
	while (pos + 46u <= cd_size && z->count < ZIP_MAX_ENTRIES) {
		uint16_t method, nlen, elen, clen;
		uint32_t csz, usz, loff;
		struct zip_entry *e;
		size_t copy_len;

		if (cd[pos] != 0x50 || cd[pos + 1] != 0x4b ||
		    cd[pos + 2] != 0x01 || cd[pos + 3] != 0x02)
			break;

		method = rd16(cd + pos + 10);
		csz = rd32(cd + pos + 20);
		usz = rd32(cd + pos + 24);
		nlen = rd16(cd + pos + 28);
		elen = rd16(cd + pos + 30);
		clen = rd16(cd + pos + 32);
		loff = rd32(cd + pos + 42);

		if (pos + 46u + nlen + elen + clen > cd_size)
			break;

		e = &z->entries[z->count];
		copy_len = nlen < (ZIP_MAX_NAME - 1) ? nlen : (ZIP_MAX_NAME - 1);
		memcpy(e->name, cd + pos + 46, copy_len);
		e->name[copy_len] = '\0';
		e->method = method;
		e->comp_size = csz;
		e->uncomp_size = usz;
		e->local_off = loff;
		z->count++;

		pos += 46u + nlen + elen + clen;
	}

	free(cd);
	return z->count > 0 ? 0 : -8;
}

int zip_find(const struct zip_file *z, const char *path)
{
	int i;

	if (!z || !z->entries || !path)
		return -1;
	for (i = 0; i < z->count; i++) {
		if (strcmp(z->entries[i].name, path) == 0)
			return i;
	}
	for (i = 0; i < z->count; i++) {
		if (ascii_strcasecmp(z->entries[i].name, path) == 0)
			return i;
	}
	return -1;
}

int zip_extract(const struct zip_file *z, int idx,
		unsigned char *out_buf, size_t out_cap, size_t *out_len)
{
	const struct zip_entry *e;
	unsigned char lhdr[30];
	uint16_t nlen, elen;
	uint32_t data_off;

	if (!z || !z->io || idx < 0 || idx >= z->count)
		return -1;
	e = &z->entries[idx];
	if (e->uncomp_size > out_cap)
		return -2;

	if (bookio_read(z->io, e->local_off, lhdr, 30) != 30)
		return -3;
	if (lhdr[0] != 0x50 || lhdr[1] != 0x4b || lhdr[2] != 0x03 || lhdr[3] != 0x04)
		return -4;

	nlen = rd16(lhdr + 26);
	elen = rd16(lhdr + 28);
	data_off = e->local_off + 30u + nlen + elen;

	if (e->method == 0) {
		if (bookio_read(z->io, data_off, out_buf, e->uncomp_size) != (long)e->uncomp_size)
			return -5;
		if (out_len)
			*out_len = e->uncomp_size;
		return 0;
	}

	if (e->method == 8) {
		unsigned char *cbuf;
		int err;

		if (e->comp_size == 0)
			return -6;
		cbuf = (unsigned char *)malloc(e->comp_size);
		if (!cbuf)
			return -7;
		if (bookio_read(z->io, data_off, cbuf, e->comp_size) != (long)e->comp_size) {
			free(cbuf);
			return -8;
		}
		err = nug_inflate(cbuf, e->comp_size, out_buf, out_cap, out_len);
		free(cbuf);
		return err;
	}

	return -9; /* unsupported compression method */
}

struct zip_stream_ctx {
	const struct book_io *io;
	uint32_t off;
	uint32_t rem;
	zip_write_fn write_cb;
	void *user_ctx;
};

static long zs_read_cb(unsigned char *buf, size_t max_len, void *ctx)
{
	struct zip_stream_ctx *sc = (struct zip_stream_ctx *)ctx;
	size_t want;
	long got;

	if (sc->rem == 0)
		return 0;
	want = max_len < sc->rem ? max_len : sc->rem;
	got = bookio_read(sc->io, sc->off, buf, want);
	if (got > 0) {
		sc->off += (uint32_t)got;
		sc->rem -= (uint32_t)got;
	}
	return got;
}

static int zs_write_cb(const unsigned char *buf, size_t len, void *ctx)
{
	struct zip_stream_ctx *sc = (struct zip_stream_ctx *)ctx;
	return sc->write_cb(buf, len, sc->user_ctx);
}

int zip_extract_stream(const struct zip_file *z, int idx, zip_write_fn write_cb, void *ctx)
{
	const struct zip_entry *e;
	unsigned char lhdr[30];
	uint16_t nlen, elen;
	uint32_t data_off;

	if (!z || !z->io || !write_cb || idx < 0 || idx >= z->count)
		return -1;
	e = &z->entries[idx];
	if (bookio_read(z->io, e->local_off, lhdr, 30) != 30)
		return -3;
	if (lhdr[0] != 0x50 || lhdr[1] != 0x4b || lhdr[2] != 0x03 || lhdr[3] != 0x04)
		return -4;

	nlen = rd16(lhdr + 26);
	elen = rd16(lhdr + 28);
	data_off = e->local_off + 30u + nlen + elen;

	if (e->method == 0) {
		unsigned char buf[4096];
		uint32_t off = data_off;
		uint32_t rem = e->uncomp_size;
		while (rem > 0) {
			size_t want = rem < sizeof(buf) ? rem : sizeof(buf);
			long got = bookio_read(z->io, off, buf, want);
			if (got <= 0)
				return -5;
			if (write_cb(buf, (size_t)got, ctx) != 0)
				return -10;
			off += (uint32_t)got;
			rem -= (uint32_t)got;
		}
		return 0;
	}

	if (e->method == 8) {
		struct zip_stream_ctx sc;
		sc.io = z->io;
		sc.off = data_off;
		sc.rem = e->comp_size;
		sc.write_cb = write_cb;
		sc.user_ctx = ctx;
		return nug_inflate_stream(zs_read_cb, zs_write_cb, &sc);
	}

	return -9;
}
