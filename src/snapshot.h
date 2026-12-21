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
} db_live_next_t;
db_status_t db_live_next_begin(db_t *db, db_live_next_t *next);
db_status_t db_live_next_publish(db_t *db, db_live_next_t *next, const char *instance);
void db_live_next_discard(db_t *db, db_live_next_t *next);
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
db_status_t db_isnap_put(db_isnap_t *x, unsigned long space, unsigned long key, const unsigned long *words);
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
db_status_t db_delta_write(db_t *db, ds_page_store_t *wal);
db_status_t db_sequence_log(db_t *db, ds_page_store_t *wal, const db_table_t *owner, const db_sequence_t *seq);
db_status_t db_delta_replay(db_t *db, ds_page_store_t *wal);
db_status_t db_delta_write_raw(db_t *db, ds_page_store_t *wal, const unsigned char *bytes, size_t size);
db_status_t db_delta_cut(db_t *db, ds_page_store_t *wal);
/* The open transaction's journal as the segment its commit would write
 * (records only, no page), into memory the caller frees (db_free). */
db_status_t db_delta_capture(db_t *db, unsigned char **out, size_t *size);
db_status_t db_delta_replay_bytes(db_t *db, const unsigned char *bytes, size_t size);
db_status_t db_store_error(db_t *db, ds_status_t error);

#endif
