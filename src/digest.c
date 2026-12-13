#include "internal.h"
#include <stdio.h>
#include <time.h>

/* MD5 (RFC 1321), SHA-1 and SHA-256 (FIPS 180-4) and CRC-32 (ISO 3309,
 * as zlib and MySQL compute it) of a string's bytes, RANDOM() and a
 * version 4 UUID. Words are unsigned long masked to 32 bits, so
 * the code is the same with C89's 32-bit and LP64's 64-bit longs. */

#define W32(x) ((x) & 0xFFFFFFFFUL)
#define ROTL(x, n) W32(((x) << (n)) | (W32(x) >> (32 - (n))))
#define ROTR(x, n) W32((W32(x) >> (n)) | ((x) << (32 - (n))))

/* ---- MD5 ---------------------------------------------------------------- */

static void md5_block(unsigned long h[4], const unsigned char *b)
{
    static const unsigned long k[64] = {
        0xd76aa478UL, 0xe8c7b756UL, 0x242070dbUL, 0xc1bdceeeUL, 0xf57c0fafUL, 0x4787c62aUL, 0xa8304613UL,
        0xfd469501UL, 0x698098d8UL, 0x8b44f7afUL, 0xffff5bb1UL, 0x895cd7beUL, 0x6b901122UL, 0xfd987193UL,
        0xa679438eUL, 0x49b40821UL, 0xf61e2562UL, 0xc040b340UL, 0x265e5a51UL, 0xe9b6c7aaUL, 0xd62f105dUL,
        0x02441453UL, 0xd8a1e681UL, 0xe7d3fbc8UL, 0x21e1cde6UL, 0xc33707d6UL, 0xf4d50d87UL, 0x455a14edUL,
        0xa9e3e905UL, 0xfcefa3f8UL, 0x676f02d9UL, 0x8d2a4c8aUL, 0xfffa3942UL, 0x8771f681UL, 0x6d9d6122UL,
        0xfde5380cUL, 0xa4beea44UL, 0x4bdecfa9UL, 0xf6bb4b60UL, 0xbebfbc70UL, 0x289b7ec6UL, 0xeaa127faUL,
        0xd4ef3085UL, 0x04881d05UL, 0xd9d4d039UL, 0xe6db99e5UL, 0x1fa27cf8UL, 0xc4ac5665UL, 0xf4292244UL,
        0x432aff97UL, 0xab9423a7UL, 0xfc93a039UL, 0x655b59c3UL, 0x8f0ccc92UL, 0xffeff47dUL, 0x85845dd1UL,
        0x6fa87e4fUL, 0xfe2ce6e0UL, 0xa3014314UL, 0x4e0811a1UL, 0xf7537e82UL, 0xbd3af235UL, 0x2ad7d2bbUL,
        0xeb86d391UL
    };
    static const int r[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15,
        21, 6, 10, 15, 21, 6, 10, 15, 21
    };
    unsigned long w[16], a, bb, c, d, f, t;
    int i, g;
    for (i = 0; i < 16; i++)
        w[i] = (unsigned long)b[4 * i] | ((unsigned long)b[4 * i + 1] << 8) | ((unsigned long)b[4 * i + 2] << 16) |
               ((unsigned long)b[4 * i + 3] << 24);
    a = h[0]; bb = h[1]; c = h[2]; d = h[3];
    for (i = 0; i < 64; i++) {
        if (i < 16) { f = (bb & c) | (~bb & d); g = i; }
        else if (i < 32) { f = (d & bb) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = bb ^ c ^ d; g = (3 * i + 5) % 16; }
        else { f = c ^ (bb | W32(~d)); g = (7 * i) % 16; }
        t = d;
        d = c;
        c = bb;
        bb = W32(bb + ROTL(W32(a + W32(f) + k[i] + w[g]), r[i]));
        a = t;
    }
    h[0] = W32(h[0] + a); h[1] = W32(h[1] + bb); h[2] = W32(h[2] + c); h[3] = W32(h[3] + d);
}

