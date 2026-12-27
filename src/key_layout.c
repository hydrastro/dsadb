/* A table's key layout, as a wide-column store reads it (CQL, cql.c):
 * the primary key's first columns form the partition key, the rest are
 * clustering columns, each ascending or descending.
 *
 *   CREATE TABLE readings (sensor INTEGER, day DATE, at TIMESTAMP, value DOUBLE PRECISION,
 *                          PRIMARY KEY (sensor, day, at))
 *     WITH (partition_key = '(sensor, day)', clustering_order = '(at DESC)');
 *
 * Without them the partition key is the primary key's first column and
 * the clustering columns ascend. Any other layout is a row of the hidden
 * table ".key_layout", keyed by the table's catalog key, the way a storage
 * policy is (storage_policy.c): journaled, logged and kept in snapshots,
 * following RENAME and going with DROP. It holds how many columns the
 * partition key has and which clustering columns descend, so renaming a
 * column keeps it; dumps write it back in the table's WITH (...). */
#include "internal.h"

#include <stdio.h>
#include <string.h>

#define HIDDEN_KEY ".key_layout"
#define HIDDEN "\".key_layout\""

static db_table_t *hidden(db_t *db)
{
    const char *key;
    db_table_t **found;
    key = HIDDEN_KEY;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

/* The primary key's columns, in key order: an INTEGER PRIMARY KEY's one,
 * or the PRIMARY KEY constraint's. */
size_t db_primary_columns(const db_table_t *t, size_t *out)
{
    size_t i;
    if (t->primary != DB_NONE) {
        out[0] = t->primary;
        return 1;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        const db_unique_t *u;
        u = *(const db_unique_t *const *)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->primary) {
            memcpy(out, u->columns, u->count * sizeof(*out));
            return u->count;
        }
    }
    return 0;
}

static int text_is(const db_value_t *v, const char *s)
{
    size_t n;
    if (db_base_type(v->type) != DB_TEXT) return 0;
    n = strlen(s);
    return v->u.basic.text.size == n && !memcmp(v->u.basic.text.data, s, n);
}

void db_key_layout(db_t *db, const db_table_t *t, db_key_layout_t *out)
{
    db_table_t *h;
    const db_row_slot_t *slots;
    size_t i, n;
    memset(out, 0, sizeof(*out));
    out->count = db_primary_columns(t, out->columns);
    out->partition = out->count ? 1 : 0;
    h = hidden(db);
    if (!h || !t->name || !out->count) return;
    n = ds_vec_size(&h->rows);
    slots = (const db_row_slot_t *)ds_vec_data(&h->rows);
    /* A hidden table is never evicted (evict.c): its rows are resident. */
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        size_t k;
        row = slots[i].stored;
        if (!row || db_row_is_handle(row) || !text_is(&row[0], t->name)) continue;
        if (row[1].type == DB_INTEGER && row[1].u.basic.integer >= 1)
            out->partition = (size_t)row[1].u.basic.integer < out->count ? (size_t)row[1].u.basic.integer : out->count;
        if (db_base_type(row[2].type) == DB_TEXT)
            for (k = 0; k < row[2].u.basic.text.size && out->partition + k < out->count; k++)
                out->descending[out->partition + k] = row[2].u.basic.text.data[k] == 'd';
        break;
    }
}

/* Whether the table has a layout other than the default. */
int db_key_layout_set(db_t *db, const db_table_t *t)
{
    db_key_layout_t l;
    size_t i;
    db_key_layout(db, t, &l);
    if (l.partition > 1) return 1;
    for (i = 0; i < l.count; i++)
        if (l.descending[i]) return 1;
    return 0;
}

/* One name of a list: unquoted ones folded to lower case, as SQL reads
 * them; into out[64]. The text after it, or NULL. */
