/* The key and cursor test runs without a database or DSA installation.
 * The sorted array implements exactly the lower-bound contract of one
 * namespace. The reference result comes from a separate slot scan. */
#include "postings.h"
#include <stdio.h>
#include <stdlib.h>

#define MAX_ROWS 131077UL
#define WORD_MAX 4294967295UL
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct entry {
    unsigned long space, key, slot;
} entry_t;

static entry_t data[2 * MAX_ROWS];
static size_t count;
static unsigned long cases, matches;

static int compare(const void *a, const void *b)
{
    const entry_t *x, *y;
    x = (const entry_t *)a;
    y = (const entry_t *)b;
    if (x->space != y->space) return x->space < y->space ? -1 : 1;
    return (x->key > y->key) - (x->key < y->key);
}

static db_status_t lower(void *arg, unsigned long space, unsigned long key,
                         unsigned long *found, unsigned long *words)
{
    entry_t request;
    size_t i, j, m;
    int mode;
    mode = *(int *)arg;
    if (mode == 1) return DB_IO;
    if (mode == 2) return DB_CANCELLED;
    request.space = space;
    request.key = key;
    i = 0;
    j = count;
    while (i < j) {
        m = i + (j - i) / 2;
        if (compare(data + m, &request) < 0) i = m + 1;
        else j = m;
    }
    if (i == count || data[i].space != space) return DB_DONE;
    *found = data[i].key;
    words[3] = data[i].slot + (mode == 3);
    return DB_OK;
}

static unsigned long value(unsigned long slot, size_t column)
{
    static const unsigned long edges[] = {0, 1, 2147483647UL, 2147483648UL, WORD_MAX - 1, WORD_MAX};
    if (column == 1) return slot * 65537UL & WORD_MAX;
    if (slot < 6) return edges[slot];
    if (slot % 3 == 0) return WORD_MAX;
    return (slot * 19) % 97;
}

static int missing(unsigned long slot, size_t column)
{
    return slot >= 6 && (slot + column) % 11 == 0;
}

static void probe(db_postings_t *p, size_t column, unsigned long wanted)
{
    unsigned long i, next, words[6];
    int mode;
    mode = 0;
    next = 0;
    for (i = 0; i < p->rows; i++) {
        if (missing(i, column) || value(i, column) != wanted) continue;
        REQUIRE(db_posting_next(p, column, wanted, &next, lower, &mode, words) == DB_ROW);
        REQUIRE(words[3] == i && next == i + 1);
        matches++;
    }
    REQUIRE(db_posting_next(p, column, wanted, &next, lower, &mode, words) == DB_DONE);
    REQUIRE(db_posting_next(p, column, wanted, &next, lower, &mode, words) == DB_DONE);
    cases++;
}

static void trial(unsigned long rows)
{
    db_postings_t p;
    unsigned long i, next, words[6];
    size_t column;
    int mode;
    REQUIRE(db_postings_layout(&p, 17, rows, 2));
    count = 0;
    for (column = 0; column < 2; column++) {
        for (i = 0; i < rows; i++) {
            entry_t *e;
            if (missing(i, column)) continue;
            e = data + count++;
            db_posting_key(&p, column, value(i, column), i, &e->space, &e->key);
            REQUIRE(e->space >= p.first + column * p.stride && e->space < p.first + (column + 1) * p.stride);
            REQUIRE(e->key <= WORD_MAX);
            e->slot = i;
        }
    }
    qsort(data, count, sizeof(*data), compare);
    for (i = 1; i < count; i++) REQUIRE(compare(data + i - 1, data + i) < 0);
    for (column = 0; column < 2; column++) {
        for (i = 0; i < 100; i++) probe(&p, column, i);
        for (i = 0; i < 6; i++) probe(&p, column, value(i, 0));
        for (i = 65534; i <= 65538; i++) probe(&p, column, value(i, column));
        if (rows) probe(&p, column, value(rows - 1, column));
    }
    if (!rows) return;
    next = 0;
    mode = 1;
    REQUIRE(db_posting_next(&p, 0, 0, &next, lower, &mode, words) == DB_IO);
    mode = 2;
    REQUIRE(db_posting_next(&p, 0, 0, &next, lower, &mode, words) == DB_CANCELLED);
    mode = 3;
    REQUIRE(db_posting_next(&p, 0, 0, &next, lower, &mode, words) == DB_CORRUPT);
    REQUIRE(next == 0);
}

int main(void)
{
    static const unsigned long sizes[] = {0, 1, 2, 3, 7, 8, 63, 64, 255, 256, 257, 1025,
                                          32769, 65535, 65536, 65537, MAX_ROWS};
    db_postings_t p;
    unsigned long space, key;
    size_t i;
    if (sizeof(unsigned long) < 8) return 0;
    REQUIRE(db_postings_layout(&p, WORD_MAX, 1, 1));
    REQUIRE(!db_postings_layout(&p, WORD_MAX, 1, 2));
    REQUIRE(!db_postings_layout(&p, 1, WORD_MAX, 1));
    REQUIRE(db_postings_layout(&p, 0, WORD_MAX, 1));
    db_posting_key(&p, 0, WORD_MAX, WORD_MAX - 1, &space, &key);
    REQUIRE(space == WORD_MAX && key == WORD_MAX - 1);
    for (i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) trial(sizes[i]);
    printf("Secondary postings: %lu equality probes, %lu matches\n", cases, matches);
    return 0;
}
