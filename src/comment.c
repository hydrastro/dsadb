#include "internal.h"
#include <stdio.h>

/* COMMENT ON (PostgreSQL's spelling; Oracle and DB2 have it too): a
 * comment on a table, view, materialized view, column, schema, sequence,
 * routine, trigger, domain or index. The comments live in the hidden
 * table ".comments", by catalog key ('OBJECT') or index name ('INDEX'),
 * column '' for the object itself, and information_schema.comments (not
 * the standard's) lists those of objects the session may see. Dropping
 * an object drops its comments; renaming it or its column carries them. */

#define HIDDEN_COMMENTS "\".comments\""

static int present(db_t *db)
{
    const char *key;
    key = ".comments";
    return ds_rh_map_contains(&db->catalog, &key);
}

static db_status_t ensure(db_t *db)
{
    if (present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN_COMMENTS " (kind VARCHAR(6) NOT NULL, object VARCHAR(63) NOT NULL, "
                      "col VARCHAR(63) NOT NULL, comment TEXT NOT NULL, PRIMARY KEY (kind, object, col))", 1,
                      NULL, NULL);
}

static db_table_t *entry(db_t *db, const char *key)
{
    db_table_t **found;
    found = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    return found ? *found : NULL;
}

static int relation(const db_table_t *t)
{
    return t && !t->sequence && !db_is_function(t) && !db_is_trigger(t) && !db_is_domain(t) &&
           !db_is_assertion(t) && !db_is_schema(t) && !db_is_module(t) && t->name[0] != '.';
}

static int has_column(const db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->name, name)) return 1;
    return 0;
}