static void md5(const unsigned char *data, size_t size, unsigned char out[16])
{
    unsigned long h[4];
    unsigned char block[64];
    size_t i, rest;
    unsigned long bits_low, bits_high;
    h[0] = 0x67452301UL; h[1] = 0xefcdab89UL; h[2] = 0x98badcfeUL; h[3] = 0x10325476UL;
    for (i = 0; i + 64 <= size; i += 64) md5_block(h, data + i);
    rest = size - i;
    memset(block, 0, sizeof(block));
    if (rest) memcpy(block, data + i, rest);
    block[rest] = 0x80;
    if (rest >= 56) {
        md5_block(h, block);
        memset(block, 0, sizeof(block));
    }
    bits_low = W32((unsigned long)size << 3);
    bits_high = W32((unsigned long)(size >> 29));
    for (i = 0; i < 4; i++) {
        block[56 + i] = (unsigned char)(bits_low >> (8 * i));
        block[60 + i] = (unsigned char)(bits_high >> (8 * i));
    }
    md5_block(h, block);
    for (i = 0; i < 16; i++) out[i] = (unsigned char)(h[i / 4] >> (8 * (i % 4)));
}

/* ---- SHA-256 ------------------------------------------------------------ */

static void sha256_block(unsigned long h[8], const unsigned char *b)
{
    static const unsigned long k[64] = {
        0x428a2f98UL, 0x71374491UL, 0xb5c0fbcfUL, 0xe9b5dba5UL, 0x3956c25bUL, 0x59f111f1UL, 0x923f82a4UL,
        0xab1c5ed5UL, 0xd807aa98UL, 0x12835b01UL, 0x243185beUL, 0x550c7dc3UL, 0x72be5d74UL, 0x80deb1feUL,
        0x9bdc06a7UL, 0xc19bf174UL, 0xe49b69c1UL, 0xefbe4786UL, 0x0fc19dc6UL, 0x240ca1ccUL, 0x2de92c6fUL,
        0x4a7484aaUL, 0x5cb0a9dcUL, 0x76f988daUL, 0x983e5152UL, 0xa831c66dUL, 0xb00327c8UL, 0xbf597fc7UL,
        0xc6e00bf3UL, 0xd5a79147UL, 0x06ca6351UL, 0x14292967UL, 0x27b70a85UL, 0x2e1b2138UL, 0x4d2c6dfcUL,
        0x53380d13UL, 0x650a7354UL, 0x766a0abbUL, 0x81c2c92eUL, 0x92722c85UL, 0xa2bfe8a1UL, 0xa81a664bUL,
        0xc24b8b70UL, 0xc76c51a3UL, 0xd192e819UL, 0xd6990624UL, 0xf40e3585UL, 0x106aa070UL, 0x19a4c116UL,
        0x1e376c08UL, 0x2748774cUL, 0x34b0bcb5UL, 0x391c0cb3UL, 0x4ed8aa4aUL, 0x5b9cca4fUL, 0x682e6ff3UL,
        0x748f82eeUL, 0x78a5636fUL, 0x84c87814UL, 0x8cc70208UL, 0x90befffaUL, 0xa4506cebUL, 0xbef9a3f7UL,
        0xc67178f2UL
    };
    unsigned long w[64], a, bb, c, d, e, f, g, hh, s0, s1, ch, maj, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((unsigned long)b[4 * i] << 24) | ((unsigned long)b[4 * i + 1] << 16) |
               ((unsigned long)b[4 * i + 2] << 8) | (unsigned long)b[4 * i + 3];
    for (i = 16; i < 64; i++) {
        s0 = ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (W32(w[i - 15]) >> 3);
        s1 = ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (W32(w[i - 2]) >> 10);
        w[i] = W32(w[i - 16] + s0 + w[i - 7] + s1);
    }
    a = h[0]; bb = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        s1 = ROTR(e, 6) ^ ROTR(e, 11) ^ ROTR(e, 25);
        ch = (e & f) ^ (W32(~e) & g);
        t1 = W32(hh + s1 + ch + k[i] + w[i]);
        s0 = ROTR(a, 2) ^ ROTR(a, 13) ^ ROTR(a, 22);
        maj = (a & bb) ^ (a & c) ^ (bb & c);
        t2 = W32(s0 + maj);
        hh = g; g = f; f = e; e = W32(d + t1);
        d = c; c = bb; bb = a; a = W32(t1 + t2);
    }
    h[0] = W32(h[0] + a); h[1] = W32(h[1] + bb); h[2] = W32(h[2] + c); h[3] = W32(h[3] + d);
    h[4] = W32(h[4] + e); h[5] = W32(h[5] + f); h[6] = W32(h[6] + g); h[7] = W32(h[7] + hh);
}

