/* compress.c's LZ4 and Snappy: blocks made by the reference libraries
 * decode to their text; every kind of input (empty, random, runs, text,
 * repeats farther than an offset reaches, long matches) comes back from
 * both formats, within the bound; a buffer one byte short is refused;
 * and damaged blocks, flipped and cut, never read or write outside their
 * buffers (run under the sanitizers too). */
#include "compress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char lz4_vector1[] = {
    0xf0, 0x10, 0x74, 0x68, 0x65, 0x20, 0x71, 0x75, 0x69, 0x63, 0x6b, 0x20, 0x62, 0x72, 0x6f, 0x77,
    0x6e, 0x20, 0x66, 0x6f, 0x78, 0x20, 0x6a, 0x75, 0x6d, 0x70, 0x73, 0x20, 0x6f, 0x76, 0x65, 0x72,
    0x20, 0x1f, 0x00, 0x91, 0x6c, 0x61, 0x7a, 0x79, 0x20, 0x64, 0x6f, 0x67, 0x3b, 0x0e, 0x00, 0x0f,
    0x2d, 0x00, 0xca, 0x50, 0x74, 0x61, 0x69, 0x6c, 0x21};
static const unsigned char snappy_vector1[] = {
    0x93, 0x02, 0x78, 0x74, 0x68, 0x65, 0x20, 0x71, 0x75, 0x69, 0x63, 0x6b, 0x20, 0x62, 0x72, 0x6f,
    0x77, 0x6e, 0x20, 0x66, 0x6f, 0x78, 0x20, 0x6a, 0x75, 0x6d, 0x70, 0x73, 0x20, 0x6f, 0x76, 0x65,
    0x72, 0x20, 0x01, 0x1f, 0x20, 0x6c, 0x61, 0x7a, 0x79, 0x20, 0x64, 0x6f, 0x67, 0x3b, 0x05, 0x0e,
    0xfe, 0x2d, 0x00, 0xfe, 0x2d, 0x00, 0xfe, 0x2d, 0x00, 0x76, 0x2d, 0x00, 0x0c, 0x61, 0x69, 0x6c,
    0x21};
static const unsigned char lz4_vector2[] = {
    0xff, 0x31, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
    0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d,
    0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d,
    0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d,
    0x3e, 0x3f, 0x40, 0x00, 0x6b, 0x50, 0x3e, 0x3f, 0x78, 0x79, 0x7a};
static const unsigned char snappy_vector2[] = {
    0xc3, 0x01, 0xf0, 0x40, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
    0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
    0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b,
    0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b,
    0x3c, 0x3d, 0x3e, 0x3f, 0x00, 0xfe, 0x40, 0x00, 0xfa, 0x40, 0x00, 0x08, 0x78, 0x79, 0x7a};

#define GUARD 64

static unsigned long checks, state = 12345;

static void fail(const char *what, size_t n, int kind)
{
    fprintf(stderr, "test-compress: %s (size %lu, kind %d)\n", what, (unsigned long)n, kind);
    exit(1);
}

static unsigned next(void)
{
    state = (state * 1103515245UL + 12345UL) & 0x7FFFFFFFUL;
    return (unsigned)(state >> 8);
}

static void fill(unsigned char *p, size_t n, int kind)
{
    size_t i;
    static const char *const words[] = {"select ", "from ", "where ", "rows ", "id = ", "'text' ", ", "};
    switch (kind) {
    case 0:
        for (i = 0; i < n; i++) p[i] = (unsigned char)next();
        break;
    case 1:
        for (i = 0; i < n; i++) p[i] = (unsigned char)("ab"[next() % 2]);
        break;
    case 2:
        memset(p, 0, n);
        break;
    case 3:
        for (i = 0; i < n;) {
            const char *w;
            size_t k;
            w = words[next() % 7];
            for (k = 0; w[k] && i < n; k++) p[i++] = (unsigned char)w[k];
        }
        break;
    case 4:
        /* A random block repeated past the farthest offset: no match reaches it. */
        for (i = 0; i < n; i++) p[i] = i < 70000 ? (unsigned char)next() : p[i - 70000];
        break;
    default:
        /* Long runs with a byte changed now and then: long matches. */
        for (i = 0; i < n; i++) p[i] = (unsigned char)(next() % 997 ? (i / 3000) & 0xFF : next());
        break;
    }
}

static void guarded(unsigned char *p, size_t capacity)
{
    memset(p + capacity, 0xA5, GUARD);
}

static void untouched(const unsigned char *p, size_t capacity, const char *what, size_t n, int kind)
{
    size_t i;
    for (i = 0; i < GUARD; i++)
        if (p[capacity + i] != 0xA5) fail(what, n, kind);
}

static void vector(const unsigned char *block, size_t size, int snappy, const unsigned char *want, size_t n)
{
    unsigned char out[400];
    long got;
    got = snappy ? db_snappy_decompress(block, size, out, sizeof(out)) : db_lz4_decompress(block, size, out, n);
    if (got != (long)n || memcmp(out, want, n)) fail(snappy ? "a Snappy vector" : "an LZ4 vector", n, 0);
    checks++;
}

