#include "internal.h"
#include <stdio.h>

/* ALTER SEQUENCE s OWNED BY t.c (PostgreSQL's, which pg_dump writes for
 * each serial column): dropping the column, or its table, drops the
 * sequence. The links live in the hidden table ".owned" (sequence, owner,
 * col, kind 'S'), so transactions, the log, snapshots and dumps keep them
 * like any table's rows. Renaming the table or the column carries a link,
 * dropping the sequence ends it, and OWNED BY NONE removes it.
 *
 * The same table names identity columns' sequences (kind 'I'): an
 * identity has no sequence of its own here, but PostgreSQL's SEQUENCE
 * NAME for it, or its default table_column_seq, reaches it through
 * NEXTVAL, CURRVAL and SETVAL (db_identity_sequence). */

#define HIDDEN_OWNED "\".owned\""

static int present(db_t *db)
{
    const char *key;
    key = ".owned";
    return ds_rh_map_contains(&db->catalog, &key);
}

static db_status_t ensure(db_t *db)
{
    if (present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN_OWNED " (sequence VARCHAR(63) NOT NULL PRIMARY KEY, "
                      "owner VARCHAR(63) NOT NULL, col VARCHAR(63) NOT NULL, kind CHAR(1) NOT NULL)", 1, NULL, NULL);
}

static db_table_t *entry(db_t *db, const char *key)
{
    db_table_t **found;
    found = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    return found ? *found : NULL;
}

/* "schema"."name", or "name" for a key of public; pg_temp."name" for
 * one of the session's temporary namespace (pg_temp_<id> is no name a
 * statement takes). */
static void put_key(db_sql_text_t *b, const char *key)
{
    size_t n;
    n = db_schema_length(key);
    if (n > 8 && !strncmp(key, "pg_temp_", 8)) {
        db_sql_put(b, "pg_temp.");
        db_sql_quoted(b, db_bare_name(key), '"');
        return;
    }
    if (n) {
        char schema[64];
        memcpy(schema, key, n < 63 ? n : 63);
        schema[n < 63 ? n : 63] = '\0';
        db_sql_quoted(b, schema, '"');
        db_sql_put(b, ".");
    }
    db_sql_quoted(b, db_bare_name(key), '"');
}

/* ALTER SEQUENCE s OWNED BY t.c | NONE: s->table_name the sequence,
 * s->new_name the table (NULL for NONE) and s->old_column its column. */
db_status_t db_owned(db_stmt_t *s)
{
    db_t *db;
    db_table_t *seq, *t;
    db_sql_text_t b;
    db_status_t status;
    size_t i, n;
    db = s->db;
    seq = entry(db, s->table_name);
    if (!seq || !seq->sequence) return db_fail(db, DB_NOT_FOUND, 0, "unknown sequence");
    status = db_check_owner(db, s->table_name);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->new_name) {
        t = entry(db, s->new_name);
        if (!t || t->view_text || t->sequence || t->name[0] == '.') return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
        for (i = 0; i < ds_vec_size(&t->columns); i++)
            if (!strcmp(((db_column_t *)ds_vec_at(&t->columns, i))->name, s->old_column)) break;
        if (i == ds_vec_size(&t->columns)) return db_fail(db, DB_NOT_FOUND, 0, "unknown column");
        /* As in PostgreSQL, the table is in the sequence's schema. */
        n = db_schema_length(s->table_name);
        if (n != db_schema_length(s->new_name) || strncmp(s->table_name, s->new_name, n))
            return db_fail(db, DB_CONSTRAINT, 0, "a sequence must be in the same schema as the table it is owned by");
        if (t->temporary != seq->temporary)
            return db_fail(db, DB_CONSTRAINT, 0, "a sequence and the table that owns it are both temporary or neither");
        status = ensure(db);
        if (status != DB_OK) return status;
    } else if (!present(db)) return DB_OK;
    db_sql_put(&b, "DELETE FROM " HIDDEN_OWNED " WHERE sequence = ");
    db_sql_quoted(&b, s->table_name, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_OK && s->new_name) {
        db_sql_put(&b, "INSERT INTO " HIDDEN_OWNED " VALUES (");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, s->old_column, '\'');
        db_sql_put(&b, ", 'S')");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

