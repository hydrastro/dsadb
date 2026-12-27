/* Write times and TTLs, as CQL has them, for any table that keeps them:
 *
 *   CREATE TABLE sessions (id UUID PRIMARY KEY, data TEXT)
 *     WITH (write_times = on, default_time_to_live = 86400);
 *   ALTER TABLE sessions SET (default_time_to_live = 3600);
 *   ALTER TABLE sessions RESET (default_time_to_live);
 *
 * write_times = on, which only CREATE TABLE takes (a default TTL implies
 * it), adds two hidden system columns at the end: ".cql", the time of
 * each cell's last write, and ".ttl", the expiry of the cells written with
 * a TTL (NULL in a row with none); cql_functions.c reads and writes them.
 * CQL (cql.c) creates its tables with them, stamps every write, resolves
 * writes by their times (the later wins, as USING TIMESTAMP asks), and
 * reads a cell whose TTL has run out as NULL and a row with nothing live
 * as gone. A non-frozen collection's elements are cells of their own,
 * kept in ".cql" after the row's. SQL statements see the stored values;
 * VACUUM removes the cells, elements and rows that have expired, and the
 * times of deletions with them.
 *
 * A table's default TTL is a row of the hidden table ".time_to_live",
 * keyed by the table's catalog key: journaled, logged and kept in
 * snapshots, following RENAME and going with DROP; dumps write both back
 * in the table's WITH (...). */
#include "internal.h"

#include <stdio.h>
#include <string.h>

#define HIDDEN_KEY ".time_to_live"
#define HIDDEN "\".time_to_live\""

static db_table_t *hidden(db_t *db)
{
    const char *key;
    db_table_t **found;
    key = HIDDEN_KEY;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

/* A cell's id: a hash of the column's name, never 0 (the row marker's) or
 * 0xFFFFFFFF (the trailer before the elements' cells, cql_functions.c). */
unsigned long db_cell_id(const char *name)
{
    unsigned long h;
    h = 2166136261UL;
    while (*name) h = ((h ^ (unsigned char)*name++) * 16777619UL) & 0xFFFFFFFFUL;
    return h && h != 0xFFFFFFFFUL ? h : 1;
}

int db_write_times_columns(const db_table_t *t, size_t *times, size_t *ttl)
{
    size_t i, n;
    *times = *ttl = DB_NONE;
    if (!t) return 0;
    n = ds_vec_size(&t->columns);
    for (i = 0; i < n; i++) {
        const db_column_t *c;
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        if (c->name[0] != '.') continue;
        if (!strcmp(c->name, ".cql")) *times = i;
        else if (!strcmp(c->name, ".ttl")) *ttl = i;
    }
    return *times != DB_NONE && *ttl != DB_NONE;
}

static int text_is(const db_value_t *v, const char *s)
{
    size_t n;
    if (db_base_type(v->type) != DB_TEXT) return 0;
    n = strlen(s);
    return v->u.basic.text.size == n && !memcmp(v->u.basic.text.data, s, n);
}

long db_default_ttl(db_t *db, const db_table_t *t)
{
    db_table_t *h;
    const db_row_slot_t *slots;
    size_t i, n, times, ttl;
    h = hidden(db);
    if (!h || !t || !t->name || !db_write_times_columns(t, &times, &ttl)) return 0;
    n = ds_vec_size(&h->rows);
    slots = (const db_row_slot_t *)ds_vec_data(&h->rows);
    /* A hidden table is never evicted (evict.c): its rows are resident. */
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        row = slots[i].stored;
        if (!row || db_row_is_handle(row) || !text_is(&row[0], t->name)) continue;
        return row[1].type == DB_INTEGER ? row[1].u.basic.integer : 0;
    }
    return 0;
}

