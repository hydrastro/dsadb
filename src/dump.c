/* The database as SQL that makes it again (db_dump, dsadb --dump), in
 * the order a fresh database accepts it:
 *
 *   roles and their memberships, schemas, collations, foreign-data
 *   wrappers, servers and user mappings;
 *   domains, enumerated types, sequences, tables (without their foreign
 *   keys and indexes), partitions, routines, modules, views and
 *   materialized views, each after what its definition names, and
 *   named property graphs after all backing tables;
 *   expression and partial indexes after all definitions;
 *   the tables' rows, as INSERT statements;
 *   indexes, foreign keys, materialized views refreshed, the sequences'
 *   and identity columns' next values, triggers, assertions, row-level
 *   security and its policies, privileges and comments.
 *
 * Definitions come from the catalog as the engine keeps them; an object
 * comes after every object whose name its definition mentions (a name in
 * a definition that is another object's counts even when it means
 * something else, which only orders more). Temporary tables, the hidden
 * tables and a system-versioned table's history are left out. */
#include "internal.h"
#include "graph_catalog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OBJ_DOMAIN, OBJ_TYPE, OBJ_SEQUENCE, OBJ_TABLE, OBJ_PARTITION, OBJ_ROUTINE, OBJ_MODULE, OBJ_VIEW, OBJ_MATVIEW
};

typedef struct object {
    db_table_t *t;
    const char *key;               /* The catalog key. */
    char name[72];                 /* The bare name, an overload's "#n" left out. */
    int kind;
    char *text;                    /* The definition its references are read from (owned). */
    char **tokens;                 /* The names its definition mentions, sorted (owned). */
    size_t token_count;
    size_t pending;                /* Objects it waits for. */
    int done;
} object_t;

typedef struct dump {
    db_t *db;
    db_dump_writer_t write;
    void *user;
    db_sql_text_t b;
    db_status_t status;
    object_t *objects;
    size_t count;
    size_t *order;                 /* The objects, in the order they are made. */
} dump_t;

/* ---- output ------------------------------------------------------------ */

static void flush(dump_t *d)
{
    if (d->status == DB_OK && d->b.failed) d->status = db_alloc_error(d->db);
    if (d->status == DB_OK && d->b.size) {
        int saved_auth;
        /* Private scans can flush a chunk. A caller-supplied sink never
         * inherits the dump's internal authorization context. */
        saved_auth = d->db->internal_auth;
        d->db->internal_auth = 0;
        d->status = d->write(d->user, d->b.data, d->b.size);
        d->db->internal_auth = saved_auth;
    }
    d->b.size = 0;
    if (d->b.data) d->b.data[0] = '\0';
}

static void put(dump_t *d, const char *text)
{
    db_sql_put(&d->b, text);
}

static void put_name(dump_t *d, const char *name)
{
    db_sql_quoted(&d->b, name, '"');
}

/* A catalog key: "schema"."name", or "name" in the default schema. */
static void put_key(dump_t *d, const char *key)
{
    size_t n;
    char schema[72];
    n = db_schema_length(key);
    if (n && n < sizeof(schema)) {
        memcpy(schema, key, n);
        schema[n] = '\0';
        put_name(d, schema);
        put(d, ".");
        put_name(d, db_bare_name(key));
    } else put_name(d, key);
}

/* A trigger's key as its name: without the @table that a name another
 * object has takes (sql.c). */
static void put_trigger_key(dump_t *d, const char *key)
{
    char name[80];
    size_t n;
    n = db_schema_length(key);
    n = n ? n + 1 + db_trigger_name_length(key) : db_trigger_name_length(key);
    if (n >= sizeof(name)) n = sizeof(name) - 1;
    memcpy(name, key, n);
    name[n] = '\0';
    put_key(d, name);
}

/* A routine's key without its overload's "#n". */
static void routine_key(const char *key, char *out, size_t size)
{
    size_t n;
    n = strlen(key);
    while (n > 0 && key[n - 1] >= '0' && key[n - 1] <= '9') n--;
    if (n > 1 && key[n - 1] == '#') n--;
    else n = strlen(key);
    if (n >= size) n = size - 1;
    memcpy(out, key, n);
    out[n] = '\0';
}

static void put_text_literal(dump_t *d, const char *text, size_t size)
{
    db_sql_text_literal(&d->b, text, size);
}

/* A materialized view's WITH (primary_key = ..., its key layout's, and a
 * CQL view's cql_view = ...), when its table has a key (matview.c). */
static void view_parameters(dump_t *d, const char *key, const db_table_t *t)
{
    db_sql_text_t list;
    db_text_t base, where_clause;
    size_t columns[DB_MAX_COLUMNS], n, i;
    n = t ? db_primary_columns(t, columns) : 0;
    if (!n) return;
    memset(&list, 0, sizeof(list));
    list.db = d->db;
    db_sql_put(&list, "(");
    for (i = 0; i < n; i++) {
        if (i) db_sql_put(&list, ", ");
        db_sql_quoted(&list, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[i]))->name, '"');
    }
    db_sql_put(&list, ")");
    put(d, " WITH (primary_key = ");
    put_text_literal(d, list.data ? list.data : "", list.size);
    db_free(d->db, list.data);
    if (list.failed && d->status == DB_OK) d->status = db_alloc_error(d->db);
    if (d->status == DB_OK) d->status = db_key_layout_ddl(d->db, t, &d->b);
    if (db_cql_view_of(d->db, key, &base, &where_clause)) {
        put(d, ", cql_view = ");
        put_text_literal(d, where_clause.data, where_clause.size);
    }
    put(d, ")");
}

/* ---- rows of hidden tables -------------------------------------------- */

typedef struct rows {
    size_t count, width, capacity;
    char **cells;                  /* count * width, NULL for NULL (owned). */
} rows_t;

/* A bigger copy of an array of pointers: count kept, room for capacity. */
static char **grow(db_t *db, char **old, size_t count, size_t capacity)
{
    char **grown;
    grown = (char **)db_calloc(db, capacity, sizeof(char *));
    if (!grown) return NULL;
    if (count) memcpy(grown, old, count * sizeof(char *));
    db_free(db, old);
    return grown;
}

