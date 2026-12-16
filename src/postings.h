#ifndef DB_POSTINGS_H
#define DB_POSTINGS_H

#include "db.h"

/* A position in the immutable base is a physical slot, never a ROW_ID.
 * Each indexed column gets stride consecutive high words of the tree key. */
typedef struct db_postings {
    unsigned long first, rows, width, stride;
} db_postings_t;

typedef db_status_t (*db_posting_lower_t)(void *arg, unsigned long space, unsigned long key,
                                          unsigned long *found, unsigned long *words);

int db_postings_layout(db_postings_t *p, unsigned long first, unsigned long rows, size_t columns);
void db_posting_key(const db_postings_t *p, size_t ordinal, unsigned long encoded, unsigned long slot,
                    unsigned long *space, unsigned long *key);
db_status_t db_posting_next(const db_postings_t *p, size_t ordinal, unsigned long encoded,
                            unsigned long *next, db_posting_lower_t lower, void *arg,
                            unsigned long *words);

#endif
