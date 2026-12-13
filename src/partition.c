/* Partitioned tables: PostgreSQL's PARTITION BY {RANGE | LIST | HASH}
 * (columns), CREATE TABLE ... PARTITION OF ... {FOR VALUES ... | DEFAULT},
 * ATTACH and DETACH PARTITION, DROP and TRUNCATE of a partition, and
 * MySQL's PARTITION BY ... (PARTITION p VALUES ..., ...) clause.
 *
 * The partitioned table holds the rows of all its partitions. A partition
 * is a view of it, SELECT * FROM parent WHERE <bound> WITH CHECK OPTION:
 * its rows are the parent's rows within its bound, and rows written
 * through it must be within it. A row written to the partitioned table
 * must fall in some partition (23514) unless a DEFAULT partition takes the
 * rest. Dropping or truncating a partition deletes its rows; DETACH makes
 * it a table of its own with them; ATTACH moves a table's rows in.
 *
 * The hidden table ".partitions" keeps the definitions: one row for each
 * partitioned table (parent NULL; strategy, key columns) and one for each
 * partition (parent; its bound as written; the condition it means; a
 * probe, the smallest key row of a range as a select list, or a hash
 * partition's modulus and remainder; whether it is the DEFAULT):
 *   (part, parent, strategy, keys, bound, cond, probe, is_default)
 * MySQL's partitions have no views; their part is "table#name". */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>

#define HIDDEN_PARTITIONS "\".partitions\""

int db_partitions_present(db_t *db)
{
    const char *name;
    name = ".partitions";
    return ds_rh_map_contains(&db->catalog, &name);
}

static db_status_t ensure(db_t *db)
{
    if (db_partitions_present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN_PARTITIONS " (part VARCHAR(160) PRIMARY KEY, parent VARCHAR(127), "
                      "strategy VARCHAR(5), keys TEXT, bound TEXT, cond TEXT, probe TEXT, is_default BOOLEAN NOT NULL)",
                      1, NULL, NULL);
}

static db_status_t run(db_t *db, db_sql_text_t *b)
{
    db_status_t status;
    status = b->failed ? db_alloc_error(db) : db_sql_run(db, b->data, 1, NULL, NULL);
    b->size = 0;
    if (b->data) b->data[0] = '\0';
    return status;
}

/* ---- reading the definitions ------------------------------------------ */

typedef struct row {
    char *part, *parent, *strategy, *keys, *cond, *probe;
    int is_default;
} row_t;

typedef struct rows {
    ds_vec_t items;                /* row_t */
} rows_t;

static char *cell(db_t *db, const db_vector_t *v, size_t r, int *failed)
{
    char *text;
    if (!v->valid[r]) return NULL;
    text = db_copy(db, v->texts[r].data, v->texts[r].size);
    if (!text) *failed = 1;
    return text;
}

static db_status_t collect(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    rows_t *out;
    row_t item;
    int failed;
    out = (rows_t *)user;
    failed = 0;
    item.part = cell(db, &b->columns[0], r, &failed);
    item.parent = cell(db, &b->columns[1], r, &failed);
    item.strategy = cell(db, &b->columns[2], r, &failed);
    item.keys = cell(db, &b->columns[3], r, &failed);
    item.cond = cell(db, &b->columns[4], r, &failed);
    item.probe = cell(db, &b->columns[5], r, &failed);
    item.is_default = b->columns[6].valid[r] && b->columns[6].integers[r];
    if (failed || ds_vec_push(&out->items, &item) != DS_OK) {
        db_free(db, item.part); db_free(db, item.parent); db_free(db, item.strategy);
        db_free(db, item.keys); db_free(db, item.cond); db_free(db, item.probe);
        return db_alloc_error(db);
    }
    return DB_OK;
}

static void rows_free(db_t *db, rows_t *rows)
{
    row_t item;
    while (ds_vec_size(&rows->items)) {
        ds_vec_pop(&rows->items, &item);
        db_free(db, item.part); db_free(db, item.parent); db_free(db, item.strategy);
        db_free(db, item.keys); db_free(db, item.cond); db_free(db, item.probe);
    }
    ds_vec_destroy(&rows->items);
}

