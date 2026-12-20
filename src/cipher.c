/* Encrypted stores: ChaCha20 and Poly1305 as RFC 8439 defines them, their
 * AEAD, the keys of a store, and a page layer that seals each page.
 *
 * A store made with a key gets a random key of its own (32 bytes), and
 * dsadb.keys keeps it sealed by a key derived from the passphrase
 * (PBKDF2-HMAC-SHA-256 over a random salt). Changing the passphrase
 * seals the same key again: no page is rewritten. Each page write takes
 * a fresh nonce, an eight-byte random prefix drawn at open and a counter,
 * so the same key never seals two writes with one nonce: a prefix is
 * drawn again when the counter would wrap or the process forks. */
#define _POSIX_C_SOURCE 200809L
#include "cipher.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if UINT_MAX == 0xFFFFFFFFUL
typedef unsigned int u32;
#define W32(x) (x)
#else
typedef unsigned long u32;
#define W32(x) ((x) & 0xFFFFFFFFUL)
#endif
#define ROTL(x, n) W32(((x) << (n)) | ((x) >> (32 - (n))))

static u32 get32(const unsigned char *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | W32((u32)p[3] << 24);
}

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v & 255);
    p[1] = (unsigned char)(v >> 8 & 255);
    p[2] = (unsigned char)(v >> 16 & 255);
    p[3] = (unsigned char)(v >> 24 & 255);
}

void db_wipe(void *p, size_t n)
{
    volatile unsigned char *q;
    q = (volatile unsigned char *)p;
    while (n--) *q++ = 0;
}

/* ---- ChaCha20 ---------------------------------------------------------- */

#define QR(a, b, c, d) \
    a = W32(a + b); d ^= a; d = ROTL(d, 16); \
    c = W32(c + d); b ^= c; b = ROTL(b, 12); \
    a = W32(a + b); d ^= a; d = ROTL(d, 8);  \
    c = W32(c + d); b ^= c; b = ROTL(b, 7)

static void chacha_setup(u32 s[16], const unsigned char key[32], const unsigned char nonce[12], unsigned long counter)
{
    int i;
    s[0] = 0x61707865UL; s[1] = 0x3320646eUL; s[2] = 0x79622d32UL; s[3] = 0x6b206574UL;
    for (i = 0; i < 8; i++) s[4 + i] = get32(key + 4 * i);
    s[12] = (u32)W32(counter);
    for (i = 0; i < 3; i++) s[13 + i] = get32(nonce + 4 * i);
}

static void chacha_block(const u32 in[16], u32 out[16])
{
    u32 x0, x1, x2, x3, x4, x5, x6, x7, x8, x9, x10, x11, x12, x13, x14, x15;
    int i;
    x0 = in[0]; x1 = in[1]; x2 = in[2]; x3 = in[3]; x4 = in[4]; x5 = in[5]; x6 = in[6]; x7 = in[7];
    x8 = in[8]; x9 = in[9]; x10 = in[10]; x11 = in[11]; x12 = in[12]; x13 = in[13]; x14 = in[14]; x15 = in[15];
    for (i = 0; i < 10; i++) {
        QR(x0, x4, x8, x12); QR(x1, x5, x9, x13); QR(x2, x6, x10, x14); QR(x3, x7, x11, x15);
        QR(x0, x5, x10, x15); QR(x1, x6, x11, x12); QR(x2, x7, x8, x13); QR(x3, x4, x9, x14);
    }
    out[0] = W32(x0 + in[0]); out[1] = W32(x1 + in[1]); out[2] = W32(x2 + in[2]); out[3] = W32(x3 + in[3]);
    out[4] = W32(x4 + in[4]); out[5] = W32(x5 + in[5]); out[6] = W32(x6 + in[6]); out[7] = W32(x7 + in[7]);
    out[8] = W32(x8 + in[8]); out[9] = W32(x9 + in[9]); out[10] = W32(x10 + in[10]);
    out[11] = W32(x11 + in[11]); out[12] = W32(x12 + in[12]); out[13] = W32(x13 + in[13]);
    out[14] = W32(x14 + in[14]); out[15] = W32(x15 + in[15]);
}

void db_chacha20(const unsigned char key[32], const unsigned char nonce[12], unsigned long counter,
                 const unsigned char *in, unsigned char *out, size_t n)
{
    u32 s[16], k[16];
    unsigned char block[64];
    size_t i, j;
    chacha_setup(s, key, nonce, counter);
    while (n >= 64) {
        chacha_block(s, k);
        for (j = 0; j < 16; j++) put32(out + 4 * j, get32(in + 4 * j) ^ k[j]);
        s[12] = W32(s[12] + 1);
        in += 64; out += 64; n -= 64;
    }
    if (n) {
        chacha_block(s, k);
        for (j = 0; j < 16; j++) put32(block + 4 * j, k[j]);
        for (i = 0; i < n; i++) out[i] = (unsigned char)(in[i] ^ block[i]);
        db_wipe(block, sizeof(block));
    }
    db_wipe(k, sizeof(k));
    db_wipe(s, sizeof(s));
}