/* COMMENT ON kind name IS 'text' | NULL. */
db_status_t db_comment(db_stmt_t *s)
{
    db_t *db;
    db_table_t *t, *owner;
    db_unique_t *unique;
    db_sql_text_t b;
    const char *kind, *object, *column, *check;
    db_status_t status;
    int ok;
    db = s->db;
    t = entry(db, s->table_name);
    kind = "OBJECT";
    object = s->table_name;
    column = "";
    check = s->table_name;
    switch (s->comment_kind) {
    case DB_COMMENT_TABLE: ok = relation(t) && !t->view_text; break;
    case DB_COMMENT_VIEW: ok = relation(t) && t->view_text; break;
    case DB_COMMENT_MATVIEW: ok = relation(t) && db_is_matview(db, t->name); break;
    case DB_COMMENT_COLUMN:
        ok = relation(t) && has_column(t, s->old_column);
        if (relation(t) && !ok) return db_fail(db, DB_NOT_FOUND, 0, "unknown column");
        column = s->old_column;
        break;
    case DB_COMMENT_SCHEMA:
        /* public has no catalog entry but is a schema all the same. */
        ok = (t && db_is_schema(t)) || !strcmp(s->table_name, "public.");
        if (!ok) return db_fail(db, DB_NOT_FOUND, 0, "unknown schema");
        check = t ? s->table_name : NULL;
        break;
    case DB_COMMENT_SEQUENCE: ok = t && t->sequence; break;
    case DB_COMMENT_ROUTINE: ok = t && db_is_function(t); break;
    case DB_COMMENT_TRIGGER: ok = t && db_is_trigger(t); break;
    case DB_COMMENT_DOMAIN: ok = t && db_is_domain(t); break;
    default:
        owner = NULL;
        unique = NULL;
        ok = db_index_named(db, s->constraint_name, &owner, &unique) || unique;
        if (!ok || !owner) return db_fail(db, DB_NOT_FOUND, 0, "unknown index");
        kind = "INDEX";
        object = s->constraint_name;
        check = owner->name;
        t = owner;
        break;
    }
    if (!ok) {
        if (!t) return db_fail(db, DB_NOT_FOUND, 0, s->comment_kind == DB_COMMENT_ROUTINE ? "unknown function" :
                               s->comment_kind == DB_COMMENT_SEQUENCE ? "unknown sequence" :
                               s->comment_kind == DB_COMMENT_TRIGGER ? "unknown trigger" :
                               s->comment_kind == DB_COMMENT_DOMAIN ? "unknown domain" : "unknown table");
        return db_fail_state(db, "42809", DB_TYPE, 0, "the object is of another kind");
    }
    /* Commenting changes the object: its schema's owner does it. */
    if (check && !db->internal_auth && !(t && t->temporary)) {
        status = db_check_owner(db, check);
        if (status != DB_OK) return status;
    }
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN_COMMENTS " WHERE kind = ");
    db_sql_quoted(&b, kind, '\'');
    db_sql_put(&b, " AND object = ");
    db_sql_quoted(&b, object, '\'');
    db_sql_put(&b, " AND col = ");
    db_sql_quoted(&b, column, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_OK && s->comment_text) {
        db_sql_put(&b, "INSERT INTO " HIDDEN_COMMENTS " VALUES (");
        db_sql_quoted(&b, kind, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, object, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, column, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, s->comment_text, '\'');
        db_sql_put(&b, ")");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

/* LIKE source INCLUDING COMMENTS: the source's column comments go to the
 * table the statement makes (db_comment_follow). */
void db_like_comments(db_stmt_t *s, const char *source)
{
    if (!s->rare) s->rare = (db_stmt_rare_t *)db_arena_alloc(s, sizeof(db_stmt_rare_t));
    if (!s->rare || s->rare->like_comment_count == 4) return;
    s->rare->like_comments[s->rare->like_comment_count] = db_arena_copy(s, source, strlen(source));
    if (s->rare->like_comments[s->rare->like_comment_count]) s->rare->like_comment_count++;
}

/* Whether the statement makes its table with LIKE's comments to copy: not
 * when IF NOT EXISTS finds the table there. */
static int like_comments_due(db_stmt_t *s)
{
    const char *key;
    if (s->kind != ST_CREATE || !s->rare || !s->rare->like_comment_count || !s->table_name) return 0;
    if (s->db->internal_auth || !present(s->db)) return 0;
    key = s->table_name;
    return !ds_rh_map_contains(&s->db->catalog, &key);
}

int db_comment_need(db_stmt_t *s)
{
    s->follow_storage = db_storage_need(s);
    s->follow_layout = db_key_layout_need(s) | (db_write_times_need(s) << 1) | (db_replica_identity_need(s) << 2);
    s->follow_ledger = db_ledger_need(s);
    if (s->follow_storage || s->follow_layout || s->follow_ledger || db_history_index_need(s)) return 1;
    if (s->rare && s->rare->like_comment_count) {
        s->rare->like_comment_count = like_comments_due(s) ? s->rare->like_comment_count : 0;
        if (s->rare->like_comment_count) return 1;
    }
    /* The kind first: a row's change looks nothing up. */
    switch (s->kind) {
    case ST_DROP: case ST_RENAME_TABLE: case ST_RENAME_COLUMN: case ST_DROP_COLUMN: case ST_DROP_INDEX:
        return (s->table_name != NULL || s->constraint_name != NULL) && !s->db->internal_auth && present(s->db);
    default:
        return 0;
    }
}

typedef struct index_names {
    db_t *db;
    ds_vec_t gone;
} index_names_t;

static db_status_t index_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    index_names_t *n;
    db_table_t *owner;
    db_unique_t *unique;
    char *name;
    n = (index_names_t *)user;
    if (!b->columns[0].valid[r]) return DB_OK;
    name = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    if (!name) return db_alloc_error(db);
    owner = NULL;
    unique = NULL;
    if (db_index_named(db, name, &owner, &unique) || unique) { db_free(db, name); return DB_OK; }
    if (ds_vec_push(&n->gone, &name) != DS_OK) { db_free(db, name); return db_alloc_error(db); }
    return DB_OK;
}

