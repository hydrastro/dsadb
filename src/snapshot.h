#ifndef DB_SNAPSHOT_H
#define DB_SNAPSHOT_H

#include "internal.h"
#include <dsa/structures/pager.h>
#include <dsa/structures/paged_btree.h>

#define DB_PAGE_BYTES 4096
#define DB_LIVE_INDEX_NAME "dsadb.idx"
#define DB_INSTANCE_NAME "dsadb.instance"
/* The next generation an online compaction builds: its pages, written
 * before it is published, and then its index beside them. */
typedef struct db_live_next {
    unsigned long generation;
    ds_page_store_t data;
    int data_fd, open;
    /* The old generation's files go by another thread: freeing a large
     * file's blocks can take longer than the switch should. 2: once the
     * caller closed its last file of theirs (db_live_retire, retired the
     * generation's number): the last close of a removed file frees it. */
    int remove_later;
    unsigned long retired;
} db_live_next_t;
void db_live_retire(db_t *db, unsigned long generation);
db_status_t db_live_next_begin(db_t *db, db_live_next_t *next);
db_status_t db_live_next_publish(db_t *db, db_live_next_t *next, const char *instance);
void db_live_next_discard(db_t *db, db_live_next_t *next);
/* A background compaction's (background.c): the child makes the next
 * generation's pages, without syncing the log it shares; the writer
 * opens them as the child left them, to append the commits since. */
db_status_t db_live_next_create(db_t *db, db_live_next_t *next);
db_status_t db_live_next_attach(db_t *db, db_live_next_t *next, unsigned long generation);
/* The live store's pages (its log over its data file), and their end:
 * the last page and the bytes it uses. */
ds_page_store_t *db_live_wal(db_t *db);
db_status_t db_live_stream_end(db_t *db, unsigned long *page, unsigned long *offset);
/* The slots of a table as a background compaction's image numbers them:
 * the rows live at the fork from 0, in slot order, then the slots made
 * since, in order. */
typedef struct db_slot_map {
    char name[64];
    unsigned long slots, live;      /* At the fork: its slots, and the live ones. */
    unsigned char *bits;            /* Bit i % 8 of byte i / 8: slot i was live. */
    unsigned long *ranks;           /* Live slots before each stripe of 512. */
} db_slot_map_t;
/* The image's slot for a slot of the table; 0 for one that was a hole at
 * the fork (the image has no row for it). select: the other way. */
int db_slot_map_renumber(const db_slot_map_t *map, unsigned long slot, unsigned long *out);
int db_slot_map_select(const db_slot_map_t *map, unsigned long slot, unsigned long *out);
const db_slot_map_t *db_slot_map_find(const db_slot_map_t *maps, size_t count, const char *name);
/* Where a segment's slots are, read from a stream or from bytes: their
 * offsets in the segment, their tables, whether each is an insert's first
 * (snapshot.c). */
typedef struct db_segment_slot {
    size_t offset;
    db_table_t *table;
    int first;
} db_segment_slot_t;
db_status_t db_segment_slots(db_t *db, const unsigned char *bytes, size_t size, ds_vec_t *slots);
/* The image of a resident store as it is, its serial its last segment's:
 * the commits after it follow it in the same files (snapshot.c). */
db_status_t db_delta_compact_background(db_t *db, ds_page_store_t *store, struct db_isnap *index,
                                        db_slot_map_t *maps, size_t count);
/* A paged writer's tables rebased on the published generation's image and
 * the commits after it replayed (snapshot.c), and the switch around it:
 * publication, the new index, the old one closed (indexed_snapshot.c). */
db_status_t db_paged_rebase_replay(db_t *db);
db_status_t db_live_background_paged_image(db_t *db, db_live_next_t *next, char instance[17], db_slot_map_t *maps,
                                           size_t count);
/* The shadow of a paged writer's background compaction (snapshot.c):
 * copies of its tables rebased on the image and the next generation's
 * index, onto which each copied segment replays as it is copied, so the
 * switch only hands them over (install, DB_DONE when it cannot: the
 * commits replay then). A segment it cannot replay gives it up for good;
 * the copy and the switch go on without it. */
typedef struct db_paged_shadow db_paged_shadow_t;
db_status_t db_paged_shadow_begin(db_t *db, db_live_next_t *next, const char *instance, db_paged_shadow_t **out);
void db_paged_shadow_segment(db_paged_shadow_t *x, const unsigned char *bytes, size_t size, unsigned long page,
                             size_t offset);
db_status_t db_paged_shadow_install(db_paged_shadow_t *x);
int db_paged_shadow_installed(const db_paged_shadow_t *x);
/* Tests (DSADB_TEST_SHADOW_CHECK): the switch replays as before, then
 * the shadow must equal what the replay made; a difference aborts. */