/* ---- Poly1305 ------------------------------------------------------------
 * Where unsigned long has 64 bits: five 26-bit limbs, products summed in
 * 64 bits (Andrew Moon's poly1305-donna-32 layout). Elsewhere seventeen
 * 8-bit limbs whose products fit 32 bits (as TweetNaCl does). */
#if ULONG_MAX > 0xFFFFFFFFUL && !defined(DB_POLY_PORTABLE)
#define POLY_WIDE 1
#endif

typedef struct poly {
#ifdef POLY_WIDE
    unsigned long r[5], h[5], pad[4];
#else
    unsigned long r[17], h[17], pad[17];
#endif
    unsigned char buffer[16];
    size_t used;
} poly_t;

#ifdef POLY_WIDE
static void poly_init(poly_t *p, const unsigned char key[32])
{
    int i;
    p->r[0] = (unsigned long)get32(key + 0) & 0x3ffffffUL;
    p->r[1] = ((unsigned long)get32(key + 3) >> 2) & 0x3ffff03UL;
    p->r[2] = ((unsigned long)get32(key + 6) >> 4) & 0x3ffc0ffUL;
    p->r[3] = ((unsigned long)get32(key + 9) >> 6) & 0x3f03fffUL;
    p->r[4] = ((unsigned long)get32(key + 12) >> 8) & 0x00fffffUL;
    for (i = 0; i < 5; i++) p->h[i] = 0;
    for (i = 0; i < 4; i++) p->pad[i] = (unsigned long)get32(key + 16 + 4 * i);
    p->used = 0;
}

static void poly_blocks(poly_t *p, const unsigned char *m, size_t bytes, unsigned long hibit)
{
    unsigned long r0, r1, r2, r3, r4, s1, s2, s3, s4, h0, h1, h2, h3, h4, d0, d1, d2, d3, d4, c;
    r0 = p->r[0]; r1 = p->r[1]; r2 = p->r[2]; r3 = p->r[3]; r4 = p->r[4];
    s1 = r1 * 5; s2 = r2 * 5; s3 = r3 * 5; s4 = r4 * 5;
    h0 = p->h[0]; h1 = p->h[1]; h2 = p->h[2]; h3 = p->h[3]; h4 = p->h[4];
    while (bytes >= 16) {
        h0 += (unsigned long)get32(m + 0) & 0x3ffffffUL;
        h1 += ((unsigned long)get32(m + 3) >> 2) & 0x3ffffffUL;
        h2 += ((unsigned long)get32(m + 6) >> 4) & 0x3ffffffUL;
        h3 += ((unsigned long)get32(m + 9) >> 6) & 0x3ffffffUL;
        h4 += ((unsigned long)get32(m + 12) >> 8) | hibit;
        d0 = h0 * r0 + h1 * s4 + h2 * s3 + h3 * s2 + h4 * s1;
        d1 = h0 * r1 + h1 * r0 + h2 * s4 + h3 * s3 + h4 * s2;
        d2 = h0 * r2 + h1 * r1 + h2 * r0 + h3 * s4 + h4 * s3;
        d3 = h0 * r3 + h1 * r2 + h2 * r1 + h3 * r0 + h4 * s4;
        d4 = h0 * r4 + h1 * r3 + h2 * r2 + h3 * r1 + h4 * r0;
        c = d0 >> 26; h0 = d0 & 0x3ffffffUL;
        d1 += c; c = d1 >> 26; h1 = d1 & 0x3ffffffUL;
        d2 += c; c = d2 >> 26; h2 = d2 & 0x3ffffffUL;
        d3 += c; c = d3 >> 26; h3 = d3 & 0x3ffffffUL;
        d4 += c; c = d4 >> 26; h4 = d4 & 0x3ffffffUL;
        h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffffUL;
        h1 += c;
        m += 16;
        bytes -= 16;
    }
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2; p->h[3] = h3; p->h[4] = h4;
}

