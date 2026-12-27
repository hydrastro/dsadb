#include "internal.h"
#include <stdio.h>

/* Materialized views: CREATE MATERIALIZED VIEW keeps its query's rows in a
 * table of the view's name and its definition in the hidden table
 * ".matviews"; REFRESH MATERIALIZED VIEW runs the query again into the
 * table; only these statements, and DROP MATERIALIZED VIEW, change it.
 * Each runs its statements in one transaction, its own when none is open. */

#define HIDDEN_MATVIEWS "\".matviews\""

static int hidden_present(db_t *db)
{
    const char *key;
    key = ".matviews";
    return ds_rh_map_contains(&db->catalog, &key);
}

/* Append text to a heap buffer, growing it. */
void db_sql_add(db_sql_text_t *b, const char *text, size_t n)
{
    char *grown;
    size_t want, need;
    if (b->failed) return;
    if (n >= DB_NONE - b->size) {
        b->db->allocation_error = DB_LIMIT;
        b->failed = 1;
        return;
    }
    need = b->size + n + 1;
    if (need > b->capacity) {
        want = b->capacity ? b->capacity : 256;
        while (want < need) {
            if (want > DB_NONE / 2) { want = need; break; }
            want *= 2;
        }
        grown = (char *)db_alloc(b->db, want);
        if (!grown) { b->failed = 1; return; }
        if (b->size) memcpy(grown, b->data, b->size);
        db_free(b->db, b->data);
        b->data = grown;
        b->capacity = want;
    }
    if (n) memcpy(b->data + b->size, text, n);
    b->size += n;
    b->data[b->size] = '\0';
}

void db_sql_put(db_sql_text_t *b, const char *text)
{
    db_sql_add(b, text, strlen(text));
}

void db_sql_quoted(db_sql_text_t *b, const char *text, char quote)
{
    const char *at;
    db_sql_add(b, &quote, 1);
    for (at = text; *at; at++) {
        db_sql_add(b, at, 1);
        if (*at == quote) db_sql_add(b, at, 1);
    }
    db_sql_add(b, &quote, 1);
}

/* SQL TEXT cells are counted. Use E'...' for NUL or backslash so neither
 * the input splitter nor string-escape settings can change their bytes. */
void db_sql_text_literal(db_sql_text_t *b, const char *text, size_t size)
{
    size_t i, start;
    int escaped;
    escaped = size != 0 && (memchr(text, '\0', size) || memchr(text, '\\', size));
    db_sql_put(b, escaped ? "E'" : "'");
    start = 0;
    for (i = 0; i < size && !b->failed; i++) {
        const char *replacement;
        if (text[i] == '\'') replacement = "''";
        else if (text[i] == '\0') replacement = "\\000";
        else if (text[i] == '\\') replacement = "\\\\";
        else continue;
        if (i > start) db_sql_add(b, text + start, i - start);
        db_sql_put(b, replacement);
        start = i + 1;
    }
    if (size > start) db_sql_add(b, text + start, size - start);
    db_sql_put(b, "'");
}

/* The view's key as a qualified name: "schema"."name", public's too. */
void db_sql_qualified(db_sql_text_t *b, const char *key)
{
    char schema[64];
    size_t n;
    n = db_schema_length(key);
    if (n > 63) n = 63;
    if (n) memcpy(schema, key, n);
    else { memcpy(schema, "public", 6); n = 6; }
    schema[n] = '\0';
    db_sql_quoted(b, schema, '"');
    db_sql_put(b, ".");
    db_sql_quoted(b, db_bare_name(key), '"');
}

/* One statement: as the session, or internal (hidden names reachable,
 * privileges not checked). Rows of a query go to row(). */
db_status_t db_sql_run(db_t *db, const char *sql, int internal,
                       db_status_t (*row)(db_t *, const db_batch_t *, size_t, void *), void *user)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t r;
    int saved;
    saved = db->internal_auth;
    if (internal) db->internal_auth = 1;
    status = db_prepare(db, sql, &s);
    db->internal_auth = saved;
    if (status != DB_OK) return status;
    if (internal) db->internal_auth = 1;
    status = db_execute(s);
    while (status == DB_OK && row && (status = db_next(s, &batch)) == DB_ROW)
        for (r = 0; r < batch->row_count && status == DB_ROW; r++) {
            status = row(db, batch, r, user);
            if (status == DB_OK) status = DB_ROW;
        }
    if (status == DB_DONE || status == DB_ROW) status = DB_OK;
    db->internal_auth = saved;
    db_finalize(s);
    return status;
}

