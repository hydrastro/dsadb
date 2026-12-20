#ifndef DSADB_PACK_H
#define DSADB_PACK_H

#include "snapshot.h"

/* pack.c: compressed pages. A store of DB_PAGE_BYTES pages kept
 * LZ4-compressed and packed into the blocks of another store (blocks of
 * DB_PACK_BLOCK), as a live store's data file when it was made with page
 * compression. A map from each page to its record is written copy-on-write
 * at every sync, and a superblock (two slots) names it: a crash leaves the
 * store as of its last sync, and a block the last sync's map names is never
 * written again until a later sync has made it unused. */

/* The blocks of the store that holds compressed pages: four pages. */
#define DB_PACK_BLOCK (4 * DB_PAGE_BYTES)
/* The inner store (blocks of DB_PACK_BLOCK) holds compressed pages: 1,
 * not: 0, an error: -1. */
int db_pack_detect(ds_page_store_t *inner);
/* The store over inner, which it takes over (closing it closes inner):
 * a new one when create (inner must be empty), else inner's. A reader's
 * store reads its map a block at a time from disk and takes no writes. */
db_status_t db_pack_open(db_t *db, ds_page_store_t *store, ds_page_store_t *inner, int create, int reader);
typedef struct db_pack_stats {
    unsigned long pages;            /* Logical pages. */
    unsigned long stored;           /* Pages held (zero pages take nothing). */
    unsigned long raw;              /* Pages kept whole: they did not compress. */
    unsigned long blocks;           /* Blocks of the inner store. */
    unsigned long free;             /* Of which unused. */
    double bytes;                   /* Bytes the records take. */
} db_pack_stats_t;
/* 1 with the counts for a compressed store, 0 for another. */
int db_pack_stats(const ds_page_store_t *store, db_pack_stats_t *out);
/* live.c: a live store's. */
int db_store_pack_stats(const db_t *db, db_pack_stats_t *out);

#endif