/* Rows of ".partitions" where column = key. */
static db_status_t select_rows(db_t *db, const char *column, const char *key, rows_t *out)
{
    db_sql_text_t b;
    db_status_t status;
    ds_vec_init(&out->items, sizeof(row_t), &db->context);
    if (!db_partitions_present(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT part, parent, strategy, keys, cond, probe, is_default FROM " HIDDEN_PARTITIONS " WHERE ");
    db_sql_put(&b, column);
    db_sql_put(&b, " = ");
    db_sql_quoted(&b, key, '\'');
    db_sql_put(&b, " ORDER BY part");
    status = b.failed ? db_alloc_error(db) : db_sql_run(db, b.data, 1, collect, out);
    db_free(db, b.data);
    return status;
}

/* The partitioned table's row, if key names one. */
static db_status_t parent_row(db_t *db, const char *key, rows_t *out)
{
    db_status_t status;
    size_t i;
    row_t item;
    status = select_rows(db, "part", key, out);
    for (i = 0; status == DB_OK && i < ds_vec_size(&out->items); i++) {
        item = *(row_t *)ds_vec_at(&out->items, i);
        if (item.parent) {
            /* A partition, not a partitioned table. */
            rows_free(db, out);
            ds_vec_init(&out->items, sizeof(row_t), &db->context);
            break;
        }
    }
    return status;
}

int db_is_partitioned(db_t *db, const char *key)
{
    rows_t rows;
    int found;
    if (!key || !db_partitions_present(db)) return 0;
    if (parent_row(db, key, &rows) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    found = ds_vec_size(&rows.items) > 0;
    rows_free(db, &rows);
    return found;
}

int db_is_partition(db_t *db, const char *key)
{
    rows_t rows;
    int found;
    if (!key || !db_partitions_present(db)) return 0;
    if (select_rows(db, "part", key, &rows) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    found = ds_vec_size(&rows.items) && ((row_t *)ds_vec_at(&rows.items, 0))->parent != NULL;
    rows_free(db, &rows);
    return found;
}

/* (c1) OR (c2) ... over the non-default partitions; *has_default. */
static void any_partition(db_sql_text_t *b, const rows_t *children, int *has_default)
{
    const row_t *item;
    size_t i, n;
    *has_default = 0;
    db_sql_put(b, "COALESCE(");
    for (i = n = 0; i < ds_vec_size(&children->items); i++) {
        item = (const row_t *)ds_vec_at((ds_vec_t *)&children->items, i);
        if (item->is_default) { *has_default = 1; continue; }
        if (!item->cond) continue;
        if (n++) db_sql_put(b, " OR ");
        db_sql_put(b, "(");
        db_sql_put(b, item->cond);
        db_sql_put(b, ")");
    }
    if (!n) db_sql_put(b, "FALSE");
    db_sql_put(b, ", FALSE)");
}

/* What a row written to the partitioned table must satisfy: NULL when it
 * is no partitioned table or a DEFAULT partition takes any row. */
db_status_t db_partition_membership(db_t *db, const char *key, char **out)
{
    rows_t parent, children;
    db_sql_text_t b;
    db_status_t status;
    int has_default;
    *out = NULL;
    status = parent_row(db, key, &parent);
    if (status != DB_OK || !ds_vec_size(&parent.items)) {
        rows_free(db, &parent);
        return status;
    }
    rows_free(db, &parent);
    status = select_rows(db, "parent", key, &children);
    if (status == DB_OK) {
        memset(&b, 0, sizeof(b));
        b.db = db;
        any_partition(&b, &children, &has_default);
        if (b.failed) status = db_alloc_error(db);
        else if (has_default) db_free(db, b.data);
        else *out = b.data;
    }
    rows_free(db, &children);
    return status;
}

/* ---- views --------------------------------------------------------------- */

/* A partition's view, made (again when replace): its parent's columns as
 * they are now, its condition, the DEFAULT's from the others'. */
static db_status_t make_view(db_t *db, const char *child, const char *parent, const char *cond, int is_default,
                             int replace)
{
    db_sql_text_t b;
    rows_t children;
    db_status_t status;
    int has_default;
    if (strchr(child, '#')) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = DB_OK;
    if (replace) {
        db_sql_put(&b, "DROP VIEW IF EXISTS ");
        db_sql_qualified(&b, child);
        status = run(db, &b);
    }
    if (status != DB_OK) {
        db_free(db, b.data);
        return status;
    }
    db_sql_put(&b, "CREATE VIEW ");
    db_sql_qualified(&b, child);
    db_sql_put(&b, " AS SELECT * FROM ");
    db_sql_qualified(&b, parent);
    db_sql_put(&b, " WHERE ");
    if (is_default) {
        status = select_rows(db, "parent", parent, &children);
        if (status == DB_OK) {
            db_sql_put(&b, "NOT ");
            any_partition(&b, &children, &has_default);
        }
        rows_free(db, &children);
    } else db_sql_put(&b, cond);
    db_sql_put(&b, " WITH CHECK OPTION");
    if (status == DB_OK) status = run(db, &b);
    db_free(db, b.data);
    return status;
}

/* Every partition's view made again: the parent's columns changed, or a
 * partition came or went (the DEFAULT's condition). */
static db_status_t refresh(db_t *db, const char *parent, int every)
{
    rows_t children;
    const row_t *item;
    db_status_t status;
    size_t i;
    status = select_rows(db, "parent", parent, &children);
    for (i = 0; status == DB_OK && i < ds_vec_size(&children.items); i++) {
        item = (const row_t *)ds_vec_at(&children.items, i);
        if (every || item->is_default) status = make_view(db, item->part, parent, item->cond, item->is_default, 1);
    }
    rows_free(db, &children);
    db->resolution_serial++;
    return status;
}

/* ---- bounds -------------------------------------------------------------- */

/* The key columns' names (quoted) and types. */
typedef struct keys {
    size_t count;
    char names[DB_MAX_COLUMNS][136];
    char types[DB_MAX_COLUMNS][96];
} keys_t;

static db_status_t read_keys(db_t *db, const char *parent, const char *text, keys_t *k)
{
    db_table_t **found;
    const char *key;
    const db_column_t *c = NULL;
    char name[128];
    size_t at, start, end, n, i, depth;
    int quote;
    key = parent;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    k->count = 0;
    at = 0;
    while (text[at]) {
        /* One key: to a comma outside parentheses and quotes. */
        while (text[at] == ' ' || text[at] == ',') at++;
        if (!text[at]) break;
        start = at;
        depth = 0;
        quote = 0;
        while (text[at] && (quote || depth || text[at] != ',')) {
            if (quote) { if (text[at] == quote) quote = 0; }
            else if (text[at] == '"' || text[at] == '\'') quote = text[at];
            else if (text[at] == '(') depth++;
            else if (text[at] == ')' && depth) depth--;
            at++;
        }
        end = at;
        while (end > start && text[end - 1] == ' ') end--;
        if (k->count == DB_MAX_COLUMNS) return db_fail(db, DB_LIMIT, 0, "too many partition key columns");
        if (end - start >= sizeof(k->names[0])) return db_fail(db, DB_LIMIT, 0, "partition key too long");
        memcpy(k->names[k->count], text + start, end - start);
        k->names[k->count][end - start] = '\0';
        k->types[k->count][0] = '\0';
        /* A column ("name" or name): its type casts the bounds. An
         * expression (MySQL's YEAR(d)) takes them as they are. */
        n = 0;
        if (text[start] == '"') {
            for (i = start + 1; i < end && n < sizeof(name) - 1; i++) {
                if (text[i] == '"') {
                    if (i + 1 < end && text[i + 1] == '"') { name[n++] = '"'; i++; continue; }
                    break;
                }
                name[n++] = text[i];
            }
            name[n] = '\0';
        } else {
            for (i = start; i < end && n < sizeof(name) - 1 &&
                 ((text[i] >= 'a' && text[i] <= 'z') || (text[i] >= '0' && text[i] <= '9') || text[i] == '_' ||
                  (text[i] >= 'A' && text[i] <= 'Z')); i++)
                name[n++] = (char)(text[i] >= 'A' && text[i] <= 'Z' ? text[i] + 32 : text[i]);
            name[n] = '\0';
            if (i != end) n = 0;
        }
        if (n) {
            for (i = 0; i < ds_vec_size(&(*found)->columns); i++) {
                c = (const db_column_t *)ds_vec_at(&(*found)->columns, i);
                if (!strcmp(c->name, name)) break;
            }
            if (i == ds_vec_size(&(*found)->columns))
                return db_fail_state(db, "42703", DB_NOT_FOUND, 0, "unknown partition key column");
            db_column_type_sql(c, k->types[k->count]);
        }
        k->count++;
    }
    if (!k->count) return db_fail_state(db, "42P16", DB_SYNTAX, 0, "a partitioned table needs a key");
    return DB_OK;
}

static int is_word(const char *v, const char *word)
{
    return !strcmp(v, word);
}

static void put_cast(db_sql_text_t *b, const char *value, const char *type)
{
    if (!*type) {
        db_sql_put(b, "(");
        db_sql_put(b, value);
        db_sql_put(b, ")");
        return;
    }
    db_sql_put(b, "CAST(");
    db_sql_put(b, value);
    db_sql_put(b, " AS ");
    db_sql_put(b, type);
    db_sql_put(b, ")");
}

/* One side of a range, over the first width keys: (k1, k2) op (v1, v2). */
static void put_side(db_sql_text_t *b, const keys_t *k, char **values, size_t width, const char *op)
{
    size_t i;
    if (width > 1) db_sql_put(b, "(");
    for (i = 0; i < width; i++) {
        if (i) db_sql_put(b, ", ");
        db_sql_put(b, k->names[i]);
    }
    if (width > 1) db_sql_put(b, ")");
    db_sql_put(b, op);
    if (width > 1) db_sql_put(b, "(");
    for (i = 0; i < width; i++) {
        if (i) db_sql_put(b, ", ");
        put_cast(b, values[i], k->types[i]);
    }
    if (width > 1) db_sql_put(b, ")");
}

/* The condition a bound means, and its probe. values: RANGE's FROM then TO
 * values (MINVALUE and MAXVALUE as those words), LIST's values, HASH's
 * modulus and remainder. */
static db_status_t bound_cond(db_t *db, const keys_t *k, const char *strategy, char **values, size_t count,
                              db_sql_text_t *cond, db_sql_text_t *probe)
{
    size_t i, n, width;
    if (!strcmp(strategy, "RANGE")) {
        char **from, **to;
        int lower, upper, empty;
        if (count != 2 * k->count)
            return db_fail_state(db, "42P16", DB_SYNTAX, 0, "a range bound has a value for each key column");
        from = values;
        to = values + k->count;
        /* A side stops at its first MINVALUE or MAXVALUE. */
        for (width = 0; width < k->count && !is_word(from[width], "MINVALUE") && !is_word(from[width], "MAXVALUE");
             width++) {}
        lower = width > 0;
        empty = !lower && is_word(from[0], "MAXVALUE");
        db_sql_put(cond, "(");
        n = 0;
        if (lower) {
            int expressions;
            put_side(cond, k, from, width, width < k->count && is_word(from[width], "MAXVALUE") ? " > " : " >= ");
            n++;
            /* The probe: the smallest row of the range ("?" when a key is
             * an expression, which no probe row can name). */
            for (i = expressions = 0; i < k->count; i++) if (!k->types[i][0]) expressions = 1;
            if (expressions) db_sql_put(probe, "?");
            for (i = 0; i < width && !expressions; i++) {
                if (i) db_sql_put(probe, ", ");
                put_cast(probe, from[i], k->types[i]);
                db_sql_put(probe, " AS ");
                db_sql_put(probe, k->names[i]);
            }
        }
        for (width = 0; width < k->count && !is_word(to[width], "MINVALUE") && !is_word(to[width], "MAXVALUE");
             width++) {}
        upper = width > 0;
        if (upper) {
            if (n++) db_sql_put(cond, " AND ");
            put_side(cond, k, to, width, width < k->count && is_word(to[width], "MAXVALUE") ? " <= " : " < ");
        } else if (is_word(to[0], "MINVALUE")) empty = 1;
        if (empty) {
            if (n++) db_sql_put(cond, " AND ");
            db_sql_put(cond, "FALSE");
        }
        if (!n) {
            /* MINVALUE to MAXVALUE: every row with its keys. */
            for (i = 0; i < k->count; i++) {
                if (i) db_sql_put(cond, " AND ");
                db_sql_put(cond, k->names[i]);
                db_sql_put(cond, " IS NOT NULL");
            }
        }
        db_sql_put(cond, ")");
    } else if (!strcmp(strategy, "LIST")) {
        int null;
        if (k->count != 1) return db_fail_state(db, "42P16", DB_SYNTAX, 0, "LIST partitioning takes one column");
        null = 0;
        db_sql_put(cond, "(");
        for (i = n = 0; i < count; i++) {
            if (is_word(values[i], "NULL")) { null = 1; continue; }
            if (!n++) {
                db_sql_put(cond, k->names[0]);
                db_sql_put(cond, " IN (");
            } else db_sql_put(cond, ", ");
            put_cast(cond, values[i], k->types[0]);
        }
        if (n) db_sql_put(cond, ")");
        if (null) {
            if (n) db_sql_put(cond, " OR ");
            db_sql_put(cond, k->names[0]);
            db_sql_put(cond, " IS NULL");
        }
        if (!n && !null) db_sql_put(cond, "FALSE");
        db_sql_put(cond, ")");
    } else {
        long modulus, remainder;
        char *end;
        if (count != 2) return db_fail_state(db, "42P16", DB_SYNTAX, 0, "a hash bound needs MODULUS and REMAINDER");
        modulus = strtol(values[0], &end, 10);
        remainder = *end ? -1 : strtol(values[1], &end, 10);
        if (modulus < 1 || modulus > 100000 || remainder < 0 || *end || remainder >= modulus)
            return db_fail_state(db, "42P16", DB_RANGE, 0,
                                 "a hash bound needs a positive MODULUS and a REMAINDER below it");
        /* A hash of the keys' text; NULL keys hash as empty strings. */
        db_sql_put(cond, "(MOD(CRC32(");
        for (i = 0; i < k->count; i++) {
            if (i) db_sql_put(cond, " || '|' || ");
            db_sql_put(cond, "COALESCE(CAST(");
            db_sql_put(cond, k->names[i]);
            db_sql_put(cond, " AS VARCHAR), '')");
        }
        {
            char numbers[64];
            sprintf(numbers, "), %ld) = %ld)", modulus, remainder);
            db_sql_put(cond, numbers);
            sprintf(numbers, "%ld %ld", modulus, remainder);
            db_sql_put(probe, numbers);
        }
    }
    return cond->failed || probe->failed ? db_alloc_error(db) : DB_OK;
}

typedef struct counted {
    long value;
} counted_t;

static db_status_t count_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    (void)db;
    if (b->columns[0].valid[r]) ((counted_t *)user)->value = b->columns[0].integers[r];
    return DB_OK;
}

static db_status_t count_query(db_t *db, db_sql_text_t *b, long *out)
{
    counted_t c;
    db_status_t status;
    c.value = 0;
    status = b->failed ? db_alloc_error(db) : db_sql_run(db, b->data, 1, count_row, &c);
    b->size = 0;
    if (b->data) b->data[0] = '\0';
    *out = c.value;
    return status;
}

/* Whether a probe row (a select list) satisfies a condition. */
static db_status_t probe_in(db_t *db, const char *probe, const char *cond, long *out)
{
    db_sql_text_t b;
    db_status_t status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT CAST(COUNT(*) AS INTEGER) FROM (SELECT ");
    db_sql_put(&b, probe);
    db_sql_put(&b, ") AS probe WHERE ");
    db_sql_put(&b, cond);
    status = count_query(db, &b, out);
    db_free(db, b.data);
    return status;
}

static long gcd(long a, long b)
{
    while (b) {
        long t;
        t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* Whether a new partition's bound overlaps an existing partition's: two
 * ranges overlap when the smaller start lies in the other range (a range
 * from MINVALUE starts below every other); lists when a value is in both;
 * hash buckets when the remainders agree modulo the moduli's greatest
 * common divisor. Also refuses an empty range. */
static db_status_t check_overlap(db_t *db, const char *strategy, const keys_t *k, char **values, size_t count,
                                 const char *cond, const char *probe, const rows_t *children)
{
    const row_t *item;
    db_sql_text_t one;
    long hits;
    size_t i, v;
    db_status_t status;
    status = DB_OK;
    /* Expression keys: no probe row names them, nothing is checked. */
    if (!strcmp(probe, "?") || (!strcmp(strategy, "LIST") && !k->types[0][0])) return DB_OK;
    if (!strcmp(strategy, "RANGE") && *probe) {
        status = probe_in(db, probe, cond, &hits);
        if (status == DB_OK && !hits)
            return db_fail_state(db, "42P17", DB_CONSTRAINT, 0, "the range bound is empty");
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&children->items); i++) {
        item = (const row_t *)ds_vec_at((ds_vec_t *)&children->items, i);
        if (item->is_default || !item->cond || (item->probe && !strcmp(item->probe, "?"))) continue;
        hits = 0;
        if (!strcmp(strategy, "RANGE")) {
            /* Both from MINVALUE overlap; else a start inside the other. */
            if (!*probe && (!item->probe || !*item->probe)) hits = 1;
            if (!hits && *probe) status = probe_in(db, probe, item->cond, &hits);
            if (status == DB_OK && !hits && item->probe && *item->probe) status = probe_in(db, item->probe, cond, &hits);
        } else if (!strcmp(strategy, "LIST")) {
            memset(&one, 0, sizeof(one));
            one.db = db;
            for (v = 0; status == DB_OK && !hits && v < count; v++) {
                one.size = 0;
                if (one.data) one.data[0] = '\0';
                if (is_word(values[v], "NULL")) db_sql_put(&one, "CAST(NULL AS ");
                else {
                    db_sql_put(&one, "CAST(");
                    db_sql_put(&one, values[v]);
                    db_sql_put(&one, " AS ");
                }
                db_sql_put(&one, k->types[0]);
                db_sql_put(&one, ") AS ");
                db_sql_put(&one, k->names[0]);
                status = one.failed ? db_alloc_error(db) : probe_in(db, one.data, item->cond, &hits);
            }
            db_free(db, one.data);
        } else if (item->probe) {
            long m1, r1, m2, r2, g;
            m1 = r1 = m2 = r2 = 0;
            sscanf(probe, "%ld %ld", &m1, &r1);
            sscanf(item->probe, "%ld %ld", &m2, &r2);
            if (m1 > 0 && m2 > 0) {
                if ((m1 % m2) && (m2 % m1))
                    return db_fail_state(db, "42P17", DB_CONSTRAINT, 0,
                                         "every hash partition modulus must be a factor of the next larger one");
                g = gcd(m1, m2);
                hits = r1 % g == r2 % g;
            }
        }
        if (status == DB_OK && hits)
            return db_fail_state(db, "42P17", DB_CONSTRAINT, 0, "the partition would overlap another partition");
    }
    return status;
}

/* ---- statements ---------------------------------------------------------- */

/* CREATE TABLE ... PARTITION OF, and ATTACH PARTITION: a partition with
 * its bound (none for DEFAULT). */
static db_status_t add_partition(db_stmt_t *s, const char *strategy, const char *keys)
{
    db_t *db;
    db_sql_text_t b, cond, probe;
    rows_t children;
    keys_t k;
    db_table_t **found;
    const char *key;
    db_status_t status;
    long outside;
    size_t i;
    int has_default;
    db = s->db;
    memset(&b, 0, sizeof(b));
    b.db = db;
    memset(&cond, 0, sizeof(cond));
    cond.db = db;
    memset(&probe, 0, sizeof(probe));
    probe.db = db;
    db_sql_put(&probe, "");
    status = select_rows(db, "parent", s->partition_parent, &children);
    if (status == DB_OK && s->partition_default) {
        for (i = 0; i < ds_vec_size(&children.items); i++)
            if (((row_t *)ds_vec_at(&children.items, i))->is_default)
                status = db_fail_state(db, "42P17", DB_CONSTRAINT, 0, "the table already has a DEFAULT partition");
    } else if (status == DB_OK) {
        if (!strcmp(strategy, "HASH") != (s->partition_kind == 3) || !strcmp(strategy, "LIST") != (s->partition_kind == 2))
            status = db_fail_state(db, "42P16", DB_SYNTAX, 0, "the bound does not match the partitioning strategy");
        if (status == DB_OK) status = read_keys(db, s->partition_parent, keys, &k);
        if (status == DB_OK)
            status = bound_cond(db, &k, strategy, s->partition_values, s->partition_value_count, &cond, &probe);
        if (status == DB_OK)
            status = check_overlap(db, strategy, &k, s->partition_values, s->partition_value_count, cond.data,
                                   probe.data ? probe.data : "", &children);
    }
    key = s->table_name;
    found = status == DB_OK ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    if (status == DB_OK && s->partition_action == DB_PARTITION_OF && found)
        status = db_fail_state(db, "42P07", DB_CONSTRAINT, 0, "a table of that name exists");
    if (status == DB_OK && s->partition_action == DB_PARTITION_ATTACH) {
        /* The table's rows move into the partitioned table: every one must
         * be within the bound. */
        if (!found || (*found)->view_text || (*found)->sequence || db_is_partition(db, s->table_name) ||
            db_is_partitioned(db, s->table_name))
            status = db_fail(db, DB_NOT_FOUND, 0, "unknown table");
        if (status == DB_OK) status = db_check_owner(db, s->table_name);
        if (status == DB_OK) {
            memset(&b, 0, sizeof(b));
            b.db = db;
            db_sql_put(&b, "SELECT CAST(COUNT(*) AS INTEGER) FROM ");
            db_sql_qualified(&b, s->table_name);
            db_sql_put(&b, " WHERE NOT ");
            if (s->partition_default) {
                any_partition(&b, &children, &has_default);
                b.size = 0;
                db_sql_put(&b, "SELECT CAST(COUNT(*) AS INTEGER) FROM ");
                db_sql_qualified(&b, s->table_name);
                db_sql_put(&b, " WHERE ");
                any_partition(&b, &children, &has_default);
            } else {
                db_sql_put(&b, "COALESCE(");
                db_sql_put(&b, cond.data);
                db_sql_put(&b, ", FALSE)");
            }
            status = count_query(db, &b, &outside);
            if (status == DB_OK && outside)
                status = db_fail_state(db, "23514", DB_CONSTRAINT, 0,
                                       "a row of the table is outside the partition's bound");
        }
        if (status == DB_OK) {
            db_sql_put(&b, "INSERT INTO ");
            db_sql_qualified(&b, s->partition_parent);
            db_sql_put(&b, " SELECT * FROM ");
            db_sql_qualified(&b, s->table_name);
            status = run(db, &b);
        }
        if (status == DB_OK) {
            db_sql_put(&b, "DROP TABLE ");
            db_sql_qualified(&b, s->table_name);
            status = run(db, &b);
        }
    }
    if (status == DB_OK) {
        db_sql_put(&b, "INSERT INTO " HIDDEN_PARTITIONS " VALUES (");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, s->partition_parent, '\'');
        db_sql_put(&b, ", NULL, NULL, ");
        db_sql_quoted(&b, s->partition_bound ? s->partition_bound : "DEFAULT", '\'');
        db_sql_put(&b, ", ");
        if (cond.data) db_sql_quoted(&b, cond.data, '\'');
        else db_sql_put(&b, "NULL");
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, probe.data ? probe.data : "", '\'');
        db_sql_put(&b, s->partition_default ? ", TRUE)" : ", FALSE)");
        status = run(db, &b);
    }
    if (status == DB_OK) status = make_view(db, s->table_name, s->partition_parent, cond.data, s->partition_default, 0);
    if (status == DB_OK) status = refresh(db, s->partition_parent, 0);
    rows_free(db, &children);
    db_free(db, b.data);
    db_free(db, cond.data);
    db_free(db, probe.data);
    return status;
}

/* DETACH, DROP and TRUNCATE of a partition: its rows go (DETACH: into a
 * table of its name). */
static db_status_t remove_partition(db_stmt_t *s, const row_t *part)
{
    db_t *db;
    db_sql_text_t b, cond;
    rows_t children;
    db_status_t status;
    int has_default;
    db = s->db;
    memset(&b, 0, sizeof(b));
    b.db = db;
    memset(&cond, 0, sizeof(cond));
    cond.db = db;
    status = DB_OK;
    if (part->is_default) {
        status = select_rows(db, "parent", part->parent, &children);
        if (status == DB_OK) {
            db_sql_put(&cond, "NOT ");
            any_partition(&cond, &children, &has_default);
        }
        rows_free(db, &children);
    } else db_sql_put(&cond, part->cond ? part->cond : "FALSE");
    if (status == DB_OK && cond.failed) status = db_alloc_error(db);
    if (status == DB_OK && s->partition_action != DB_PARTITION_TRUNCATE && !strchr(part->part, '#')) {
        db_sql_put(&b, "DROP VIEW ");
        db_sql_qualified(&b, part->part);
        status = run(db, &b);
    }
    if (status == DB_OK && s->partition_action == DB_PARTITION_DETACH) {
        db_sql_put(&b, "CREATE TABLE ");
        db_sql_qualified(&b, part->part);
        db_sql_put(&b, " (LIKE ");
        db_sql_qualified(&b, part->parent);
        db_sql_put(&b, " INCLUDING DEFAULTS)");
        status = run(db, &b);
        if (status == DB_OK) {
            db_sql_put(&b, "INSERT INTO ");
            db_sql_qualified(&b, part->part);
            db_sql_put(&b, " SELECT * FROM ");
            db_sql_qualified(&b, part->parent);
            db_sql_put(&b, " WHERE ");
            db_sql_put(&b, cond.data);
            status = run(db, &b);
        }
    }
    if (status == DB_OK) {
        db_sql_put(&b, "DELETE FROM ");
        db_sql_qualified(&b, part->parent);
        db_sql_put(&b, " WHERE ");
        db_sql_put(&b, cond.data);
        status = run(db, &b);
    }
    if (status == DB_OK && s->partition_action != DB_PARTITION_TRUNCATE) {
        db_sql_put(&b, "DELETE FROM " HIDDEN_PARTITIONS " WHERE part = ");
        db_sql_quoted(&b, part->part, '\'');
        status = run(db, &b);
        if (status == DB_OK) status = refresh(db, part->parent, 0);
    }
    db_free(db, b.data);
    db_free(db, cond.data);
    return status;
}

/* The partition statements (ST_PARTITION). */
db_status_t db_partition(db_stmt_t *s)
{
    db_t *db;
    rows_t rows;
    const row_t *item;
    db_status_t status;
    db = s->db;
    status = ensure(db);
    if (status != DB_OK) return status;
    if (s->partition_action == DB_PARTITION_OF || s->partition_action == DB_PARTITION_ATTACH) {
        status = parent_row(db, s->partition_parent, &rows);
        if (status == DB_OK && !ds_vec_size(&rows.items))
            status = db_fail_state(db, "42809", DB_TYPE, 0, "the table is not partitioned");
        if (status == DB_OK) status = db_check_owner(db, s->partition_parent);
        if (status == DB_OK) {
            item = (const row_t *)ds_vec_at(&rows.items, 0);
            status = add_partition(s, item->strategy, item->keys);
        }
        rows_free(db, &rows);
    } else {
        char name[200];
        const char *part;
        part = s->table_name;
        if (s->mysql_partition_name) {
            /* MySQL's ALTER TABLE t {DROP | TRUNCATE} PARTITION p. */
            sprintf(name, "%.127s#%.63s", s->table_name, s->mysql_partition_name);
            part = name;
        }
        status = select_rows(db, "part", part, &rows);
        item = status == DB_OK && ds_vec_size(&rows.items) ? (const row_t *)ds_vec_at(&rows.items, 0) : NULL;
        if (status == DB_OK && (!item || !item->parent)) status = db_fail(db, DB_NOT_FOUND, 0, "unknown partition");
        if (status == DB_OK && s->partition_parent && strcmp(s->partition_parent, item->parent))
            status = db_fail_state(db, "42P01", DB_NOT_FOUND, 0, "the table is not a partition of that table");
        if (status == DB_OK) status = db_check_owner(db, item->parent);
        if (status == DB_OK) status = remove_partition(s, item);
        rows_free(db, &rows);
    }
    if (status == DB_OK) db->resolution_serial++;
    return status;
}

/* CREATE TABLE ... PARTITION BY, once the table is made: its row, then
 * MySQL's partitions, each a row without a view. */
db_status_t db_partition_table(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b, cond, probe;
    keys_t k;
    db_status_t status;
    size_t i, n, first;
    char name[200];
    db = s->db;
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = read_keys(db, s->table_name, s->partition_keys, &k);
    if (status == DB_OK) {
        db_sql_put(&b, "INSERT INTO " HIDDEN_PARTITIONS " VALUES (");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, ", NULL, ");
        db_sql_quoted(&b, s->partition_strategy, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, s->partition_keys, '\'');
        db_sql_put(&b, ", NULL, NULL, NULL, FALSE)");
        status = run(db, &b);
    }
    for (i = 0; status == DB_OK && i < s->mysql_partition_count; i++) {
        first = s->mysql_partition_first[i];
        n = (i + 1 < s->mysql_partition_count ? s->mysql_partition_first[i + 1] : s->partition_value_count) - first;
        memset(&cond, 0, sizeof(cond));
        cond.db = db;
        memset(&probe, 0, sizeof(probe));
        probe.db = db;
        if (!s->mysql_partition_default[i])
            status = bound_cond(db, &k, s->partition_strategy, s->partition_values + first, n, &cond, &probe);
        if (status == DB_OK) {
            /* A MySQL partition keeps its position and VALUES as written. */
            char position[24];
            sprintf(name, "%.127s#%.63s", s->table_name, s->mysql_partition_names[i]);
            sprintf(position, "%lu", (unsigned long)i);
            db_sql_put(&b, "INSERT INTO " HIDDEN_PARTITIONS " VALUES (");
            db_sql_quoted(&b, name, '\'');
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, s->table_name, '\'');
            db_sql_put(&b, ", NULL, ");
            db_sql_quoted(&b, position, '\'');
            db_sql_put(&b, ", ");
            if (s->mysql_partition_bounds && s->mysql_partition_bounds[i])
                db_sql_quoted(&b, s->mysql_partition_bounds[i], '\'');
            else db_sql_put(&b, "NULL");
            db_sql_put(&b, ", ");
            if (cond.data) db_sql_quoted(&b, cond.data, '\'');
            else db_sql_put(&b, "NULL");
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, probe.data ? probe.data : "", '\'');
            db_sql_put(&b, s->mysql_partition_default[i] ? ", TRUE)" : ", FALSE)");
            status = run(db, &b);
        }
        db_free(db, cond.data);
        db_free(db, probe.data);
    }
    db_free(db, b.data);
    db->resolution_serial++;
    return status;
}

