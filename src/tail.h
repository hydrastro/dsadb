#ifndef DSADB_TAIL_H
#define DSADB_TAIL_H

/* tail.c: the slots an indexed live table changed since its last
 * compaction, with their newest rows, and the primary keys those rows
 * own. Each reader and writer builds its own from the log.
 *
 * Recent changes are hash maps in memory (level 0). Past
 * paged_tail_rows changed slots (by default as many as a quarter of
 * the memory budget holds) they move to level 1: B+ trees on the pages
 * of a private temporary file, sealed like the store, read through a
 * pager of their own, so a growing tail costs pages, not memory. */

#include "internal.h"
#include <limits.h>

#if UINT_MAX >= 0xFFFFFFFFUL
typedef unsigned int live_u32_t;
#else
typedef unsigned long live_u32_t;
#endif

/* The newest row of a changed slot: its bookmark (page MAX: deleted),
 * row ID and encoded key. edited marks a slot whose original row an
 * UPDATE or DELETE replaced; a row inserted since compaction is not.
 * Slots, pages, offsets and IDs fit 32 bits, and IDs start at 1. */
typedef struct live_version {
    unsigned long key;
    live_u32_t page, offset, id, edited;
} live_version_t;

typedef struct db_tail db_tail_t;

db_status_t db_tail_open(db_t *db, db_tail_t **out);
void db_tail_close(db_tail_t *t);
/* DB_ROW with *out, DB_DONE when the slot has no version, else an error. */
db_status_t db_tail_find(db_tail_t *t, unsigned long slot, live_version_t *out);
/* A slot's version becomes x (id nonzero); prior is its version before,
 * as db_tail_find gave it, or NULL. */
db_status_t db_tail_set(db_tail_t *t, unsigned long slot, const live_version_t *x, const live_version_t *prior);
/* The slot loses its version, prior. */
db_status_t db_tail_remove(db_tail_t *t, unsigned long slot, const live_version_t *prior);
/* DB_ROW with the slot owning an encoded key, DB_DONE, else an error. */
db_status_t db_tail_owner(db_tail_t *t, unsigned long key, unsigned long *slot);
db_status_t db_tail_own(db_tail_t *t, unsigned long key, unsigned long slot);
/* The key's mapping goes if the slot still owns it (a key swap in one
 * statement can have given it to another slot already). */
db_status_t db_tail_disown(db_tail_t *t, unsigned long key, unsigned long slot);
/* The owned key nearest to key: the smallest at or above it, or with
 * reverse the largest at or below it. DB_ROW, DB_DONE or an error. */
db_status_t db_tail_nearest(db_tail_t *t, unsigned long key, int reverse, unsigned long *found,
                            unsigned long *slot);
/* Slots with a version, at least (a removed one can still count). */
unsigned long db_tail_count(const db_tail_t *t);
/* A flush in the background (snapshot.c): db_tail_freeze stands level 0
 * still, the changes after going to a new one, while a child writes the
 * frozen changes as a run; db_tail_frozen_done gives the tail the run in
 * their place. db_tail_thaw brings them back into level 0, all or none:
 * refused (memory), they stay frozen and are read there, and the next
 * run (db_tail_export) takes them. A tail on its pages (level 1) does
 * not freeze. db_tail_fresh_count: the private versions but the frozen
 * ones. */
struct db_run;
db_status_t db_tail_freeze(db_tail_t *t);
int db_tail_frozen(const db_tail_t *t);
db_status_t db_tail_frozen_done(db_tail_t *t, struct db_run *run, size_t table);
db_status_t db_tail_thaw(db_tail_t *t);
unsigned long db_tail_fresh_count(const db_tail_t *t);
/* Versions with edited set. */
unsigned long db_tail_edited(const db_tail_t *t);
/* Whether level 1 holds anything. */
int db_tail_spilled(const db_tail_t *t);
/* The slots with a version in level 0, unordered, into slots (room for
 * db_tail_count); their number. Meant for a tail that has not spilled. */
size_t db_tail_slots(const db_tail_t *t, unsigned long *slots);
/* Level 0 moves to level 1 once it holds more than limit slots (zero:
 * as many as a quarter of the memory budget holds), its codes once they
 * pass a sixteenth. Not while frozen: db_tail_settle_due says when it
 * would (half: when it is half way there), so a flush's end comes first. */
db_status_t db_tail_settle(db_tail_t *t, unsigned long limit);
int db_tail_settle_due(const db_tail_t *t, unsigned long limit, int half);
/* An undo that could not restore the tail: every later use fails with
 * status, rather than answer from a tail that is not the log's. */
void db_tail_fail(db_tail_t *t, db_status_t status);
/* Codes: for each of a table's posting columns, the words key << 32 |
 * slot of the versions recorded (keys and slots fit 32 bits), every one
 * kept, so a superset of the current ones. Level 0 is an ordered tree
 * per column in memory; past a sixteenth of the memory budget they move
 * to B+ trees on private pages, as versions do. db_tail_codes sets the
 * columns' number once; a refusal (memory, I/O) gives the codes up
 * (db_tail_coded is then 0 for good: they would miss one). */
db_status_t db_tail_codes(db_tail_t *t, size_t sets);
int db_tail_coded(const db_tail_t *t);
/* Gives the codes up, as a refusal would. */
void db_tail_drop_codes(db_tail_t *t);
/* Whether codes were set and given up. */
int db_tail_codes_dropped(const db_tail_t *t);
void db_tail_code(db_tail_t *t, size_t set, unsigned long word);
/* The slots of set's words in [lo, hi], from both levels, appended to
 * *slots (*count used of *capacity, grown): unordered, maybe repeated. */
db_status_t db_tail_code_slots(db_tail_t *t, size_t set, unsigned long lo, unsigned long hi, unsigned long **slots,
                               size_t *count, size_t *capacity);
/* Adds the tail's counts to out. */
void db_tail_stats(const db_tail_t *t, db_live_tail_stats_t *out);
/* Whether any of the tail is on its private pages (past paged_tail_rows,
 * or its secondary keys past their share): a forked child, holding the
 * tail's memory as the fork left it, cannot read those. */
int db_tail_on_pages(const db_tail_t *t);

/* Durable runs below level 1 (runs.c), added oldest first: lookups go
 * from the newest to the oldest. The tail holds each it is given. A run
 * without the table's codes gives them up. */
struct db_run;
struct db_run_writer;
db_status_t db_tail_add_run(db_tail_t *t, struct db_run *run, size_t table);
/* The tail lets go of its runs (a merge replaced them). */
void db_tail_drop_runs(db_tail_t *t);
size_t db_tail_run_count(const db_tail_t *t);
/* Versions in level 0 and level 1: what a flush would write. */
unsigned long db_tail_private_count(const db_tail_t *t);
size_t db_tail_code_set_count(const db_tail_t *t);
/* Levels 0 and 1, moved together onto the pages, written in order into
 * the run's current table: versions, owners, codes. Then, once the run is
 * published and added, db_tail_clear_private empties them. */
db_status_t db_tail_export(db_tail_t *t, struct db_run_writer *w);
void db_tail_clear_private(db_tail_t *t);

#endif