static void sha256(const unsigned char *data, size_t size, unsigned char out[32])
{
    unsigned long h[8];
    unsigned char block[64];
    size_t i, rest;
    unsigned long bits_low, bits_high;
    h[0] = 0x6a09e667UL; h[1] = 0xbb67ae85UL; h[2] = 0x3c6ef372UL; h[3] = 0xa54ff53aUL;
    h[4] = 0x510e527fUL; h[5] = 0x9b05688cUL; h[6] = 0x1f83d9abUL; h[7] = 0x5be0cd19UL;
    for (i = 0; i + 64 <= size; i += 64) sha256_block(h, data + i);
    rest = size - i;
    memset(block, 0, sizeof(block));
    if (rest) memcpy(block, data + i, rest);
    block[rest] = 0x80;
    if (rest >= 56) {
        sha256_block(h, block);
        memset(block, 0, sizeof(block));
    }
    bits_low = W32((unsigned long)size << 3);
    bits_high = W32((unsigned long)(size >> 29));
    for (i = 0; i < 4; i++) {
        block[63 - i] = (unsigned char)(bits_low >> (8 * i));
        block[59 - i] = (unsigned char)(bits_high >> (8 * i));
    }
    sha256_block(h, block);
    for (i = 0; i < 32; i++) out[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
}

void db_sha256_compress(unsigned long h[8], const unsigned char *block)
{
    sha256_block(h, block);
}

void db_md5_digest(const unsigned char *data, size_t size, unsigned char out[16])
{
    md5(data, size, out);
}

/* ---- SHA-1 -------------------------------------------------------------- */

static void sha1_block(unsigned long h[5], const unsigned char *b)
{
    unsigned long w[80], a, bb, c, d, e, f, k, t;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((unsigned long)b[4 * i] << 24) | ((unsigned long)b[4 * i + 1] << 16) |
               ((unsigned long)b[4 * i + 2] << 8) | (unsigned long)b[4 * i + 3];
    for (i = 16; i < 80; i++) w[i] = ROTL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = h[0]; bb = h[1]; c = h[2]; d = h[3]; e = h[4];
    for (i = 0; i < 80; i++) {
        if (i < 20) { f = (bb & c) | (W32(~bb) & d); k = 0x5a827999UL; }
        else if (i < 40) { f = bb ^ c ^ d; k = 0x6ed9eba1UL; }
        else if (i < 60) { f = (bb & c) | (bb & d) | (c & d); k = 0x8f1bbcdcUL; }
        else { f = bb ^ c ^ d; k = 0xca62c1d6UL; }
        t = W32(ROTL(a, 5) + f + e + k + w[i]);
        e = d;
        d = c;
        c = ROTL(bb, 30);
        bb = a;
        a = t;
    }
    h[0] = W32(h[0] + a); h[1] = W32(h[1] + bb); h[2] = W32(h[2] + c); h[3] = W32(h[3] + d);
    h[4] = W32(h[4] + e);
}

static void sha1(const unsigned char *data, size_t size, unsigned char out[20])
{
    unsigned long h[5];
    unsigned char block[64];
    size_t i, rest;
    unsigned long bits_low, bits_high;
    h[0] = 0x67452301UL; h[1] = 0xefcdab89UL; h[2] = 0x98badcfeUL; h[3] = 0x10325476UL; h[4] = 0xc3d2e1f0UL;
    for (i = 0; i + 64 <= size; i += 64) sha1_block(h, data + i);
    rest = size - i;
    memset(block, 0, sizeof(block));
    if (rest) memcpy(block, data + i, rest);
    block[rest] = 0x80;
    if (rest >= 56) {
        sha1_block(h, block);
        memset(block, 0, sizeof(block));
    }
    bits_low = W32((unsigned long)size << 3);
    bits_high = W32((unsigned long)(size >> 29));
    for (i = 0; i < 4; i++) {
        block[63 - i] = (unsigned char)(bits_low >> (8 * i));
        block[59 - i] = (unsigned char)(bits_high >> (8 * i));
    }
    sha1_block(h, block);
    for (i = 0; i < 20; i++) out[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
}

/* CRC-32, reflected, polynomial 0xEDB88320, bit by bit. */
static unsigned long crc32(const unsigned char *data, size_t size)
{
    unsigned long crc;
    size_t i;
    int k;
    crc = 0xFFFFFFFFUL;
    for (i = 0; i < size; i++) {
        crc ^= data[i];
        for (k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
        crc = W32(crc);
    }
    return W32(~crc);
}

/* ---- random numbers ----------------------------------------------------- */

/* xoshiro128** (Blackman and Vigna): four 32-bit words, seeded once per
 * database from the clock and an address, through splitmix32. */
static unsigned long next32(db_t *db)
{
    unsigned long *s, result, t;
    s = db->random_state;
    if (!db->random_seeded) {
        unsigned long seed;
        int i;
        seed = W32((unsigned long)time(NULL) ^ (unsigned long)clock() ^ (unsigned long)(size_t)db);
        for (i = 0; i < 4; i++) {
            unsigned long z;
            seed = W32(seed + 0x9E3779B9UL);
            z = seed;
            z = W32((z ^ (z >> 16)) * 0x85EBCA6BUL);
            z = W32((z ^ (z >> 13)) * 0xC2B2AE35UL);
            s[i] = W32(z ^ (z >> 16));
        }
        if (!(s[0] | s[1] | s[2] | s[3])) s[0] = 1;
        db->random_seeded = 1;
    }
    result = W32(ROTL(W32(s[1] * 5), 7) * 9);
    t = W32(s[1] << 9);
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = ROTL(s[3], 11);
    return result;
}

unsigned long db_random32(db_t *db)
{
    return next32(db);
}

/* A version 4 UUID's 36 characters and a terminating NUL. */
void db_uuid_format(db_t *db, char *out)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char b[16];
    unsigned long r;
    size_t i, n;
    r = 0;
    for (i = 0; i < 16; i++) {
        if (i % 4 == 0) r = next32(db);
        b[i] = (unsigned char)(r >> (8 * (i % 4)));
    }
    b[6] = (unsigned char)(0x40 | (b[6] & 0x0F));
    b[8] = (unsigned char)(0x80 | (b[8] & 0x3F));
    for (i = n = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hex[b[i] >> 4];
        out[n++] = hex[b[i] & 15];
    }
    out[n] = '\0';
}

/* A new UUID as a text value in the statement's scratch memory. */
db_status_t db_uuid_value(db_stmt_t *s, db_value_t *out)
{
    char *dst;
    db_value_clear(out);
    dst = (char *)db_text_alloc(s, 37);
    if (!dst) return db_alloc_error(s->db);
    db_uuid_format(s->db, dst);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = 36;
    return DB_OK;
}

/* RANDOM(), GEN_RANDOM_UUID(), MD5(s) and SHA256(s). */
db_status_t db_digest_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                               db_value_t *out)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char sum[32];
    char *dst;
    size_t i;
    db_value_clear(out);
    if (ins->op == OP_RANDOM) {
        /* 53 random bits: a DOUBLE in [0, 1). */
        unsigned long hi, lo;
        hi = next32(s->db) >> 5;
        lo = next32(s->db) >> 6;
        return db_double_value(s->db, ((double)hi * 67108864.0 + (double)lo) / 9007199254740992.0, ins->offset, out);
    }
    if (ins->op == OP_UUID) return db_uuid_value(s, out);
    if (args[0].type == DB_NULL) return DB_OK;
    if (ins->op == OP_CRC32) {
        /* An unsigned 32-bit sum: a BIGINT. */
        char digits[32];
        sprintf(digits, "%lu", crc32((const unsigned char *)args[0].u.basic.text.data, args[0].u.basic.text.size));
        return db_parse_number(s->db, digits, strlen(digits), 0, DB_BIGINT, 0, out);
    }
    if (ins->op == OP_MD5 || ins->op == OP_SHA1) {
        size_t n;
        n = ins->op == OP_MD5 ? 16 : 20;
        if (ins->op == OP_MD5) md5((const unsigned char *)args[0].u.basic.text.data, args[0].u.basic.text.size, sum);
        else sha1((const unsigned char *)args[0].u.basic.text.data, args[0].u.basic.text.size, sum);
        dst = (char *)db_text_alloc(s, 2 * n + 1);
        if (!dst) return db_alloc_error(s->db);
        for (i = 0; i < n; i++) {
            dst[2 * i] = hex[sum[i] >> 4];
            dst[2 * i + 1] = hex[sum[i] & 15];
        }
        dst[2 * n] = '\0';
        out->type = DB_TEXT;
        out->u.basic.text.data = dst;
        out->u.basic.text.size = 2 * n;
        return DB_OK;
    }
    sha256((const unsigned char *)args[0].u.basic.text.data, args[0].u.basic.text.size, sum);
    dst = (char *)db_text_alloc(s, 33);
    if (!dst) return db_alloc_error(s->db);
    memcpy(dst, sum, 32);
    dst[32] = '\0';
    out->type = DB_BINARY;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = 32;
    return DB_OK;
}