static void poly_finish(poly_t *p, unsigned char tag[16])
{
    unsigned long h0, h1, h2, h3, h4, g0, g1, g2, g3, g4, c, mask, f;
    if (p->used) {
        size_t i;
        p->buffer[p->used] = 1;
        for (i = p->used + 1; i < 16; i++) p->buffer[i] = 0;
        poly_blocks(p, p->buffer, 16, 0);
    }
    h0 = p->h[0]; h1 = p->h[1]; h2 = p->h[2]; h3 = p->h[3]; h4 = p->h[4];
    c = h1 >> 26; h1 &= 0x3ffffffUL;
    h2 += c; c = h2 >> 26; h2 &= 0x3ffffffUL;
    h3 += c; c = h3 >> 26; h3 &= 0x3ffffffUL;
    h4 += c; c = h4 >> 26; h4 &= 0x3ffffffUL;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffffUL;
    h1 += c;
    g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffffUL;
    g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffffUL;
    g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffffUL;
    g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffffUL;
    g4 = h4 + c - (1UL << 26);
    /* h when h < 2^130 - 5 (g4 went below zero), g otherwise. */
    mask = (g4 >> (sizeof(unsigned long) * CHAR_BIT - 1)) - 1;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;
    h0 = (h0 | (h1 << 26)) & 0xffffffffUL;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffUL;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffUL;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffUL;
    f = h0 + p->pad[0]; h0 = f & 0xffffffffUL;
    f = h1 + p->pad[1] + (f >> 32); h1 = f & 0xffffffffUL;
    f = h2 + p->pad[2] + (f >> 32); h2 = f & 0xffffffffUL;
    f = h3 + p->pad[3] + (f >> 32); h3 = f & 0xffffffffUL;
    put32(tag, h0); put32(tag + 4, h1); put32(tag + 8, h2); put32(tag + 12, h3);
    db_wipe(p, sizeof(*p));
}
#else
static void poly_init(poly_t *p, const unsigned char key[32])
{
    int j;
    for (j = 0; j < 17; j++) p->r[j] = p->h[j] = p->pad[j] = 0;
    for (j = 0; j < 16; j++) p->r[j] = key[j];
    p->r[3] &= 15; p->r[4] &= 252; p->r[7] &= 15; p->r[8] &= 252;
    p->r[11] &= 15; p->r[12] &= 252; p->r[15] &= 15;
    for (j = 0; j < 16; j++) p->pad[j] = key[16 + j];
    p->used = 0;
}

static void add1305(unsigned long *h, const unsigned long *c)
{
    unsigned long u;
    int j;
    u = 0;
    for (j = 0; j < 17; j++) {
        u += h[j] + c[j];
        h[j] = u & 255;
        u >>= 8;
    }
}

/* One block of n bytes (16, or fewer for the last one, which then takes
 * its 0x01 byte where it ends instead of at 2^128). */
static void poly_block(poly_t *p, const unsigned char *m, size_t n)
{
    unsigned long c[17], x[17], u;
    int i, j;
    for (j = 0; j < 17; j++) c[j] = 0;
    for (j = 0; j < (int)n; j++) c[j] = m[j];
    c[n] = 1;
    add1305(p->h, c);
    for (i = 0; i < 17; i++) {
        x[i] = 0;
        for (j = 0; j < 17; j++) x[i] += p->h[j] * (j <= i ? p->r[i - j] : 320 * p->r[i + 17 - j]);
    }
    for (i = 0; i < 17; i++) p->h[i] = x[i];
    u = 0;
    for (j = 0; j < 16; j++) { u += p->h[j]; p->h[j] = u & 255; u >>= 8; }
    u += p->h[16]; p->h[16] = u & 3;
    u = 5 * (u >> 2);
    for (j = 0; j < 16; j++) { u += p->h[j]; p->h[j] = u & 255; u >>= 8; }
    u += p->h[16]; p->h[16] = u;
}

static void poly_blocks(poly_t *p, const unsigned char *m, size_t bytes, unsigned long hibit)
{
    (void)hibit;
    while (bytes >= 16) {
        poly_block(p, m, 16);
        m += 16;
        bytes -= 16;
    }
}

static void poly_finish(poly_t *p, unsigned char tag[16])
{
    static const unsigned long minusp[17] = { 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 252 };
    unsigned long g[17], s;
    int j;
    if (p->used) poly_block(p, p->buffer, p->used);
    for (j = 0; j < 17; j++) g[j] = p->h[j];
    add1305(p->h, minusp);
    s = 0UL - (p->h[16] >> 7);
    for (j = 0; j < 17; j++) p->h[j] ^= s & (g[j] ^ p->h[j]);
    add1305(p->h, p->pad);
    for (j = 0; j < 16; j++) tag[j] = (unsigned char)p->h[j];
    db_wipe(p, sizeof(*p));
    db_wipe(g, sizeof(g));
}
#endif

static void poly_update(poly_t *p, const unsigned char *m, size_t n)
{
    size_t take;
    if (p->used) {
        take = 16 - p->used;
        if (take > n) take = n;
        memcpy(p->buffer + p->used, m, take);
        p->used += take;
        m += take;
        n -= take;
        if (p->used < 16) return;
        poly_blocks(p, p->buffer, 16, 1UL << 24);
        p->used = 0;
    }
    take = n & ~(size_t)15;
    if (take) poly_blocks(p, m, take, 1UL << 24);
    m += take;
    n -= take;
    if (n) {
        memcpy(p->buffer, m, n);
        p->used = n;
    }
}

void db_poly1305(const unsigned char key[32], const unsigned char *m, size_t n, unsigned char tag[16])
{
    poly_t p;
    poly_init(&p, key);
    poly_update(&p, m, n);
    poly_finish(&p, tag);
}

/* ---- the AEAD -------------------------------------------------------------- */