/* The default TTL's row for `key`: gone, then the new one unless 0. */
static db_status_t store(db_t *db, const char *key, long seconds)
{
    db_sql_text_t b;
    db_status_t status;
    if (!hidden(db)) {
        if (seconds <= 0) return DB_OK;
        status = db_sql_run(db, "CREATE TABLE " HIDDEN " (object VARCHAR(127) PRIMARY KEY, seconds INTEGER NOT NULL)",
                            1, NULL, NULL);
        if (status != DB_OK) return status;
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_OK && seconds > 0) {
        char number[32];
        b.size = 0;
        db_sql_put(&b, "INSERT INTO " HIDDEN " VALUES (");
        db_sql_quoted(&b, key, '\'');
        sprintf(number, ", %ld)", seconds);
        db_sql_put(&b, number);
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

/* ALTER TABLE ... SET (default_time_to_live = n) and RESET: the default
 * TTL of a table that keeps write times. Write times themselves are set
 * when the table is created, as its columns come with it. */
db_status_t db_write_times_set(db_stmt_t *s, db_table_t *t)
{
    size_t times, ttl;
    if (s->write_times)
        return db_fail_state(s->db, "0A000", DB_UNSUPPORTED, 0, "a table's write times are set when it is created");
    if (!db_write_times_columns(t, &times, &ttl))
        return db_fail_state(s->db, "55000", DB_STATE, 0,
                             "the table keeps no write times: create it WITH (write_times = on)");
    return store(s->db, t->name, (long)s->default_ttl - 1);
}

int db_write_times_need(db_stmt_t *s)
{
    if (s->db->internal_auth) return 0;
    switch (s->kind) {
    case ST_CREATE:
        if (!s->table_name || (s->if_not_exists && ds_rh_map_contains(&s->db->catalog, &s->table_name))) return 0;
        return s->write_times == 1 || s->default_ttl > 1 || hidden(s->db) != NULL;
    case ST_DROP: case ST_RENAME_TABLE:
        return s->table_name && hidden(s->db);
    default:
        return 0;
    }
}

/* After CREATE, DROP or RENAME of a table: its columns and default TTL. */
db_status_t db_write_times_follow(db_stmt_t *s)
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
        /* The system columns came with the table (sql.c); the default TTL. */
        return store(db, key, s->default_ttl > 1 ? (long)s->default_ttl - 1 : 0);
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

/* ", write_times = on, default_time_to_live = n" for a table that keeps
 * write times; nothing otherwise. */
db_status_t db_write_times_ddl(db_t *db, const db_table_t *t, db_sql_text_t *b)
{
    size_t times, ttl;
    long seconds;
    if (!db_write_times_columns(t, &times, &ttl)) return DB_OK;
    db_sql_put(b, ", write_times = on");
    seconds = db_default_ttl(db, t);
    if (seconds > 0) {
        char number[48];
        sprintf(number, ", default_time_to_live = %ld", seconds);
        db_sql_put(b, number);
    }
    return b->failed ? db_alloc_error(db) : DB_OK;
}

/* The regular columns' "id, name" pairs: the columns outside the primary
 * key and the system's. The count. */
static size_t regular_columns(const db_table_t *t, size_t *out)
{
    size_t key[DB_MAX_COLUMNS], nkey, i, k, n, count;
    nkey = db_primary_columns(t, key);
    n = ds_vec_size(&t->columns);
    count = 0;
    for (i = 0; i < n; i++) {
        const db_column_t *c;
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        if (db_hidden_column(c)) continue;
        for (k = 0; k < nkey && key[k] != i; k++) {}
        if (k < nkey) continue;
        out[count++] = i;
    }
    return count;
}

static void put_id(db_sql_text_t *b, const char *name)
{
    char number[24];
    sprintf(number, "%lu", db_cell_id(name));
    db_sql_put(b, number);
}

/* VACUUM: the expired rows deleted, the expired cells made NULL (and the
 * expired elements taken out of collections) and their times forgotten, in
 * every table that keeps write times. */
db_status_t db_write_times_purge(db_t *db)
{
    size_t cursor, times, ttl, columns[DB_MAX_COLUMNS], n, i, count, done;
    const void *key;
    void *value;
    char **keys;
    db_sql_text_t b;
    db_status_t status;
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (!t->view_text && !t->info && db_write_times_columns(t, &times, &ttl)) count++;
    }
    if (!count) return DB_OK;
    keys = (char **)db_alloc(db, count * sizeof(char *));
    if (!keys) return db_alloc_error(db);
    n = 0;
    cursor = 0;
    while (n < count && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (t->view_text || t->info || !db_write_times_columns(t, &times, &ttl)) continue;
        keys[n] = db_copy(db, t->name, strlen(t->name));
        if (!keys[n]) break;
        n++;
    }
    status = n == count ? DB_OK : db_alloc_error(db);
    memset(&b, 0, sizeof(b));
    b.db = db;
    for (done = 0; status == DB_OK && done < n; done++) {
        db_table_t **found;
        const char *name;
        size_t regular;
        name = keys[done];
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
        if (!found || !db_write_times_columns(*found, &times, &ttl)) continue;
        regular = regular_columns(*found, columns);
        b.size = 0;
        db_sql_put(&b, "DELETE FROM ");
        db_sql_qualified(&b, name);
        db_sql_put(&b, " WHERE \".ttl\" IS NOT NULL AND NOT cql_alive(\".ttl\", \".cql\"");
        for (i = 0; i < regular; i++) {
            const char *column;
            column = ((const db_column_t *)ds_vec_at(&(*found)->columns, columns[i]))->name;
            db_sql_put(&b, ", ");
            put_id(&b, column);
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, column, '"');
        }
        db_sql_put(&b, ")");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        if (status != DB_OK) break;
        b.size = 0;
        db_sql_put(&b, "UPDATE ");
        db_sql_qualified(&b, name);
        db_sql_put(&b, " SET ");
        for (i = 0; i < regular; i++) {
            const char *column;
            column = ((const db_column_t *)ds_vec_at(&(*found)->columns, columns[i]))->name;
            db_sql_quoted(&b, column, '"');
            db_sql_put(&b, " = cql_cell(\".ttl\", ");
            put_id(&b, column);
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, column, '"');
            db_sql_put(&b, ", \".cql\"), ");
        }
        db_sql_put(&b, "\".cql\" = cql_prune(\".cql\", \".ttl\"), \".ttl\" = cql_prune_ttl(\".ttl\", \".cql\") "
                   "WHERE \".ttl\" IS NOT NULL AND cql_expired(\".ttl\", \".cql\")");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    for (i = 0; i < n; i++) db_free(db, keys[i]);
    db_free(db, keys);
    db_free(db, b.data);
    return status;
}
