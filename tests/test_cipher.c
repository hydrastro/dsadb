/* ChaCha20, Poly1305 and their AEAD (src/cipher.c) against RFC 8439's
 * vectors, then a digest of many random messages and keys: the build
 * with 64-bit limbs and the portable one (DB_POLY_PORTABLE) must print
 * the same digest (make test-cipher). */
#include "cipher.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_cipher.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

static const char sunscreen[] = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for "
                                "the future, sunscreen would be it.";

static void unhex(const char *hex, unsigned char *out, size_t n)
{
    size_t i;
    unsigned v;
    for (i = 0; i < n; i++) {
        CHECK(sscanf(hex + 2 * i, "%2x", &v) == 1);
        out[i] = (unsigned char)v;
    }
}

static unsigned long state = 0x9E3779B9UL;

static unsigned next_byte(void)
{
    state = (state * 1103515245UL + 12345UL) & 0xFFFFFFFFUL;
    return (unsigned)(state >> 16) & 255u;
}

static unsigned long fold(unsigned long h, const unsigned char *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) h = ((h ^ p[i]) * 16777619UL) & 0xFFFFFFFFUL;
    return h;
}

int main(void)
{
    unsigned char key[32], nonce[12], aad[12], out[256], back[256], tag[16], expect[160];
    static unsigned char m[5000], c[5000], d[5000];
    size_t n, i, k;
    unsigned long digest;
    /* 2.4.2: the cipher. */
    for (i = 0; i < 32; i++) key[i] = (unsigned char)i;
    unhex("000000000000004a00000000", nonce, 12);
    n = sizeof(sunscreen) - 1;
    db_chacha20(key, nonce, 1, (const unsigned char *)sunscreen, out, n);
    unhex("6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0bf91b65c5524733ab8f593dabcd62b357"
          "1639d624e65152ab8f530c359f0861d807ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab77937365a"
          "f90bbf74a35be6b40b8eedf2785e42874d", expect, n);
    CHECK(!memcmp(out, expect, n));
    /* 2.5.2: the authenticator. */
    unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", key, 32);
    db_poly1305(key, (const unsigned char *)"Cryptographic Forum Research Group", 34, tag);
    unhex("a8061dc1305136c6c22b8baf0c0127a9", expect, 16);
    CHECK(!memcmp(tag, expect, 16));
    /* 2.8.2: the AEAD, then every bit of it flipped in turn. */
    for (i = 0; i < 32; i++) key[i] = (unsigned char)(0x80 + i);
    unhex("070000004041424344454647", nonce, 12);
    unhex("50515253c0c1c2c3c4c5c6c7", aad, 12);
    db_aead_seal(key, nonce, aad, 12, (const unsigned char *)sunscreen, out, n, tag);
    unhex("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b"
          "1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
          "3ff4def08e4b7a9de576d26586cec64b6116", expect, n);
    CHECK(!memcmp(out, expect, n));
    unhex("1ae10b594f09e26a7e902ecbd0600691", expect, 16);
    CHECK(!memcmp(tag, expect, 16));
    CHECK(db_aead_open(key, nonce, aad, 12, out, back, n, tag) && !memcmp(back, sunscreen, n));
    for (i = 0; i < 8 * n; i++) {
        out[i / 8] ^= (unsigned char)(1u << (i % 8));
        CHECK(!db_aead_open(key, nonce, aad, 12, out, back, n, tag));
        out[i / 8] ^= (unsigned char)(1u << (i % 8));
    }
    for (i = 0; i < 8 * 16; i++) {
        tag[i / 8] ^= (unsigned char)(1u << (i % 8));
        CHECK(!db_aead_open(key, nonce, aad, 12, out, back, n, tag));
        tag[i / 8] ^= (unsigned char)(1u << (i % 8));
    }
    aad[3] ^= 1;
    CHECK(!db_aead_open(key, nonce, aad, 12, out, back, n, tag));
    /* Random keys, lengths around every block edge, and whole pages. */
    digest = 2166136261UL;
    for (n = 0; n < 5000; n = n < 300 ? n + 1 : n * 2 + 7) {
        for (k = 0; k < 3; k++) {
            for (i = 0; i < 32; i++) key[i] = (unsigned char)next_byte();
            for (i = 0; i < 12; i++) nonce[i] = (unsigned char)next_byte();
            for (i = 0; i < n; i++) m[i] = (unsigned char)next_byte();
            /* Keys at the edges: r all ones (before clamping) and zero. */
            if (k == 1) memset(key, 0xFF, 32);
            if (k == 2) memset(key, 0, 16);
            db_poly1305(key, m, n, tag);
            digest = fold(digest, tag, 16);
            db_aead_seal(key, nonce, m, n % 40, m, c, n, tag);
            digest = fold(fold(digest, c, n), tag, 16);
            CHECK(db_aead_open(key, nonce, m, n % 40, c, d, n, tag) && !memcmp(d, m, n));
        }
    }
    /* Accumulators at their largest: a message of 0xFF bytes. */
    memset(m, 0xFF, sizeof(m));
    memset(key, 0xFF, 32);
    db_poly1305(key, m, sizeof(m), tag);
    digest = fold(digest, tag, 16);
    printf("cipher vectors passed; digest %08lx\n", digest);
    return 0;
}
