#ifndef DSADB_COMPRESS_H
#define DSADB_COMPRESS_H

#include <stddef.h>

/* compress.c: LZ4's block format and Snappy's raw format, for CQL frames.
 * Compressing needs the bound's bytes of room; decompressing returns the
 * size, or -1 for a malformed block or one that would not fit. */
size_t db_lz4_bound(size_t n);
size_t db_lz4_compress(const unsigned char *in, size_t n, unsigned char *out);
long db_lz4_decompress(const unsigned char *in, size_t n, unsigned char *out, size_t capacity);
size_t db_snappy_bound(size_t n);
size_t db_snappy_compress(const unsigned char *in, size_t n, unsigned char *out);
long db_snappy_length(const unsigned char *in, size_t n);
long db_snappy_decompress(const unsigned char *in, size_t n, unsigned char *out, size_t capacity);

#endif
