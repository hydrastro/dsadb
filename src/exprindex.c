#include "internal.h"
#include <stdio.h>

/* Indexes on an expression, and UNIQUE indexes with a WHERE condition.
 *
 * CREATE INDEX i ON t (a, lower(b)) adds to t a hidden generated column,
 * ".ix1" GENERATED ALWAYS AS (lower(b)), and indexes (a, ".ix1"): every
 * write computes the column, so the index stays current through the paths
 * that keep any index. CREATE UNIQUE INDEX i ON t (a) WHERE c makes the
 * column CASE WHEN (c) THEN TRUE END and constrains (a, ".ix1"): a row the
 * condition leaves out has a NULL key part, which no other row's key
 * equals; with an expression, the column is CASE WHEN (c) THEN (e) END.
 * The planner reads an equality on the expression as one on the column
 * (db_index_expression_match). Hidden columns begin with '.', which no
 * statement's column name can.
 *
 * The hidden table ".indexes" (name, tbl, col, definition) keeps each such
 * index's parts and condition as written, for SHOW CREATE TABLE and dumps;
 * DROP INDEX drops the column, and renaming or dropping the table follows.
 *
 * One expression per index; an ordinary index on more expressions, or on
 * an expression whose value no column type holds exactly (DECIMAL,
 * intervals, collections), is accepted on its columns alone as before. */

#define HIDDEN_INDEXES "\".indexes\""

/* Invert the generated column templates below. The catalog borrows the
 * original expression and predicate from the column, including after
 * replay. Return 0 for the extra TRUE key of a partial column index. */
int db_index_hidden_part(const db_table_t *t, size_t column, db_text_t *expr, db_text_t *predicate)
{
    const db_generated_t *g;
    const char *s;
    size_t i, n, end;
    expr->data = predicate->data = NULL;
    expr->size = predicate->size = 0;
    for (i = 0; i < ds_vec_size(&t->generated); i++) {
        g = (const db_generated_t *)ds_vec_at((ds_vec_t *)&t->generated, i);
        if (g->column != column) continue;
        s = g->text;
        n = strlen(s);
        if (!strncmp(s, "CASE WHEN (", 11)) {
            end = db_sql_group_end(s + 10, n - 10);
            if (!end) return 0;
            predicate->data = s + 11;
            predicate->size = end - 2;
            s += 10 + end;
            n -= 10 + end;
            if (!strcmp(s, " THEN TRUE END")) return 0;
            if (n < 12 || strncmp(s, " THEN (", 7) || strcmp(s + n - 4, " END")) return 0;
            s += 6;
            n -= 10;
        }
        if (n < 2 || s[0] != '(' || s[n - 1] != ')') return 0;
        expr->data = s + 1;
        expr->size = n - 2;
        return 1;
    }
    return 0;
}

static int present(db_t *db)
{
    const char *key;
    key = ".indexes";
    return ds_rh_map_contains(&db->catalog, &key);
}

static db_status_t ensure(db_t *db)
{
    if (present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN_INDEXES " (name VARCHAR(63) NOT NULL PRIMARY KEY, "
                      "tbl VARCHAR(63) NOT NULL, col VARCHAR(63) NOT NULL, definition TEXT NOT NULL)", 1, NULL, NULL);
}

static db_table_t *entry(db_t *db, const char *key)
{
    db_table_t **found;
    found = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    return found ? *found : NULL;
}

static void put_key(db_sql_text_t *b, const char *key)
{
    size_t n;
    n = db_schema_length(key);
    if (n) {
        char schema[64];
        memcpy(schema, key, n < 63 ? n : 63);
        schema[n < 63 ? n : 63] = '\0';
        db_sql_quoted(b, schema, '"');
        db_sql_put(b, ".");
    }
    db_sql_quoted(b, db_bare_name(key), '"');
}

typedef struct probe {
    int type;
} probe_t;

/* The SQL type a hidden column of the expression's value takes: one that
 * holds every value exactly, so the stored key equals the one a query
 * computes. NULL for a type that would round or reformat it. */
