#ifndef DB_SNAPSHOT_H
#define DB_SNAPSHOT_H

#include "internal.h"
#include <dsa/structures/pager.h>

#define DB_PAGE_BYTES 4096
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
db_status_t db_delta_compact(db_t *db, ds_page_store_t *wal);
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
