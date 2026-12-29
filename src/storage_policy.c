/* Per-table storage policy: how a table's rows meet column-at-a-time
 * work (columnar.c).
 *
 *   CREATE TABLE t (...) WITH (storage = auto | row | column)
 *   CREATE TABLE t (...) USING heap | columnar
 *   ALTER TABLE t SET (storage = ...) | RESET (storage)
 *   ALTER TABLE t SET ACCESS METHOD heap | columnar
 *
 * auto (the default) builds a table's column mirror when aggregates scan
 * it and backs off when writes keep making the mirror stale; row never
 * builds one; column always keeps one, whatever the writes.
 *
 * A policy other than auto is a row of the hidden table ".table_storage",
 * keyed by the table's catalog key: it is journaled, logged and kept in
 * snapshots like any row, follows RENAME and goes with DROP. Dumps carry
 * it in the table's DDL. Each table caches its policy with the hidden
 * table's write serial, so a lookup is a comparison. */
#include "internal.h"

#include <string.h>

#define HIDDEN_KEY ".table_storage"
#define HIDDEN "\".table_storage\""

static db_table_t *hidden(db_t *db)
{
    const char *key;
    db_table_t **found;
    key = HIDDEN_KEY;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

static db_status_t ensure(db_t *db)
{
    if (hidden(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN " (object VARCHAR(127) PRIMARY KEY, storage VARCHAR(6) NOT NULL)", 1,
                      NULL, NULL);
}

const char *db_storage_name(int storage)
{
    return storage == DB_STORAGE_ROW ? "row" : storage == DB_STORAGE_COLUMN ? "column" : "auto";
}

static int text_is(const db_value_t *v, const char *s)
{
    size_t n;
    if (db_base_type(v->type) != DB_TEXT) return 0;
    n = strlen(s);
    return v->u.basic.text.size == n && !memcmp(v->u.basic.text.data, s, n);
}

int db_table_storage(db_t *db, db_table_t *t)
{
    db_table_t *h;
    const db_row_slot_t *slots;
    size_t i, n;
    h = hidden(db);
    if (!h || !t || !t->name) return DB_STORAGE_AUTO;
    if (t->storage_source == h && t->storage_serial == h->write_serial) return t->storage;
    t->storage = DB_STORAGE_AUTO;
    n = ds_vec_size(&h->rows);
    slots = (const db_row_slot_t *)ds_vec_data(&h->rows);
    /* A hidden table is never evicted (evict.c): its rows are resident. */
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        row = slots[i].stored;
        if (!row || db_row_is_handle(row) || !text_is(&row[0], t->name)) continue;
        if (text_is(&row[1], "row")) t->storage = DB_STORAGE_ROW;
        else if (text_is(&row[1], "column")) t->storage = DB_STORAGE_COLUMN;
        break;
    }
    t->storage_source = h;
    t->storage_serial = h->write_serial;
    return t->storage;
}

/* The policy's row for `key`: gone, then `storage`'s unless auto. */
static db_status_t store(db_t *db, const char *key, int storage)
{
    db_sql_text_t b;
    db_status_t status;
    if (!hidden(db) && storage == DB_STORAGE_AUTO) return DB_OK;
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_OK && storage != DB_STORAGE_AUTO) {
        b.size = 0;
        db_sql_put(&b, "INSERT INTO " HIDDEN " VALUES (");
        db_sql_quoted(&b, key, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, db_storage_name(storage), '\'');
        db_sql_put(&b, ")");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

int db_storage_need(db_stmt_t *s)
{
    if (s->db->internal_auth) return 0;
    switch (s->kind) {
    case ST_CREATE:
        /* Asked before the statement runs: IF NOT EXISTS of a table that
         * is there changes nothing. */
        if (!s->table_name || (s->if_not_exists && ds_rh_map_contains(&s->db->catalog, &s->table_name))) return 0;
        return s->storage_policy || hidden(s->db) != NULL;
    case ST_DROP: case ST_RENAME_TABLE:
        return s->table_name && hidden(s->db);
    default:
        return 0;
    }
}

/* After CREATE, DROP or RENAME of a table: its policy row follows. */
db_status_t db_storage_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    if (s->kind == ST_CREATE) {
        const char *key;
        db_table_t **found;
        key = s->table_name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found || (*found)->view_text) return DB_OK;
        return store(db, s->table_name, s->storage_policy ? s->storage_policy - 1 : DB_STORAGE_AUTO);
    }
    if (!hidden(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->kind == ST_DROP) {
        db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
        db_sql_quoted(&b, s->table_name, '\'');
    } else if (s->kind == ST_RENAME_TABLE && s->new_name) {
        db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
        db_sql_quoted(&b, s->new_name, '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        if (status != DB_OK) {
            db_free(db, b.data);
            return status;
        }
        b.size = 0;
        db_sql_put(&b, "UPDATE " HIDDEN " SET object = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE object = ");
        db_sql_quoted(&b, s->table_name, '\'');
    } else return DB_OK;
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* ALTER TABLE t SET (storage = ...), RESET (storage), SET ACCESS METHOD. */
db_status_t db_table_storage_statement(db_stmt_t *s)
{
    db_t *db;
    const char *key;
    db_table_t **found, *t;
    db_status_t status;
    db = s->db;
    key = s->table_name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || (*found)->view_text || (*found)->info || (*found)->sequence || db_is_function(*found) ||
        db_is_trigger(*found) || db_is_domain(*found) || db_is_schema(*found) || db_is_assertion(*found) ||
        db_is_module(*found)) {
        if (s->if_exists) return DB_OK;
        return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, "unknown table");
    }
    t = *found;
    status = db_check_owner(db, t->name);
    if (status == DB_OK && s->ledger) status = db_ledger_set(s, t);
    if (status == DB_OK && (s->write_times || s->default_ttl)) status = db_write_times_set(s, t);
    if (status == DB_OK && s->cursor_flags) status = db_replica_identity_set(s, t);
    if (status == DB_OK && s->rare && s->rare->trigger_state) return db_trigger_state_set(s, t);
    if (status == DB_OK && s->rare && s->rare->altered_constraint) return db_alter_constraint(s, t);
    if (status != DB_OK || !s->storage_policy) return status;
    status = store(db, t->name, s->storage_policy - 1);
    if (status == DB_OK && t->mirror && s->storage_policy - 1 == DB_STORAGE_ROW) db_mirror_free(db, t);
    return status;
}
