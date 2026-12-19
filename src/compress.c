/* Two small compressors: LZ4's block format and Snappy's raw format, as
 * Cassandra's native protocol frames them. Both find repeats with a
 * table of recent positions keyed by a hash of four bytes and copy the
 * rest as literals, greedily; both decoders check every length and offset
 * against their input and output, so a damaged or hostile frame fails
 * instead of reading or writing past either. No allocation: the callers
 * size their buffers with the bounds. */
#include "compress.h"

#include <string.h>

#define HASH_BITS 12
#define HASH_SIZE (1UL << HASH_BITS)
#define SKIP_SHIFT 5

static unsigned long read32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

static size_t hash4(const unsigned char *p)
{
    return (size_t)(((read32(p) * 2654435761UL) & 0xFFFFFFFFUL) >> (32 - HASH_BITS));
}

/* ---- LZ4 ------------------------------------------------------------------- */

/* A block of at most n bytes never compresses past this. */
size_t db_lz4_bound(size_t n)
{
    return n + n / 255 + 16;
}

/* A run length past the token's 15: 255s, then the rest. */
static size_t put_length(unsigned char *out, size_t op, size_t rest)
{
    while (rest >= 255) {
        out[op++] = 255;
        rest -= 255;
    }
    out[op++] = (unsigned char)rest;
    return op;
}

static size_t sequence(unsigned char *out, size_t op, const unsigned char *literals, size_t count, size_t offset,
                       size_t match)
{
    unsigned char *token;
    token = &out[op++];
    *token = (unsigned char)((count >= 15 ? 15 : count) << 4);
    if (count >= 15) op = put_length(out, op, count - 15);
    memcpy(out + op, literals, count);
    op += count;
    if (!match) return op;
    out[op++] = (unsigned char)(offset & 0xFF);
    out[op++] = (unsigned char)(offset >> 8);
    match -= 4;
    *token |= (unsigned char)(match >= 15 ? 15 : match);
    if (match >= 15) op = put_length(out, op, match - 15);
    return op;
}

/* in's n bytes as one LZ4 block in out (db_lz4_bound(n) bytes at least):
 * its size. The last match ends 5 bytes before the end and starts 12
 * before it, as the format asks. */
size_t db_lz4_compress(const unsigned char *in, size_t n, unsigned char *out)
{
    size_t table[HASH_SIZE];
    size_t ip, anchor, op, misses;
    memset(table, 0, sizeof(table));
    ip = anchor = op = misses = 0;
    while (n > 12 && ip + 12 < n) {
        size_t h, ref, length;
        h = hash4(in + ip);
        ref = table[h];
        table[h] = ip + 1;
        if (!ref || ip - (ref - 1) > 65535 || read32(in + ref - 1) != read32(in + ip)) {
            /* Further each time nothing repeats: noise is passed quickly. */
            ip += 1 + (misses++ >> SKIP_SHIFT);
            continue;
        }
        misses = 0;
        ref--;
        length = 4;
        while (ip + length < n - 5 && in[ref + length] == in[ip + length]) length++;
        op = sequence(out, op, in + anchor, ip - anchor, ip - ref, length);
        ip += length;
        anchor = ip;
        if (ip + 12 < n) table[hash4(in + ip - 2)] = ip - 1;
    }
    return sequence(out, op, in + anchor, n - anchor, 0, 0);
}

/* An LZ4 block into out's capacity: its size, or -1 when it is malformed
 * or would not fit. */
long db_lz4_decompress(const unsigned char *in, size_t n, unsigned char *out, size_t capacity)
{
    size_t ip, op, count, offset, k;
    unsigned b;
    ip = op = 0;
    while (ip < n) {
        unsigned token;
        token = in[ip++];
        count = token >> 4;
        if (count == 15)
            do {
                if (ip >= n) return -1;
                b = in[ip++];
                count += b;
            } while (b == 255);
        if (count > n - ip || count > capacity - op) return -1;
        memcpy(out + op, in + ip, count);
        ip += count;
        op += count;
        if (ip == n) break;
        if (n - ip < 2) return -1;
        offset = (size_t)in[ip] | ((size_t)in[ip + 1] << 8);
        ip += 2;
        if (!offset || offset > op) return -1;
        count = token & 15;
        if (count == 15)
            do {
                if (ip >= n) return -1;
                b = in[ip++];
                count += b;
            } while (b == 255);
        count += 4;
        if (count > capacity - op) return -1;
        if (offset >= count) memcpy(out + op, out + op - offset, count);
        else
            for (k = 0; k < count; k++) out[op + k] = out[op - offset + k];
        op += count;
    }
    return (long)op;
}

/* ---- Snappy ---------------------------------------------------------------- */

size_t db_snappy_bound(size_t n)
{
    return 32 + n + n / 6;
}