static void round_trip(const unsigned char *in, size_t n, int kind, unsigned char *packed, unsigned char *out)
{
    size_t size;
    long got;
    size = db_lz4_compress(in, n, packed);
    if (size > db_lz4_bound(n)) fail("LZ4 past its bound", n, kind);
    guarded(out, n);
    got = db_lz4_decompress(packed, size, out, n);
    if (got != (long)n || (n && memcmp(out, in, n))) fail("LZ4 round trip", n, kind);
    untouched(out, n, "LZ4 wrote past its output", n, kind);
    if (n) {
        guarded(out, n - 1);
        if (db_lz4_decompress(packed, size, out, n - 1) != -1) fail("LZ4 one byte short", n, kind);
        untouched(out, n - 1, "LZ4 wrote past a short output", n, kind);
    }
    size = db_snappy_compress(in, n, packed);
    if (size > db_snappy_bound(n)) fail("Snappy past its bound", n, kind);
    if (db_snappy_length(packed, size) != (long)n) fail("Snappy's preamble", n, kind);
    guarded(out, n);
    got = db_snappy_decompress(packed, size, out, n);
    if (got != (long)n || (n && memcmp(out, in, n))) fail("Snappy round trip", n, kind);
    untouched(out, n, "Snappy wrote past its output", n, kind);
    if (n && db_snappy_decompress(packed, size, out, n - 1) != -1) fail("Snappy one byte short", n, kind);
    checks += 6;
}

/* Damaged copies of a good block: an answer within the capacity or -1,
 * and nothing written past it. The copy is exactly as long as its
 * input, so the sanitizer sees a read past it. */
static void damaged(const unsigned char *packed, size_t size, int snappy, size_t n, unsigned char *out)
{
    int round;
    for (round = 0; round < 40; round++) {
        unsigned char *copy;
        size_t cut, flips, i, capacity;
        long got;
        cut = round % 4 == 0 && size ? next() % size : size;
        copy = (unsigned char *)malloc(cut ? cut : 1);
        if (!copy) fail("out of memory", n, 0);
        memcpy(copy, packed, cut);
        flips = round % 4 == 0 ? 0 : 1 + next() % 3;
        for (i = 0; i < flips && cut; i++) copy[next() % cut] ^= (unsigned char)(1 + next() % 255);
        capacity = n + 16;
        guarded(out, capacity);
        got = snappy ? db_snappy_decompress(copy, cut, out, capacity) : db_lz4_decompress(copy, cut, out, capacity);
        if (got < -1 || got > (long)capacity) fail("a damaged block's answer", n, round);
        untouched(out, capacity, "a damaged block wrote past its output", n, round);
        free(copy);
        checks++;
    }
}

int main(void)
{
    static const size_t sizes[] = {41, 60, 100, 255, 256, 270, 1000, 4096, 65535, 65536, 65537, 140000, 300000};
    unsigned char text1[300], text2[200];
    unsigned char *in, *packed, *out;
    size_t i, n, max;
    int kind;
    for (i = 0; i < 6; i++) memcpy(text1 + i * 45, "the quick brown fox jumps over the lazy dog; ", 45);
    memcpy(text1 + 270, "tail!", 5);
    for (i = 0; i < 192; i++) text2[i] = (unsigned char)(i % 64);
    memcpy(text2 + 192, "xyz", 3);
    vector(lz4_vector1, sizeof(lz4_vector1), 0, text1, 275);
    vector(snappy_vector1, sizeof(snappy_vector1), 1, text1, 275);
    vector(lz4_vector2, sizeof(lz4_vector2), 0, text2, 195);
    vector(snappy_vector2, sizeof(snappy_vector2), 1, text2, 195);
    max = 300000;
    in = (unsigned char *)malloc(max);
    packed = (unsigned char *)malloc(db_snappy_bound(max) + db_lz4_bound(max));
    out = (unsigned char *)malloc(max + 16 + GUARD);
    if (!in || !packed || !out) fail("out of memory", max, 0);
    for (kind = 0; kind < 6; kind++) {
        for (n = 0; n <= 40; n++) {
            fill(in, n, kind);
            round_trip(in, n, kind, packed, out);
        }
        for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            fill(in, sizes[i], kind);
            round_trip(in, sizes[i], kind, packed, out);
        }
        for (i = 0; i < 30; i++) {
            size_t size;
            n = 1 + next() % 3000;
            fill(in, n, kind);
            size = db_lz4_compress(in, n, packed);
            damaged(packed, size, 0, n, out);
            size = db_snappy_compress(in, n, packed);
            damaged(packed, size, 1, n, out);
        }
    }
    for (i = 0; i < 2000; i++) {
        /* Pure noise as a block. */
        long got;
        n = next() % 200;
        fill(in, n, 0);
        got = db_lz4_decompress(in, n, out, 1000);
        if (got < -1 || got > 1000) fail("noise as LZ4", n, 0);
        got = db_snappy_decompress(in, n, out, 1000);
        if (got < -1 || got > 1000) fail("noise as Snappy", n, 0);
        checks += 2;
    }
    free(in);
    free(packed);
    free(out);
    printf("compress: %lu checks\n", checks);
    return 0;
}