/* After DROP TABLE, RENAME, or a column change of a partitioned table:
 * its partitions go, follow it, or have their views made again. */
db_status_t db_partition_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    if (!db_partitions_present(db) || !s->table_name) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = DB_OK;
    if (s->kind == ST_DROP) {
        db_sql_put(&b, "DELETE FROM " HIDDEN_PARTITIONS " WHERE part = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " OR parent = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = run(db, &b);
    } else if (s->kind == ST_RENAME_TABLE && s->new_name) {
        db_sql_put(&b, "UPDATE " HIDDEN_PARTITIONS " SET part = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE part = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = run(db, &b);
        if (status == DB_OK) {
            db_sql_put(&b, "UPDATE " HIDDEN_PARTITIONS " SET parent = ");
            db_sql_quoted(&b, s->new_name, '\'');
            db_sql_put(&b, " WHERE parent = ");
            db_sql_quoted(&b, s->table_name, '\'');
            status = run(db, &b);
        }
        if (status == DB_OK && db_is_partitioned(db, s->new_name)) status = refresh(db, s->new_name, 1);
    } else if (db_is_partitioned(db, s->table_name)) status = refresh(db, s->table_name, 1);
    db_free(db, b.data);
    db->resolution_serial++;
    return status;
}

/* DROP TABLE of a partitioned table drops its partitions' views first. */
db_status_t db_partition_drop_views(db_t *db, const char *parent)
{
    rows_t children;
    const row_t *item;
    db_sql_text_t b;
    db_status_t status;
    size_t i;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = select_rows(db, "parent", parent, &children);
    for (i = 0; status == DB_OK && i < ds_vec_size(&children.items); i++) {
        item = (const row_t *)ds_vec_at(&children.items, i);
        if (strchr(item->part, '#')) continue;
        db_sql_put(&b, "DROP VIEW IF EXISTS ");
        db_sql_qualified(&b, item->part);
        status = run(db, &b);
    }
    rows_free(db, &children);
    db_free(db, b.data);
    return status;
}

static db_status_t bound_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    char **out;
    out = (char **)user;
    if (*out || !b->columns[0].valid[r]) return DB_OK;
    *out = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    return *out ? DB_OK : db_alloc_error(db);
}