/* An identity given a SEQUENCE NAME: CREATE TABLE's or ADD GENERATED's. */
static int names_identity(const db_stmt_t *s)
{
    return s->sequence_def && s->sequence_def->sequence_name &&
           ((s->kind == ST_CREATE && s->identity_column != DB_NONE) || (s->kind == ST_ADD_CONSTRAINT && s->identity_add));
}

int db_owned_need(db_stmt_t *s)
{
    if (s->db->internal_auth) return 0;
    if (names_identity(s)) return 1;
    switch (s->kind) {
    case ST_DROP: case ST_RENAME_TABLE: case ST_RENAME_COLUMN: case ST_DROP_COLUMN:
        return s->table_name != NULL && present(s->db);
    case ST_TRUNCATE:
        return s->restart_identity && s->table_name != NULL && present(s->db);
    default:
        return 0;
    }
}

typedef struct names {
    db_t *db;
    ds_vec_t keys;
} names_t;

static db_status_t name_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    names_t *n;
    char *key;
    n = (names_t *)user;
    if (!b->columns[0].valid[r]) return DB_OK;
    key = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    if (!key) return db_alloc_error(db);
    if (ds_vec_push(&n->keys, &key) != DS_OK) { db_free(db, key); return db_alloc_error(db); }
    return DB_OK;
}

/* The sequences owned by the table, or by its column: dropped. */
static db_status_t drop_owned(db_stmt_t *s, const char *column)
{
    db_t *db;
    names_t n;
    db_sql_text_t b;
    db_table_t *seq;
    db_status_t status;
    size_t i;
    db = s->db;
    n.db = db;
    ds_vec_init(&n.keys, sizeof(char *), &db->context);
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT sequence FROM " HIDDEN_OWNED " WHERE kind = 'S' AND owner = ");
    db_sql_quoted(&b, s->table_name, '\'');
    if (column) {
        db_sql_put(&b, " AND col = ");
        db_sql_quoted(&b, column, '\'');
    }
    status = db_sql_run_text(db, &b, 1, name_row, &n);
    for (i = 0; status == DB_OK && i < ds_vec_size(&n.keys); i++) {
        const char *key;
        key = *(char **)ds_vec_at(&n.keys, i);
        seq = entry(db, key);
        if (!seq || !seq->sequence) continue;
        db_sql_put(&b, "DROP SEQUENCE ");
        put_key(&b, key);
        /* CASCADE drops other columns' defaults that draw from it. */
        if (s->drop_behavior == DROP_CASCADE) db_sql_put(&b, " CASCADE");
        /* Not internal: its comments, grants and link follow it. */
        status = db_sql_run_text(db, &b, 0, NULL, NULL);
    }
    for (i = 0; i < ds_vec_size(&n.keys); i++) db_free(db, *(char **)ds_vec_at(&n.keys, i));
    ds_vec_destroy(&n.keys);
    db_free(db, b.data);
    return status;
}

/* TRUNCATE ... RESTART IDENTITY: the sequences owned by the table's
 * columns (a SERIAL's) restart too, as PostgreSQL's do, in the
 * transaction. */