static const char *list_name(const char *at, char *out)
{
    size_t n;
    while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') at++;
    n = 0;
    if (*at == '"') {
        for (at++; *at; at++) {
            if (*at == '"') {
                if (at[1] != '"') break;
                at++;
            }
            if (n == 63) return NULL;
            out[n++] = *at;
        }
        if (*at != '"') return NULL;
        at++;
    } else {
        while ((*at >= 'a' && *at <= 'z') || (*at >= 'A' && *at <= 'Z') || (*at >= '0' && *at <= '9') ||
               *at == '_' || (unsigned char)*at >= 128) {
            if (n == 63) return NULL;
            out[n++] = *at >= 'A' && *at <= 'Z' ? (char)(*at + 32) : *at;
            at++;
        }
    }
    out[n] = '\0';
    return n ? at : NULL;
}

static int word_at(const char *at, const char *word)
{
    size_t i;
    for (i = 0; word[i]; i++)
        if ((at[i] >= 'A' && at[i] <= 'Z' ? at[i] + 32 : at[i]) != word[i]) return 0;
    return !((at[i] >= 'a' && at[i] <= 'z') || (at[i] >= 'A' && at[i] <= 'Z') || at[i] == '_');
}

/* Reads "(name [ASC | DESC], ...)" (the parentheses optional) against the
 * primary key's columns from *at on: how many it names. */
static db_status_t read_list(db_t *db, const db_table_t *t, const char *text, const size_t *columns, size_t count,
                             int directions, unsigned char *descending, size_t *named)
{
    const char *at;
    char name[64];
    int open;
    *named = 0;
    at = text;
    while (*at == ' ') at++;
    open = *at == '(';
    if (open) at++;
    for (;;) {
        const db_column_t *c;
        while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') at++;
        if (open && *at == ')' && !*named) break;
        at = list_name(at, name);
        if (!at) return db_fail(db, DB_SYNTAX, 0, "expected a column name in the table's key layout");
        if (*named == count) return db_fail(db, DB_SYNTAX, 0, "the key layout names more columns than the primary key has");
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[*named]);
        if (strcmp(c->name, name))
            return db_fail(db, DB_SYNTAX, 0, "the key layout names the primary key's columns in their order");
        while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') at++;
        if (directions && word_at(at, "desc")) {
            descending[*named] = 1;
            at += 4;
        } else if (directions && word_at(at, "asc")) at += 3;
        (*named)++;
        while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') at++;
        if (*at != ',') break;
        at++;
    }
    if (open && *at++ != ')') return db_fail(db, DB_SYNTAX, 0, "expected ) in the table's key layout");
    while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') at++;
    if (*at) return db_fail(db, DB_SYNTAX, 0, "unexpected text after the table's key layout");
    return DB_OK;
}