/* A catalog key as a name: "schema"."name" for another schema's. */
static void put_name_key(db_sql_text_t *b, const char *key)
{
    size_t n;
    n = db_schema_length(key);
    if (n) db_sql_qualified(b, key);
    else db_sql_quoted(b, key, '"');
}

/* SHOW CREATE TABLE: a partitioned table's PARTITION BY clause, appended. */
typedef struct mysql_parts {
    size_t count, capacity;
    char **names, **bounds;
} mysql_parts_t;

static db_status_t mysql_part_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    mysql_parts_t *parts;
    parts = (mysql_parts_t *)user;
    if (!b->columns[0].valid[r] || !b->columns[1].valid[r]) return DB_OK;
    if (parts->count == parts->capacity) {
        size_t capacity;
        char **names, **bounds;
        capacity = parts->capacity ? 2 * parts->capacity : 8;
        names = (char **)db_calloc(db, capacity, sizeof(char *));
        bounds = (char **)db_calloc(db, capacity, sizeof(char *));
        if (!names || !bounds) {
            db_free(db, names);
            db_free(db, bounds);
            return db_alloc_error(db);
        }
        if (parts->count) {
            memcpy(names, parts->names, parts->count * sizeof(char *));
            memcpy(bounds, parts->bounds, parts->count * sizeof(char *));
        }
        db_free(db, parts->names);
        db_free(db, parts->bounds);
        parts->names = names;
        parts->bounds = bounds;
        parts->capacity = capacity;
    }
    parts->names[parts->count] = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    parts->bounds[parts->count] = db_copy(db, b->columns[1].texts[r].data, b->columns[1].texts[r].size);
    if (!parts->names[parts->count] || !parts->bounds[parts->count]) {
        db_free(db, parts->names[parts->count]);
        db_free(db, parts->bounds[parts->count]);
        return db_alloc_error(db);
    }
    parts->count++;
    return DB_OK;
}