db_status_t db_sql_run_text(db_t *db, db_sql_text_t *b, int internal,
                            db_status_t (*row)(db_t *, const db_batch_t *, size_t, void *), void *user)
{
    db_status_t status;
    if (b->failed || !b->data) {
        db_free(db, b->data);
        b->data = NULL;
        b->size = b->capacity = 0;
        b->failed = 0;
        return db_alloc_error(db);
    }
    status = db_sql_run(db, b->data, internal, row, user);
    b->size = 0;
    return status;
}

typedef struct definition {
    char *query;
    int found;
} definition_t;

static db_status_t definition_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    definition_t *d;
    const db_vector_t *v;
    d = (definition_t *)user;
    d->found = 1;
    v = &b->columns[0];
    if (!v->valid[r]) return DB_OK;
    d->query = db_copy(db, v->texts[r].data, v->texts[r].size);
    return d->query ? DB_OK : db_alloc_error(db);
}

/* The stored query of the materialized view keyed key, if it is one. */
static db_status_t lookup(db_t *db, const char *key, definition_t *d)
{
    db_sql_text_t b;
    db_status_t status;
    d->query = NULL;
    d->found = 0;
    if (!hidden_present(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT query FROM " HIDDEN_MATVIEWS " WHERE name = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, definition_row, d);
    db_free(db, b.data);
    return status;
}

char *db_matview_text(db_t *db, const char *key)
{
    definition_t d;
    db_error_t saved;
    if (!key || !hidden_present(db)) return NULL;
    saved = db->error;
    if (lookup(db, key, &d) != DB_OK) {
        db->error = saved;
        return NULL;
    }
    if (!d.found) {
        db_free(db, d.query);
        return NULL;
    }
    return d.query;
}

int db_is_matview(db_t *db, const char *key)
{
    definition_t d;
    db_error_t saved;
    if (!key || !hidden_present(db)) return 0;
    saved = db->error;
    if (lookup(db, key, &d) != DB_OK) {
        db->error = saved;
        return 0;
    }
    db_free(db, d.query);
    return d.found;
}

/* Statements other than these may read a materialized view, or index it,
 * but not change it, alter it or drop it as a table. */
db_status_t db_matview_guard(db_stmt_t *s)
{
    db_t *db;
    db = s->db;
    if (db->matview_writes || db->internal_auth || !s->table_name || !hidden_present(db)) return DB_OK;
    switch (s->kind) {
    case ST_INSERT: case ST_UPDATE: case ST_DELETE: case ST_MERGE: case ST_TRUNCATE:
    case ST_RENAME_TABLE: case ST_RENAME_COLUMN: case ST_ADD_COLUMN: case ST_DROP_COLUMN:
    case ST_ALTER_COLUMN: case ST_ADD_CONSTRAINT: case ST_DROP_CONSTRAINT:
        break;
    case ST_DROP:
        if (s->drop_view || s->drop_sequence || s->drop_schema || s->drop_module) return DB_OK;
        break;
    default:
        return DB_OK;
    }
    if (!db_is_matview(db, s->table_name)) return DB_OK;
    return db_fail_state(db, "42809", DB_TYPE, 0, s->kind == ST_DROP ?
                         "a materialized view is dropped with DROP MATERIALIZED VIEW" :
                         "cannot change materialized view");
}

static db_status_t ensure_hidden(db_t *db)
{
    if (hidden_present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN_MATVIEWS " (name VARCHAR(63) PRIMARY KEY, query TEXT NOT NULL)", 1,
               NULL, NULL);
}

db_status_t db_matview_record(db_t *db, const char *key, const char *query)
{
    db_sql_text_t b;
    db_status_t status;
    status = ensure_hidden(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "INSERT INTO " HIDDEN_MATVIEWS " VALUES (");
    db_sql_quoted(&b, key, '\'');
    db_sql_put(&b, ", ");
    db_sql_quoted(&b, query, '\'');
    db_sql_put(&b, ")");
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* ---- keys and CQL views ------------------------------------------------ */

/* WITH (primary_key = '(a, b)', partition_key = ..., clustering_order =
 * ...): the view's table is made with the primary key (the clause for its
 * CREATE TABLE ... AS), and then gets the layout, before an incremental
 * view's rows go in, so its rows are read by key as a table's are. */
void db_matview_key_clause(db_stmt_t *s, db_sql_text_t *b)
{
    if (!s->index_parts_text) return;
    db_sql_put(b, " WITH (primary_key = ");
    db_sql_quoted(b, s->index_parts_text, '\'');
    db_sql_put(b, ")");
}

db_status_t db_matview_key(db_stmt_t *s)
{
    if (!s->index_parts_text) {
        if (s->partition_key_text || s->clustering_order_text)
            return db_fail_state(s->db, "42P16", DB_SYNTAX, 0, "a key layout needs a primary key");
        return DB_OK;
    }
    if (!s->partition_key_text && !s->clustering_order_text) return DB_OK;
    return db_key_layout_apply(s->db, s->table_name, s->partition_key_text, s->clustering_order_text);
}

/* CQL's materialized views (cql.c): incremental views made WITH (cql_view
 * = 'where clause'), each a row of the hidden table ".cql_views" with its
 * base table's catalog key and its WHERE clause as CQL wrote it, which
 * system_schema.views and DESCRIBE give back. Journaled, logged and kept
 * in snapshots as a table is; the row goes with DROP MATERIALIZED VIEW. */
#define HIDDEN_CQL_VIEWS_KEY ".cql_views"
#define HIDDEN_CQL_VIEWS "\".cql_views\""

static db_table_t *cql_views(db_t *db)
{
    const char *key;
    db_table_t **found;
    key = HIDDEN_CQL_VIEWS_KEY;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

db_status_t db_cql_view_record(db_t *db, const char *key, const char *base, const char *where_clause)
{
    db_sql_text_t b;
    db_status_t status;
    status = DB_OK;
    if (!cql_views(db))
        status = db_sql_run(db, "CREATE TABLE " HIDDEN_CQL_VIEWS " (name VARCHAR(130) PRIMARY KEY, base VARCHAR(130) "
                            "NOT NULL, where_clause TEXT NOT NULL)", 1, NULL, NULL);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "INSERT INTO " HIDDEN_CQL_VIEWS " VALUES (");
    db_sql_quoted(&b, key, '\'');
    db_sql_put(&b, ", ");
    db_sql_quoted(&b, base, '\'');
    db_sql_put(&b, ", ");
    db_sql_quoted(&b, where_clause, '\'');
    db_sql_put(&b, ")");
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* The CQL views whose name is key, or (prefix) whose name begins with it:
 * gone. */
static db_status_t cql_view_forget(db_t *db, const char *key, int prefix)
{
    db_sql_text_t b;
    db_status_t status;
    char number[24];
    if (!cql_views(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN_CQL_VIEWS " WHERE ");
    if (prefix) {
        sprintf(number, "%lu", (unsigned long)strlen(key));
        db_sql_put(&b, "SUBSTRING(name FROM 1 FOR ");
        db_sql_put(&b, number);
        db_sql_put(&b, ") = ");
    } else db_sql_put(&b, "name = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* The CQL views: how many there are, and the i-th's catalog key, base
 * table's key and WHERE clause (text of the hidden table's row, valid
 * until it changes). db_cql_view_of: the one of key, or NULL. */
size_t db_cql_view_count(db_t *db)
{
    db_table_t *h;
    h = cql_views(db);
    return h ? ds_vec_size(&h->rows) : 0;
}

int db_cql_view_at(db_t *db, size_t i, db_text_t *name, db_text_t *base, db_text_t *where_clause)
{
    db_table_t *h;
    const db_row_slot_t *slots;
    const db_value_t *row;
    h = cql_views(db);
    if (!h || i >= ds_vec_size(&h->rows)) return 0;
    slots = (const db_row_slot_t *)ds_vec_data(&h->rows);
    /* A hidden table is never evicted (evict.c): its rows are resident. */
    row = slots[i].stored;
    if (!row || db_row_is_handle(row) || db_base_type(row[0].type) != DB_TEXT ||
        db_base_type(row[1].type) != DB_TEXT || db_base_type(row[2].type) != DB_TEXT) return 0;
    *name = row[0].u.basic.text;
    *base = row[1].u.basic.text;
    *where_clause = row[2].u.basic.text;
    return 1;
}

int db_cql_view_of(db_t *db, const char *key, db_text_t *base, db_text_t *where_clause)
{
    size_t i, n;
    db_text_t name;
    n = db_cql_view_count(db);
    for (i = 0; i < n; i++)
        if (db_cql_view_at(db, i, &name, base, where_clause) && name.size == strlen(key) &&
            !memcmp(name.data, key, name.size)) return 1;
    return 0;
}

/* Whether a CQL view reads the table of catalog key `key`. */
int db_cql_view_reads(db_t *db, const char *key)
{
    size_t i, n;
    db_text_t name, base, where_clause;
    n = db_cql_view_count(db);
    for (i = 0; i < n; i++)
        if (db_cql_view_at(db, i, &name, &base, &where_clause) && base.size == strlen(key) &&
            !memcmp(base.data, key, base.size)) return 1;
    return 0;
}

static db_status_t create(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_scope_t scope;
    const char *key;
    db_status_t status;
    db = s->db;
    key = s->table_name;
    if (s->if_not_exists && ds_rh_map_contains(&db->catalog, &key)) return DB_OK;
    if (s->matview_action == 4) return db_ivm_create(s);
    if (s->comment_text)
        return db_fail_state(db, "42601", DB_SYNTAX, 0, "a CQL view is an incremental materialized view");
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "CREATE TABLE ");
    db_sql_qualified(&b, key);
    if (s->matview_columns) {
        db_sql_put(&b, " ");
        db_sql_put(&b, s->matview_columns);
    }
    db_matview_key_clause(s, &b);
    db_sql_put(&b, " AS (");
    db_sql_put(&b, s->cursor_query);
    db_sql_put(&b, s->no_data ? ") WITH NO DATA" : ") WITH DATA");
    /* The query's names are read in the view's schema, now and later. */
    db_scope_enter(db, &scope, key);
    status = db_sql_run_text(db, &b, 0, NULL, NULL);
    db_scope_leave(db, &scope);
    if (status == DB_OK) status = db_matview_key(s);
    if (status == DB_OK) status = db_matview_record(db, key, s->cursor_query);
    db_free(db, b.data);
    return status;
}

static db_status_t refresh(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    definition_t d;
    db_scope_t scope;
    db_status_t status;
    db = s->db;
    status = lookup(db, s->table_name, &d);
    if (status != DB_OK) return status;
    if (!d.found) {
        const char *key;
        key = s->table_name;
        return ds_rh_map_contains(&db->catalog, &key) ?
               db_fail_state(db, "42809", DB_TYPE, 0, "not a materialized view") :
               db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    }
    if (db_is_incremental(db, s->table_name)) {
        db_free(db, d.query);
        return db_ivm_refresh(db, s->table_name, s->no_data);
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db->matview_writes++;
    db_sql_put(&b, "DELETE FROM ");
    db_sql_qualified(&b, s->table_name);
    status = db_sql_run_text(db, &b, 0, NULL, NULL);
    if (status == DB_OK && !s->no_data) {
        /* The query's names are read in the view's schema, as at CREATE. */
        db_sql_put(&b, "INSERT INTO ");
        db_sql_qualified(&b, s->table_name);
        db_sql_put(&b, " ");
        db_sql_put(&b, d.query);
        db_scope_enter(db, &scope, s->table_name);
        status = db_sql_run_text(db, &b, 0, NULL, NULL);
        db_scope_leave(db, &scope);
    }
    db->matview_writes--;
    db_free(db, b.data);
    db_free(db, d.query);
    return status;
}

static db_status_t drop(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    definition_t d;
    db_status_t status;
    db = s->db;
    status = lookup(db, s->table_name, &d);
    if (status != DB_OK) return status;
    db_free(db, d.query);
    if (!d.found) {
        const char *key;
        key = s->table_name;
        if (s->if_exists && !ds_rh_map_contains(&db->catalog, &key)) return DB_OK;
        return ds_rh_map_contains(&db->catalog, &key) ?
               db_fail_state(db, "42809", DB_TYPE, 0, "not a materialized view") :
               db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db->matview_writes++;
    db_sql_put(&b, "DROP TABLE ");
    db_sql_qualified(&b, s->table_name);
    if (s->drop_behavior == DROP_CASCADE) db_sql_put(&b, " CASCADE");
    else if (s->drop_behavior == DROP_RESTRICT) db_sql_put(&b, " RESTRICT");
    status = db_sql_run_text(db, &b, 0, NULL, NULL);
    db->matview_writes--;
    if (status == DB_OK) {
        db_sql_put(&b, "DELETE FROM " HIDDEN_MATVIEWS " WHERE name = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    if (status == DB_OK) status = db_ivm_forget(db, s->table_name, 0);
    if (status == DB_OK) status = cql_view_forget(db, s->table_name, 0);
    db_free(db, b.data);
    return status;
}

db_status_t db_matview(db_stmt_t *s)
{
    switch (s->matview_action) {
    case 1: case 4: return create(s);
    case 2: return refresh(s);
    default: return drop(s);
    }
}

/* DROP SCHEMA ... CASCADE dropped the views of the schema with it. */
db_status_t db_matview_forget_schema(db_t *db, const char *schema_key)
{
    db_sql_text_t b;
    db_status_t status;
    size_t n;
    char prefix[70];
    if (!hidden_present(db)) return DB_OK;
    n = strlen(schema_key);
    if (n > 64) return DB_OK;
    memcpy(prefix, schema_key, n);
    prefix[n] = '\0';
    if (!n || prefix[n - 1] != '.') { prefix[n++] = '.'; prefix[n] = '\0'; }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN_MATVIEWS " WHERE SUBSTRING(name FROM 1 FOR ");
    {
        char number[24];
        sprintf(number, "%lu", (unsigned long)n);
        db_sql_put(&b, number);
    }
    db_sql_put(&b, ") = ");
    db_sql_quoted(&b, prefix, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    if (status == DB_OK) status = db_ivm_forget(db, prefix, 1);
    if (status == DB_OK) status = cql_view_forget(db, prefix, 1);
    return status;
}