static db_status_t ensure(db_t *db)
{
    if (hidden(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN " (object VARCHAR(127) PRIMARY KEY, partition_columns INTEGER NOT "
                      "NULL, descending VARCHAR(64) NOT NULL)", 1, NULL, NULL);
}

/* The layout's row for `key`: gone, then the new one unless default. */
static db_status_t store(db_t *db, const char *key, size_t partition, const unsigned char *descending, size_t count)
{
    db_sql_text_t b;
    db_status_t status;
    size_t i;
    int plain;
    plain = partition <= 1;
    for (i = 0; i < count; i++)
        if (descending[i]) plain = 0;
    if (!hidden(db) && plain) return DB_OK;
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_OK && !plain) {
        char flags[DB_MAX_COLUMNS + 1], number[24];
        for (i = partition; i < count; i++) flags[i - partition] = descending[i] ? 'd' : 'a';
        flags[count > partition ? count - partition : 0] = '\0';
        b.size = 0;
        db_sql_put(&b, "INSERT INTO " HIDDEN " VALUES (");
        db_sql_quoted(&b, key, '\'');
        sprintf(number, ", %lu, ", (unsigned long)partition);
        db_sql_put(&b, number);
        db_sql_quoted(&b, flags, '\'');
        db_sql_put(&b, ")");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

int db_key_layout_need(db_stmt_t *s)
{
    if (s->db->internal_auth) return 0;
    switch (s->kind) {
    case ST_CREATE:
        if (!s->table_name || (s->if_not_exists && ds_rh_map_contains(&s->db->catalog, &s->table_name))) return 0;
        return s->partition_key_text || s->clustering_order_text || hidden(s->db) != NULL;
    case ST_DROP: case ST_RENAME_TABLE:
        return s->table_name && hidden(s->db);
    default:
        return 0;
    }
}

/* The layout WITH (partition_key = ..., clustering_order = ...) gives
 * the table of catalog key `key`, which has its primary key: a new table,
 * or a materialized view's (matview.c). */
db_status_t db_key_layout_apply(db_t *db, const char *key, const char *partition_text, const char *clustering_text)
{
    db_table_t **found;
    size_t columns[DB_MAX_COLUMNS], count, partition, named;
    unsigned char descending[DB_MAX_COLUMNS];
    db_status_t status;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || (*found)->view_text) return DB_OK;
    count = db_primary_columns(*found, columns);
    memset(descending, 0, sizeof(descending));
    partition = 1;
    if ((partition_text || clustering_text) && !count)
        return db_fail_state(db, "42P16", DB_SYNTAX, 0, "a key layout needs a primary key");
    if (partition_text) {
        status = read_list(db, *found, partition_text, columns, count, 0, descending, &partition);
        if (status == DB_OK && !partition) status = db_fail(db, DB_SYNTAX, 0, "a partition key has a column");
        if (status != DB_OK) return status;
    }
    if (clustering_text) {
        status = read_list(db, *found, clustering_text, columns + partition, count - partition, 1,
                           descending + partition, &named);
        if (status != DB_OK) return status;
    }
    return store(db, key, partition, descending, count);
}

/* After CREATE, DROP or RENAME of a table: its layout row follows. */
db_status_t db_key_layout_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    if (s->kind == ST_CREATE) return db_key_layout_apply(db, s->table_name, s->partition_key_text,
                                                         s->clustering_order_text);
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

static void put_list_name(db_sql_text_t *b, const char *name)
{
    const char *at;
    int plain;
    plain = name[0] && !(name[0] >= '0' && name[0] <= '9');
    for (at = name; *at; at++)
        if (!((*at >= 'a' && *at <= 'z') || (*at >= '0' && *at <= '9') || *at == '_')) plain = 0;
    if (plain) {
        db_sql_put(b, name);
        return;
    }
    db_sql_put(b, "\"");
    for (at = name; *at; at++) db_sql_add(b, *at == '"' ? "\"\"" : at, *at == '"' ? 2 : 1);
    db_sql_put(b, "\"");
}

/* ", partition_key = '(...)', clustering_order = '(...)'" for a table whose
 * layout is not the default; nothing otherwise. */
db_status_t db_key_layout_ddl(db_t *db, const db_table_t *t, db_sql_text_t *b)
{
    db_key_layout_t l;
    db_sql_text_t list;
    size_t i;
    if (!db_key_layout_set(db, t)) return DB_OK;
    db_key_layout(db, t, &l);
    memset(&list, 0, sizeof(list));
    list.db = db;
    db_sql_put(&list, "(");
    for (i = 0; i < l.partition; i++) {
        if (i) db_sql_put(&list, ", ");
        put_list_name(&list, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, l.columns[i]))->name);
    }
    db_sql_put(&list, ")");
    db_sql_put(b, ", partition_key = ");
    db_sql_quoted(b, list.data ? list.data : "", '\'');
    if (l.partition < l.count) {
        list.size = 0;
        db_sql_put(&list, "(");
        for (i = l.partition; i < l.count; i++) {
            if (i > l.partition) db_sql_put(&list, ", ");
            put_list_name(&list, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, l.columns[i]))->name);
            db_sql_put(&list, l.descending[i] ? " DESC" : " ASC");
        }
        db_sql_put(&list, ")");
        db_sql_put(b, ", clustering_order = ");
        db_sql_quoted(b, list.data, '\'');
    }
    db_free(db, list.data);
    return b->failed ? db_alloc_error(db) : DB_OK;
}