static void aead_tag(const unsigned char key[32], const unsigned char nonce[12], const unsigned char *aad,
                     size_t aad_size, const unsigned char *cipher, size_t n, unsigned char tag[16])
{
    static const unsigned char zeros[16] = { 0 };
    u32 s[16], k[16];
    unsigned char otk[32], lengths[16];
    poly_t p;
    int j;
    chacha_setup(s, key, nonce, 0);
    chacha_block(s, k);
    for (j = 0; j < 8; j++) put32(otk + 4 * j, k[j]);
    poly_init(&p, otk);
    poly_update(&p, aad, aad_size);
    if (aad_size % 16) poly_update(&p, zeros, 16 - aad_size % 16);
    poly_update(&p, cipher, n);
    if (n % 16) poly_update(&p, zeros, 16 - n % 16);
    put32(lengths, (unsigned long)aad_size); put32(lengths + 4, 0);
    put32(lengths + 8, (unsigned long)n); put32(lengths + 12, 0);
    poly_update(&p, lengths, 16);
    poly_finish(&p, tag);
    db_wipe(otk, sizeof(otk));
    db_wipe(k, sizeof(k));
    db_wipe(s, sizeof(s));
}

void db_aead_seal(const unsigned char key[32], const unsigned char nonce[12], const unsigned char *aad,
                  size_t aad_size, const unsigned char *in, unsigned char *out, size_t n, unsigned char tag[16])
{
    db_chacha20(key, nonce, 1, in, out, n);
    aead_tag(key, nonce, aad, aad_size, out, n, tag);
}

int db_aead_open(const unsigned char key[32], const unsigned char nonce[12], const unsigned char *aad,
                 size_t aad_size, const unsigned char *in, unsigned char *out, size_t n,
                 const unsigned char tag[16])
{
    unsigned char expect[16];
    unsigned diff;
    int i;
    aead_tag(key, nonce, aad, aad_size, in, n, expect);
    diff = 0;
    for (i = 0; i < 16; i++) diff |= (unsigned)(expect[i] ^ tag[i]);
    if (diff) return 0;
    db_chacha20(key, nonce, 1, in, out, n);
    return 1;
}

