/* crc.c's CRC-32: the check value of "123456789", and db_crc32 against
 * the polynomial a bit at a time, at every length to 300 and random
 * ones past it, any start and any register (the processor's folding
 * runs from 64 bytes); db_crc32_zeros against db_crc32 over the zeros
 * it skips: every length a page's tail can have, longer runs too, after
 * random bytes and from any register, and chained; and db_crc32_combine
 * against the sum of both parts at once (make test-crc). */
#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_crc.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

/* The reflected polynomial a bit at a time. */
static unsigned long bitwise(unsigned long crc, const unsigned char *p, size_t n)
{
    int k;
    crc = ~crc & 0xFFFFFFFFUL;
    while (n--) {
        crc ^= *p++;
        for (k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1)));
    }
    return ~crc & 0xFFFFFFFFUL;
}

int main(void)
{
    static unsigned char buf[3 * 4096], zeros[3 * 4096];
    unsigned long seed, crc, checks;
    size_t i, head, tail;
    CHECK(db_crc32(0, "123456789", 9) == 0xCBF43926UL);
    CHECK(db_crc32_zeros(0, 0) == 0);
    seed = 20261227UL;
    for (i = 0; i < sizeof(buf); i++) {
        seed = seed * 1103515245UL + 12345UL;
        buf[i] = (unsigned char)(seed >> 16);
    }
    memset(zeros, 0, sizeof(zeros));
    checks = 0;
    for (i = 0; i < 20000; i++) {
        unsigned long start;
        size_t at;
        seed = seed * 1103515245UL + 12345UL;
        head = i < 300 * 64 ? i / 64 : (seed >> 8) % 9000;
        at = i % 61;
        seed = seed * 1103515245UL + 12345UL;
        start = i % 5 ? (seed >> 3) & 0xFFFFFFFFUL : 0;
        CHECK(db_crc32(start, buf + at, head) == bitwise(start, buf + at, head));
        checks++;
    }
    /* A page: 16 header bytes and a payload, then zeros to its checksum. */
    for (head = 0; head <= 4092; head += 1 + head / 64) {
        tail = 4092 - head;
        crc = db_crc32(0, buf, head);
        memcpy(zeros, buf, head);
        CHECK(db_crc32_zeros(crc, tail) == db_crc32(0, zeros, 4092));
        memset(zeros, 0, head);
        checks++;
    }
    for (i = 0; i < 4000; i++) {
        unsigned long start;
        seed = seed * 1103515245UL + 12345UL;
        head = (seed >> 8) % 4096;
        seed = seed * 1103515245UL + 12345UL;
        tail = (seed >> 8) % (sizeof(zeros) - 1);
        start = (seed >> 3) & 0xFFFFFFFFUL;
        crc = db_crc32(start, buf + i % 64, head);
        CHECK(db_crc32_zeros(crc, tail) == db_crc32(crc, zeros, tail));
        /* In two steps, the same. */
        CHECK(db_crc32_zeros(db_crc32_zeros(crc, tail / 3), tail - tail / 3) == db_crc32(crc, zeros, tail));
        checks += 2;
    }
    /* A then B from their sums: zlib's crc32_combine. */
    for (i = 0; i < 3000; i++) {
        size_t a_size, b_size;
        seed = seed * 1103515245UL + 12345UL;
        a_size = (seed >> 8) % 5000;
        seed = seed * 1103515245UL + 12345UL;
        b_size = (seed >> 8) % 5000;
        /* A page's payload as B, as every commit combines: its tables. */
        if (i % 3 == 0) b_size = CRC_PAGE_PAYLOAD;
        CHECK(db_crc32_combine(db_crc32(0, buf, a_size), db_crc32(0, buf + a_size, b_size), b_size) ==
              db_crc32(0, buf, a_size + b_size));
        checks++;
    }
    printf("crc: %lu checks\n", checks);
    return 0;
}
