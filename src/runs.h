#ifndef DSADB_RUNS_H
#define DSADB_RUNS_H

/* runs.c: durable runs of paged tables' change tails (W03).
 *
 * A run is an immutable file of the store's generation (dsadb.run-K, or
 * dsadb.run-K.N in a later generation) that a paged writer writes after
 * a commit: for each table that changed, its tail's versions in slot
 * order, the keys they own in key order and its codes, each a section of
 * fixed-size entries on pages, with the first key of every page in a
 * directory; a bitmap of its slots and a Bloom filter of its keys; and
 * the table's state at the run's serial (its ranges and changed blocks,
 * snapshot.c). The manifest (dsadb.runs, or dsadb.runs.N) names the runs
 * in order. Opening reads the newest run's states and replays only the
 * segments after it; lookups go from the newest run to the oldest.
 *
 * An owner in a run can be stale (a newer run, or the tail in memory,
 * changed the slot's key without leaving a mark): readers check a slot's
 * newest version holds the key they found it by. */

#include "tail.h"

typedef struct db_run db_run_t;
typedef struct db_run_writer db_run_writer_t;

typedef struct db_run_head {
    unsigned long id, generation, serial, end_page, end_offset;
    /* The live index's counters at the run (db_live_index_stats_t), and
     * the changes logged since the base (compact_ratio counts them). */
    unsigned long stats[8], logged;
    char instance[17];
} db_run_head_t;

/* Writing: fd (O_RDWR, empty) is taken, sealed as the store is. Tables
 * one after another; for each, its versions in slot order, then its
 * owners in key order, then each code set's words in order, then its
 * state. db_run_finish writes the directory and the head and syncs. */
db_status_t db_run_create(db_t *db, int fd, db_run_writer_t **out);
db_status_t db_run_table(db_run_writer_t *w, const char *name, size_t code_sets, int coded);
/* About how many owners the table will have: its filter's size. */
void db_run_owners_hint(db_run_writer_t *w, unsigned long keys);
db_status_t db_run_version(db_run_writer_t *w, unsigned long slot, const live_version_t *x);
db_status_t db_run_owner(db_run_writer_t *w, unsigned long key, unsigned long slot);
db_status_t db_run_code(db_run_writer_t *w, size_t set, unsigned long word);
db_status_t db_run_state(db_run_writer_t *w, const unsigned char *bytes, size_t size);
db_status_t db_run_finish(db_run_writer_t *w, const db_run_head_t *head);
/* Closes the writer; finished or not, the file stays (the caller removes
 * an unfinished one). */
void db_run_close_writer(db_run_writer_t *w);

/* Reading: fd is taken. A run is shared by the tails of its tables and
 * closed when its last holder lets go. */
db_status_t db_run_open(db_t *db, int fd, db_run_t **out);
void db_run_hold(db_run_t *r);
void db_run_release(db_run_t *r);
const db_run_head_t *db_run_head(const db_run_t *r);
/* The table's place in the run, or -1 when the run has none of it. */
long db_run_find(const db_run_t *r, const char *name);
unsigned long db_run_versions(const db_run_t *r, size_t table);
unsigned long db_run_edited(const db_run_t *r, size_t table);
unsigned long db_run_owners(const db_run_t *r, size_t table);
size_t db_run_code_sets(const db_run_t *r, size_t table);
int db_run_coded(const db_run_t *r, size_t table);
/* Whether the run may hold a version of slot (exact) or an owner of key
 * (a Bloom filter). */
int db_run_may_version(const db_run_t *r, size_t table, unsigned long slot);
int db_run_may_owner(const db_run_t *r, size_t table, unsigned long key);
/* DB_ROW with the entry, DB_DONE, or an error. */
db_status_t db_run_get_version(db_run_t *r, size_t table, unsigned long slot, live_version_t *out);
db_status_t db_run_get_owner(db_run_t *r, size_t table, unsigned long key, unsigned long *slot);
/* The owner of the smallest key at or above key (reverse: the largest at
 * or below it). */
db_status_t db_run_near_owner(db_run_t *r, size_t table, unsigned long key, int reverse, unsigned long *found,
                              unsigned long *slot);
/* The slots of set's words in [lo, hi], appended as db_tail_code_slots
 * does. */
db_status_t db_run_code_slots(db_run_t *r, size_t table, size_t set, unsigned long lo, unsigned long hi,
                              unsigned long **slots, size_t *count, size_t *capacity);
/* The table's state, in memory the caller frees (db_free). */
db_status_t db_run_read_state(db_run_t *r, size_t table, unsigned char **bytes, size_t *size);

/* A section read in order (merges): versions, owners or a code set's. */
typedef struct db_run_cursor {
    db_run_t *run;
    size_t table, section;
    unsigned long at, count, key;
    unsigned long words[4];
    int valid;
} db_run_cursor_t;
enum { DB_RUN_VERSIONS, DB_RUN_OWNERS, DB_RUN_CODES };
db_status_t db_run_cursor_start(db_run_cursor_t *c, db_run_t *r, size_t table, int kind, size_t set);
db_status_t db_run_cursor_next(db_run_cursor_t *c);
void db_run_cursor_version(const db_run_cursor_t *c, live_version_t *out);

/* Memory the open runs hold (bitmaps, filters, directories), and the
 * entries a run has (versions and owners of all its tables). */
size_t db_run_bytes(const db_run_t *r);
unsigned long db_run_size(const db_run_t *r);

#endif