int db_paged_shadow_checking(void);
void db_paged_shadow_compare(db_paged_shadow_t *x);
void db_paged_shadow_free(db_paged_shadow_t *x);
db_status_t db_live_background_paged_switch(db_t *db, db_live_next_t *next, const char *instance,
                                            db_paged_shadow_t *shadow);
/* A generation's index (instance: its pages'; data: their store) as a view
 * of its own; DB_DONE when it has none that matches (indexed_snapshot.c). */
db_status_t db_live_index_view(db_t *db, unsigned long generation, ds_page_store_t *data, const char *instance,
                               struct db_isnap **out);
void db_live_index_view_close(struct db_isnap *x);
/* The store's segments from a position on, their slots renumbered,
 * appended to the next generation's pages after its image. */
typedef struct db_translation db_translation_t;
db_status_t db_translation_begin(db_t *db, ds_page_store_t *out, unsigned long page, unsigned long offset,
                                 const db_slot_map_t *maps, size_t count, db_translation_t **result);
/* A table's slot in the store now (its store_slots) to the image's. */
int db_translation_slot(const db_slot_map_t *to, const db_table_t *table, unsigned long slot, int first,
                        unsigned long *out);
/* Segments until the store's end (*done) or a deadline (db_wall_seconds;
 * zero for none), at least one. DB_DONE: a segment that cannot be
 * renumbered, a schema change or a truncation. */
db_status_t db_translation_step(db_translation_t *t, double deadline, int *done);
/* The compaction's place in the history: a segment of the serial alone. */
db_status_t db_translation_mark(db_translation_t *t, unsigned long serial);
unsigned long db_translation_changes(const db_translation_t *t);
unsigned long db_translation_segments(const db_translation_t *t);
void db_translation_end(db_translation_t *t);
/* Each segment copied from now on, and the marker, go to the shadow too. */
void db_translation_shadow(db_translation_t *t, db_paged_shadow_t *x);
int db_live_paged_writer(const db_t *db);
void db_live_crash_point(db_t *db, int point);
void db_live_run_crash_point(db_t *db, int point);
int db_store_instance_new(int dir, const char *name, char out[17]);
const char *db_store_instance_peek(db_t *db);
/* A paged writer's durable runs (live.c, runs.c). */
size_t db_live_take_runs(db_t *db, int **fds, unsigned long **ids);
int db_live_run_create(db_t *db, unsigned long *id);
int db_live_run_open(db_t *db, unsigned long id);
void db_live_run_remove(db_t *db, unsigned long id);
db_status_t db_live_runs_publish(db_t *db, const unsigned long *ids, size_t count);
void db_live_runs_forget(db_t *db);
/* The descriptor of the index of the generation a reader opened, taken
 * with its files; -1 when it has none. */
int db_live_index_descriptor(db_t *db);
/* A generation's index file, opened to read (live.c); -1 if none. */
int db_live_generation_index(db_t *db, unsigned long generation);
void db_live_index_open(db_t *db);
void db_live_index_close(db_t *db);
void db_live_index_read(db_t *db);
void db_live_index_change(db_t *db, int kind, int first_slot, int first_block);
db_status_t db_live_index_base(db_t *db, unsigned long serial, unsigned long entries,
                               unsigned long pages, size_t used);
void db_live_index_segment(db_t *db);
typedef struct db_isnap db_isnap_t;
db_status_t db_live_index_publish(db_t *db, ds_page_store_t *existing, int streaming);
db_status_t db_write_paged_base(db_t *db, db_isnap_t *index);
db_status_t db_delta_compact_staged(db_t *db, ds_page_store_t *store, db_isnap_t *index);
db_status_t db_paged_rebase(db_t *db);
/* After a commit: the tails' changes into a durable run once they pass
 * paged_run_rows (force: whatever they are, even with paged_runs off). */
db_status_t db_paged_runs_flush(db_t *db, int force, unsigned long changed);
void db_paged_runs_close(db_t *db);
/* A flush in the background (paged_flush_background) finished now, after
 * its child (a checkpoint, a compaction and a close do first); given up on
 * a handle whose state is uncertain. */
void db_paged_flush_finish(db_t *db);
/* Whether no paged table's tail holds a change a run does not (after a
 * flush: the private pages hold nothing). */
int db_paged_tails_empty(db_t *db);
/* Whether every paged table's tail is in memory (db_tail_on_pages). */
int db_paged_tails_in_memory(db_t *db);
void db_paged_state_free(db_t *db);
db_status_t db_live_compact_online(db_t *db);
db_status_t db_scan_compacted(db_t *db, ds_page_store_t *wal, db_isnap_t *index,
                              unsigned long *serial, unsigned long *pages, unsigned long *used);