db_status_t db_partition_clause(db_t *db, const char *key, db_sql_text_t *b)
{
    rows_t rows;
    const row_t *item;
    db_status_t status;
    if (!db_partitions_present(db)) return DB_OK;
    status = parent_row(db, key, &rows);
    if (status == DB_OK && ds_vec_size(&rows.items)) {
        item = (const row_t *)ds_vec_at(&rows.items, 0);
        db_sql_put(b, " PARTITION BY ");
        db_sql_put(b, item->strategy);
        db_sql_put(b, " (");
        db_sql_put(b, item->keys);
        db_sql_put(b, ")");
    }
    rows_free(db, &rows);
    if (status == DB_OK) {
        /* MySQL's partitions, in their order: (PARTITION p VALUES ..., ...). */
        db_sql_text_t q;
        mysql_parts_t parts;
        size_t i;
        memset(&q, 0, sizeof(q));
        q.db = db;
        memset(&parts, 0, sizeof(parts));
        db_sql_put(&q, "SELECT part, bound FROM " HIDDEN_PARTITIONS " WHERE parent = ");
        db_sql_quoted(&q, key, '\'');
        db_sql_put(&q, " AND bound IS NOT NULL AND keys IS NOT NULL ORDER BY CAST(keys AS INTEGER)");
        status = q.failed ? db_alloc_error(db) : db_sql_run(db, q.data, 1, mysql_part_row, &parts);
        db_free(db, q.data);
        for (i = 0; status == DB_OK && i < parts.count; i++) {
            const char *hash;
            hash = strchr(parts.names[i], '#');
            db_sql_put(b, i ? ",\n  PARTITION " : " (\n  PARTITION ");
            db_sql_quoted(b, hash ? hash + 1 : parts.names[i], '"');
            db_sql_put(b, " ");
            db_sql_put(b, parts.bounds[i]);
        }
        if (status == DB_OK && parts.count) db_sql_put(b, "\n)");
        for (i = 0; i < parts.count; i++) {
            db_free(db, parts.names[i]);
            db_free(db, parts.bounds[i]);
        }
        db_free(db, parts.names);
        db_free(db, parts.bounds);
    }
    return status;
}