int db_random_bytes(unsigned char *out, size_t n)
{
    size_t done;
    ssize_t got;
    int fd;
    do { fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return 0;
    done = 0;
    while (done < n) {
        got = read(fd, out + done, n - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        done += (size_t)got;
    }
    (void)close(fd);
    return done == n;
}

/* ---- a store's keys -------------------------------------------------------
 * dsadb.keys, DB_KEYS_BYTES little-endian bytes:
 *     0  "DSKY"            4  version (1)     8  cipher (1: ChaCha20-Poly1305)
 *    12  kdf (1: PBKDF2-HMAC-SHA-256)        16  rounds
 *    20  the key's generation               24  salt (16 bytes)
 *    40  nonce (12)        52  the store's key, sealed (32)   84  its tag (16)
 *   100  zeros (24)       124  CRC-32 of the bytes before
 * The seal's associated data is bytes 0 to 40, so the rounds and salt
 * cannot be changed under the key either. */
struct db_keyring {
    unsigned char key[DB_CIPHER_KEY];
    unsigned long generation, counter, failures, iterations;
    unsigned char prefix[8];
    long pid;
    int ephemeral;
    unsigned char file[DB_KEYS_BYTES];
    /* One inner page, the largest a store sealed with these keys has
     * needed (made at its first call, not before: a reader of compressed
     * pages, which reads in place, never makes one of a block's size),
     * that they share: each call fills and empties it before returning,
     * and a handle's stores are called from one thread at a time. */
    unsigned char *page;
    size_t page_size;
};

/* A prefix of eight 0xFF bytes is never drawn: its nonces are the check
 * value's (db_keyring_check). */
static int fresh_prefix(db_keyring_t *k)
{
    int i, all;
    do {
        if (!db_random_bytes(k->prefix, sizeof(k->prefix))) return 0;
        for (i = all = 0; i < 8; i++) all += k->prefix[i] == 0xFF;
    } while (all == 8);
    k->counter = 0;
    k->pid = (long)getpid();
    return 1;
}

/* The next write's nonce: 0 without a source of randomness. */
static int next_nonce(db_keyring_t *k, unsigned char nonce[12])
{
    if (k->pid != (long)getpid() || k->counter >= 0xFFFFFFFFUL) {
        if (!fresh_prefix(k)) return 0;
    }
    memcpy(nonce, k->prefix, 8);
    put32(nonce + 8, k->counter);
    k->counter++;
    return 1;
}

static int sync_fd(int fd)
{
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

/* dsadb.keys written whole beside, synced, then renamed over the old
 * one and the directory synced: a crash leaves one or the other. */
static int write_keys(int dir, const unsigned char *bytes)
{
    size_t done;
    ssize_t n;
    int fd, ok;
    (void)unlinkat(dir, DB_KEYS_NAME ".new", 0);
    fd = openat(dir, DB_KEYS_NAME ".new", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    done = 0;
    while (done < DB_KEYS_BYTES) {
        n = write(fd, bytes + done, DB_KEYS_BYTES - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    ok = done == DB_KEYS_BYTES && sync_fd(fd) == 0;
    (void)close(fd);
    if (ok) ok = renameat(dir, DB_KEYS_NAME ".new", dir, DB_KEYS_NAME) == 0 && sync_fd(dir) == 0;
    if (!ok) (void)unlinkat(dir, DB_KEYS_NAME ".new", 0);
    return ok;
}

/* 1 with the file's bytes, 0 when it is missing, -1 when unreadable or
 * not DB_KEYS_BYTES long. */
static int read_keys(int dir, unsigned char *bytes)
{
    struct stat info;
    size_t done;
    ssize_t n;
    int fd;
    fd = openat(dir, DB_KEYS_NAME, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size != DB_KEYS_BYTES) {
        (void)close(fd);
        return -1;
    }
    done = 0;
    while (done < DB_KEYS_BYTES) {
        n = read(fd, bytes + done, DB_KEYS_BYTES - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    (void)close(fd);
    return done == DB_KEYS_BYTES ? 1 : -1;
}

/* The file's bytes with the key sealed by kek under a fresh nonce. */
static int seal_file(db_keyring_t *k, const unsigned char kek[32], const unsigned char salt[16],
                     unsigned long iterations)
{
    unsigned char *f;
    f = k->file;
    memset(f, 0, DB_KEYS_BYTES);
    memcpy(f, "DSKY", 4);
    put32(f + 4, 1);
    put32(f + 8, 1);
    put32(f + 12, 1);
    put32(f + 16, iterations);
    put32(f + 20, k->generation);
    memcpy(f + 24, salt, 16);
    if (!db_random_bytes(f + 40, DB_CIPHER_NONCE)) return 0;
    db_aead_seal(kek, f + 40, f, 40, k->key, f + 52, DB_CIPHER_KEY, f + 84);
    put32(f + 124, db_crc32(0, f, 124));
    return 1;
}

static db_keyring_t *keyring_new(db_t *db)
{
    db_keyring_t *k;
    k = (db_keyring_t *)db_calloc(db, 1, sizeof(*k));
    if (!k) {
        (void)db_alloc_error(db);
        return NULL;
    }
    return k;
}

static void *no_randomness(db_t *db, db_keyring_t *k)
{
    (void)db_fail(db, DB_IO, 0, "an encrypted store needs /dev/urandom");
    db_keyring_free(db, k);
    return NULL;
}

/* A passphrase's key: PBKDF2-HMAC-SHA-256, a 32-byte block. */
static void derive(const unsigned char *pass, size_t size, const unsigned char salt[16], unsigned long rounds,
                   unsigned char kek[32])
{
    db_pbkdf2_sha256(pass, size, salt, 16, rounds, kek);
}

static db_status_t store_keys(db_t *db, db_keyring_t *k, int dir, const unsigned char *pass, size_t size,
                              unsigned long iterations)
{
    unsigned char salt[16], kek[32];
    int ok;
    if (!db_random_bytes(salt, sizeof(salt))) return db_fail(db, DB_IO, 0, "an encrypted store needs /dev/urandom");
    derive(pass, size, salt, iterations, kek);
    ok = seal_file(k, kek, salt, iterations);
    db_wipe(kek, sizeof(kek));
    if (!ok) return db_fail(db, DB_IO, 0, "an encrypted store needs /dev/urandom");
    k->iterations = iterations;
    if (dir >= 0 && !write_keys(dir, k->file)) return db_fail(db, DB_IO, 0, "cannot write dsadb.keys");
    return DB_OK;
}

db_keyring_t *db_keyring_create(db_t *db, int dir, const unsigned char *pass, size_t size,
                                unsigned long iterations)
{
    db_keyring_t *k;
    k = keyring_new(db);
    if (!k) return NULL;
    if (!iterations) iterations = DB_CIPHER_ITERATIONS;
    if (iterations > 0xFFFFFFFFUL) iterations = 0xFFFFFFFFUL;
    k->generation = 1;
    if (!db_random_bytes(k->key, sizeof(k->key)) || !fresh_prefix(k)) return no_randomness(db, k);
    if (store_keys(db, k, dir, pass, size, iterations) != DB_OK) {
        db_keyring_free(db, k);
        return NULL;
    }
    return k;
}

db_keyring_t *db_keyring_open(db_t *db, int dir, const unsigned char *pass, size_t size)
{
    unsigned char f[DB_KEYS_BYTES];
    int got;
    got = read_keys(dir, f);
    if (got <= 0) {
        (void)db_fail(db, got == 0 ? DB_NOT_FOUND : DB_CORRUPT, 0, "dsadb.keys is missing or damaged");
        return NULL;
    }
    return db_keyring_unwrap(db, f, pass, size);
}

const unsigned char *db_keyring_file(const db_keyring_t *k)
{
    return k->file;
}

db_keyring_t *db_keyring_unwrap(db_t *db, const unsigned char *file, const unsigned char *pass, size_t size)
{
    db_keyring_t *k;
    unsigned char kek[32];
    unsigned char *f;
    int opened;
    k = keyring_new(db);
    if (!k) return NULL;
    f = k->file;
    memcpy(f, file, DB_KEYS_BYTES);
    if (memcmp(f, "DSKY", 4) || get32(f + 124) != db_crc32(0, f, 124)) {
        (void)db_fail(db, DB_CORRUPT, 0, "dsadb.keys is missing or damaged");
        db_keyring_free(db, k);
        return NULL;
    }
    if (get32(f + 4) != 1 || get32(f + 8) != 1 || get32(f + 12) != 1 || !get32(f + 16)) {
        (void)db_fail(db, DB_FORMAT, 0, "dsadb.keys has a version or cipher this build does not know");
        db_keyring_free(db, k);
        return NULL;
    }
    k->iterations = (unsigned long)get32(f + 16);
    k->generation = (unsigned long)get32(f + 20);
    derive(pass, size, f + 24, k->iterations, kek);
    opened = db_aead_open(kek, f + 40, f, 40, f + 52, k->key, DB_CIPHER_KEY, f + 84);
    db_wipe(kek, sizeof(kek));
    if (!opened) {
        (void)db_fail_state(db, "28P01", DB_DENIED, 0, "the key does not open this encrypted store");
        db_keyring_free(db, k);
        return NULL;
    }
    if (!fresh_prefix(k)) return no_randomness(db, k);
    return k;
}

db_keyring_t *db_keyring_copy(db_t *db, const db_keyring_t *from, int dir)
{
    db_keyring_t *k;
    k = keyring_new(db);
    if (!k) return NULL;
    memcpy(k->key, from->key, sizeof(k->key));
    memcpy(k->file, from->file, sizeof(k->file));
    k->generation = from->generation;
    k->iterations = from->iterations;
    k->ephemeral = from->ephemeral;
    /* Never the original's nonces: the two stores share the key. */
    if (!fresh_prefix(k)) return no_randomness(db, k);
    if (dir >= 0 && !write_keys(dir, k->file)) {
        (void)db_fail(db, DB_IO, 0, "cannot write dsadb.keys");
        db_keyring_free(db, k);
        return NULL;
    }
    return k;
}

db_keyring_t *db_keyring_ephemeral(db_t *db)
{
    db_keyring_t *k;
    k = keyring_new(db);
    if (!k) return NULL;
    k->generation = 1;
    k->ephemeral = 1;
    if (!db_random_bytes(k->key, sizeof(k->key)) || !fresh_prefix(k)) return no_randomness(db, k);
    return k;
}

db_status_t db_keyring_rewrap(db_t *db, db_keyring_t *k, int dir, const unsigned char *pass, size_t size,
                              unsigned long iterations)
{
    unsigned char saved[DB_KEYS_BYTES];
    unsigned long rounds;
    db_status_t status;
    if (k->ephemeral) return db_fail(db, DB_STATE, 0, "a temporary key has no passphrase");
    memcpy(saved, k->file, sizeof(saved));
    rounds = k->iterations;
    status = store_keys(db, k, dir, pass, size, iterations ? iterations : k->iterations);
    if (status != DB_OK) {
        memcpy(k->file, saved, sizeof(saved));
        k->iterations = rounds;
    }
    return status;
}

int db_keyring_matches(const db_keyring_t *k, int dir)
{
    unsigned char bytes[DB_KEYS_BYTES];
    return read_keys(dir, bytes) == 1 && !memcmp(bytes, k->file, DB_KEYS_BYTES);
}

unsigned long db_keyring_failures(const db_keyring_t *k)
{
    return k ? k->failures : 0;
}

unsigned long db_keyring_iterations(const db_keyring_t *k)
{
    return k ? k->iterations : 0;
}

void db_keyring_free(db_t *db, db_keyring_t *k)
{
    if (!k) return;
    if (k->page) {
        db_wipe(k->page, k->page_size);
        db_free(db, k->page);
    }
    db_wipe(k, sizeof(*k));
    db_free(db, k);
}

/* ---- temporary files: streams under the keys -------------------------------- */

int db_keyring_nonce(db_keyring_t *k, unsigned char nonce[12])
{
    return next_nonce(k, nonce);
}

void db_keyring_block(const db_keyring_t *k, const unsigned char nonce[12], unsigned long counter,
                      unsigned char out[64])
{
    u32 s[16], x[16];
    int j;
    chacha_setup(s, k->key, nonce, counter);
    chacha_block(s, x);
    for (j = 0; j < 16; j++) put32(out + 4 * j, x[j]);
    db_wipe(x, sizeof(x));
    db_wipe(s, sizeof(s));
}

void db_keyring_stream(const db_keyring_t *k, const unsigned char nonce[12], unsigned long offset,
                       unsigned char *data, size_t n)
{
    unsigned char block[64];
    size_t at, i;
    at = offset % 64;
    offset /= 64;
    while (n) {
        db_keyring_block(k, nonce, offset++, block);
        for (i = at; i < 64 && n; i++, n--) *data++ ^= block[i];
        at = 0;
    }
    db_wipe(block, sizeof(block));
}

/* ---- sealed records ------------------------------------------------------------ */

void db_keyring_check(const db_keyring_t *k, unsigned char out[16])
{
    unsigned char nonce[DB_CIPHER_NONCE], block[64];
    memset(nonce, 0xFF, sizeof(nonce));
    db_keyring_block(k, nonce, 0, block);
    memcpy(out, block, 16);
    db_wipe(block, sizeof(block));
}

int db_keyring_seal_chunks(db_keyring_t *k, const unsigned char *aad, size_t aad_size, const unsigned char *in,
                           size_t n, int (*put)(void *user, const unsigned char *chunk, size_t size), void *user,
                           unsigned char trailer[DB_CIPHER_NONCE + DB_CIPHER_TAG])
{
    static const unsigned char zeros[16] = { 0 };
    unsigned char nonce[DB_CIPHER_NONCE], chunk[4096], otk[64], lengths[16];
    poly_t p;
    size_t done, m;
    int ok;
    if (!next_nonce(k, nonce)) return 0;
    /* RFC 8439's construction, as db_aead_seal, a chunk at a time: block
     * 0 keys Poly1305, the text takes blocks from 1 on. */
    db_keyring_block(k, nonce, 0, otk);
    poly_init(&p, otk);
    poly_update(&p, aad, aad_size);
    if (aad_size % 16) poly_update(&p, zeros, 16 - aad_size % 16);
    ok = 1;
    for (done = 0; done < n && ok; done += m) {
        m = n - done < sizeof(chunk) ? n - done : sizeof(chunk);
        db_chacha20(k->key, nonce, 1 + (unsigned long)(done / 64), in + done, chunk, m);
        poly_update(&p, chunk, m);
        ok = !put(user, chunk, m);
    }
    if (n % 16) poly_update(&p, zeros, 16 - n % 16);
    put32(lengths, (unsigned long)aad_size); put32(lengths + 4, 0);
    put32(lengths + 8, (unsigned long)n); put32(lengths + 12, 0);
    poly_update(&p, lengths, 16);
    memcpy(trailer, nonce, DB_CIPHER_NONCE);
    poly_finish(&p, trailer + DB_CIPHER_NONCE);
    db_wipe(chunk, sizeof(chunk));
    db_wipe(otk, sizeof(otk));
    return ok;
}

int db_keyring_open_record(const db_keyring_t *k, const unsigned char *aad, size_t aad_size, unsigned char *buf,
                           size_t n, const unsigned char trailer[DB_CIPHER_NONCE + DB_CIPHER_TAG])
{
    return db_aead_open(k->key, trailer, aad, aad_size, buf, buf, n, trailer + DB_CIPHER_NONCE);
}

/* ---- the page layer --------------------------------------------------------- */

typedef struct cipher_store {
    ds_page_store_t inner;
    db_keyring_t *keys;
    db_t *db;
    unsigned member;
    size_t size;                    /* A page's bytes; the inner store's are DB_CIPHER_TRAILER more. */
} cipher_store_t;

/* A page's associated data: its member, number and key generation. */
static void page_aad(unsigned char aad[16], unsigned member, unsigned long page, unsigned long generation)
{
    put32(aad, member);
    put32(aad + 4, page & 0xFFFFFFFFUL);
    put32(aad + 8, (page >> 16) >> 16);
    put32(aad + 12, generation);
}

static int unwritten(const unsigned char *trailer)
{
    unsigned char any;
    int i;
    any = 0;
    for (i = 0; i < DB_CIPHER_NONCE + DB_CIPHER_TAG; i++) any |= trailer[i];
    return !any;
}

/* An inner page of size + DB_CIPHER_TRAILER bytes in, the page out: 1 if
 * it opened, 0 if not. */
static int open_page(db_keyring_t *k, unsigned member, unsigned long page, const unsigned char *in,
                     unsigned char *out, size_t size)
{
    const unsigned char *t;
    unsigned char aad[16];
    t = in + size;
    if ((unsigned long)get32(t + DB_CIPHER_NONCE + DB_CIPHER_TAG) != k->generation) return 0;
    page_aad(aad, member, page, k->generation);
    return db_aead_open(k->key, t, aad, sizeof(aad), in, out, size, t + DB_CIPHER_NONCE);
}

/* The shared inner page, as wide as c's. */
static ds_status_t room(cipher_store_t *c)
{
    unsigned char *larger;
    db_keyring_t *k;
    k = c->keys;
    if (k->page_size >= c->size + DB_CIPHER_TRAILER) return DS_OK;
    larger = (unsigned char *)db_alloc(c->db, c->size + DB_CIPHER_TRAILER);
    if (!larger) return DS_ERR_ALLOC;
    if (k->page) {
        db_wipe(k->page, k->page_size);
        db_free(c->db, k->page);
    }
    k->page = larger;
    k->page_size = c->size + DB_CIPHER_TRAILER;
    return DS_OK;
}

/* The inner page in held (as wide as the inner store's), opened in place
 * into its first c->size bytes. */
static void open_in_place(cipher_store_t *c, unsigned long page, unsigned char *held, unsigned char *out)
{
    if (unwritten(held + c->size)) {
        memset(out, 0, c->size);
        return;
    }
    if (!open_page(c->keys, c->member, page, held, out, c->size)) {
        c->keys->failures++;
        memset(out, 0xA5, c->size);
    }
}

static ds_status_t cipher_read(void *impl, unsigned long page, void *buf)
{
    cipher_store_t *c;
    ds_status_t rc;
    c = (cipher_store_t *)impl;
    rc = room(c);
    if (rc == DS_OK) rc = ds_page_store_read(&c->inner, page, c->keys->page);
    if (rc != DS_OK) return rc;
    open_in_place(c, page, c->keys->page, (unsigned char *)buf);
    return DS_OK;
}

static ds_status_t cipher_write(void *impl, unsigned long page, const void *buf)
{
    cipher_store_t *c;
    unsigned char aad[16], *t;
    ds_status_t rc;
    c = (cipher_store_t *)impl;
    rc = room(c);
    if (rc != DS_OK) return rc;
    t = c->keys->page + c->size;
    if (!next_nonce(c->keys, t)) return DS_ERR_IO;
    put32(t + DB_CIPHER_NONCE + DB_CIPHER_TAG, c->keys->generation);
    page_aad(aad, c->member, page, c->keys->generation);
    db_aead_seal(c->keys->key, t, aad, sizeof(aad), (const unsigned char *)buf, c->keys->page, c->size,
                 t + DB_CIPHER_NONCE);
    return ds_page_store_write(&c->inner, page, c->keys->page);
}

static ds_status_t cipher_sync(void *impl)
{
    return ds_page_store_sync(&((cipher_store_t *)impl)->inner);
}

static unsigned long cipher_count(const void *impl)
{
    return ds_page_store_count(&((const cipher_store_t *)impl)->inner);
}

static ds_status_t cipher_truncate(void *impl, unsigned long pages)
{
    return ds_page_store_truncate(&((cipher_store_t *)impl)->inner, pages);
}

static void cipher_close(void *impl)
{
    cipher_store_t *c;
    c = (cipher_store_t *)impl;
    ds_page_store_close(&c->inner);
    if (c->keys->page) db_wipe(c->keys->page, c->keys->page_size);
    db_free(c->db, c);
}

#define CIPHER_OPS(traits) \
    { "dsadb cipher", traits, cipher_read, cipher_write, cipher_sync, cipher_count, cipher_truncate, cipher_close }
/* One per combination of the inner store's traits, which it keeps. */
static const ds_page_store_ops_t cipher_ops[8] = {
    CIPHER_OPS(0), CIPHER_OPS(1), CIPHER_OPS(2), CIPHER_OPS(3),
    CIPHER_OPS(4), CIPHER_OPS(5), CIPHER_OPS(6), CIPHER_OPS(7)
};

db_status_t db_cipher_store(db_t *db, ds_page_store_t *store, ds_page_store_t *inner, db_keyring_t *keys,
                            unsigned member)
{
    cipher_store_t *c;
    if (inner->page_size <= DB_CIPHER_TRAILER + 16)
        return db_fail(db, DB_ERROR, 0, "encrypted pages need a wider store");
    c = (cipher_store_t *)db_alloc(db, sizeof(*c));
    if (!c) return db_alloc_error(db);
    c->inner = *inner;
    c->keys = keys;
    c->db = db;
    c->member = member;
    c->size = inner->page_size - DB_CIPHER_TRAILER;
    store->ops = &cipher_ops[inner->ops->traits & 7u];
    store->impl = c;
    store->page_size = c->size;
    return DB_OK;
}

ds_status_t db_cipher_read_into(ds_page_store_t *store, unsigned long page, unsigned char *buf)
{
    cipher_store_t *c;
    ds_status_t rc;
    int i, ours;
    for (i = ours = 0; i < 8; i++) ours |= store->ops == &cipher_ops[i];
    if (!ours) return ds_page_store_read(store, page, buf);
    c = (cipher_store_t *)store->impl;
    rc = ds_page_store_read(&c->inner, page, buf);
    if (rc == DS_OK) open_in_place(c, page, buf, buf);
    return rc;
}

int db_cipher_first_page(db_keyring_t *keys, int fd, unsigned member, unsigned char *out)
{
    unsigned char page[DB_CIPHER_PAGE];
    int ok;
    ok = db_cipher_block(keys, fd, member, 0, DB_PAGE_BYTES, page, out);
    db_wipe(page, sizeof(page));
    return ok;
}

int db_cipher_block(db_keyring_t *keys, int fd, unsigned member, unsigned long index, size_t size,
                    unsigned char *scratch, unsigned char *out)
{
    size_t done, physical;
    ssize_t n;
    physical = size + DB_CIPHER_TRAILER;
    done = 0;
    while (done < physical) {
        n = pread(fd, scratch + done, physical - done, (off_t)(index * physical + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    return done == physical && !unwritten(scratch + size) && open_page(keys, member, index, scratch, out, size);
}