/* Comments of indexes that went with their table. */
static db_status_t prune_indexes(db_t *db)
{
    index_names_t n;
    db_sql_text_t b;
    db_status_t status;
    size_t i;
    n.db = db;
    ds_vec_init(&n.gone, sizeof(char *), &db->context);
    status = db_sql_run(db, "SELECT object FROM " HIDDEN_COMMENTS " WHERE kind = 'INDEX'", 1, index_row, &n);
    memset(&b, 0, sizeof(b));
    b.db = db;
    for (i = 0; status == DB_OK && i < ds_vec_size(&n.gone); i++) {
        db_sql_put(&b, "DELETE FROM " HIDDEN_COMMENTS " WHERE kind = 'INDEX' AND object = ");
        db_sql_quoted(&b, *(char **)ds_vec_at(&n.gone, i), '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    for (i = 0; i < ds_vec_size(&n.gone); i++) db_free(db, *(char **)ds_vec_at(&n.gone, i));
    ds_vec_destroy(&n.gone);
    db_free(db, b.data);
    return status;
}

/* After the statement changed an object: its comments follow it. */
db_status_t db_comment_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    if (s->follow_storage) {
        status = db_storage_follow(s);
        if (status != DB_OK) return status;
    }
    if (s->follow_layout & 1) {
        status = db_key_layout_follow(s);
        if (status != DB_OK) return status;
    }
    if (s->follow_layout & 2) {
        status = db_write_times_follow(s);
        if (status != DB_OK) return status;
    }
    if (s->follow_layout & 4) {
        status = db_replica_identity_follow(s);
        if (status != DB_OK) return status;
    }
    if (s->follow_ledger) {
        status = db_ledger_follow(s);
        if (status != DB_OK) return status;
    }
    if (db_history_index_need(s)) {
        status = db_history_index_follow(s);
        if (status != DB_OK) return status;
    }
    if (!present(db) || db->internal_auth) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->rare && s->rare->like_comment_count && s->table_name) {
        size_t i;
        status = DB_OK;
        for (i = 0; status == DB_OK && i < s->rare->like_comment_count; i++) {
            b.size = 0;
            db_sql_put(&b, "INSERT INTO " HIDDEN_COMMENTS " SELECT kind, ");
            db_sql_quoted(&b, s->table_name, '\'');
            db_sql_put(&b, ", col, comment FROM " HIDDEN_COMMENTS " WHERE kind = 'OBJECT' AND col <> '' AND object = ");
            db_sql_quoted(&b, s->rare->like_comments[i], '\'');
            db_sql_put(&b, " ON CONFLICT DO NOTHING");
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
        }
        db_free(db, b.data);
        return status;
    }
    switch (s->kind) {
    case ST_DROP:
        if (!s->table_name) return DB_OK;
        db_sql_put(&b, "DELETE FROM " HIDDEN_COMMENTS " WHERE kind = 'OBJECT' AND object = ");
        db_sql_quoted(&b, s->table_name, '\'');
        break;
    case ST_DROP_INDEX:
        if (!s->constraint_name) return DB_OK;
        db_sql_put(&b, "DELETE FROM " HIDDEN_COMMENTS " WHERE kind = 'INDEX' AND object = ");
        db_sql_quoted(&b, s->constraint_name, '\'');
        break;
    case ST_RENAME_TABLE:
        if (!s->table_name || !s->new_name) return DB_OK;
        db_sql_put(&b, "UPDATE " HIDDEN_COMMENTS " SET object = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE kind = 'OBJECT' AND object = ");
        db_sql_quoted(&b, s->table_name, '\'');
        break;
    case ST_RENAME_COLUMN:
        if (!s->table_name || !s->old_column || !s->new_name) return DB_OK;
        db_sql_put(&b, "UPDATE " HIDDEN_COMMENTS " SET col = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE kind = 'OBJECT' AND object = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND col = ");
        db_sql_quoted(&b, s->old_column, '\'');
        break;
    case ST_DROP_COLUMN:
        if (!s->table_name || !s->old_column) return DB_OK;
        db_sql_put(&b, "DELETE FROM " HIDDEN_COMMENTS " WHERE kind = 'OBJECT' AND object = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND col = ");
        db_sql_quoted(&b, s->old_column, '\'');
        break;
    default:
        return DB_OK;
    }
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    if (status == DB_OK && s->kind == ST_DROP) status = prune_indexes(db);
    return status;
}

/* DROP SCHEMA: the schema's own comment (its objects' went with them). */
db_status_t db_comment_forget_schema(db_t *db, const char *schema_key)
{
    db_sql_text_t b;
    db_status_t status;
    if (!present(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN_COMMENTS " WHERE kind = 'OBJECT' AND object = ");
    db_sql_quoted(&b, schema_key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

typedef struct each_comment {
    db_comment_row_t row;
    void *user;
} each_comment_t;

static db_status_t comment_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    each_comment_t *e;
    char *text[4];
    size_t i;
    db_status_t status;
    e = (each_comment_t *)user;
    for (i = 0; i < 4; i++) {
        text[i] = db_copy(db, b->columns[i].texts[r].data, b->columns[i].texts[r].size);
        if (!text[i]) {
            while (i-- > 0) db_free(db, text[i]);
            return db_alloc_error(db);
        }
    }
    status = e->row(db, text[0], text[1], text[2], text[3], e->user);
    for (i = 0; i < 4; i++) db_free(db, text[i]);
    return status;
}

/* Each stored comment: kind, object, column ('' for none) and text. */
db_status_t db_comment_each(db_t *db, db_comment_row_t row, void *user)
{
    each_comment_t e;
    if (!present(db)) return DB_OK;
    e.row = row;
    e.user = user;
    return db_sql_run(db, "SELECT kind, object, col, comment FROM " HIDDEN_COMMENTS " ORDER BY kind, object, col",
                      1, comment_row, &e);
}