static const char *column_type(int type)
{
    switch (type) {
    case DB_TEXT: return "TEXT";
    case DB_INTEGER: return "INTEGER";
    case DB_BIGINT: return "BIGINT";
    case DB_BOOLEAN: return "BOOLEAN";
    case DB_DATE: return "DATE";
    case DB_TIME: return "TIME(6)";
    case DB_TIMESTAMP: return "TIMESTAMP(6)";
    case DB_DOUBLE: return "DOUBLE PRECISION";
    case DB_BINARY: return "BLOB";
    case DB_JSONB: return "JSONB";
    default: return NULL;
    }
}

/* A collation the expression's strings may carry: an explicit COLLATE,
 * else a collated column it reads; 0 for none. A key compared under one
 * is no raw value: the hidden column records it, so that probes leave the
 * column to the WHERE and a UNIQUE key compares under it. */
static int tree_collation(const db_expr_t *e, size_t depth)
{
    const db_expr_t *arg;
    int c;
    if (!e) return 0;
    if (depth > 64) return DB_COLLATE_UNICODE;
    if (e->op == OP_COLLATE) return (int)(e->value.u.basic.integer & 0x7F);
    if (e->op == OP_COLUMN && e->collation) return e->collation & 0x7F;
    for (arg = e->left; arg; arg = arg->next)
        if ((c = tree_collation(arg, depth + 1)) != 0) return c;
    return tree_collation(e->right, depth + 1);
}

/* The expression's type, as SELECT (e) FROM t computes it, and its
 * strings' collation. */
static db_status_t expression_type(db_t *db, const char *key, const char *text, int *type, int *collation)
{
    db_sql_text_t b;
    db_stmt_t *s;
    db_status_t status;
    int saved;
    *type = DB_NULL;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT (");
    db_sql_put(&b, text);
    db_sql_put(&b, ") FROM ");
    put_key(&b, key);
    if (b.failed) { db_free(db, b.data); return db_alloc_error(db); }
    saved = db->internal_auth;
    db->internal_auth = 1;
    status = db_prepare(db, b.data, &s);
    db->internal_auth = saved;
    db_free(db, b.data);
    if (status != DB_OK) return status;
    *type = ds_vec_size(&s->projections) == 1 ?
            (int)((db_projection_t *)ds_vec_at(&s->projections, 0))->program->type : DB_NULL;
    *collation = *type == DB_TEXT ? tree_collation(((db_projection_t *)ds_vec_at(&s->projections, 0))->expr, 0) : 0;
    db_finalize(s);
    return DB_OK;
}

static int has_column(const db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->name, name)) return 1;
    return 0;
}

static int name_taken(db_t *db, const char *name)
{
    db_table_t *owner;
    db_unique_t *u;
    size_t cursor;
    const void *k;
    void *v;
    if (db_index_named(db, name, &owner, &u) || u) return 1;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &k, &v))
        if (db_has_constraint(*(db_table_t **)v, name)) return 1;
    return 0;
}


int db_index_name_used(db_t *db, const char *name)
{
    return name_taken(db, name);
}

/* CREATE INDEX's USING and WITH, as the statement gave them, for the
 * index the expression's statement makes. */
static void put_index_options(db_sql_text_t *b, const db_stmt_t *s, int before_parts)
{
    char spec[96];
    if (before_parts) {
        if (s->index_options.method != DB_METHOD_BTREE) {
            db_sql_put(b, "USING ");
            db_sql_put(b, db_index_method_name(s->index_options.method));
            db_sql_put(b, " ");
        }
        return;
    }
    if (!(s->index_given & 3)) return;
    db_sql_put(b, " WITH (");
    if (s->index_given & 1) {
        db_map_spec_text(s->index_options.map, spec, sizeof(spec));
        db_sql_put(b, "map = '");
        db_sql_put(b, spec);
        db_sql_put(b, "'");
    }
    if (s->index_given & 2) {
        db_order_spec_text(s->index_options.order, spec, sizeof(spec));
        db_sql_put(b, s->index_given & 1 ? ", order = '" : "order = '");
        db_sql_put(b, spec);
        db_sql_put(b, "'");
    }
    db_sql_put(b, ")");
}