db_status_t db_snapshot_layout(db_t *db, ds_page_store_t *store, db_isnap_t *index, unsigned long *pages);
db_status_t db_isnap_encode(db_t *db, ds_page_store_t *file);
db_status_t db_isnap_wrap(db_t *db, ds_page_store_t *store, int paged);
db_isnap_t *db_isnap_reader(db_t *db);
int db_isnap_secondary(const db_isnap_t *x);
int db_isnap_wide(const db_isnap_t *x);
void db_isnap_need_wide(db_isnap_t *x);
int db_isnap_key64(const db_isnap_t *x);
int db_isnap_need_key64(db_isnap_t *x);
int db_isnap_reserve(db_isnap_t *x, unsigned long top);
db_status_t db_isnap_subspace(db_isnap_t *x, unsigned long *space);
int db_isnap_typed(const db_isnap_t *x);
void db_isnap_need_typed(db_isnap_t *x);
int db_isnap_lexemes(const db_isnap_t *x);
void db_isnap_need_lexemes(db_isnap_t *x);
db_status_t db_isnap_put(db_isnap_t *x, unsigned long space, unsigned long key, const unsigned long *words);
int db_isnap_lists(const db_isnap_t *x);
db_status_t db_isnap_list_write(db_isnap_t *x, const unsigned char *bytes, size_t size,
                                unsigned long *page, unsigned long *offset);
db_status_t db_isnap_list_close(db_isnap_t *x);
db_status_t db_isnap_get(db_isnap_t *x, unsigned long space, unsigned long key, unsigned long *words);
typedef struct db_bulk_index db_bulk_index_t;
db_bulk_index_t *db_isnap_bulk_open(db_isnap_t *x, size_t count);
void db_isnap_bulk_close(db_t *db, db_bulk_index_t *bulk);
typedef struct db_index_walk {
    ds_pbtree_iter_t iter;
    db_bulk_index_t *bulk;
    unsigned long stride;
} db_index_walk_t;
db_status_t db_isnap_advance(db_isnap_t *x, unsigned long space, unsigned long key,
                             unsigned long *last, unsigned long *words, db_index_walk_t *walk);
db_status_t db_isnap_list_read(db_isnap_t *x, db_index_walk_t *walk, unsigned long *page,
                               unsigned long *offset, unsigned char *out, size_t size);
db_status_t db_isnap_entry(db_isnap_t *x, db_index_walk_t *walk, unsigned long space, unsigned long key,
                           unsigned long end_space, unsigned long *found_space, unsigned long *found_key,
                           unsigned long *words);
void db_isnap_probe(db_isnap_t *x, int primary);
/* The destination store must be empty. Decode into a fresh, private db
 * and discard it after any failure. The caller owns the store. */
db_status_t db_snapshot_encode(db_t *db, ds_page_store_t *store);
db_status_t db_snapshot_decode(db_t *db, ds_page_store_t *store);
typedef struct db_snapshot_visitor {
    const char *name;
    db_snapshot_table_fn table;
    db_snapshot_row_fn row;
    void *user;
    int found;
} db_snapshot_visitor_t;
db_status_t db_snapshot_read(db_t *db, ds_page_store_t *store, db_snapshot_visitor_t *visitor);
int db_live_member_name(const char *name);
int db_directory_has_live_store(int fd);
db_status_t db_delta_compact(db_t *db, ds_page_store_t *wal, db_isnap_t *index);
/* A commit's segment; defer: its last page stays in the tail buffer, for
 * db_delta_write_tail to write (a write-behind, live.c). */
db_status_t db_delta_write(db_t *db, ds_page_store_t *wal, int defer);
db_status_t db_delta_write_tail(db_t *db, ds_page_store_t *wal);
db_status_t db_sequence_log(db_t *db, ds_page_store_t *wal, const db_table_t *owner, const db_sequence_t *seq);
db_status_t db_delta_replay(db_t *db, ds_page_store_t *wal);
db_status_t db_delta_write_raw(db_t *db, ds_page_store_t *wal, const unsigned char *bytes, size_t size);
/* count empty segments, each holding a span of places for the commit that
 * follows them (db_logical_spans). */
db_status_t db_delta_fillers(db_t *db, ds_page_store_t *wal, size_t count);
/* A renumbering (a record 'R') as a segment of its own (tag 19): the
 * store's rows take its slots when it opens. */
db_status_t db_delta_write_renumbering(db_t *db, ds_page_store_t *wal, const unsigned char *record, size_t size);
db_status_t db_delta_cut(db_t *db, ds_page_store_t *wal);
/* The open transaction's journal as the segment its commit would write
 * (records only, no page), into memory the caller frees (db_free). */
db_status_t db_delta_capture(db_t *db, unsigned char **out, size_t *size);
db_status_t db_delta_replay_bytes(db_t *db, const unsigned char *bytes, size_t size);
db_status_t db_store_error(db_t *db, ds_status_t error);

#endif