/* SHOW CREATE TABLE of a partition: CREATE TABLE ... PARTITION OF parent
 * and its bound as written. *found: it is one. */
db_status_t db_partition_show(db_t *db, const char *key, db_sql_text_t *b, int *found)
{
    db_sql_text_t q;
    rows_t rows;
    const row_t *item;
    db_status_t status;
    char *bound;
    *found = 0;
    if (!db_partitions_present(db)) return DB_OK;
    status = select_rows(db, "part", key, &rows);
    item = status == DB_OK && ds_vec_size(&rows.items) ? (const row_t *)ds_vec_at(&rows.items, 0) : NULL;
    if (item && item->parent) {
        memset(&q, 0, sizeof(q));
        q.db = db;
        bound = NULL;
        db_sql_put(&q, "SELECT bound FROM " HIDDEN_PARTITIONS " WHERE part = ");
        db_sql_quoted(&q, key, '\'');
        status = q.failed ? db_alloc_error(db) : db_sql_run(db, q.data, 1, bound_row, &bound);
        db_free(db, q.data);
        if (status == DB_OK) {
            *found = 1;
            db_sql_put(b, "CREATE TABLE ");
            put_name_key(b, key);
            db_sql_put(b, " PARTITION OF ");
            put_name_key(b, item->parent);
            db_sql_put(b, " ");
            db_sql_put(b, bound ? bound : "DEFAULT");
        }
        db_free(db, bound);
    }
    rows_free(db, &rows);
    return status;
}