static db_status_t collect_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    rows_t *rows;
    char **grown;
    size_t k;
    rows = (rows_t *)user;
    rows->width = b->column_count;
    if (rows->count == rows->capacity) {
        grown = grow(db, rows->cells, rows->count * rows->width, (rows->capacity ? 2 * rows->capacity : 8) *
                     (rows->width ? rows->width : 1));
        if (!grown) return db_alloc_error(db);
        rows->cells = grown;
        rows->capacity = rows->capacity ? 2 * rows->capacity : 8;
    }
    for (k = 0; k < rows->width; k++) {
        char **cell;
        cell = &rows->cells[rows->count * rows->width + k];
        *cell = NULL;
        if (!b->columns[k].valid[r]) continue;
        if (b->columns[k].type == DB_BOOLEAN || b->columns[k].type == DB_INTEGER) {
            char number[32];
            sprintf(number, "%ld", b->columns[k].integers[r]);
            *cell = db_copy(db, number, strlen(number));
        } else *cell = db_copy(db, b->columns[k].texts[r].data, b->columns[k].texts[r].size);
        if (!*cell) {
            for (; k > 0; k--) db_free(db, rows->cells[rows->count * rows->width + k - 1]);
            return db_alloc_error(db);
        }
    }
    rows->count++;
    return DB_OK;
}

static void rows_free(db_t *db, rows_t *rows)
{
    size_t i;
    for (i = 0; i < rows->count * rows->width; i++) db_free(db, rows->cells[i]);
    db_free(db, rows->cells);
    memset(rows, 0, sizeof(*rows));
}

static int hidden_present(db_t *db, const char *name)
{
    return ds_rh_map_contains(&db->catalog, &name);
}

/* The rows of a query of hidden tables, when the first one exists. */
static db_status_t select_rows(dump_t *d, const char *table, const char *sql, rows_t *rows)
{
    memset(rows, 0, sizeof(*rows));
    if (d->status != DB_OK || !hidden_present(d->db, table)) return d->status;
    d->status = db_sql_run(d->db, sql, 1, collect_row, rows);
    return d->status;
}

#define CELL(rows, i, k) ((rows).cells[(i) * (rows).width + (k)])

/* ---- references -------------------------------------------------------- */

static int compare_strings(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* The names a definition mentions: words lower-cased, quoted names as
 * they are; string literals and comments skipped. */
static db_status_t read_tokens(db_t *db, object_t *o)
{
    const char *p;
    char word[72], **list, **grown;
    size_t n, capacity, count, i, kept;
    list = NULL;
    count = capacity = 0;
    p = o->text ? o->text : "";
    while (*p) {
        n = 0;
        if (*p == '\'') {
            for (p++; *p && !(*p == '\'' && p[1] != '\''); p += *p == '\'' ? 2 : 1) {}
            if (*p) p++;
            continue;
        }
        if (*p == '-' && p[1] == '-') {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (*p == '/' && p[1] == '*') {
            const char *end;
            end = strstr(p + 2, "*/");
            p = end ? end + 2 : p + strlen(p);
            continue;
        }
        if (*p == '"' || *p == '`') {
            char quote;
            quote = *p++;
            while (*p && !(*p == quote && p[1] != quote)) {
                if (*p == quote) p++;
                if (n < sizeof(word) - 1) word[n++] = *p;
                p++;
            }
            if (*p) p++;
        } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || (unsigned char)*p >= 0x80) {
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '$' ||
                   (*p >= '0' && *p <= '9') || (unsigned char)*p >= 0x80) {
                if (n < sizeof(word) - 1) word[n++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 'a' - 'A' : *p);
                p++;
            }
        } else {
            p++;
            continue;
        }
        if (!n) continue;
        word[n] = '\0';
        if (count == capacity) {
            grown = grow(db, list, count, capacity ? 2 * capacity : 16);
            if (!grown) goto failed;
            list = grown;
            capacity = capacity ? 2 * capacity : 16;
        }
        list[count] = db_copy(db, word, n);
        if (!list[count]) goto failed;
        count++;
    }
    if (count > 1) qsort(list, count, sizeof(char *), compare_strings);
    for (i = kept = 0; i < count; i++) {
        if (kept && !strcmp(list[kept - 1], list[i])) db_free(db, list[i]);
        else list[kept++] = list[i];
    }
    o->tokens = list;
    o->token_count = kept;
    return DB_OK;
failed:
    for (i = 0; i < count; i++) db_free(db, list[i]);
    db_free(db, list);
    return db_alloc_error(db);
}

static int mentions(const object_t *o, const char *name)
{
    return o->token_count && bsearch(&name, o->tokens, o->token_count, sizeof(char *), compare_strings) != NULL;
}

/* ---- the objects ------------------------------------------------------- */

static int compare_objects(const void *a, const void *b)
{
    const object_t *x, *y;
    x = (const object_t *)a;
    y = (const object_t *)b;
    if (x->kind != y->kind) return x->kind - y->kind;
    return strcmp(x->key, y->key);
}

static int dumped_table(db_t *db, const db_table_t *t)
{
    return !t->view_text && !t->sequence && !t->info && !t->temporary && t->name[0] != '.' &&
           !db_history_name(t->name) && strncmp(t->name, "MODULE.", 7) && !db_is_matview(db, t->name);
}

static db_status_t add_object(dump_t *d, db_table_t *t, int kind, object_t *list, size_t *n)
{
    object_t *o;
    db_sql_text_t text;
    o = &list[(*n)++];
    memset(o, 0, sizeof(*o));
    o->t = t;
    o->key = t->name;
    o->kind = kind;
    routine_key(db_bare_name(t->name), o->name, sizeof(o->name));
    if (kind != OBJ_ROUTINE && kind != OBJ_MODULE) {
        strncpy(o->name, db_bare_name(t->name), sizeof(o->name) - 1);
        o->name[sizeof(o->name) - 1] = '\0';
    }
    memset(&text, 0, sizeof(text));
    text.db = d->db;
    if (kind == OBJ_TABLE) d->status = db_table_ddl_parts(d->db, t->name, t, &text, DB_DDL_TABLE);
    else if (kind == OBJ_MATVIEW) {
        rows_t rows;
        db_sql_text_t q;
        memset(&q, 0, sizeof(q));
        q.db = d->db;
        db_sql_put(&q, "SELECT query FROM \".matviews\" WHERE name = ");
        db_sql_quoted(&q, t->name, '\'');
        if (!q.failed) select_rows(d, ".matviews", q.data, &rows);
        else d->status = db_alloc_error(d->db);
        db_free(d->db, q.data);
        if (d->status == DB_OK && rows.count && CELL(rows, 0, 0)) db_sql_put(&text, CELL(rows, 0, 0));
        rows_free(d->db, &rows);
    } else if (t->view_text) db_sql_put(&text, t->view_text);
    if (d->status == DB_OK && text.failed) d->status = db_alloc_error(d->db);
    o->text = text.data;
    if (d->status == DB_OK) d->status = read_tokens(d->db, o);
    return d->status;
}