db_status_t db_expression_index(db_stmt_t *s)
{
    db_t *db;
    db_table_t *t;
    db_unique_def_t *def;
    db_sql_text_t b;
    char hidden[16], name[64];
    const char *type_name;
    size_t i, part, n;
    int type, collation;
    db_status_t status;
    db = s->db;
    type = DB_NULL;
    t = entry(db, s->table_name);
    if (!t || t->view_text || t->sequence || t->name[0] == '.' || db_is_foreign_table(db, t->name))
        return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    status = db_check_owner(db, s->table_name);
    if (status != DB_OK) return status;
    {
        size_t start, end;
        if (db_versioned(t, &start, &end))
            return db_fail_state(db, "0A000", DB_CONSTRAINT, 0,
                                 "an index on an expression of a system-versioned table is not supported");
    }
    def = (db_unique_def_t *)ds_vec_at(&s->unique_defs, 0);
    for (i = 0; i < def->count; i++)
        if (!has_column(t, def->columns[i]) || def->columns[i][0] == '.') return db_fail(db, DB_NOT_FOUND, def->offset, "unknown column");
    /* Its name: as given, else table_expr_idx[n]. */
    if (def->name) {
        if (name_taken(db, def->name)) {
            if (s->if_not_exists) return DB_OK;
            return db_fail(db, DB_CONSTRAINT, def->offset, "index name already exists");
        }
        if (strlen(def->name) > 63) return db_fail(db, DB_LIMIT, def->offset, "index name too long");
        strcpy(name, def->name);
    } else {
        const char *bare;
        unsigned long suffix;
        bare = db_bare_name(t->name);
        n = strlen(bare) > 40 ? 40 : strlen(bare);
        memcpy(name, bare, n);
        strcpy(name + n, "_expr_idx");
        n = strlen(name);
        for (suffix = 1; name_taken(db, name); suffix++) sprintf(name + n, "%lu", suffix);
    }
    /* The key's type. */
    if (s->index_expression) {
        status = expression_type(db, t->name, s->index_expression, &type, &collation);
        if (status != DB_OK) return status;
        type_name = column_type(type);
        if (!type_name) {
            if (s->index_unique)
                return db_fail_state(db, "0A000", DB_TYPE, def->offset,
                                     "a UNIQUE index on an expression of this type is not supported");
            /* As before: an ordinary index on its columns alone. */
            if (!def->count) return DB_OK;
            memset(&b, 0, sizeof(b));
            b.db = db;
            db_sql_put(&b, "CREATE INDEX ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " ON ");
            put_key(&b, t->name);
            db_sql_put(&b, " ");
            put_index_options(&b, s, 1);
            db_sql_put(&b, "(");
            for (i = 0; i < def->count; i++) {
                if (i) db_sql_put(&b, ", ");
                db_sql_quoted(&b, def->columns[i], '"');
            }
            db_sql_put(&b, ")");
            put_index_options(&b, s, 0);
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
            db_free(db, b.data);
            return status;
        }
    } else {
        type_name = "BOOLEAN";
        collation = 0;
    }
    for (n = 1; n < 1000; n++) {
        sprintf(hidden, ".ix%lu", (unsigned long)n);
        if (!has_column(t, hidden)) break;
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    /* The hidden column, computed for the rows there now. */
    db_sql_put(&b, "ALTER TABLE ");
    put_key(&b, t->name);
    db_sql_put(&b, " ADD COLUMN ");
    db_sql_quoted(&b, hidden, '"');
    db_sql_put(&b, " ");
    db_sql_put(&b, type_name);
    if (collation) {
        db_sql_put(&b, " COLLATE ");
        db_sql_quoted(&b, db_collation_name(collation), '"');
    }
    db_sql_put(&b, " GENERATED ALWAYS AS (");
    if (s->index_where) {
        db_sql_put(&b, "CASE WHEN (");
        db_sql_put(&b, s->index_where);
        db_sql_put(&b, ") THEN ");
    }
    if (s->index_expression) {
        db_sql_put(&b, "(");
        db_sql_put(&b, s->index_expression);
        db_sql_put(&b, ")");
    } else db_sql_put(&b, "TRUE");
    if (s->index_where) db_sql_put(&b, " END");
    db_sql_put(&b, ")");
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_STATE)
        status = db_fail(db, DB_STATE, 0, "make an expression index before other changes to its table in a transaction");
    /* The index on the columns, the hidden one in the expression's place
     * (or last, for the condition). */
    if (status == DB_OK) {
        db_sql_put(&b, s->index_unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ");
        db_sql_quoted(&b, name, '"');
        db_sql_put(&b, " ON ");
        put_key(&b, t->name);
        db_sql_put(&b, " ");
        put_index_options(&b, s, 1);
        db_sql_put(&b, "(");
        for (i = part = 0; part < s->index_parts_count; part++) {
            if (part) db_sql_put(&b, ", ");
            if (s->index_expression && part == s->index_expression_at) db_sql_quoted(&b, hidden, '"');
            else db_sql_quoted(&b, def->columns[i++], '"');
        }
        if (!s->index_expression) {
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, hidden, '"');
        }
        db_sql_put(&b, ")");
        put_index_options(&b, s, 0);
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    if (status == DB_OK) status = ensure(db);
    if (status == DB_OK) {
        db_sql_put(&b, "INSERT INTO " HIDDEN_INDEXES " VALUES (");
        db_sql_quoted(&b, name, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, t->name, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, hidden, '\'');
        db_sql_put(&b, ", ");
        if (s->index_where) {
            char *text;
            text = (char *)db_alloc(db, strlen(s->index_parts_text) + strlen(s->index_where) + 8);
            if (!text) status = db_alloc_error(db);
            else {
                sprintf(text, "%s WHERE %s", s->index_parts_text, s->index_where);
                db_sql_quoted(&b, text, '\'');
                db_free(db, text);
            }
        } else db_sql_quoted(&b, s->index_parts_text, '\'');
        db_sql_put(&b, ")");
        if (status == DB_OK) status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

int db_index_expression_need(db_stmt_t *s)
{
    int named;
    switch (s->kind) {
    case ST_DROP: case ST_RENAME_TABLE: named = s->table_name != NULL; break;
    case ST_DROP_INDEX: named = s->constraint_name != NULL; break;
    default: return 0;
    }
    return named && !s->db->internal_auth && present(s->db);
}

typedef struct row_text {
    db_t *db;
    char *values[2];
} row_text_t;

static db_status_t text_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    row_text_t *t;
    size_t i;
    t = (row_text_t *)user;
    for (i = 0; i < 2 && i < b->column_count; i++) {
        if (t->values[i] || !b->columns[i].valid[r]) continue;
        t->values[i] = db_copy(db, b->columns[i].texts[r].data, b->columns[i].texts[r].size);
        if (!t->values[i]) return db_alloc_error(db);
    }
    return DB_OK;
}

/* After DROP INDEX, DROP TABLE or RENAME TABLE: the hidden column goes
 * with its index, and the records follow their tables. */
db_status_t db_index_expression_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    row_text_t found;
    db_status_t status;
    db = s->db;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = DB_OK;
    if (s->kind == ST_DROP_INDEX) {
        found.db = db;
        found.values[0] = found.values[1] = NULL;
        db_sql_put(&b, "SELECT tbl, col FROM " HIDDEN_INDEXES " WHERE name = ");
        db_sql_quoted(&b, s->constraint_name, '\'');
        status = db_sql_run_text(db, &b, 1, text_row, &found);
        if (status == DB_OK && found.values[0] && found.values[1] && entry(db, found.values[0]) &&
            has_column(entry(db, found.values[0]), found.values[1])) {
            db_sql_put(&b, "ALTER TABLE ");
            put_key(&b, found.values[0]);
            db_sql_put(&b, " DROP COLUMN ");
            db_sql_quoted(&b, found.values[1], '"');
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
        }
        db_free(db, found.values[0]);
        db_free(db, found.values[1]);
        if (status == DB_OK) {
            db_sql_put(&b, "DELETE FROM " HIDDEN_INDEXES " WHERE name = ");
            db_sql_quoted(&b, s->constraint_name, '\'');
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
        }
    } else if (s->kind == ST_DROP) {
        if (s->drop_schema) {
            char bound[72];
            size_t n;
            n = strlen(s->table_name);
            if (n && n <= 64) {
                memcpy(bound, s->table_name, n);
                bound[n - 1] = '/';
                bound[n] = '\0';
                db_sql_put(&b, "DELETE FROM " HIDDEN_INDEXES " WHERE tbl >= ");
                db_sql_quoted(&b, s->table_name, '\'');
                db_sql_put(&b, " AND tbl < ");
                db_sql_quoted(&b, bound, '\'');
                status = db_sql_run_text(db, &b, 1, NULL, NULL);
            }
        } else {
            db_sql_put(&b, "DELETE FROM " HIDDEN_INDEXES " WHERE tbl = ");
            db_sql_quoted(&b, s->table_name, '\'');
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
        }
    } else if (s->kind == ST_RENAME_TABLE && s->new_name) {
        db_sql_put(&b, "UPDATE " HIDDEN_INDEXES " SET tbl = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE tbl = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

static db_status_t definition_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    char **out;
    out = (char **)user;
    if (*out || !b->columns[0].valid[r]) return DB_OK;
    *out = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    return *out ? DB_OK : db_alloc_error(db);
}

db_status_t db_index_expression_text(db_t *db, const char *name, char **out)
{
    db_sql_text_t b;
    db_status_t status;
    *out = NULL;
    if (!present(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT definition FROM " HIDDEN_INDEXES " WHERE name = ");
    db_sql_quoted(&b, name, '\'');
    status = db_sql_run_text(db, &b, 1, definition_row, out);
    db_free(db, b.data);
    return status;
}

/* ALTER INDEX: the index made again, in the same transaction, with the
 * structures SET or RESET names, or under its new name. Its rows are
 * linked again from the table; an expression index keeps its hidden
 * column and its definition (renamed with it). */
/* ALTER INDEX of a UNIQUE index or a key RENAME TO: ALTER TABLE ... RENAME
 * INDEX, which renames it in place (db_rename_constraint). */
static db_status_t rename_index(db_t *db, const db_table_t *t, const db_stmt_t *s)
{
    db_sql_text_t b;
    db_status_t status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "ALTER TABLE ");
    put_key(&b, t->name);
    db_sql_put(&b, " RENAME INDEX ");
    db_sql_quoted(&b, s->constraint_name, '"');
    db_sql_put(&b, " TO ");
    db_sql_quoted(&b, s->new_name, '"');
    status = db_sql_run_text(db, &b, 0, NULL, NULL);
    db_free(db, b.data);
    return status;
}

db_status_t db_alter_index(db_stmt_t *s)
{
    db_t *db;
    db_table_t *t;
    db_unique_t *u;
    db_index_t *ix;
    db_index_options_t options, defaults;
    db_sql_text_t b;
    const char *name;
    char spec[96];
    size_t i;
    db_status_t status;
    db = s->db;
    ix = db_index_named(db, s->constraint_name, &t, &u);
    if (!ix && !u) {
        if (name_taken(db, s->constraint_name)) {
            /* A key's or UNIQUE constraint's index: RENAME TO renames the
             * constraint, as PostgreSQL's does. */
            size_t cursor;
            const void *k;
            void *v;
            cursor = 0;
            t = NULL;
            while (!t && ds_rh_map_next(&db->catalog, &cursor, &k, &v))
                if (db_has_constraint(*(db_table_t **)v, s->constraint_name)) t = *(db_table_t **)v;
            if (t && s->new_name && !(s->index_given & 3) && !s->index_reset) return rename_index(db, t, s);
            return db_fail_state(db, "0A000", DB_SYNTAX, 0,
                                 "the index of a UNIQUE constraint or primary key is the constraint's");
        }
        if (s->if_exists) return DB_OK;
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown index");
    }
    status = db_check_owner(db, t->name);
    if (status != DB_OK) return status;
    if (u) {
        int expression;
        expression = 0;
        for (i = 0; i < u->count; i++)
            if (db_hidden_column((db_column_t *)ds_vec_at(&t->columns, u->columns[i]))) expression = 1;
        if (s->new_name && !expression && !(s->index_given & 3) && !s->index_reset) return rename_index(db, t, s);
        if (s->new_name || (s->index_given & 3) || s->index_reset)
            return db_fail_state(db, "0A000", DB_SYNTAX, 0,
                                 "a UNIQUE index is its constraint's: its keys follow unique_map, its name the "
                                 "constraint's");
        return DB_OK;
    }
    options = ix->options;
    db_index_default_options(db, options.method, &defaults);
    if (s->index_reset & 1) options.map = defaults.map;
    if (s->index_reset & 2) options.order = defaults.order;
    if (s->index_given & 1) options.map = s->index_options.map;
    if (s->index_given & 2) options.order = s->index_options.order;
    name = s->new_name ? s->new_name : ix->name;
    if (!strcmp(name, ix->name) && options.map == ix->options.map && options.order == ix->options.order)
        return DB_OK;
    if (strcmp(name, ix->name)) {
        if (name_taken(db, name)) return db_fail_state(db, "42P07", DB_CONSTRAINT, 0, "index name already exists");
        if (strlen(name) > 63) return db_fail(db, DB_LIMIT, 0, "index name too long");
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DROP INDEX ");
    db_sql_quoted(&b, ix->name, '"');
    /* The CREATE INDEX that makes it again, before the DROP frees it. */
    {
        db_sql_text_t c;
        memset(&c, 0, sizeof(c));
        c.db = db;
        db_sql_put(&c, "CREATE INDEX ");
        db_sql_quoted(&c, name, '"');
        db_sql_put(&c, " ON ");
        put_key(&c, t->name);
        db_sql_put(&c, " USING ");
        db_sql_put(&c, db_index_method_name(options.method));
        db_sql_put(&c, " (");
        for (i = 0; i < ix->count; i++) {
            if (i) db_sql_put(&c, ", ");
            db_sql_quoted(&c, ((db_column_t *)ds_vec_at(&t->columns, ix->columns[i]))->name, '"');
        }
        db_sql_put(&c, ") WITH (map = '");
        db_map_spec_text(options.map, spec, sizeof(spec));
        db_sql_put(&c, spec);
        db_sql_put(&c, "', order = '");
        db_order_spec_text(options.order, spec, sizeof(spec));
        db_sql_put(&c, spec);
        db_sql_put(&c, "')");
        if (c.failed) {
            db_free(db, c.data);
            db_free(db, b.data);
            return db_alloc_error(db);
        }
        if (present(db) && strcmp(name, ix->name)) {
            /* An expression index's definition follows its name. */
            db_sql_text_t r;
            memset(&r, 0, sizeof(r));
            r.db = db;
            db_sql_put(&r, "UPDATE " HIDDEN_INDEXES " SET name = ");
            db_sql_quoted(&r, name, '\'');
            db_sql_put(&r, " WHERE name = ");
            db_sql_quoted(&r, ix->name, '\'');
            status = db_sql_run_text(db, &r, 1, NULL, NULL);
            db_free(db, r.data);
        }
        if (status == DB_OK) status = db_sql_run_text(db, &b, 1, NULL, NULL);
        if (status == DB_OK) status = db_sql_run_text(db, &c, 1, NULL, NULL);
        db_free(db, c.data);
    }
    db_free(db, b.data);
    return status;
}