static size_t snappy_literal(unsigned char *out, size_t op, const unsigned char *data, size_t count)
{
    size_t n;
    if (!count) return op;
    n = count - 1;
    if (n < 60) out[op++] = (unsigned char)(n << 2);
    else if (n < 256) {
        out[op++] = 60 << 2;
        out[op++] = (unsigned char)n;
    } else if (n < 65536) {
        out[op++] = 61 << 2;
        out[op++] = (unsigned char)(n & 0xFF);
        out[op++] = (unsigned char)(n >> 8);
    } else if (n < 16777216UL) {
        out[op++] = 62 << 2;
        out[op++] = (unsigned char)(n & 0xFF);
        out[op++] = (unsigned char)((n >> 8) & 0xFF);
        out[op++] = (unsigned char)(n >> 16);
    } else {
        out[op++] = 63 << 2;
        out[op++] = (unsigned char)(n & 0xFF);
        out[op++] = (unsigned char)((n >> 8) & 0xFF);
        out[op++] = (unsigned char)((n >> 16) & 0xFF);
        out[op++] = (unsigned char)((n >> 24) & 0xFF);
    }
    memcpy(out + op, data, count);
    return op + count;
}

/* A match as copies: 64 bytes at most each, three bytes apiece, but two
 * for 4 to 11 bytes at an offset under 2048. */
static size_t snappy_copy(unsigned char *out, size_t op, size_t offset, size_t length)
{
    while (length) {
        size_t step;
        if (length <= 11 && offset < 2048) {
            out[op++] = (unsigned char)(1 | ((length - 4) << 2) | ((offset >> 8) << 5));
            out[op++] = (unsigned char)(offset & 0xFF);
            break;
        }
        step = length > 64 ? 64 : length;
        if (length > 64 && length - 64 < 4) step = length - 4;
        out[op++] = (unsigned char)(((step - 1) << 2) | 2);
        out[op++] = (unsigned char)(offset & 0xFF);
        out[op++] = (unsigned char)(offset >> 8);
        length -= step;
    }
    return op;
}

/* in's n bytes in Snappy's raw format in out (db_snappy_bound(n) bytes
 * at least): its size. */
size_t db_snappy_compress(const unsigned char *in, size_t n, unsigned char *out)
{
    size_t table[HASH_SIZE];
    size_t ip, anchor, op, v, misses;
    memset(table, 0, sizeof(table));
    op = 0;
    for (v = n; v >= 128; v >>= 7) out[op++] = (unsigned char)((v & 127) | 128);
    out[op++] = (unsigned char)v;
    ip = anchor = misses = 0;
    while (n >= 8 && ip + 4 <= n - 4) {
        size_t h, ref, length;
        h = hash4(in + ip);
        ref = table[h];
        table[h] = ip + 1;
        if (!ref || ip - (ref - 1) > 65535 || read32(in + ref - 1) != read32(in + ip)) {
            ip += 1 + (misses++ >> SKIP_SHIFT);
            continue;
        }
        misses = 0;
        ref--;
        length = 4;
        while (ip + length < n && in[ref + length] == in[ip + length]) length++;
        op = snappy_literal(out, op, in + anchor, ip - anchor);
        op = snappy_copy(out, op, ip - ref, length);
        ip += length;
        anchor = ip;
    }
    return snappy_literal(out, op, in + anchor, n - anchor);
}

/* The size a Snappy block decompresses to, from its preamble; -1 if bad. */
long db_snappy_length(const unsigned char *in, size_t n)
{
    unsigned long length;
    size_t i;
    unsigned shift;
    length = 0;
    for (i = 0, shift = 0; i < n && i < 5; i++, shift += 7) {
        length |= (unsigned long)(in[i] & 127) << shift;
        if (!(in[i] & 128)) return length > 0x7FFFFFFFUL ? -1 : (long)length;
    }
    return -1;
}

/* A Snappy block into out's capacity: its size, or -1 when it is
 * malformed, disagrees with its preamble or would not fit. */
long db_snappy_decompress(const unsigned char *in, size_t n, unsigned char *out, size_t capacity)
{
    size_t ip, op, length, offset, k;
    long expected;
    expected = db_snappy_length(in, n);
    if (expected < 0 || (size_t)expected > capacity) return -1;
    for (ip = 0; ip < n && (in[ip] & 128); ip++) {}
    ip++;
    op = 0;
    while (ip < n) {
        unsigned tag;
        tag = in[ip++];
        if ((tag & 3) == 0) {
            length = tag >> 2;
            if (length >= 60) {
                size_t bytes, j;
                bytes = length - 59;
                if (n - ip < bytes) return -1;
                for (length = 0, j = 0; j < bytes; j++) length |= (size_t)in[ip + j] << (8 * j);
                ip += bytes;
            }
            length++;
            if (length > n - ip || length > (size_t)expected - op) return -1;
            memcpy(out + op, in + ip, length);
            ip += length;
            op += length;
            continue;
        }
        if ((tag & 3) == 1) {
            if (n - ip < 1) return -1;
            length = 4 + ((tag >> 2) & 7);
            offset = ((size_t)(tag >> 5) << 8) | in[ip];
            ip += 1;
        } else if ((tag & 3) == 2) {
            if (n - ip < 2) return -1;
            length = (tag >> 2) + 1;
            offset = (size_t)in[ip] | ((size_t)in[ip + 1] << 8);
            ip += 2;
        } else {
            if (n - ip < 4) return -1;
            length = (tag >> 2) + 1;
            offset = (size_t)read32(in + ip);
            ip += 4;
        }
        if (!offset || offset > op || length > (size_t)expected - op) return -1;
        if (offset >= length) memcpy(out + op, out + op - offset, length);
        else
            for (k = 0; k < length; k++) out[op + k] = out[op - offset + k];
        op += length;
    }
    return op == (size_t)expected ? (long)op : -1;
}
