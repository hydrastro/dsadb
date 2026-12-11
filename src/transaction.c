#include "internal.h"

int db_in_transaction(const db_t *db)
{
    return db != NULL && db->transaction;
}

db_status_t db_check_usable(db_t *db)
{
    if (db->uncertain)
        return db_fail(db, DB_IO_UNCERTAIN, 0, "commit outcome uncertain; close and reopen");
    return DB_OK;
}

void db_undo_to(db_t *db, size_t count)
{
    db_change_t entry;
    db_table_t *t;
    db_row_slot_t slot;
    db_key_t key;
    int domains;
    domains = 0;
    while (ds_vec_size(&db->journal) > count) {
        ds_vec_pop(&db->journal, &entry);
        t = entry.table;
        /* Columns borrow their domain's default from the domain's entry. */
        if (t && db_is_domain(t)) domains = 1;
        if (entry.kind == ST_CREATE) {
            ds_rh_map_remove(&db->catalog, &t->name, NULL);
            t->detached = 1;
            if (t->plan_refs == 0) db_table_destroy(db, t);
        } else if (db_schema_edit(entry.kind)) {
            db_undo_schema(db, &entry);
        } else if (db_column_edit(entry.kind)) {
            db_undo_columns(db, &entry);
        } else if (entry.kind == ST_ADD_CONSTRAINT || entry.kind == ST_DROP_CONSTRAINT) {
            db_undo_constraint(db, &entry);
        } else if (entry.kind == ST_ALTER_SEQUENCE) {
            /* Restore the definition; values handed out stay used. */
            db_sequence_t *target;
            target = t->sequence ? t->sequence : t->identity;
            if (target && entry.saved) *target = *entry.saved;
            if (t->identity && t->identity_always != entry.restart_identity) {
                t->identity_always = entry.restart_identity;
                t->version = ++db->layout_epoch;
            }
        } else if (entry.kind == ST_UPDATE || entry.kind == ST_DELETE) {
            (void)db_apply_edits(db, &entry, 1);
        } else if (entry.kind == ST_INSERT) {
            while (ds_vec_size(&t->rows) > entry.first) {
                ds_vec_pop(&t->rows, &slot);
                t->last_id--;
                if (t->primary != DB_NONE) {
                    db_primary_key(&slot.row[t->primary],&key);
                    ds_rh_map_remove(&t->index, &key, NULL);
                }
                if (slot.row) db_unique_remove(t, slot.row, ds_vec_size(&t->rows));
                db_row_destroy(db, slot.row, ds_vec_size(&t->columns));
            }
        }
        db_release_change(db, &entry, 0);
    }
    if (domains) (void)db_domain_refresh(db);
}

db_status_t db_finish_transaction(db_t *db)
{
    db_status_t status;
    size_t i;
    if (db->live != NULL && ds_vec_size(&db->journal) != 0) {
        status = db_live_commit(db);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&db->journal); i++)
        db_release_change(db, (db_change_t *)ds_vec_at(&db->journal, i), 1);
    ds_vec_clear(&db->journal);
    ds_vec_clear(&db->savepoints);
    db->transaction = 0;
    db->read_only = 0;
    return DB_OK;
}

/* COMMIT or ROLLBACK AND CHAIN: the next transaction starts at once,
 * with the access mode of the one that ended. */
static void chain(db_t *db, int read_only)
{
    db->transaction = 1;
    db->transaction_serial++;
    db->read_only = read_only;
}

db_status_t db_control(db_stmt_t *stmt)
{
    db_t *db;
    db_savepoint_t mark;
    db_savepoint_t *found;
    size_t n;
    db = stmt->db;
    if (stmt->kind == ST_VACUUM) return db_vacuum(db);
    if (stmt->kind == ST_CHECKPOINT) return db_checkpoint(db);
    if (stmt->kind == ST_BEGIN) {
        if (db->transaction) return db_fail(db, DB_STATE, 0, "transaction already active");
        db->transaction = 1;
        db->transaction_serial++;
        db->read_only = stmt->access_mode == 1;
        return DB_OK;
    }
    if (stmt->kind == ST_SET_CONSTRAINTS) return db_set_constraints(stmt);
    if (stmt->kind == ST_SET_TRANSACTION) {
        if (!db->transaction) return db_fail(db, DB_STATE, 0, "SET TRANSACTION needs an open transaction");
        if (ds_vec_size(&db->journal))
            return db_fail(db, DB_STATE, 0, "SET TRANSACTION must come before the transaction's first change");
        if (stmt->access_mode) db->read_only = stmt->access_mode == 1;
        return DB_OK;
    }
    if (!db->transaction) return db_fail(db, DB_STATE, 0, "no active transaction");
    if (stmt->kind == ST_COMMIT) {
        /* Deferred constraints decide the commit; a violation rolls back. */
        db_status_t status;
        int read_only;
        read_only = db->read_only;
        status = db_check_deferred(db, NULL);
        if (status == DB_OK) status = db_check_assertions(db, 0, 1, NULL);
        if (status != DB_OK) {
            db_undo_to(db, 0);
            ds_vec_clear(&db->savepoints);
            db->transaction = 0;
            db->read_only = 0;
            return status;
        }
        status = db_finish_transaction(db);
        if (status == DB_OK && stmt->chain) chain(db, read_only);
        return status;
    }
    if (stmt->kind == ST_ROLLBACK) {
        int read_only;
        read_only = db->read_only;
        db_undo_to(db, 0);
        ds_vec_clear(&db->savepoints);
        db->transaction = 0;
        db->read_only = 0;
        if (stmt->chain) chain(db, read_only);
        return DB_OK;
    }
    if (stmt->kind == ST_SAVEPOINT) {
        strcpy(mark.name, stmt->savepoint_name);
        mark.change_count = ds_vec_size(&db->journal);
        if (ds_vec_push(&db->savepoints, &mark) != DS_OK) return db_alloc_error(db);
        return DB_OK;
    }
    n = ds_vec_size(&db->savepoints);
    while (n > 0) {
        n--;
        found = (db_savepoint_t *)ds_vec_at(&db->savepoints, n);
        if (strcmp(found->name, stmt->savepoint_name) == 0) {
            if (stmt->kind == ST_ROLLBACK_TO) {
                db_undo_to(db, found->change_count);
                n++; /* Retain the named savepoint for further rollbacks. */
            }
            ds_vec_resize(&db->savepoints, n, NULL);
            return DB_OK;
        }
    }
    return db_fail(db, DB_NOT_FOUND, 0, "unknown savepoint");
}