static db_status_t collect(dump_t *d)
{
    size_t cursor, n, capacity, i, j;
    const void *key;
    void *value;
    db_table_t *t;
    char module[64];
    int kind;
    capacity = ds_rh_map_size(&d->db->catalog);
    d->objects = (object_t *)db_calloc(d->db, capacity ? capacity : 1, sizeof(object_t));
    if (!d->objects) return d->status = db_alloc_error(d->db);
    n = 0;
    cursor = 0;
    while (d->status == DB_OK && ds_rh_map_next(&d->db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (t->name[0] == '.' || t->info || t->temporary || db_is_schema(t) || db_is_trigger(t) ||
            db_is_assertion(t) || !strncmp(t->name, "MODULE.", 7))
            continue;
        if (t->sequence) kind = OBJ_SEQUENCE;
        else if (db_is_domain(t))
            kind = strstr(t->view_text, " ENUM (") || db_is_composite(t) ? OBJ_TYPE : OBJ_DOMAIN;
        else if (db_is_function(t)) {
            if (db_routine_module(t, module)) continue;
            kind = OBJ_ROUTINE;
        } else if (db_is_module(t)) kind = OBJ_MODULE;
        else if (t->view_text) kind = db_partitions_present(d->db) && db_is_partition(d->db, t->name) ?
                                      OBJ_PARTITION : OBJ_VIEW;
        else if (db_is_matview(d->db, t->name)) kind = OBJ_MATVIEW;
        else if (dumped_table(d->db, t)) kind = OBJ_TABLE;
        else continue;
        add_object(d, t, kind, d->objects, &n);
    }
    d->count = n;
    if (d->status != DB_OK) return d->status;
    qsort(d->objects, n, sizeof(object_t), compare_objects);
    /* Each object waits for those its definition names; the rest go in
     * kind and name order. */
    d->order = (size_t *)db_calloc(d->db, n ? n : 1, sizeof(size_t));
    if (!d->order) return d->status = db_alloc_error(d->db);
    for (i = 0; i < n; i++)
        for (j = 0; j < n; j++)
            if (i != j && mentions(&d->objects[i], d->objects[j].name)) d->objects[i].pending++;
    for (i = 0; i < n; i++) {
        size_t pick;
        pick = n;
        for (j = 0; j < n && pick == n; j++)
            if (!d->objects[j].done && !d->objects[j].pending) pick = j;
        /* A cycle: the first left goes, and the load reports it. */
        for (j = 0; j < n && pick == n; j++)
            if (!d->objects[j].done) pick = j;
        d->objects[pick].done = 1;
        d->order[i] = pick;
        for (j = 0; j < n; j++)
            if (!d->objects[j].done && d->objects[j].pending && mentions(&d->objects[j], d->objects[pick].name))
                d->objects[j].pending--;
    }
    return DB_OK;
}

static void release(dump_t *d)
{
    size_t i, k;
    for (i = 0; i < d->count; i++) {
        db_free(d->db, d->objects[i].text);
        for (k = 0; k < d->objects[i].token_count; k++) db_free(d->db, d->objects[i].tokens[k]);
        db_free(d->db, d->objects[i].tokens);
    }
    db_free(d->db, d->objects);
    db_free(d->db, d->order);
    db_free(d->db, d->b.data);
}

/* ---- roles, schemas, collations, foreign data ------------------------- */

static void roles(dump_t *d)
{
    rows_t rows;
    size_t i;
    select_rows(d, ".roles", "SELECT name FROM \".roles\" ORDER BY name", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        put(d, "CREATE ROLE ");
        put_name(d, CELL(rows, i, 0));
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
    select_rows(d, ".members", "SELECT role, grantee, admin FROM \".members\" WHERE grantor <> '_SYSTEM' "
                "ORDER BY role, grantee", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        put(d, "GRANT ");
        put_name(d, CELL(rows, i, 0));
        put(d, " TO ");
        put_name(d, CELL(rows, i, 1));
        put(d, CELL(rows, i, 2) && strcmp(CELL(rows, i, 2), "0") ? " WITH ADMIN OPTION;\n" : ";\n");
    }
    rows_free(d->db, &rows);
    /* Logins: the password's verifier, never the password, as
     * PostgreSQL's pg_dumpall writes it. */
    select_rows(d, ".logins", "SELECT role, CASE WHEN can_login THEN 1 ELSE 0 END, verifier, valid_until "
                "FROM \".logins\" ORDER BY role", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        put(d, "ALTER ROLE ");
        put_name(d, CELL(rows, i, 0));
        put(d, CELL(rows, i, 1) && strcmp(CELL(rows, i, 1), "0") ? " WITH LOGIN" : " WITH NOLOGIN");
        if (CELL(rows, i, 2)) {
            put(d, " PASSWORD ");
            put_text_literal(d, CELL(rows, i, 2), strlen(CELL(rows, i, 2)));
        }
        if (CELL(rows, i, 3)) {
            put(d, " VALID UNTIL ");
            put_text_literal(d, CELL(rows, i, 3), strlen(CELL(rows, i, 3)));
        }
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

static int compare_keys(const void *a, const void *b)
{
    return strcmp((*(db_table_t *const *)a)->name, (*(db_table_t *const *)b)->name);
}

static void schemas(dump_t *d)
{
    size_t cursor, n, i;
    const void *key;
    void *value;
    db_table_t *t, **list;
    n = 0;
    cursor = 0;
    while (ds_rh_map_next(&d->db->catalog, &cursor, &key, &value))
        if (db_is_schema(*(db_table_t **)value)) n++;
    if (!n) return;
    list = (db_table_t **)db_calloc(d->db, n, sizeof(*list));
    if (!list) { d->status = db_alloc_error(d->db); return; }
    n = 0;
    cursor = 0;
    while (ds_rh_map_next(&d->db->catalog, &cursor, &key, &value))
        if (db_is_schema(*(db_table_t **)value)) list[n++] = *(db_table_t **)value;
    qsort(list, n, sizeof(*list), compare_keys);
    for (i = 0; i < n; i++) {
        char name[72];
        size_t length;
        const char *owner;
        t = list[i];
        length = strlen(t->name);
        if (length && t->name[length - 1] == '.') length--;
        if (length >= sizeof(name)) length = sizeof(name) - 1;
        memcpy(name, t->name, length);
        name[length] = '\0';
        put(d, "CREATE SCHEMA ");
        put_name(d, name);
        owner = t->view_text + 7;
        if (*owner && !db_is_owner_user(owner)) {
            put(d, " AUTHORIZATION ");
            put_name(d, owner);
        }
        put(d, ";\n");
    }
    db_free(d->db, list);
    flush(d);
}

static void collations(dump_t *d)
{
    rows_t rows;
    size_t i;
    select_rows(d, ".collations", "SELECT name, collation FROM \".collations\" ORDER BY name", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        put(d, "CREATE COLLATION ");
        put_key(d, CELL(rows, i, 0));
        put(d, " FROM ");
        put_name(d, db_collation_name(atoi(CELL(rows, i, 1) ? CELL(rows, i, 1) : "0")));
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

static void foreign_data(dump_t *d)
{
    rows_t rows;
    size_t i;
    const char *kind, *name, *parent, *options, *written;
    select_rows(d, ".foreign", "SELECT kind, name, parent, options, written FROM \".foreign\" WHERE kind <> 'TABLE' "
                "ORDER BY CASE kind WHEN 'WRAPPER' THEN 0 WHEN 'SERVER' THEN 1 ELSE 2 END, name", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        kind = CELL(rows, i, 0);
        name = CELL(rows, i, 1);
        parent = CELL(rows, i, 2);
        options = CELL(rows, i, 3);
        written = CELL(rows, i, 4);
        if (!strcmp(kind, "WRAPPER")) {
            put(d, "CREATE FOREIGN DATA WRAPPER ");
            put_name(d, name);
            if (options) {
                put(d, " HANDLER ");
                put_name(d, options);
            }
        } else if (!strcmp(kind, "SERVER")) {
            put(d, "CREATE SERVER ");
            put_name(d, name);
            put(d, " FOREIGN DATA WRAPPER ");
            put_name(d, parent ? parent : "");
        } else {
            const char *at;
            char user[72];
            size_t n;
            at = strrchr(name, '@');
            n = at ? (size_t)(at - name) : strlen(name);
            if (n >= sizeof(user)) n = sizeof(user) - 1;
            memcpy(user, name, n);
            user[n] = '\0';
            put(d, "CREATE USER MAPPING FOR ");
            if (!strcmp(user, "PUBLIC")) put(d, "PUBLIC");
            else put_name(d, user);
            put(d, " SERVER ");
            put_name(d, parent ? parent : "");
        }
        if (written) {
            put(d, " OPTIONS (");
            put(d, written);
            put(d, ")");
        }
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

/* ---- definitions -------------------------------------------------------- */

static void sequence_clause(dump_t *d, const db_sequence_t *q)
{
    char number[96];
    put(d, q->type == DB_BIGINT ? " AS BIGINT" : q->smallint ? " AS SMALLINT" : " AS INTEGER");
    put(d, " START WITH ");
    number[db_format_number(&q->start, number)] = '\0';
    put(d, number);
    put(d, " INCREMENT BY ");
    number[db_format_number(&q->increment, number)] = '\0';
    put(d, number);
    put(d, " MINVALUE ");
    number[db_format_number(&q->minimum, number)] = '\0';
    put(d, number);
    put(d, " MAXVALUE ");
    number[db_format_number(&q->maximum, number)] = '\0';
    put(d, number);
    put(d, q->cycle ? " CYCLE" : " NO CYCLE");
}

static void definition(dump_t *d, const object_t *o)
{
    db_table_t *t;
    char key[80];
    int incremental;
    t = o->t;
    switch (o->kind) {
    case OBJ_DOMAIN:
        put(d, "CREATE DOMAIN ");
        put_key(d, o->key);
        put(d, " AS ");
        put(d, t->view_text + 7);
        break;
    case OBJ_TYPE:
        put(d, "CREATE TYPE ");
        put_key(d, o->key);
        if (db_is_composite(t)) {
            /* A composite type: its fields as written. */
            put(d, " AS (");
            put(d, t->view_text + 15);
            break;
        }
        put(d, " AS");
        put(d, strstr(t->view_text, " ENUM ("));
        break;
    case OBJ_SEQUENCE:
        put(d, "CREATE SEQUENCE ");
        put_key(d, o->key);
        sequence_clause(d, t->sequence);
        break;
    case OBJ_TABLE:
        put(d, o->text ? o->text : "");
        break;
    case OBJ_PARTITION: {
        int found;
        found = 0;
        d->status = db_partition_show(d->db, o->key, &d->b, &found);
        break;
    }
    case OBJ_ROUTINE:
        routine_key(o->key, key, sizeof(key));
        put(d, db_is_procedure(t) ? "CREATE PROCEDURE " : "CREATE FUNCTION ");
        put_key(d, key);
        put(d, t->view_text + (db_is_procedure(t) ? 10 : 9));
        break;
    case OBJ_MODULE:
        put(d, "CREATE MODULE ");
        put_key(d, o->key);
        put(d, " ");
        put(d, t->view_text + 7);
        break;
    case OBJ_VIEW:
        put(d, "CREATE VIEW ");
        put_key(d, o->key);
        put(d, " AS ");
        put(d, t->view_text);
        break;
    default:
        /* An incremental view is kept from the REFRESH at the end, not
         * while the rows go in. */
        incremental = db_is_incremental(d->db, o->key);
        put(d, incremental ? "CREATE INCREMENTAL MATERIALIZED VIEW " : "CREATE MATERIALIZED VIEW ");
        put_key(d, o->key);
        view_parameters(d, o->key, t);
        put(d, " AS ");
        put(d, o->text ? o->text : "");
        if (incremental) put(d, " WITH NO DATA");
        break;
    }
    put(d, ";\n");
    flush(d);
}

/* ---- rows ------------------------------------------------------------- */

static void put_scalar(dump_t *d, db_type_t type, int valid, long integer, const db_text_t *text)
{
    char number[32];
    if (!valid) { put(d, "NULL"); return; }
    switch (type) {
    case DB_INTEGER:
        sprintf(number, "%ld", integer);
        put(d, number);
        return;
    case DB_BOOLEAN:
        put(d, integer ? "TRUE" : "FALSE");
        return;
    case DB_BIGINT: case DB_DECIMAL: case DB_DOUBLE:
        db_sql_add(&d->b, text->data, text->size);
        return;
    case DB_BINARY: {
        static const char digits[] = "0123456789ABCDEF";
        char pair[2];
        size_t i;
        put(d, "X'");
        for (i = 0; i < text->size; i++) {
            pair[0] = digits[(unsigned char)text->data[i] >> 4];
            pair[1] = digits[(unsigned char)text->data[i] & 15];
            db_sql_add(&d->b, pair, 2);
        }
        put(d, "'");
        return;
    }
    case DB_JSONB: {
        /* A document as CAST('its text' AS JSONB). */
        char *json;
        size_t n;
        n = db_jsonb_view_text(text, NULL, 0);
        json = (char *)db_alloc(d->db, n + 1);
        if (!json) {
            if (d->status == DB_OK) d->status = db_alloc_error(d->db);
            return;
        }
        (void)db_jsonb_view_text(text, json, n);
        put(d, "CAST(");
        put_text_literal(d, json, n);
        put(d, " AS JSONB)");
        db_free(d->db, json);
        return;
    }
    case DB_DATE: put(d, "DATE "); break;
    case DB_TIME: put(d, "TIME "); break;
    case DB_TIME_TZ: put(d, "TIME WITH TIME ZONE "); break;
    case DB_TIMESTAMP: put(d, "TIMESTAMP "); break;
    case DB_TIMESTAMP_TZ: put(d, "TIMESTAMP WITH TIME ZONE "); break;
    case DB_INTERVAL:
        /* PostgreSQL's, whatever interval_model the restore reads under. */
        put(d, "CAST(");
        put_text_literal(d, text->data, text->size);
        put(d, " AS pg_catalog.interval)");
        return;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: {
        /* [-]Y-M, or [-][D ]HH:MM:SS[.f]: the day always given. */
        const char *at;
        size_t size;
        at = text->data;
        size = text->size;
        put(d, "INTERVAL '");
        if (type == DB_INTERVAL_DT && !memchr(at, ' ', size)) {
            if (size && *at == '-') {
                put(d, "-");
                at++;
                size--;
            }
            put(d, "0 ");
        }
        db_sql_add(&d->b, at, size);
        put(d, type == DB_INTERVAL_YM ? "' YEAR TO MONTH" : "' DAY TO SECOND");
        return;
    }
    default: break;
    }
    put_text_literal(d, text->data, text->size);
}

static void put_cell(dump_t *d, const db_vector_t *v, size_t r, const db_column_t *c)
{
    db_type_t element;
    if (!v->valid[r]) {
        put(d, "NULL");
        return;
    }
    if (db_is_collection(v->type)) {
        size_t offset;
        int valid, first;
        long integer;
        db_text_t text;
        char buffer[DB_ELEMENT_BUFFER];
        element = db_is_multiset(v->type) ? (db_type_t)(v->type - DB_MULTISET) : (db_type_t)(v->type - DB_ARRAY);
        put(d, "CAST(");
        put(d, db_is_multiset(v->type) ? "MULTISET[" : "ARRAY[");
        offset = 0;
        first = 1;
        while (db_collection_next(&v->texts[r], element, &offset, &valid, &integer, &text, buffer)) {
            if (!first) put(d, ", ");
            first = 0;
            put_scalar(d, element, valid, integer, &text);
        }
        put(d, "] AS ");
        db_sql_column_type(&d->b, c);
        put(d, ")");
        return;
    }
    if (v->type == DB_RECORD) {
        /* A composite value as its text, which the column reads back. */
        char *text;
        size_t n;
        n = db_record_pg_text(&v->texts[r], NULL, 0);
        text = (char *)db_alloc(d->db, n + 1);
        if (!text) {
            if (d->status == DB_OK) d->status = db_alloc_error(d->db);
            return;
        }
        (void)db_record_pg_text(&v->texts[r], text, n);
        put_text_literal(d, text, n);
        db_free(d->db, text);
        return;
    }
    put_scalar(d, v->type, 1, v->integers ? v->integers[r] : 0, v->texts ? &v->texts[r] : NULL);
}

/* An INSERT's rows stay within the engine's default limits (64 KiB of
 * SQL, 1024 expression nodes) where a row allows. */
#define DUMP_BYTES 60000
#define DUMP_NODES 900

/* The expression nodes a row's literals take, about. */
static size_t row_nodes(const db_batch_t *batch, size_t r, size_t count)
{
    size_t k, n;
    const db_vector_t *v;
    n = 1;
    for (k = 0; k < count; k++) {
        v = &batch->columns[k];
        if (!v->valid[r]) n++;
        else if (db_is_collection(v->type)) n += 3 + 2 * db_collection_size(&v->texts[r]);
        else n += 2;
    }
    return n;
}

static void table_rows(dump_t *d, const object_t *o)
{
    db_table_t *t;
    db_sql_text_t q, head;
    db_stmt_t *s;
    const db_batch_t *batch;
    const db_column_t *c;
    size_t i, k, width, rows, nodes, picked[DB_MAX_COLUMNS], count;
    db_status_t status;
    int saved, overriding;
    t = o->t;
    if (db_is_foreign_table(d->db, o->key)) return;
    width = ds_vec_size(&t->columns);
    count = 0;
    overriding = 0;
    memset(&q, 0, sizeof(q));
    memset(&head, 0, sizeof(head));
    q.db = head.db = d->db;
    db_sql_put(&q, "SELECT ");
    db_sql_put(&head, "INSERT INTO ");
    if (db_schema_length(o->key)) db_sql_qualified(&head, o->key);
    else db_sql_quoted(&head, o->key, '"');
    db_sql_put(&head, " (");
    for (i = 0; i < width; i++) {
        int generated;
        generated = 0;
        for (k = 0; k < ds_vec_size(&t->generated); k++)
            if (((const db_generated_t *)ds_vec_at(&t->generated, k))->column == i) generated = 1;
        if (generated) continue;
        c = (const db_column_t *)ds_vec_at(&t->columns, i);
        if (t->identity && t->identity_column == i && t->identity_always) overriding = 1;
        if (count) {
            db_sql_put(&q, ", ");
            db_sql_put(&head, ", ");
        }
        db_sql_quoted(&q, c->name, '"');
        db_sql_quoted(&head, c->name, '"');
        picked[count++] = i;
    }
    db_sql_put(&q, " FROM ");
    db_sql_qualified(&q, o->key);
    /* A ledger table's rows come back in their order, keeping its hash. */
    if (db_is_ledger(d->db, t)) db_sql_put(&q, " ORDER BY ROW_ID()");
    db_sql_put(&head, overriding ? ") OVERRIDING SYSTEM VALUE VALUES\n" : ") VALUES\n");
    if (q.failed || head.failed) d->status = db_alloc_error(d->db);
    if (d->status != DB_OK || !count) {
        db_free(d->db, q.data);
        db_free(d->db, head.data);
        return;
    }
    saved = d->db->internal_auth;
    d->db->internal_auth = 1;
    status = db_prepare(d->db, q.data, &s);
    if (status == DB_OK) status = db_execute(s);
    rows = nodes = 0;
    while (status == DB_OK && d->status == DB_OK && (status = db_next(s, &batch)) == DB_ROW) {
        status = DB_OK;
        for (i = 0; i < batch->row_count && d->status == DB_OK; i++) {
            size_t these;
            these = row_nodes(batch, i, count);
            if (rows && (nodes + these > DUMP_NODES || d->b.size > DUMP_BYTES)) {
                put(d, ";\n");
                flush(d);
                rows = nodes = 0;
            }
            put(d, rows ? ",\n" : head.data);
            put(d, "(");
            for (k = 0; k < count; k++) {
                if (k) put(d, ", ");
                put_cell(d, &batch->columns[k], i, (const db_column_t *)ds_vec_at(&t->columns, picked[k]));
            }
            put(d, ")");
            rows++;
            nodes += these;
        }
    }
    if (status == DB_DONE) status = DB_OK;
    if (rows) put(d, ";\n");
    flush(d);
    if (status == DB_OK || status == DB_ROW) db_finalize(s);
    else if (s) db_finalize(s);
    d->db->internal_auth = saved;
    if (d->status == DB_OK && status != DB_OK && status != DB_ROW) d->status = status;
    db_free(d->db, q.data);
    db_free(d->db, head.data);
}

/* ---- after the rows ----------------------------------------------------- */

/* The value NEXT VALUE FOR would give now (1), or for a sequence at its
 * end with no CYCLE its current value (0). */
static int restart_value(dump_t *d, const db_sequence_t *q, char *out)
{
    db_value_t next, zero;
    int ascending, beyond;
    if (!q->called) {
        out[db_format_number(&q->current, out)] = '\0';
        return 1;
    }
    memset(&zero, 0, sizeof(zero));
    zero.type = DB_INTEGER;
    ascending = db_compare_values(&q->increment, &zero) > 0;
    db_value_clear(&next);
    beyond = db_apply(d->db, OP_ADD, &q->current, &q->increment, 0, &next) != DB_OK;
    if (beyond) db_clear_error(d->db);
    else beyond = ascending ? db_compare_values(&next, &q->maximum) > 0 : db_compare_values(&next, &q->minimum) < 0;
    if (beyond) {
        if (!q->cycle) {
            out[db_format_number(&q->current, out)] = '\0';
            return 0;
        }
        next = ascending ? q->minimum : q->maximum;
    }
    out[db_format_number(&next, out)] = '\0';
    return 1;
}

static void sequence_positions(dump_t *d)
{
    size_t i;
    const object_t *o;
    char number[96];
    for (i = 0; d->status == DB_OK && i < d->count; i++) {
        o = &d->objects[d->order[i]];
        if (o->kind == OBJ_SEQUENCE) {
            if (restart_value(d, o->t->sequence, number)) {
                put(d, "ALTER SEQUENCE ");
                put_key(d, o->key);
                put(d, " RESTART WITH ");
                put(d, number);
                put(d, ";\n");
            } else {
                /* Used up: the next NEXT VALUE FOR fails as it would. */
                put(d, "SELECT SETVAL(");
                put_text_literal(d, o->key, strlen(o->key));
                put(d, ", ");
                put(d, number);
                put(d, ", TRUE);\n");
            }
        } else if (o->kind == OBJ_TABLE && o->t->identity) {
            if (!restart_value(d, o->t->identity, number)) continue;
            put(d, "ALTER TABLE ");
            put_key(d, o->key);
            put(d, " ALTER COLUMN ");
            put_name(d, ((const db_column_t *)ds_vec_at(&o->t->columns, o->t->identity_column))->name);
            put(d, " RESTART WITH ");
            put(d, number);
            put(d, ";\n");
        }
    }
    flush(d);
}

/* ALTER SEQUENCE s OWNED BY t.c, once both exist. */
static db_status_t owned_row(db_t *db, const char *sequence, const char *table, const char *column, void *user)
{
    dump_t *d;
    (void)db;
    d = (dump_t *)user;
    put(d, "ALTER SEQUENCE ");
    put_key(d, sequence);
    put(d, " OWNED BY ");
    put_key(d, table);
    put(d, ".");
    put_name(d, column);
    put(d, ";\n");
    flush(d);
    return d->status;
}

static void owned_sequences(dump_t *d)
{
    db_status_t status;
    status = db_owned_each(d->db, owned_row, d);
    if (d->status == DB_OK) d->status = status;
}

static long trigger_order(const db_table_t *t)
{
    const char *at;
    at = t->view_text + 8;
    return !strncmp(at, "/*", 2) ? atol(at + 2) : 0;
}

static int compare_triggers(const void *a, const void *b)
{
    const db_table_t *x, *y;
    long i, j;
    x = *(db_table_t *const *)a;
    y = *(db_table_t *const *)b;
    i = trigger_order(x);
    j = trigger_order(y);
    if (i != j) return i < j ? -1 : 1;
    return strcmp(x->name, y->name);
}

/* Triggers in the order they fire, then assertions. */
static void triggers_and_assertions(dump_t *d)
{
    size_t cursor, n, i;
    const void *key;
    void *value;
    db_table_t *t, **list;
    int pass;
    for (pass = 0; pass < 2 && d->status == DB_OK; pass++) {
        n = 0;
        cursor = 0;
        while (ds_rh_map_next(&d->db->catalog, &cursor, &key, &value)) {
            t = *(db_table_t **)value;
            if (pass ? db_is_assertion(t) : db_is_trigger(t)) n++;
        }
        if (!n) continue;
        list = (db_table_t **)db_calloc(d->db, n, sizeof(*list));
        if (!list) { d->status = db_alloc_error(d->db); return; }
        n = 0;
        cursor = 0;
        while (ds_rh_map_next(&d->db->catalog, &cursor, &key, &value)) {
            t = *(db_table_t **)value;
            if (pass ? db_is_assertion(t) : db_is_trigger(t)) list[n++] = t;
        }
        qsort(list, n, sizeof(*list), pass ? compare_keys : compare_triggers);
        for (i = 0; i < n; i++) {
            t = list[i];
            if (!pass) {
                const char *at;
                int state;
                at = t->view_text + 8;
                if (!strncmp(at, "/*", 2) && strstr(at, "*/")) at = strstr(at, "*/") + 2;
                while (*at == ' ') at++;
                put(d, "CREATE TRIGGER ");
                put_trigger_key(d, t->name);
                put(d, " ");
                put(d, at);
                state = db_trigger_state(t->view_text);
                if (state != 'O') {
                    /* Its state, as pg_dump writes it after the trigger. */
                    char bare[72];
                    size_t n;
                    put(d, ";\nALTER TABLE ");
                    put_key(d, ((db_column_t *)ds_vec_at(&t->columns, 0))->name);
                    put(d, state == 'D' ? " DISABLE TRIGGER " : state == 'R' ? " ENABLE REPLICA TRIGGER " :
                        " ENABLE ALWAYS TRIGGER ");
                    n = db_trigger_name_length(t->name);
                    if (n >= sizeof(bare)) n = sizeof(bare) - 1;
                    memcpy(bare, db_bare_name(t->name), n);
                    bare[n] = '\0';
                    put_name(d, bare);
                }
            } else {
                int deferrable, deferred;
                const char *condition;
                size_t length;
                if (db_assertion_parse(t->view_text, &deferrable, &deferred, &condition, &length) != DB_OK) {
                    db_clear_error(d->db);
                    continue;
                }
                put(d, "CREATE ASSERTION ");
                put_key(d, t->name);
                put(d, " CHECK (");
                db_sql_add(&d->b, condition, length);
                put(d, deferrable ? (deferred ? ") DEFERRABLE INITIALLY DEFERRED" : ") DEFERRABLE INITIALLY IMMEDIATE") :
                    ")");
            }
            put(d, ";\n");
            flush(d);
        }
        db_free(d->db, list);
    }
}

/* REPLICA IDENTITY other than DEFAULT (logical.c), after the indexes. */
static void replica_identities(dump_t *d)
{
    rows_t rows;
    size_t i;
    select_rows(d, ".replica_identity", "SELECT object, mode, index_name FROM \".replica_identity\" ORDER BY object",
                &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        const char *mode;
        mode = CELL(rows, i, 1);
        put(d, "ALTER TABLE ");
        put_key(d, CELL(rows, i, 0));
        put(d, " REPLICA IDENTITY ");
        if (mode && !strcmp(mode, "f")) put(d, "FULL");
        else if (mode && !strcmp(mode, "i") && CELL(rows, i, 2)) {
            put(d, "USING INDEX ");
            put_name(d, CELL(rows, i, 2));
        } else put(d, "NOTHING");
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
}

static void row_security(dump_t *d)
{
    rows_t rows;
    size_t i;
    select_rows(d, ".row_security", "SELECT tbl, forced FROM \".row_security\" ORDER BY tbl", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        put(d, "ALTER TABLE ");
        put_key(d, CELL(rows, i, 0));
        put(d, " ENABLE ROW LEVEL SECURITY;\n");
        if (CELL(rows, i, 1) && strcmp(CELL(rows, i, 1), "0")) {
            put(d, "ALTER TABLE ");
            put_key(d, CELL(rows, i, 0));
            put(d, " FORCE ROW LEVEL SECURITY;\n");
        }
    }
    rows_free(d->db, &rows);
    select_rows(d, ".policies", "SELECT tbl, name, permissive, command, roles, using_text, check_text "
                "FROM \".policies\" ORDER BY tbl, name", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        put(d, "CREATE POLICY ");
        put_name(d, CELL(rows, i, 1));
        put(d, " ON ");
        put_key(d, CELL(rows, i, 0));
        if (CELL(rows, i, 2) && !strcmp(CELL(rows, i, 2), "0")) put(d, " AS RESTRICTIVE");
        if (CELL(rows, i, 3) && strcmp(CELL(rows, i, 3), "ALL")) {
            put(d, " FOR ");
            put(d, CELL(rows, i, 3));
        }
        if (CELL(rows, i, 4) && strcmp(CELL(rows, i, 4), "PUBLIC")) {
            put(d, " TO ");
            put(d, CELL(rows, i, 4));
        }
        if (CELL(rows, i, 5)) {
            put(d, " USING (");
            put(d, CELL(rows, i, 5));
            put(d, ")");
        }
        if (CELL(rows, i, 6)) {
            put(d, " WITH CHECK (");
            put(d, CELL(rows, i, 6));
            put(d, ")");
        }
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

static db_table_t *entry(db_t *db, const char *key)
{
    db_table_t **found;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

/* An object a grant or a comment names, as GRANT and COMMENT ON name it. */
static void put_object(dump_t *d, db_table_t *t, const char *key, int comment)
{
    char name[80];
    if (t && db_is_function(t)) {
        routine_key(key, name, sizeof(name));
        put(d, db_is_procedure(t) ? "PROCEDURE " : "FUNCTION ");
        put_key(d, name);
        return;
    }
    if (t && t->sequence) put(d, "SEQUENCE ");
    else if (t && db_is_domain(t)) put(d, db_enum_labels(d->db, key) || db_is_composite(t) ? "TYPE " : "DOMAIN ");
    else if (t && db_is_trigger(t)) {
        put(d, "TRIGGER ");
        put_trigger_key(d, key);
        put(d, " ON ");
        put_key(d, ((db_column_t *)ds_vec_at(&t->columns, 0))->name);
        return;
    } else if (t && comment && t->view_text) put(d, "VIEW ");
    else if (t && comment && db_is_matview(d->db, key)) put(d, "MATERIALIZED VIEW ");
    else put(d, "TABLE ");
    put_key(d, key);
}

static void privileges(dump_t *d)
{
    rows_t rows;
    size_t i;
    db_table_t *t;
    select_rows(d, ".grants", "SELECT grantee, object, col, privilege, grantable FROM \".grants\" "
                "ORDER BY object, grantee, privilege, col", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        const char *object;
        size_t n;
        object = CELL(rows, i, 1);
        n = strlen(object);
        t = entry(d->db, object);
        if (n > 1 && object[n - 1] == '.' && (!t || db_is_schema(t))) {
            /* A schema's privilege (PostgreSQL's USAGE and CREATE). */
            char name[70];
            if (n > sizeof(name)) continue;
            memcpy(name, object, n - 1);
            name[n - 1] = '\0';
            put(d, "GRANT ");
            put(d, CELL(rows, i, 3));
            put(d, " ON SCHEMA ");
            put_name(d, name);
            put(d, " TO ");
            if (!strcmp(CELL(rows, i, 0), "PUBLIC")) put(d, "PUBLIC");
            else put_name(d, CELL(rows, i, 0));
            put(d, CELL(rows, i, 4) && strcmp(CELL(rows, i, 4), "0") ? " WITH GRANT OPTION;\n" : ";\n");
            continue;
        }
        if (!t || t->temporary) continue;
        put(d, "GRANT ");
        put(d, CELL(rows, i, 3));
        if (CELL(rows, i, 2)) {
            put(d, " (");
            put_name(d, CELL(rows, i, 2));
            put(d, ")");
        }
        put(d, " ON ");
        put_object(d, t, CELL(rows, i, 1), 0);
        put(d, " TO ");
        if (!strcmp(CELL(rows, i, 0), "PUBLIC")) put(d, "PUBLIC");
        else put_name(d, CELL(rows, i, 0));
        put(d, CELL(rows, i, 4) && strcmp(CELL(rows, i, 4), "0") ? " WITH GRANT OPTION;\n" : ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

/* ALTER DEFAULT PRIVILEGES, after every object: loading the dump gives
 * its objects the grants the dump writes, and new ones the defaults. */
static void default_privileges(dump_t *d)
{
    rows_t rows;
    size_t i;
    select_rows(d, ".default_grants", "SELECT creator, schema_key, kind, grantee, privilege, grantable FROM "
                "\".default_grants\" ORDER BY creator, schema_key NULLS FIRST, kind, grantee, privilege", &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        const char *schema, *kind;
        schema = CELL(rows, i, 1);
        kind = CELL(rows, i, 2) ? CELL(rows, i, 2) : "T";
        put(d, "ALTER DEFAULT PRIVILEGES FOR ROLE ");
        put_name(d, CELL(rows, i, 0));
        if (schema && strlen(schema) > 1 && strlen(schema) < 70) {
            char name[70];
            memcpy(name, schema, strlen(schema) - 1);
            name[strlen(schema) - 1] = '\0';
            put(d, " IN SCHEMA ");
            put_name(d, name);
        }
        put(d, " GRANT ");
        put(d, CELL(rows, i, 4));
        put(d, *kind == 'S' ? " ON SEQUENCES TO " : *kind == 'F' ? " ON FUNCTIONS TO " :
            *kind == 'D' ? " ON TYPES TO " : *kind == 'N' ? " ON SCHEMAS TO " : " ON TABLES TO ");
        if (!strcmp(CELL(rows, i, 3), "PUBLIC")) put(d, "PUBLIC");
        else put_name(d, CELL(rows, i, 3));
        put(d, CELL(rows, i, 5) && strcmp(CELL(rows, i, 5), "0") ? " WITH GRANT OPTION;\n" : ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

static void comments(dump_t *d)
{
    rows_t rows;
    size_t i, n;
    db_table_t *t;
    const char *kind, *object, *column, *text;
    select_rows(d, ".comments", "SELECT kind, object, col, comment FROM \".comments\" ORDER BY kind, object, col",
                &rows);
    for (i = 0; d->status == DB_OK && i < rows.count; i++) {
        kind = CELL(rows, i, 0);
        object = CELL(rows, i, 1);
        column = CELL(rows, i, 2);
        text = CELL(rows, i, 3);
        put(d, "COMMENT ON ");
        if (!strcmp(kind, "INDEX")) {
            put(d, "INDEX ");
            put_name(d, object);
        } else if ((n = strlen(object)) && object[n - 1] == '.') {
            char schema[72];
            if (n - 1 >= sizeof(schema)) n = sizeof(schema);
            memcpy(schema, object, n - 1);
            schema[n - 1] = '\0';
            put(d, "SCHEMA ");
            put_name(d, schema);
        } else if (column && *column) {
            put(d, "COLUMN ");
            put_key(d, object);
            put(d, ".");
            put_name(d, column);
        } else {
            t = entry(d->db, object);
            if (!t || t->temporary) {
                d->b.size = 0;
                continue;
            }
            put_object(d, t, object, 1);
        }
        put(d, " IS ");
        put_text_literal(d, text ? text : "", text ? strlen(text) : 0);
        put(d, ";\n");
    }
    rows_free(d->db, &rows);
    flush(d);
}

/* ---- the dump ----------------------------------------------------------- */

db_status_t db_dump(db_t *db, db_dump_writer_t write, void *user)
{
    dump_t d;
    size_t i;
    const object_t *o;
    if (!db || !write) return DB_ERROR;
    /* A whole backup includes private metadata and bypasses row filters.
     * Authorize before any privileged read or callback, including header. */
    if (!db_is_owner_user(db_current_user(db)))
        return db_fail_state(db, "42501", DB_DENIED, 0, "only the database owner can dump all SQL objects");
    memset(&d, 0, sizeof(d));
    d.db = db;
    d.write = write;
    d.user = user;
    d.b.db = db;
    d.status = DB_OK;
    put(&d, "-- dsadb ");
    put(&d, db_version());
    put(&d, " dump\n");
    flush(&d);
    collect(&d);
    if (d.status == DB_OK) roles(&d);
    if (d.status == DB_OK) schemas(&d);
    if (d.status == DB_OK) collations(&d);
    if (d.status == DB_OK) foreign_data(&d);
    for (i = 0; d.status == DB_OK && i < d.count; i++) definition(&d, &d.objects[d.order[i]]);
    if (d.status == DB_OK) d.status = db_graph_type_dump(db, write, user);
    if (d.status == DB_OK) d.status = db_graph_dump(db, write, user);
    if (d.status == DB_OK) d.status = db_cube_dump(db, write, user);
    /* Expression and partial indexes add hidden generated columns. Do
     * this with no pending rows, after routine/domain dependencies exist. */
    for (i = 0; d.status == DB_OK && i < d.count; i++) {
        o = &d.objects[d.order[i]];
        if (o->kind != OBJ_TABLE) continue;
        d.status = db_table_ddl_parts(db, o->key, o->t, &d.b, DB_DDL_EXPRESSION_INDEXES);
        flush(&d);
    }
    for (i = 0; d.status == DB_OK && i < d.count; i++) {
        o = &d.objects[d.order[i]];
        if (o->kind == OBJ_TABLE) table_rows(&d, o);
    }
    /* A materialized view's own indexes too (an incremental view's for
     * keeping it are made with it). */
    for (i = 0; d.status == DB_OK && i < d.count; i++) {
        o = &d.objects[d.order[i]];
        if (o->kind != OBJ_TABLE && o->kind != OBJ_MATVIEW) continue;
        d.status = db_table_ddl_parts(db, o->key, o->t, &d.b, DB_DDL_INDEXES);
        flush(&d);
    }
    /* A colliding CHECK must come after its index. A foreign key can
     * refer to an ordinary UNIQUE index on any table, including a later
     * one in dump order. Both validate after all rows and indexes, so
     * no restoration path has to bypass constraint checks. */
    for (i = 0; d.status == DB_OK && i < d.count; i++) {
        o = &d.objects[d.order[i]];
        if (o->kind != OBJ_TABLE) continue;
        d.status = db_table_late_checks(db, o->key, o->t, &d.b);
        if (d.status == DB_OK) d.status = db_table_foreign_keys(db, o->key, o->t, &d.b);
        flush(&d);
    }
    /* An updatable ledger table and its history, both with their rows,
     * linked again (ledger.c). */
    for (i = 0; d.status == DB_OK && i < d.count; i++) {
        o = &d.objects[d.order[i]];
        if (o->kind != OBJ_TABLE) continue;
        d.status = db_ledger_link_ddl(db, o->key, o->t, &d.b);
        flush(&d);
    }
    for (i = 0; d.status == DB_OK && i < d.count; i++) {
        o = &d.objects[d.order[i]];
        if (o->kind != OBJ_MATVIEW) continue;
        put(&d, "REFRESH MATERIALIZED VIEW ");
        put_key(&d, o->key);
        put(&d, ";\n");
        flush(&d);
    }
    if (d.status == DB_OK) sequence_positions(&d);
    if (d.status == DB_OK) owned_sequences(&d);
    if (d.status == DB_OK) triggers_and_assertions(&d);
    if (d.status == DB_OK) row_security(&d);
    if (d.status == DB_OK) replica_identities(&d);
    if (d.status == DB_OK) privileges(&d);
    if (d.status == DB_OK) default_privileges(&d);
    if (d.status == DB_OK) comments(&d);
    release(&d);
    return d.status;
}