static db_status_t restart_owned(db_stmt_t *s)
{
    db_t *db;
    names_t n;
    db_sql_text_t b;
    db_table_t *seq;
    db_status_t status;
    size_t i;
    db = s->db;
    n.db = db;
    ds_vec_init(&n.keys, sizeof(char *), &db->context);
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT sequence FROM " HIDDEN_OWNED " WHERE kind = 'S' AND owner = ");
    db_sql_quoted(&b, s->table_name, '\'');
    status = db_sql_run_text(db, &b, 1, name_row, &n);
    for (i = 0; status == DB_OK && i < ds_vec_size(&n.keys); i++) {
        const char *key;
        key = *(char **)ds_vec_at(&n.keys, i);
        seq = entry(db, key);
        if (!seq || !seq->sequence) continue;
        db_sql_put(&b, "ALTER SEQUENCE ");
        put_key(&b, key);
        db_sql_put(&b, " RESTART");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    for (i = 0; i < ds_vec_size(&n.keys); i++) db_free(db, *(char **)ds_vec_at(&n.keys, i));
    ds_vec_destroy(&n.keys);
    db_free(db, b.data);
    return status;
}

/* After the statement changed a table, a column or a sequence: the links
 * follow, and owned sequences go with their table or column. */
db_status_t db_owned_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = DB_OK;
    if (names_identity(s)) {
        /* The identity's sequence name, kept for NEXTVAL and SETVAL. */
        const char *column;
        db_table_t *t;
        t = entry(db, s->table_name);
        if (!t || !t->identity) return DB_OK;
        column = ((db_column_t *)ds_vec_at(&t->columns, t->identity_column))->name;
        status = ensure(db);
        if (status != DB_OK) return status;
        db_sql_put(&b, "DELETE FROM " HIDDEN_OWNED " WHERE sequence = ");
        db_sql_quoted(&b, s->sequence_def->sequence_name, '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        if (status == DB_OK) {
            db_sql_put(&b, "INSERT INTO " HIDDEN_OWNED " VALUES (");
            db_sql_quoted(&b, s->sequence_def->sequence_name, '\'');
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, t->name, '\'');
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, column, '\'');
            db_sql_put(&b, ", 'I')");
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
        }
        db_free(db, b.data);
        return status;
    }
    switch (s->kind) {
    case ST_TRUNCATE:
        return restart_owned(s);
    case ST_DROP:
        if (s->drop_schema) {
            /* Its objects went with it: the links of keys "schema." ... */
            char bound[72];
            size_t n;
            n = strlen(s->table_name);
            if (!n || n > 64) return DB_OK;
            memcpy(bound, s->table_name, n);
            bound[n - 1] = '/';
            bound[n] = '\0';
            db_sql_put(&b, "DELETE FROM " HIDDEN_OWNED " WHERE (owner >= ");
            db_sql_quoted(&b, s->table_name, '\'');
            db_sql_put(&b, " AND owner < ");
            db_sql_quoted(&b, bound, '\'');
            db_sql_put(&b, ") OR (sequence >= ");
            db_sql_quoted(&b, s->table_name, '\'');
            db_sql_put(&b, " AND sequence < ");
            db_sql_quoted(&b, bound, '\'');
            db_sql_put(&b, ")");
            break;
        }
        status = drop_owned(s, NULL);
        db_sql_put(&b, "DELETE FROM " HIDDEN_OWNED " WHERE owner = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " OR sequence = ");
        db_sql_quoted(&b, s->table_name, '\'');
        break;
    case ST_DROP_COLUMN:
        if (!s->old_column) return DB_OK;
        status = drop_owned(s, s->old_column);
        db_sql_put(&b, "DELETE FROM " HIDDEN_OWNED " WHERE owner = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND col = ");
        db_sql_quoted(&b, s->old_column, '\'');
        break;
    case ST_RENAME_TABLE:
        if (!s->new_name) return DB_OK;
        db_sql_put(&b, "UPDATE " HIDDEN_OWNED " SET owner = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE owner = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        if (status != DB_OK) break;
        db_sql_put(&b, "UPDATE " HIDDEN_OWNED " SET sequence = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE sequence = ");
        db_sql_quoted(&b, s->table_name, '\'');
        break;
    case ST_RENAME_COLUMN:
        if (!s->old_column || !s->new_name) return DB_OK;
        db_sql_put(&b, "UPDATE " HIDDEN_OWNED " SET col = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE owner = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND col = ");
        db_sql_quoted(&b, s->old_column, '\'');
        break;
    default:
        return DB_OK;
    }
    if (status == DB_OK) status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

typedef struct each_owned {
    db_owned_row_t row;
    void *user;
} each_owned_t;

static db_status_t owned_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    each_owned_t *e;
    char *values[3];
    db_table_t *seq, *t;
    db_status_t status;
    size_t i;
    e = (each_owned_t *)user;
    for (i = 0; i < 3; i++) values[i] = NULL;
    status = DB_OK;
    for (i = 0; i < 3 && status == DB_OK; i++) {
        values[i] = db_copy(db, b->columns[i].texts[r].data, b->columns[i].texts[r].size);
        if (!values[i]) status = db_alloc_error(db);
    }
    if (status == DB_OK) {
        seq = entry(db, values[0]);
        t = entry(db, values[1]);
        if (seq && seq->sequence && t && !t->view_text) status = e->row(db, values[0], values[1], values[2], e->user);
    }
    for (i = 0; i < 3; i++) db_free(db, values[i]);
    return status;
}

/* Each link whose sequence and table exist, ordered by sequence. */
db_status_t db_owned_each(db_t *db, db_owned_row_t row, void *user)
{
    each_owned_t e;
    if (!present(db)) return DB_OK;
    e.row = row;
    e.user = user;
    return db_sql_run(db, "SELECT sequence, owner, col FROM " HIDDEN_OWNED " WHERE kind = 'S' ORDER BY sequence", 1,
                      owned_row, &e);
}

typedef struct alias {
    db_t *db;
    db_table_t *table;
} alias_t;

static db_status_t alias_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    alias_t *a;
    db_table_t *t;
    char *owner, *column;
    a = (alias_t *)user;
    owner = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    column = db_copy(db, b->columns[1].texts[r].data, b->columns[1].texts[r].size);
    if (!owner || !column) {
        db_free(db, owner);
        db_free(db, column);
        return db_alloc_error(db);
    }
    t = entry(db, owner);
    if (t && t->identity && !strcmp(((db_column_t *)ds_vec_at(&t->columns, t->identity_column))->name, column))
        a->table = t;
    db_free(db, owner);
    db_free(db, column);
    return DB_OK;
}

