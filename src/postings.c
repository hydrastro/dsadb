/* Integer equality postings in the existing 64-bit DSA B+ tree.
 * In each stripe the key orders by signed value, then physical slot.
 * Splitting at 65536 slots bounds the spare key space for a partial stripe.
 * Small tables use a single, narrower power-of-two stripe. */
#include "postings.h"

#define WORD_MAX 4294967295UL

int db_postings_layout(db_postings_t *p, unsigned long first, unsigned long rows, size_t columns)
{
    unsigned long width;
    if (sizeof(unsigned long) < 8 || rows > WORD_MAX) return 0;
    width = 1;
    while (width < rows && width < 65536UL) width *= 2;
    p->first = first;
    p->rows = rows;
    p->width = width;
    p->stride = ((rows + width - 1) / width) * width;
    if (!columns || !rows) return 1;
    return first <= WORD_MAX && columns <= (WORD_MAX - first + 1) / p->stride;
}

void db_posting_key(const db_postings_t *p, size_t ordinal, unsigned long encoded, unsigned long slot,
                    unsigned long *space, unsigned long *key)
{
    unsigned long suffix, offset;
    offset = slot % p->width;
    suffix = encoded * p->width + offset;
    *space = p->first + ordinal * p->stride + (slot - offset) + ((suffix >> 16) >> 16);
    *key = suffix & WORD_MAX;
}

/* Seek once per stripe, then advance over adjacent duplicates. The upper
 * word increases across stripes. Re-seek when the namespace changes.
 * No list proportional to the number of matches is ever materialized. */
db_status_t db_posting_next(const db_postings_t *p, size_t ordinal, unsigned long encoded,
                            unsigned long *next, db_posting_lower_t lower, void *arg,
                            unsigned long *words)
{
    unsigned long space, key, found, mask, slot;
    db_status_t status;
    mask = p->width - 1;
    while (*next < p->rows) {
        db_posting_key(p, ordinal, encoded, *next, &space, &key);
        status = lower(arg, space, key, &found, words);
        if (status != DB_OK && status != DB_DONE) return status;
        if (status == DB_OK && found < key) return DB_CORRUPT;
        if (status == DB_OK && (found & ~mask) == (key & ~mask)) {
            slot = (*next & ~mask) + (found & mask);
            if (slot >= p->rows || words[3] != slot) return DB_CORRUPT;
            *next = slot + 1;
            return DB_ROW;
        }
        *next = (*next & ~mask) + p->width;
    }
    return DB_DONE;
}