db_table_t *db_identity_sequence(db_t *db, const char *key)
{
    alias_t a;
    db_sql_text_t b;
    const void *k;
    void *v;
    db_table_t *t;
    const char *bare, *column;
    size_t cursor, n, schema, length;
    a.db = db;
    a.table = NULL;
    if (present(db)) {
        memset(&b, 0, sizeof(b));
        b.db = db;
        db_sql_put(&b, "SELECT owner, col FROM " HIDDEN_OWNED " WHERE kind = 'I' AND sequence = ");
        db_sql_quoted(&b, key, '\'');
        if (db_sql_run_text(db, &b, 1, alias_row, &a) != DB_OK) db_clear_error(db);
        db_free(db, b.data);
        if (a.table) return a.table;
    }
    /* PostgreSQL's default: table_column_seq, in the table's schema. */
    schema = db_schema_length(key);
    bare = db_bare_name(key);
    length = strlen(bare);
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &k, &v)) {
        t = *(db_table_t **)v;
        if (!t->identity || t->view_text || db_schema_length(t->name) != schema || strncmp(t->name, key, schema))
            continue;
        column = ((db_column_t *)ds_vec_at(&t->columns, t->identity_column))->name;
        n = strlen(db_bare_name(t->name));
        if (length == n + strlen(column) + 5 && !strncmp(bare, db_bare_name(t->name), n) && bare[n] == '_' &&
            !strncmp(bare + n + 1, column, strlen(column)) && !strcmp(bare + n + 1 + strlen(column), "_seq"))
            return t;
    }
    return NULL;
}

typedef struct naming {
    char *out;
    size_t room;
    int found;
} naming_t;

static db_status_t identity_name_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    naming_t *n;
    size_t size;
    (void)db;
    n = (naming_t *)user;
    size = b->columns[0].texts[r].size;
    if (n->found || size >= n->room) return DB_OK;
    memcpy(n->out, b->columns[0].texts[r].data, size);
    n->out[size] = '\0';
    n->found = 1;
    return DB_OK;
}

/* The catalog key of a table's identity sequence, as NEXTVAL and the
 * catalogs name it: its SEQUENCE NAME, or table_column_seq. */
void db_identity_sequence_name(db_t *db, const db_table_t *t, char *out, size_t room)
{
    naming_t n;
    const char *column;
    size_t schema;
    out[0] = '\0';
    if (!t->identity || room < 8) return;
    n.out = out;
    n.room = room;
    n.found = 0;
    if (present(db)) {
        db_sql_text_t b;
        memset(&b, 0, sizeof(b));
        b.db = db;
        db_sql_put(&b, "SELECT sequence FROM " HIDDEN_OWNED " WHERE kind = 'I' AND owner = ");
        db_sql_quoted(&b, t->name, '\'');
        if (db_sql_run_text(db, &b, 1, identity_name_row, &n) != DB_OK) db_clear_error(db);
        db_free(db, b.data);
        if (n.found) return;
    }
    column = ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, t->identity_column))->name;
    schema = db_schema_length(t->name);
    if (schema + strlen(db_bare_name(t->name)) + strlen(column) + 8 > room) return;
    memcpy(out, t->name, schema);
    out[schema] = '\0';
    if (schema) strcat(out, ".");
    strcat(out, db_bare_name(t->name));
    strcat(out, "_");
    strcat(out, column);
    strcat(out, "_seq");
}
