/* Incremental materialized views: views kept current from each change to
 * the tables they read, not by running their queries again.
 *
 *   CREATE INCREMENTAL MATERIALIZED VIEW by_region AS
 *     SELECT region, COUNT(*) AS n, SUM(amount) AS total, AVG(amount) AS mean,
 *            MAX(amount) AS top
 *     FROM sales JOIN shops ON sales.shop = shops.id
 *     WHERE amount > 0 GROUP BY region;
 *
 * The view is a materialized view (matview.c) whose table has hidden
 * columns after its own, which only the engine reads:
 *
 *   a grouped query: its GROUP BY expressions (".k1"...), the rows of each
 *     group (".n"), and for SUM and AVG the count of their values (".c<i>",
 *     <i> the column's place) and for AVG their sum (".s<i>");
 *   SELECT DISTINCT: how many rows each of its rows stands for (".n");
 *   any other query: the ROW_ID of the row of each table each of its rows
 *     was made from (".r1"...).
 *
 * A statement that changes one of the tables keeps the view once its own
 * changes and cascades are done and before AFTER triggers run, in its own
 * transaction. The journal since the statement began gives each table's
 * rows before and after: a row's first image there and its slot's now.
 * The view's query then runs over those rows in place of the table: a
 * shadow table, which binds instead of the table while the query is
 * prepared (plan.c). The other tables are read as they are.
 *
 *   rows: every row of the view made from a changed row goes (by ROW_ID,
 *     through an index on the hidden column), and the query over each
 *     changed table's rows after puts back what they make now;
 *   groups: the groups of the query over the rows after add to the view's,
 *     over the rows before subtract. With more than one table changed, the
 *     terms of the product rule do: each subset of the changed tables, each
 *     table before or after, the others as they are, signed. COUNT, SUM and
 *     AVG adjust; MIN and MAX adjust to rows added; a group that lost its
 *     MIN or MAX, or has another aggregate, runs the query for that group
 *     alone. A group whose count reaches zero goes.
 *
 * A table the query reads twice is two tables here, each FROM item bound
 * to its shadow alone (by the item's name). An outer join is linear in
 * the tables it keeps every row of; a change to its NULL side runs the
 * whole query, as do TRUNCATE of a table and more than three tables of a
 * grouped view changed by one statement. The views are rows of the hidden
 * table ".incremental"; WITH NO DATA leaves a view unkept until REFRESH. */
#include "internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HIDDEN_KEY ".incremental"
#define HIDDEN "\".incremental\""
#define MAX_BASES 8
#define MAX_CHANGED 3
#define MASKS 64
#define FEW_IDS 64
#define ROW_PARAM ((size_t)-1)

enum { KIND_GROUPS = 1, KIND_DISTINCT, KIND_ROWS };
enum { ITEM_PLAIN, ITEM_COUNT_ALL, ITEM_COUNT, ITEM_SUM, ITEM_AVG, ITEM_MIN, ITEM_MAX, ITEM_OTHER };
enum { MARK_REDO = 1, MARK_AVERAGE = 2 };

/* While a view's statement is prepared: each table bound to its changed
 * rows, by the name its FROM item has when the view reads a table twice
 * (NULL: any). */
struct db_ivm_shadows {
    size_t count;
    db_table_t *from[MAX_BASES], *to[MAX_BASES];
    const char *name[MAX_BASES];
};

/* A row a statement touched: its first image in the journal (NULL when
 * it was new) and its image now (NULL when it is gone). */
typedef struct change {
    size_t position;
    unsigned long order, id;
    const db_value_t *before, *after;
} change_t;

typedef struct base {
    char *key;                     /* The table's catalog key. */
    char *name;                    /* Its name in the query, for ROW_ID(name). */
    db_table_t *table, *shadow;
    int nullable;                  /* An outer join's side that NULLs make up for: not kept row by row. */
    ds_vec_t changes;              /* change_t, by position, one per row. */
    size_t befores, afters;
    int whole;                     /* TRUNCATE or a rewrite of every row. */
} base_t;

typedef struct mark {
    unsigned long row;
    int flags;
} mark_t;

typedef struct rows {
    db_value_t *cells;
    int *signs;
    size_t count, capacity, width;
} rows_t;

typedef struct view {
    struct view *next;
    char *key, *query;
    unsigned long id;
    int kind, populated, global, redo, averages, broken;
    int self_join;                 /* A table read twice: its FROM items change one at a time. */
    int keeping;                   /* Its own writes reach views over it, not it. */
    char *list, *from, *where, *group;
    char *having;                  /* Its groups are those that meet it: each changed one is made again. */
    char *keys[DB_MAX_COLUMNS];
    size_t key_count;
    int item[DB_MAX_COLUMNS];
    char *args[DB_MAX_COLUMNS];
    size_t width, columns, key_at, n_at, r_at;
    size_t c_at[DB_MAX_COLUMNS], s_at[DB_MAX_COLUMNS];
    base_t bases[MAX_BASES];
    size_t base_count;
    db_table_t *table;
    db_stmt_t *delta[1 << MAX_BASES];
    db_stmt_t *restore[MAX_BASES], *forget[MAX_BASES], *forget_all[MAX_BASES];
    db_stmt_t *find[MASKS], *again[MASKS];
    db_stmt_t *more, *less, *put, *cut, *read, *write, *average, *count;
    size_t *more_plan, *less_plan;
    size_t more_params, less_params;
} view_t;

struct db_ivm {
    unsigned long ddl_serial, hidden_serial, serial;
    const void *hidden_source;
    int valid, busy;
    view_t *views;
};

/* ---- the hidden table --------------------------------------------------- */

/* Every data change asks, so the lookup holds until the schema changes. */
static db_table_t *hidden(db_t *db)
{
    const char *key;
    db_table_t **found;
    if (db->ivm_hidden_serial != db->ddl_serial + 1) {
        key = HIDDEN_KEY;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        db->ivm_hidden = found ? *found : NULL;
        db->ivm_hidden_serial = db->ddl_serial + 1;
    }
    return db->ivm_hidden;
}

int db_ivm_present(db_t *db)
{
    db_table_t *h;
    h = hidden(db);
    return h && ds_vec_size(&h->rows) > h->holes;
}

static db_status_t refuse(db_t *db, const char *what)
{
    char message[256];
    sprintf(message, "an incremental materialized view cannot have %.150s", what);
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, message);
}

static void text_init(db_t *db, db_sql_text_t *b)
{
    memset(b, 0, sizeof(*b));
    b->db = db;
}

static void put_number(db_sql_text_t *b, unsigned long n)
{
    char number[32];
    sprintf(number, "%lu", n);
    db_sql_put(b, number);
}

/* ---- reading the query's text ------------------------------------------ */

enum { T_END, T_WORD, T_QUOTED, T_STRING, T_NUMBER, T_OPEN, T_CLOSE, T_COMMA, T_PARAM, T_OTHER };

typedef struct token {
    int kind;
    size_t at, end;
} token_t;

static int word_char(int c)
{
    return isalnum(c) || c == '_' || c == '$' || c >= 0x80;
}

static size_t quoted_end(const char *s, size_t n, size_t i, char quote, int backslash)
{
    for (i++; i < n; i++) {
        if (backslash && s[i] == '\\' && i + 1 < n) { i++; continue; }
        if (s[i] != quote) continue;
        if (i + 1 < n && s[i + 1] == quote) { i++; continue; }
        return i + 1;
    }
    return n;
}

static token_t next_token(const char *s, size_t n, size_t *at)
{
    token_t t;
    size_t i;
    int c;
    i = *at;
    for (;;) {
        while (i < n && isspace((unsigned char)s[i])) i++;
        if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') {
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            int depth;
            for (depth = 1, i += 2; i < n && depth;) {
                if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') { depth++; i += 2; }
                else if (i + 1 < n && s[i] == '*' && s[i + 1] == '/') { depth--; i += 2; }
                else i++;
            }
            continue;
        }
        break;
    }
    t.at = i;
    t.kind = T_OTHER;
    if (i >= n) {
        t.kind = T_END;
        t.end = *at = n;
        return t;
    }
    c = (unsigned char)s[i];
    if (c == '\'') { t.kind = T_STRING; i = quoted_end(s, n, i, '\'', 0); }
    else if (c == '"') { t.kind = T_QUOTED; i = quoted_end(s, n, i, '"', 0); }
    else if ((c == 'e' || c == 'E') && i + 1 < n && s[i + 1] == '\'') {
        t.kind = T_STRING;
        i = quoted_end(s, n, i + 1, '\'', 1);
    } else if (c == '$' && i + 1 < n && isdigit((unsigned char)s[i + 1])) {
        t.kind = T_PARAM;
        for (i++; i < n && isdigit((unsigned char)s[i]); i++) {}
    } else if (c == '$') {
        size_t tag, length, j;
        for (tag = i + 1; tag < n && s[tag] != '$' && word_char((unsigned char)s[tag]); tag++) {}
        if (tag < n && s[tag] == '$') {
            length = tag + 1 - i;
            for (j = tag + 1; j + length <= n && memcmp(s + j, s + i, length); j++) {}
            t.kind = T_STRING;
            i = j + length <= n ? j + length : n;
        } else i++;
    } else if (c == '?') {
        t.kind = T_PARAM;
        i++;
    } else if (isdigit(c) || (c == '.' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) {
        t.kind = T_NUMBER;
        while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '.' ||
                         ((s[i] == '+' || s[i] == '-') && (s[i - 1] == 'e' || s[i - 1] == 'E')))) i++;
    } else if (word_char(c)) {
        t.kind = T_WORD;
        while (i < n && word_char((unsigned char)s[i])) i++;
        if (i - t.at == 1 && i < n && s[i] == '\'' && strchr("nNxXbB", c)) {
            t.kind = T_STRING;
            i = quoted_end(s, n, i, '\'', 0);
        }
    } else if (c == '(' || c == '[') { t.kind = T_OPEN; i++; }
    else if (c == ')' || c == ']') { t.kind = T_CLOSE; i++; }
    else if (c == ',') { t.kind = T_COMMA; i++; }
    else i++;
    t.end = *at = i;
    return t;
}

static int word_is(const char *s, const token_t *t, const char *word)
{
    size_t i, n;
    n = strlen(word);
    if (t->kind != T_WORD || t->end - t->at != n) return 0;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)s[t->at + i]) != word[i]) return 0;
    return 1;
}

static int listed(const char *s, const token_t *t, const char *const *words)
{
    for (; *words; words++)
        if (word_is(s, t, *words)) return 1;
    return 0;
}

/* The clauses of SELECT [DISTINCT] items FROM ... [WHERE ...] [GROUP BY ...]. */
typedef struct shape {
    int distinct;
    size_t items_at, items_end, from_at, from_end, where_at, where_end, group_at, group_end;
    size_t having_at, having_end;
    size_t elements;
    size_t element_at[DB_MAX_COLUMNS], element_end[DB_MAX_COLUMNS];
} shape_t;

static const char *const unsteady[] = {
    "random", "rand", "setseed", "uuid", "gen_random_uuid", "uuid_generate_v4", "newid", "nextval", "currval",
    "setval", "lastval", "current_user", "session_user", "current_role", "user", "system_user",
    "current_schema", "current_catalog", "current_path", NULL
};

static const char *closing_name(const char *s, const token_t *t)
{
    if (word_is(s, t, "having")) return "HAVING";
    if (word_is(s, t, "window") || word_is(s, t, "qualify")) return "WINDOW or QUALIFY";
    if (word_is(s, t, "order")) return "ORDER BY";
    if (word_is(s, t, "limit") || word_is(s, t, "offset") || word_is(s, t, "fetch")) return "LIMIT, OFFSET or FETCH";
    if (word_is(s, t, "union") || word_is(s, t, "intersect") || word_is(s, t, "except"))
        return "UNION, INTERSECT or EXCEPT";
    if (word_is(s, t, "for")) return "FOR UPDATE, FOR SYSTEM_TIME or FOR PORTION OF";
    if (word_is(s, t, "into")) return "INTO";
    return NULL;
}

static size_t trim_end(const char *s, size_t at, size_t end)
{
    while (end > at && isspace((unsigned char)s[end - 1])) end--;
    return end;
}

static size_t trim_at(const char *s, size_t at, size_t end)
{
    while (at < end && isspace((unsigned char)s[at])) at++;
    return at;
}

static db_status_t read_shape(db_t *db, const char *s, shape_t *sh)
{
    size_t n, at, peek, depth;
    int clause;
    token_t t, u;
    const char *closing;
    memset(sh, 0, sizeof(*sh));
    n = strlen(s);
    at = 0;
    t = next_token(s, n, &at);
    if (!word_is(s, &t, "select"))
        return refuse(db, "a query other than one SELECT (WITH, VALUES, TABLE or a parenthesized query)");
    peek = at;
    u = next_token(s, n, &peek);
    if (word_is(s, &u, "distinct")) {
        at = peek;
        sh->distinct = 1;
        u = next_token(s, n, &peek);
        if (word_is(s, &u, "on")) return refuse(db, "DISTINCT ON");
    } else if (word_is(s, &u, "all")) at = peek;
    sh->items_at = at;
    depth = 0;
    clause = 0;
    for (;;) {
        t = next_token(s, n, &at);
        if (t.kind == T_END) break;
        if (t.kind == T_OPEN) { depth++; continue; }
        if (t.kind == T_CLOSE) { if (depth) depth--; continue; }
        if (t.kind == T_PARAM) return refuse(db, "parameters");
        if (t.kind != T_WORD) continue;
        if (word_is(s, &t, "select") || word_is(s, &t, "values") || word_is(s, &t, "exists"))
            return refuse(db, "subqueries");
        if (word_is(s, &t, "over")) return refuse(db, "window functions");
        if (word_is(s, &t, "lateral")) return refuse(db, "LATERAL");
        if (word_is(s, &t, "tablesample")) return refuse(db, "TABLESAMPLE");
        if (word_is(s, &t, "next")) {
            peek = at;
            u = next_token(s, n, &peek);
            if (word_is(s, &u, "value")) return refuse(db, "sequences");
        }
        if (listed(s, &t, unsteady)) return refuse(db, "functions whose values change from one run to the next");
        if (depth) continue;
        if (!clause) {
            if (word_is(s, &t, "from")) {
                sh->items_end = trim_end(s, sh->items_at, t.at);
                sh->from_at = at;
                clause = 1;
            }
            continue;
        }
        if (clause == 1 && word_is(s, &t, "where")) {
            sh->from_end = trim_end(s, sh->from_at, t.at);
            sh->where_at = at;
            clause = 2;
            continue;
        }
        if (clause == 3 && word_is(s, &t, "having")) {
            sh->group_end = trim_end(s, sh->group_at, t.at);
            sh->having_at = at;
            clause = 4;
            continue;
        }
        if (clause <= 2 && word_is(s, &t, "having")) return refuse(db, "HAVING without GROUP BY");
        if (clause <= 2 && word_is(s, &t, "group")) {
            u = next_token(s, n, &at);
            if (!word_is(s, &u, "by")) return db_fail(db, DB_SYNTAX, 0, "expected GROUP BY");
            if (clause == 1) sh->from_end = trim_end(s, sh->from_at, t.at);
            else sh->where_end = trim_end(s, sh->where_at, t.at);
            sh->group_at = at;
            clause = 3;
            continue;
        }
        closing = closing_name(s, &t);
        if (closing) return refuse(db, closing);
    }
    if (!clause) return refuse(db, "a query without FROM");
    if (clause == 1) sh->from_end = trim_end(s, sh->from_at, n);
    else if (clause == 2) sh->where_end = trim_end(s, sh->where_at, n);
    else if (clause == 3) sh->group_end = trim_end(s, sh->group_at, n);
    else {
        sh->having_end = trim_end(s, sh->having_at, n);
        if (sh->having_end == sh->having_at) return db_fail(db, DB_SYNTAX, 0, "expected a HAVING condition");
    }
    if (clause >= 3) {
        size_t start;
        at = sh->group_at;
        start = at;
        depth = 0;
        for (;;) {
            t = next_token(s, sh->group_end, &at);
            if (start == sh->group_at && t.kind == T_WORD &&
                (word_is(s, &t, "grouping") || word_is(s, &t, "rollup") || word_is(s, &t, "cube") ||
                 word_is(s, &t, "distinct") || word_is(s, &t, "all")))
                return refuse(db, "GROUPING SETS, ROLLUP or CUBE");
            if (t.kind == T_OPEN && start == t.at) {
                peek = at;
                u = next_token(s, sh->group_end, &peek);
                if (u.kind == T_CLOSE) return refuse(db, "GROUPING SETS, ROLLUP or CUBE");
            }
            if (t.kind == T_OPEN) depth++;
            else if (t.kind == T_CLOSE && depth) depth--;
            if (t.kind == T_END || (t.kind == T_COMMA && !depth)) {
                if (sh->elements == DB_MAX_COLUMNS) return refuse(db, "so many GROUP BY expressions");
                sh->element_at[sh->elements] = trim_at(s, start, t.at);
                sh->element_end[sh->elements] = trim_end(s, start, t.at);
                if (sh->element_at[sh->elements] == sh->element_end[sh->elements])
                    return db_fail(db, DB_SYNTAX, 0, "expected a GROUP BY expression");
                sh->elements++;
                start = at;
                if (t.kind == T_END) break;
            }
        }
    }
    return DB_OK;
}

/* ---- the query's plan ---------------------------------------------------- */

static int has_aggregate(const db_expr_t *e)
{
    for (; e; e = e->next) {
        if (e->op == OP_AGG) return 1;
        if (has_aggregate(e->left) || has_aggregate(e->right)) return 1;
    }
    return 0;
}

/* name ( argument ) and nothing after: the argument's span. */
static int plain_call(const char *s, size_t at, size_t end, size_t *arg_at, size_t *arg_end)
{
    token_t t;
    size_t depth;
    t = next_token(s, end, &at);
    if (t.kind != T_WORD) return 0;
    t = next_token(s, end, &at);
    if (t.kind != T_OPEN) return 0;
    *arg_at = at;
    for (depth = 1;;) {
        t = next_token(s, end, &at);
        if (t.kind == T_END) return 0;
        if (t.kind == T_OPEN) depth++;
        else if (t.kind == T_CLOSE && !--depth) break;
    }
    *arg_end = t.at;
    t = next_token(s, end, &at);
    return t.kind == T_END;
}

static char *span(db_t *db, const char *s, size_t at, size_t end)
{
    at = trim_at(s, at, end);
    end = trim_end(s, at, end);
    return db_copy(db, s + at, end - at);
}

static int classify(db_t *db, view_t *v, size_t i, const db_projection_t *p, int type)
{
    const db_expr_t *e;
    const char *q;
    size_t arg_at, arg_end, at;
    token_t t;
    e = p->expr;
    q = v->query;
    if (!e || !has_aggregate(e)) return ITEM_PLAIN;
    if (e->op != OP_AGG || e->distinct || p->text_end <= p->text_start ||
        !plain_call(q, p->text_start, p->text_end, &arg_at, &arg_end))
        return ITEM_OTHER;
    at = arg_at;
    t = next_token(q, arg_end, &at);
    if (word_is(q, &t, "all")) arg_at = at;
    switch (e->aggregate) {
    case AGG_COUNT:
        at = arg_at;
        t = next_token(q, arg_end, &at);
        if (t.kind == T_OTHER && q[t.at] == '*' && next_token(q, arg_end, &at).kind == T_END) return ITEM_COUNT_ALL;
        return ITEM_COUNT;
    case AGG_SUM: case AGG_AVG:
        if (db_is_any_interval(type)) return ITEM_OTHER;
        v->args[i] = span(db, q, arg_at, arg_end);
        if (!v->args[i]) return -1;
        return e->aggregate == AGG_SUM ? ITEM_SUM : ITEM_AVG;
    case AGG_MIN:
        return e->name && !strcmp(e->name, "min") ? ITEM_MIN : ITEM_OTHER;
    case AGG_MAX:
        return ITEM_MAX;
    default:
        return ITEM_OTHER;
    }
}

static int security_on(db_t *db, const char *key)
{
    db_sql_text_t b;
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    db_error_t saved;
    int found;
    if (!db_rls_present(db)) return 0;
    saved = db->error;
    text_init(db, &b);
    db_sql_put(&b, "SELECT 1 FROM \".row_security\" WHERE tbl = ");
    db_sql_quoted(&b, key, '\'');
    found = 0;
    if (!b.failed) {
        int internal;
        internal = db->internal_auth;
        db->internal_auth = 1;
        status = db_prepare(db, b.data, &s);
        if (status == DB_OK) {
            if (db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW && batch->row_count) found = 1;
            db_finalize(s);
        }
        db->internal_auth = internal;
    }
    db_free(db, b.data);
    db->error = saved;
    return found;
}

static db_status_t add_base(db_t *db, view_t *v, db_table_t *t, const char *alias)
{
    base_t *b;
    size_t i;
    if (!t || t->info || t->view_text || t->sequence || t->name[0] == '.')
        return refuse(db, "a FROM item other than a table or materialized view");
    if (t->temporary) return refuse(db, "temporary tables");
    if (db->writer || t->disk)
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0,
                             "incremental materialized views need a database whose rows are in memory");
    if (db_is_foreign_table(db, t->name)) return refuse(db, "foreign tables");
    if (db_is_partitioned(db, t->name)) return refuse(db, "partitioned tables");
    if (security_on(db, t->name)) return refuse(db, "tables with row-level security");
    for (i = 0; i < v->base_count; i++)
        if (v->bases[i].table == t) v->self_join = 1;
    if (v->base_count == MAX_BASES) return refuse(db, "more than eight tables");
    b = &v->bases[v->base_count++];
    b->table = t;
    b->key = db_copy(db, t->name, strlen(t->name));
    alias = alias ? alias : db_bare_name(t->name);
    b->name = db_copy(db, alias, strlen(alias));
    if (!b->key || !b->name) return db_alloc_error(db);
    return DB_OK;
}

static int same_word(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return 1;
}

static int column_named(const view_t *v, const char *s, size_t at, size_t end)
{
    const db_column_t *c;
    size_t i, j, n;
    n = end - at;
    for (i = 0; i < v->base_count; i++)
        for (j = 0; j < ds_vec_size(&v->bases[i].table->columns); j++) {
            c = (const db_column_t *)ds_vec_at((ds_vec_t *)&v->bases[i].table->columns, j);
            if (strlen(c->name) == n && same_word(c->name, s + at, n)) return 1;
        }
    return 0;
}

/* The GROUP BY expressions as the select list can name them: an ordinal
 * or an output name becomes the item's expression. */
static db_status_t key_texts(db_t *db, view_t *v, const shape_t *sh, db_stmt_t *s)
{
    const db_projection_t *p;
    const char *q;
    size_t i, j, at, end, n;
    token_t t;
    q = v->query;
    for (i = 0; i < sh->elements; i++) {
        at = sh->element_at[i];
        end = sh->element_end[i];
        p = NULL;
        n = 0;
        while (at + n < end && isdigit((unsigned char)q[at + n])) n++;
        if (n && at + n == end) {
            j = (size_t)atol(q + at);
            if (!j || j > ds_vec_size(&s->projections))
                return db_fail(db, DB_SYNTAX, 0, "GROUP BY position out of range");
            p = (const db_projection_t *)ds_vec_at(&s->projections, j - 1);
        } else {
            size_t look;
            look = at;
            t = next_token(q, end, &look);
            if (t.kind == T_WORD && next_token(q, end, &look).kind == T_END && !column_named(v, q, at, end)) {
                for (j = 0; j < ds_vec_size(&s->projections); j++) {
                    const db_projection_t *o;
                    o = (const db_projection_t *)ds_vec_at(&s->projections, j);
                    if (o->name && strlen(o->name) == end - at && same_word(o->name, q + at, end - at)) {
                        p = o;
                        break;
                    }
                }
            }
        }
        if (p) {
            if (p->text_end <= p->text_start) return refuse(db, "this GROUP BY");
            at = p->text_start;
            end = p->text_end;
        }
        v->keys[v->key_count] = span(db, q, at, end);
        if (!v->keys[v->key_count]) return db_alloc_error(db);
        v->key_count++;
    }
    return DB_OK;
}

static db_status_t read_plan(db_t *db, view_t *v, const shape_t *sh, db_stmt_t *s)
{
    const db_projection_t *p;
    const db_join_t *j;
    size_t i, count;
    int aggregates;
    db_status_t status;
    if (s->kind != ST_SELECT || !s->table) return refuse(db, "a query without tables");
    /* A view read through its base table (plan.c, merge_view) is a view. */
    if (s->rare && s->rare->merged_view) return refuse(db, "a FROM item other than a table or materialized view");
    if (s->uses_clock) return refuse(db, "functions whose values change from one run to the next");
    if (s->uses_sample) return refuse(db, "TABLESAMPLE");
    status = add_base(db, v, s->table, s->alias);
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->joins); i++) {
        size_t k;
        j = (const db_join_t *)ds_vec_at(&s->joins, i);
        if (j->derived || j->info || !j->table)
            status = refuse(db, "derived tables, table functions or information schema views");
        else if (j->kind != JOIN_INNER && j->kind != JOIN_CROSS && j->kind != JOIN_NONE && j->kind != JOIN_LEFT &&
                 j->kind != JOIN_RIGHT && j->kind != JOIN_FULL)
            status = refuse(db, "this join");
        else status = add_base(db, v, j->table, j->alias);
        /* A join is linear in the tables it keeps every row of: a change
         * there adjusts the view; one to the side NULLs fill in for can
         * add or take away a row of NULLs elsewhere, so it runs the query
         * again (the tables before a RIGHT or FULL JOIN, the one after a
         * LEFT or FULL JOIN). */
        if (status == DB_OK && (j->kind == JOIN_RIGHT || j->kind == JOIN_FULL))
            for (k = 0; k + 1 < v->base_count; k++) v->bases[k].nullable = 1;
        if (status == DB_OK && (j->kind == JOIN_LEFT || j->kind == JOIN_FULL))
            v->bases[v->base_count - 1].nullable = 1;
    }
    if (status != DB_OK) return status;
    count = ds_vec_size(&s->projections);
    if (!count || count != db_column_count(s) || count > DB_MAX_COLUMNS / 2)
        return refuse(db, "this select list");
    aggregates = 0;
    for (i = 0; i < count; i++) {
        p = (const db_projection_t *)ds_vec_at(&s->projections, i);
        v->item[i] = classify(db, v, i, p, db_column_type(s, i));
        if (v->item[i] < 0) return db_alloc_error(db);
        if (v->item[i] != ITEM_PLAIN) aggregates = 1;
        if (v->item[i] == ITEM_OTHER) v->redo = 1;
        if (v->item[i] == ITEM_AVG) v->averages = 1;
    }
    v->width = count;
    if (aggregates || sh->group_at) {
        if (sh->distinct) return refuse(db, "DISTINCT with GROUP BY or aggregates");
        v->kind = KIND_GROUPS;
        v->global = !sh->group_at;
        return key_texts(db, v, sh, s);
    }
    v->kind = sh->distinct ? KIND_DISTINCT : KIND_ROWS;
    return DB_OK;
}

/* The select list kept: the view's own, then its hidden columns. */
static db_status_t build_texts(db_t *db, view_t *v, const shape_t *sh)
{
    db_sql_text_t b;
    const char *q;
    size_t i, at;
    q = v->query;
    text_init(db, &b);
    db_sql_add(&b, q + sh->items_at, sh->items_end - sh->items_at);
    at = v->width;
    if (v->kind == KIND_GROUPS) {
        v->key_at = at;
        for (i = 0; i < v->key_count; i++) {
            db_sql_put(&b, ", (");
            db_sql_put(&b, v->keys[i]);
            db_sql_put(&b, ") AS \".k");
            put_number(&b, (unsigned long)i + 1);
            db_sql_put(&b, "\"");
        }
        at += v->key_count;
    }
    if (v->kind != KIND_ROWS) {
        db_sql_put(&b, ", COUNT(*) AS \".n\"");
        v->n_at = at++;
    }
    for (i = 0; v->kind == KIND_GROUPS && i < v->width; i++) {
        if (v->item[i] == ITEM_AVG) {
            db_sql_put(&b, ", SUM(");
            db_sql_put(&b, v->args[i]);
            db_sql_put(&b, ") AS \".s");
            put_number(&b, (unsigned long)i + 1);
            db_sql_put(&b, "\"");
            v->s_at[i] = at++;
        }
        if (v->item[i] == ITEM_SUM || v->item[i] == ITEM_AVG) {
            db_sql_put(&b, ", COUNT(");
            db_sql_put(&b, v->args[i]);
            db_sql_put(&b, ") AS \".c");
            put_number(&b, (unsigned long)i + 1);
            db_sql_put(&b, "\"");
            v->c_at[i] = at++;
        }
    }
    if (v->kind == KIND_ROWS) {
        v->r_at = at;
        for (i = 0; i < v->base_count; i++) {
            db_sql_put(&b, ", ROW_ID(");
            db_sql_quoted(&b, v->bases[i].name, '"');
            db_sql_put(&b, ") AS \".r");
            put_number(&b, (unsigned long)i + 1);
            db_sql_put(&b, "\"");
        }
        at += v->base_count;
    }
    v->columns = at;
    if (b.failed) { db_free(db, b.data); return db_alloc_error(db); }
    v->list = b.data;
    v->from = span(db, q, sh->from_at, sh->from_end);
    if (!v->from) return db_alloc_error(db);
    if (sh->where_at) {
        v->where = span(db, q, sh->where_at, sh->where_end);
        if (!v->where) return db_alloc_error(db);
    }
    if (v->kind == KIND_GROUPS && sh->group_at) {
        v->group = span(db, q, sh->group_at, sh->group_end);
        if (!v->group) return db_alloc_error(db);
        if (sh->having_at) {
            v->having = span(db, q, sh->having_at, sh->having_end);
            if (!v->having) return db_alloc_error(db);
        }
    } else if (v->kind == KIND_DISTINCT) {
        text_init(db, &b);
        for (i = 0; i < v->width; i++) {
            if (i) db_sql_put(&b, ", ");
            put_number(&b, (unsigned long)i + 1);
        }
        if (b.failed) { db_free(db, b.data); return db_alloc_error(db); }
        v->group = b.data;
    }
    return DB_OK;
}

/* The query kept, optionally with the conditions of one group; with its
 * HAVING but for a change's delta, whose groups are partial. */
static void put_query(db_sql_text_t *b, const view_t *v, size_t nulls, int restricted, int filtered)
{
    size_t i;
    int any;
    db_sql_put(b, "SELECT ");
    db_sql_put(b, v->list);
    db_sql_put(b, " FROM ");
    db_sql_put(b, v->from);
    any = 0;
    if (v->where) {
        db_sql_put(b, " WHERE (");
        db_sql_put(b, v->where);
        db_sql_put(b, ")");
        any = 1;
    }
    for (i = 0; restricted && i < v->key_count; i++) {
        db_sql_put(b, any ? " AND (" : " WHERE (");
        any = 1;
        db_sql_put(b, v->keys[i]);
        db_sql_put(b, i < 64 && (nulls >> i) & 1 ? ") IS NULL" : ") = ?");
    }
    if (v->group) {
        db_sql_put(b, " GROUP BY ");
        db_sql_put(b, v->group);
    }
    if (v->having && filtered) {
        db_sql_put(b, " HAVING (");
        db_sql_put(b, v->having);
        db_sql_put(b, ")");
    }
}

/* Read the definition: the query's clauses, its tables and what each of
 * its columns is. As the session at CREATE (its privileges), else as
 * the engine. */
static db_status_t analyze(db_t *db, view_t *v, int session)
{
    shape_t sh;
    db_stmt_t *s;
    db_scope_t scope;
    db_status_t status;
    int saved;
    status = read_shape(db, v->query, &sh);
    if (status != DB_OK) return status;
    saved = db->internal_auth;
    if (!session) db->internal_auth = 1;
    db_scope_enter(db, &scope, v->key);
    status = db_prepare(db, v->query, &s);
    db_scope_leave(db, &scope);
    db->internal_auth = saved;
    if (status != DB_OK) return status;
    /* Creating it reads the tables as the session may. */
    if (session) status = db_check_privileges(s);
    if (status == DB_OK) status = read_plan(db, v, &sh, s);
    db_finalize(s);
    if (status == DB_OK) status = build_texts(db, v, &sh);
    return status;
}

/* ---- shadows, statements and rows ------------------------------------ */

static db_status_t make_shadow(db_t *db, base_t *b)
{
    db_column_t columns[DB_MAX_COLUMNS];
    size_t i, width;
    width = ds_vec_size(&b->table->columns);
    for (i = 0; i < width; i++) {
        columns[i] = *(db_column_t *)ds_vec_at(&b->table->columns, i);
        columns[i].primary = columns[i].not_null = columns[i].has_default = columns[i].clock_default = 0;
        columns[i].domain_default = 0;
        columns[i].sequence = NULL;
        db_value_clear(&columns[i].default_value);
    }
    return db_make_table(db, b->table->name, columns, width, &b->shadow);
}

static void empty(db_t *db, base_t *b)
{
    db_table_t *t;
    size_t i, width;
    t = b->shadow;
    if (!t) return;
    width = ds_vec_size(&t->columns);
    for (i = 0; i < ds_vec_size(&t->rows); i++) db_row_destroy(db, db_slot(t, i)->stored, width);
    ds_vec_clear(&t->rows);
    t->last_id = 0;
    t->write_serial++;
}

/* The shadow holds the rows before (after = 0) or after, with their own
 * ROW_IDs, in position order, so in ID order. */
static db_status_t fill(db_t *db, base_t *b, int after)
{
    db_table_t *t;
    const change_t *c;
    const db_value_t *row;
    db_value_t *copy;
    db_row_slot_t slot;
    size_t i, k, width;
    db_status_t status;
    empty(db, b);
    t = b->shadow;
    width = ds_vec_size(&t->columns);
    for (i = 0; i < ds_vec_size(&b->changes); i++) {
        c = (const change_t *)ds_vec_at(&b->changes, i);
        row = after ? c->after : c->before;
        if (!row) continue;
        copy = (db_value_t *)db_calloc(db, width, sizeof(*copy));
        if (!copy) return db_alloc_error(db);
        for (k = 0; k < width; k++) {
            status = db_copy_cell(db, (db_column_t *)ds_vec_at(&t->columns, k), &row[k], &copy[k]);
            if (status != DB_OK) { db_row_destroy(db, copy, width); return status; }
        }
        slot.stored = copy;
        slot.id = c->id;
        if (ds_vec_push(&t->rows, &slot) != DS_OK) {
            db_row_destroy(db, copy, width);
            return db_alloc_error(db);
        }
        t->last_id = c->id;
    }
    t->write_serial++;
    return DB_OK;
}

db_table_t *db_ivm_shadow(db_t *db, db_table_t *t, const char *name)
{
    const struct db_ivm_shadows *s;
    size_t i;
    s = db->ivm_shadows;
    for (i = 0; s && i < s->count; i++)
        if (s->from[i] == t && (!s->name[i] || (name && !strcmp(s->name[i], name)))) return s->to[i];
    return t;
}

/* Prepare as the engine in the view's schema, the tables in mask bound
 * to their shadows: in the view's query (query) by their FROM items'
 * names when it reads a table twice, so each item changes alone. */
static db_status_t prepare_bound(db_t *db, view_t *v, unsigned mask, int query, db_sql_text_t *b,
                                 db_stmt_t **out)
{
    struct db_ivm_shadows shadows, *outer;
    db_scope_t scope;
    db_status_t status;
    size_t i;
    int saved;
    *out = NULL;
    if (b->failed || !b->data) {
        db_free(db, b->data);
        return db_alloc_error(db);
    }
    shadows.count = 0;
    for (i = 0; i < v->base_count; i++) {
        if (!(mask & (1u << i))) continue;
        shadows.from[shadows.count] = v->bases[i].table;
        shadows.name[shadows.count] = query && v->self_join ? v->bases[i].name : NULL;
        shadows.to[shadows.count++] = v->bases[i].shadow;
    }
    outer = db->ivm_shadows;
    db->ivm_shadows = shadows.count ? &shadows : NULL;
    saved = db->internal_auth;
    db->internal_auth = 1;
    db_scope_enter(db, &scope, v->key);
    status = db_prepare(db, b->data, out);
    db_scope_leave(db, &scope);
    db->internal_auth = saved;
    db->ivm_shadows = outer;
    db_free(db, b->data);
    b->data = NULL;
    b->size = b->capacity = 0;
    return status;
}

static db_status_t prepare(db_t *db, view_t *v, unsigned mask, db_sql_text_t *b, db_stmt_t **out)
{
    return prepare_bound(db, v, mask, 1, b, out);
}

static void rows_free(db_t *db, rows_t *r)
{
    size_t i;
    for (i = 0; i < r->count * r->width; i++) db_value_release(db, &r->cells[i]);
    db_free(db, r->cells);
    db_free(db, r->signs);
    memset(r, 0, sizeof(*r));
}

static db_status_t own(db_t *db, const db_value_t *from, db_value_t *to)
{
    char *data;
    *to = *from;
    if (!db_is_string(from->type)) return DB_OK;
    data = (char *)db_alloc(db, from->u.basic.text.size + 1);
    if (!data) { db_value_clear(to); return db_alloc_error(db); }
    if (from->u.basic.text.size) memcpy(data, from->u.basic.text.data, from->u.basic.text.size);
    data[from->u.basic.text.size] = '\0';
    to->u.basic.text.data = data;
    return DB_OK;
}

static db_status_t keep_row(db_t *db, rows_t *r, const db_batch_t *batch, size_t row, int sign)
{
    db_value_t cell;
    size_t i;
    db_status_t status;
    if (!r->width) r->width = batch->column_count;
    if (r->count == r->capacity) {
        size_t capacity;
        db_value_t *cells;
        int *signs;
        capacity = r->capacity ? r->capacity * 2 : 16;
        cells = (db_value_t *)db_calloc(db, capacity * r->width, sizeof(*cells));
        signs = (int *)db_calloc(db, capacity, sizeof(*signs));
        if (!cells || !signs) {
            db_free(db, cells);
            db_free(db, signs);
            return db_alloc_error(db);
        }
        if (r->count) {
            memcpy(cells, r->cells, r->count * r->width * sizeof(*cells));
            memcpy(signs, r->signs, r->count * sizeof(*signs));
        }
        db_free(db, r->cells);
        db_free(db, r->signs);
        r->cells = cells;
        r->signs = signs;
        r->capacity = capacity;
    }
    for (i = 0; i < r->width; i++) {
        status = db_vector_cell(db, &batch->columns[i], row, &cell);
        if (status == DB_OK) status = own(db, &cell, &r->cells[r->count * r->width + i]);
        if (status != DB_OK) {
            while (i--) db_value_release(db, &r->cells[r->count * r->width + i]);
            return status;
        }
    }
    r->signs[r->count++] = sign;
    return DB_OK;
}

/* Run s with params; its rows, if any, to into with sign. */
static db_status_t run(db_t *db, db_stmt_t *s, const db_value_t *const *params, size_t count, rows_t *into,
                       int sign)
{
    const db_batch_t *batch;
    db_status_t status;
    size_t i;
    int saved;
    db_reset(s);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < count; i++) status = db_bind_cell(s, i + 1, params[i]);
    if (status != DB_OK) return status;
    saved = db->internal_auth;
    db->internal_auth = 1;
    db->matview_writes++;
    status = db_execute(s);
    while (status == DB_OK && into) {
        status = db_next(s, &batch);
        if (status != DB_ROW) break;
        status = DB_OK;
        for (i = 0; status == DB_OK && i < batch->row_count; i++) status = keep_row(db, into, batch, i, sign);
    }
    if (status == DB_DONE || status == DB_ROW) status = DB_OK;
    db->matview_writes--;
    db->internal_auth = saved;
    db_reset(s);
    return status;
}

static void integer_value(db_value_t *v, long n)
{
    db_value_clear(v);
    v->type = DB_INTEGER;
    v->u.basic.integer = n;
}

/* An INTEGER or BIGINT value (ROW_ID() is a BIGINT), 0 for others. */
static long integer_of(const db_value_t *v)
{
    db_key_t key;
    unsigned long u;
    int i;
    if (v->type == DB_INTEGER) return v->u.basic.integer;
    if (!db_is_wide(v->type) || !db_primary_key(v, &key)) return 0;
    for (u = 0, i = 7; i >= 0; i--) u = (u << 8) | key.bytes[i];
    return (long)u;
}

static const char *column_name(const view_t *v, size_t i)
{
    return ((const db_column_t *)ds_vec_at((ds_vec_t *)&v->table->columns, i))->name;
}

static void put_columns(db_sql_text_t *b, const view_t *v)
{
    size_t i;
    for (i = 0; i < v->columns; i++) {
        if (i) db_sql_put(b, ", ");
        db_sql_quoted(b, column_name(v, i), '"');
    }
}

/* The statements on the view's own table, prepared the first time. */
static db_status_t own_statement(db_t *db, view_t *v, db_stmt_t **slot, int which)
{
    db_sql_text_t b;
    size_t i;
    if (*slot) return DB_OK;
    text_init(db, &b);
    switch (which) {
    case 0:                                      /* put */
        db_sql_put(&b, "INSERT INTO ");
        db_sql_qualified(&b, v->key);
        db_sql_put(&b, " (");
        put_columns(&b, v);
        db_sql_put(&b, ") VALUES (");
        for (i = 0; i < v->columns; i++) db_sql_put(&b, i ? ", ?" : "?");
        db_sql_put(&b, ")");
        break;
    case 1:                                      /* cut */
        db_sql_put(&b, "DELETE FROM ");
        db_sql_qualified(&b, v->key);
        db_sql_put(&b, " WHERE ROW_ID() = ?");
        break;
    case 2:                                      /* read */
        db_sql_put(&b, "SELECT ROW_ID(), ");
        put_columns(&b, v);
        db_sql_put(&b, " FROM ");
        db_sql_qualified(&b, v->key);
        db_sql_put(&b, " WHERE ROW_ID() = ?");
        break;
    case 3:                                      /* write */
        db_sql_put(&b, "UPDATE ");
        db_sql_qualified(&b, v->key);
        db_sql_put(&b, " SET ");
        for (i = 0; i < v->columns; i++) {
            if (i) db_sql_put(&b, ", ");
            db_sql_quoted(&b, column_name(v, i), '"');
            db_sql_put(&b, " = ?");
        }
        db_sql_put(&b, " WHERE ROW_ID() = ?");
        break;
    case 4:                                      /* average */
        db_sql_put(&b, "UPDATE ");
        db_sql_qualified(&b, v->key);
        db_sql_put(&b, " SET ");
        for (i = 0; i < v->width; i++) {
            if (v->item[i] != ITEM_AVG) continue;
            if (b.data && b.data[b.size - 1] == '?') db_sql_put(&b, ", ");
            db_sql_quoted(&b, column_name(v, i), '"');
            db_sql_put(&b, " = ?");
        }
        db_sql_put(&b, " WHERE ROW_ID() = ?");
        break;
    default:                                     /* count: DISTINCT */
        db_sql_put(&b, "UPDATE ");
        db_sql_qualified(&b, v->key);
        db_sql_put(&b, " SET \".n\" = ? WHERE ROW_ID() = ?");
        break;
    }
    return prepare(db, v, 0, &b, slot);
}

/* The view's row of the group of row (a delta row), by its keys. */
static db_status_t find(db_t *db, view_t *v, const db_value_t *row, rows_t *found)
{
    const db_value_t *params[DB_MAX_COLUMNS];
    db_sql_text_t b;
    db_stmt_t *s, **slot;
    size_t i, at, count, nulls, n;
    db_status_t status;
    at = v->kind == KIND_GROUPS ? v->key_at : 0;
    count = v->kind == KIND_GROUPS ? v->key_count : v->width;
    nulls = 0;
    for (i = n = 0; i < count; i++) {
        if (row[at + i].type == DB_NULL) { if (i < 64) nulls |= (size_t)1 << i; }
        else params[n++] = &row[at + i];
    }
    slot = nulls < MASKS && count <= 64 ? &v->find[nulls] : NULL;
    s = slot ? *slot : NULL;
    if (!s) {
        text_init(db, &b);
        db_sql_put(&b, "SELECT ROW_ID(), ");
        put_columns(&b, v);
        db_sql_put(&b, " FROM ");
        db_sql_qualified(&b, v->key);
        for (i = 0; i < count; i++) {
            db_sql_put(&b, i ? " AND " : " WHERE ");
            db_sql_quoted(&b, column_name(v, at + i), '"');
            db_sql_put(&b, i < 64 && (nulls >> i) & 1 ? " IS NULL" : " = ?");
        }
        status = prepare(db, v, 0, &b, &s);
        if (status != DB_OK) return status;
        if (slot) *slot = s;
    }
    status = run(db, s, params, n, found, 1);
    if (!slot) db_finalize(s);
    return status;
}

/* ---- the journal's changes -------------------------------------------- */

static int by_position(const void *a, const void *b)
{
    const change_t *x, *y;
    x = (const change_t *)a;
    y = (const change_t *)b;
    if (x->position != y->position) return x->position < y->position ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

static db_status_t touch(db_t *db, base_t *b, size_t position, unsigned long order, const db_value_t *before)
{
    change_t c;
    memset(&c, 0, sizeof(c));
    c.position = position;
    c.order = order;
    c.before = before;
    return ds_vec_push(&b->changes, &c) == DS_OK ? DB_OK : db_alloc_error(db);
}

static void release(db_t *db, view_t *v)
{
    size_t i;
    for (i = 0; i < v->base_count; i++) {
        ds_vec_clear(&v->bases[i].changes);
        v->bases[i].befores = v->bases[i].afters = 0;
        v->bases[i].whole = 0;
        empty(db, &v->bases[i]);
    }
}

/* Each base's rows the journal's entries [mark, end) touched: the first
 * image of each and its slot's row now. */
static db_status_t collect(db_t *db, view_t *v, size_t mark, size_t end)
{
    db_change_t *e;
    base_t *b;
    change_t *c;
    db_row_slot_t *slot;
    size_t i, j, k, kept;
    unsigned long order;
    db_status_t status;
    status = DB_OK;
    order = 0;
    for (i = mark; status == DB_OK && i < end; i++) {
        e = (db_change_t *)ds_vec_at(&db->journal, i);
        for (j = 0; status == DB_OK && j < v->base_count; j++) {
            b = &v->bases[j];
            if (b->table != e->table) continue;
            if (e->kind == ST_TRUNCATE || e->shape || e->full_table_image || e->unjournaled) {
                b->whole = 1;
                continue;
            }
            if (e->kind == ST_INSERT) {
                for (k = 0; status == DB_OK && k < e->count; k++) status = touch(db, b, e->first + k, order++, NULL);
            } else if (e->kind == ST_UPDATE || e->kind == ST_DELETE) {
                for (k = 0; status == DB_OK && k < ds_vec_size(&e->items); k++) {
                    const db_edit_t *edit;
                    edit = (const db_edit_t *)ds_vec_at(&e->items, k);
                    status = touch(db, b, edit->position, order++, edit->before);
                }
            }
        }
    }
    for (j = 0; status == DB_OK && j < v->base_count; j++) {
        b = &v->bases[j];
        if (!ds_vec_size(&b->changes)) continue;
        qsort(ds_vec_data(&b->changes), ds_vec_size(&b->changes), sizeof(change_t), by_position);
        for (i = kept = 0; i < ds_vec_size(&b->changes); i++) {
            c = (change_t *)ds_vec_at(&b->changes, i);
            if (kept && ((change_t *)ds_vec_at(&b->changes, kept - 1))->position == c->position) continue;
            *(change_t *)ds_vec_at(&b->changes, kept++) = *c;
        }
        while (ds_vec_size(&b->changes) > kept) ds_vec_pop(&b->changes, NULL);
        for (i = 0; i < kept; i++) {
            c = (change_t *)ds_vec_at(&b->changes, i);
            c->after = NULL;
            c->id = 0;
            if (c->position < ds_vec_size(&b->table->rows)) {
                slot = db_slot(b->table, c->position);
                c->id = slot->id;
                if (slot->stored) c->after = db_row_get(db, b->table, slot);
            }
            if (c->before) b->befores++;
            if (c->after) b->afters++;
        }
    }
    return status;
}

/* ---- keeping a view ---------------------------------------------------- */

static db_status_t run_text(db_t *db, view_t *v, db_sql_text_t *b)
{
    db_stmt_t *s;
    db_status_t status;
    status = prepare(db, v, 0, b, &s);
    if (status == DB_OK) status = run(db, s, NULL, 0, NULL, 1);
    db_finalize(s);
    return status;
}

/* Run the whole query again into the view. */
static db_status_t refresh_whole(db_t *db, view_t *v, int data)
{
    db_sql_text_t b;
    db_status_t status;
    text_init(db, &b);
    db_sql_put(&b, "DELETE FROM ");
    db_sql_qualified(&b, v->key);
    status = run_text(db, v, &b);
    if (status != DB_OK || !data) return status;
    db_sql_put(&b, "INSERT INTO ");
    db_sql_qualified(&b, v->key);
    db_sql_put(&b, " (");
    put_columns(&b, v);
    db_sql_put(&b, ") ");
    put_query(&b, v, 0, 0, 1);
    return run_text(db, v, &b);
}

static db_status_t delta_statement(db_t *db, view_t *v, unsigned mask)
{
    db_sql_text_t b;
    if (v->delta[mask]) return DB_OK;
    text_init(db, &b);
    put_query(&b, v, 0, 0, 0);
    return prepare(db, v, mask, &b, &v->delta[mask]);
}

static int id_touched(const base_t *b, unsigned long id)
{
    size_t lo, hi, mid;
    const change_t *c;
    lo = 0;
    hi = ds_vec_size((ds_vec_t *)&b->changes);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        c = (const change_t *)ds_vec_at((ds_vec_t *)&b->changes, mid);
        if (c->id == id) return c->after != NULL;
        if (c->id < id) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

/* Rows: forget every row made from a touched row, then make the rows of
 * each changed table's rows after, once each. */
static db_status_t keep_rows(db_t *db, view_t *v, const size_t *changed, size_t count)
{
    db_sql_text_t b;
    db_value_t id;
    const db_value_t *param;
    rows_t made;
    base_t *base;
    const change_t *c;
    size_t i, j, k, r;
    db_status_t status;
    status = DB_OK;
    for (k = 0; status == DB_OK && k < count; k++) {
        i = changed[k];
        base = &v->bases[i];
        if (!base->befores) continue;
        if (base->befores <= FEW_IDS) {
            if (!v->forget[i]) {
                text_init(db, &b);
                db_sql_put(&b, "DELETE FROM ");
                db_sql_qualified(&b, v->key);
                db_sql_put(&b, " WHERE ");
                db_sql_quoted(&b, column_name(v, v->r_at + i), '"');
                db_sql_put(&b, " = ?");
                status = prepare(db, v, 0, &b, &v->forget[i]);
            }
            for (j = 0; status == DB_OK && j < ds_vec_size(&base->changes); j++) {
                c = (const change_t *)ds_vec_at(&base->changes, j);
                if (!c->before) continue;
                integer_value(&id, (long)c->id);
                param = &id;
                status = run(db, v->forget[i], &param, 1, NULL, 1);
            }
            continue;
        }
        if (!v->forget_all[i]) {
            text_init(db, &b);
            db_sql_put(&b, "DELETE FROM ");
            db_sql_qualified(&b, v->key);
            db_sql_put(&b, " WHERE ");
            db_sql_quoted(&b, column_name(v, v->r_at + i), '"');
            db_sql_put(&b, " IN (SELECT ROW_ID() FROM ");
            db_sql_qualified(&b, base->key);
            db_sql_put(&b, ")");
            status = prepare_bound(db, v, 1u << i, 0, &b, &v->forget_all[i]);
        }
        if (status == DB_OK) status = fill(db, base, 0);
        if (status == DB_OK) status = run(db, v->forget_all[i], NULL, 0, NULL, 1);
        empty(db, base);
    }
    for (k = 0; status == DB_OK && k < count; k++) {
        i = changed[k];
        base = &v->bases[i];
        if (!base->afters) continue;
        status = fill(db, base, 1);
        if (status != DB_OK) break;
        if (count == 1) {
            if (!v->restore[i]) {
                text_init(db, &b);
                db_sql_put(&b, "INSERT INTO ");
                db_sql_qualified(&b, v->key);
                db_sql_put(&b, " (");
                put_columns(&b, v);
                db_sql_put(&b, ") ");
                put_query(&b, v, 0, 0, 0);
                status = prepare(db, v, 1u << i, &b, &v->restore[i]);
            }
            if (status == DB_OK) status = run(db, v->restore[i], NULL, 0, NULL, 1);
        } else {
            memset(&made, 0, sizeof(made));
            status = delta_statement(db, v, 1u << i);
            if (status == DB_OK) status = run(db, v->delta[1u << i], NULL, 0, &made, 1);
            if (status == DB_OK) status = own_statement(db, v, &v->put, 0);
            for (r = 0; status == DB_OK && r < made.count; r++) {
                const db_value_t *row, *params[DB_MAX_COLUMNS];
                size_t m;
                int seen;
                row = &made.cells[r * made.width];
                for (m = seen = 0; m < k && !seen; m++)
                    seen = id_touched(&v->bases[changed[m]], (unsigned long)integer_of(&row[v->r_at + changed[m]]));
                if (seen) continue;
                for (m = 0; m < v->columns; m++) params[m] = &row[m];
                status = run(db, v->put, params, v->columns, NULL, 1);
            }
            rows_free(db, &made);
        }
        empty(db, base);
    }
    return status;
}

/* The UPDATE of a group by a delta row: counts computed (odd entries),
 * sums from the delta row (even), and the group's ROW_ID last. */
static db_status_t adjust_statement(db_t *db, view_t *v, int more)
{
    db_sql_text_t b;
    size_t *plan, count, i;
    const char *op, *name;
    db_stmt_t **slot;
    if (more ? v->more != NULL : v->less != NULL) return DB_OK;
    plan = (size_t *)db_calloc(db, 4 * v->columns + 4, sizeof(*plan));
    if (!plan) return db_alloc_error(db);
    count = 0;
    op = more ? " + " : " - ";
    text_init(db, &b);
    db_sql_put(&b, "UPDATE ");
    db_sql_qualified(&b, v->key);
    db_sql_put(&b, " SET \".n\" = ?");
    plan[count++] = v->n_at * 2 + 1;
    for (i = 0; i < v->width; i++) {
        name = column_name(v, i);
        switch (v->item[i]) {
        case ITEM_COUNT_ALL: case ITEM_COUNT:
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " = ?");
            plan[count++] = i * 2 + 1;
            break;
        case ITEM_SUM:
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, column_name(v, v->c_at[i]), '"');
            db_sql_put(&b, " = ?, ");
            plan[count++] = v->c_at[i] * 2 + 1;
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " = CASE WHEN ? = 0 THEN NULL ELSE COALESCE(");
            plan[count++] = v->c_at[i] * 2 + 1;
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, ", 0)");
            db_sql_put(&b, op);
            db_sql_put(&b, "COALESCE(?, 0) END");
            plan[count++] = i * 2;
            break;
        case ITEM_AVG:
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, column_name(v, v->c_at[i]), '"');
            db_sql_put(&b, " = ?, ");
            plan[count++] = v->c_at[i] * 2 + 1;
            db_sql_quoted(&b, column_name(v, v->s_at[i]), '"');
            db_sql_put(&b, " = COALESCE(");
            db_sql_quoted(&b, column_name(v, v->s_at[i]), '"');
            db_sql_put(&b, ", 0)");
            db_sql_put(&b, op);
            db_sql_put(&b, "COALESCE(?, 0)");
            plan[count++] = v->s_at[i] * 2;
            break;
        case ITEM_MIN: case ITEM_MAX:
            if (!more) break;
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " = CASE WHEN ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " IS NULL OR ? ");
            db_sql_put(&b, v->item[i] == ITEM_MIN ? "<" : ">");
            db_sql_put(&b, " ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " THEN ? ELSE ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " END");
            plan[count++] = i * 2;
            plan[count++] = i * 2;
            break;
        default:
            break;
        }
    }
    db_sql_put(&b, " WHERE ROW_ID() = ?");
    plan[count++] = ROW_PARAM;
    slot = more ? &v->more : &v->less;
    db_free(db, more ? v->more_plan : v->less_plan);
    if (more) { v->more_plan = plan; v->more_params = count; }
    else { v->less_plan = plan; v->less_params = count; }
    return prepare(db, v, 0, &b, slot);
}

static int ordered_type(int type)
{
    return type == DB_INTEGER || db_is_wide(type) || type == DB_DOUBLE || db_is_temporal(type) ||
           type == DB_BOOLEAN || db_is_any_interval(type);
}

static db_status_t note(db_t *db, ds_vec_t *marks, unsigned long row, int flags)
{
    mark_t m;
    m.row = row;
    m.flags = flags;
    return ds_vec_push(marks, &m) == DS_OK ? DB_OK : db_alloc_error(db);
}

/* One delta row of a grouped or DISTINCT view, signed. */
static db_status_t apply(db_t *db, view_t *v, const db_value_t *row, int sign, ds_vec_t *marks, int *whole)
{
    rows_t found;
    db_value_t fresh[DB_MAX_COLUMNS], id;
    const db_value_t *cur, *params[4 * DB_MAX_COLUMNS + 4];
    const size_t *plan;
    size_t i, count;
    long n;
    int flags;
    db_status_t status;
    if (integer_of(&row[v->n_at]) == 0) return DB_OK;
    memset(&found, 0, sizeof(found));
    status = find(db, v, row, &found);
    if (status != DB_OK) { rows_free(db, &found); return status; }
    if (!found.count) {
        rows_free(db, &found);
        if (sign < 0 || v->global) { *whole = 1; return DB_OK; }
        status = own_statement(db, v, &v->put, 0);
        for (i = 0; i < v->columns; i++) params[i] = &row[i];
        if (status == DB_OK) status = run(db, v->put, params, v->columns, NULL, 1);
        return status;
    }
    integer_value(&id, integer_of(&found.cells[0]));
    cur = &found.cells[1];
    n = integer_of(&cur[v->n_at]) + sign * integer_of(&row[v->n_at]);
    if (n < 0 || (n == 0 && v->global && v->kind != KIND_GROUPS)) { rows_free(db, &found); *whole = 1; return DB_OK; }
    if (n == 0 && !v->global) {
        rows_free(db, &found);
        status = own_statement(db, v, &v->cut, 1);
        params[0] = &id;
        if (status == DB_OK) status = run(db, v->cut, params, 1, NULL, 1);
        return status;
    }
    if (v->kind == KIND_DISTINCT) {
        rows_free(db, &found);
        integer_value(&fresh[0], n);
        params[0] = &fresh[0];
        params[1] = &id;
        status = own_statement(db, v, &v->count, 5);
        if (status == DB_OK) status = run(db, v->count, params, 2, NULL, 1);
        return status;
    }
    for (i = 0; i < v->columns; i++) db_value_clear(&fresh[i]);
    integer_value(&fresh[v->n_at], n);
    flags = v->redo ? MARK_REDO : 0;
    if (v->averages) flags |= MARK_AVERAGE;
    for (i = 0; i < v->width; i++) {
        switch (v->item[i]) {
        case ITEM_COUNT_ALL:
            integer_value(&fresh[i], n);
            break;
        case ITEM_COUNT:
            integer_value(&fresh[i], integer_of(&cur[i]) + sign * integer_of(&row[i]));
            break;
        case ITEM_SUM: case ITEM_AVG:
            integer_value(&fresh[v->c_at[i]], integer_of(&cur[v->c_at[i]]) + sign * integer_of(&row[v->c_at[i]]));
            break;
        case ITEM_MIN: case ITEM_MAX:
            if (sign > 0 || row[i].type == DB_NULL) break;
            if (cur[i].type == DB_NULL || !ordered_type(cur[i].type) || cur[i].type != row[i].type ||
                (v->item[i] == ITEM_MIN ? db_compare_values(&row[i], &cur[i]) <= 0 :
                                          db_compare_values(&row[i], &cur[i]) >= 0))
                flags |= MARK_REDO;
            break;
        default:
            break;
        }
    }
    status = adjust_statement(db, v, sign > 0) ;
    if (status == DB_OK) {
        plan = sign > 0 ? v->more_plan : v->less_plan;
        count = sign > 0 ? v->more_params : v->less_params;
        for (i = 0; i < count; i++)
            params[i] = plan[i] == ROW_PARAM ? &id : plan[i] & 1 ? &fresh[plan[i] / 2] : &row[plan[i] / 2];
        status = run(db, sign > 0 ? v->more : v->less, params, count, NULL, 1);
    }
    if (status == DB_OK && flags) status = note(db, marks, (unsigned long)integer_of(&id), flags);
    rows_free(db, &found);
    return status;
}

static int by_row(const void *a, const void *b)
{
    const mark_t *x, *y;
    x = (const mark_t *)a;
    y = (const mark_t *)b;
    return x->row < y->row ? -1 : x->row > y->row;
}

static db_status_t average_of(db_t *db, const db_value_t *sum, long count, db_value_t *out)
{
    db_average_t avg;
    db_status_t status;
    db_value_clear(out);
    if (count <= 0 || sum->type == DB_NULL) return DB_OK;
    memset(&avg, 0, sizeof(avg));
    status = db_average_add(db, &avg, sum, 0);
    if (status != DB_OK) return status;
    avg.count = (unsigned long)count;
    db_average_result(&avg, out);
    return DB_OK;
}

/* Groups whose values the adjustments could not give: run the query for
 * each alone, or compute their averages. */
static db_status_t finish(db_t *db, view_t *v, ds_vec_t *marks)
{
    rows_t row, again;
    db_value_t id, averages[DB_MAX_COLUMNS];
    const db_value_t *params[DB_MAX_COLUMNS + 1];
    mark_t *m;
    size_t i, j, n, kept, nulls;
    db_stmt_t *s;
    db_status_t status;
    if (!ds_vec_size(marks)) return DB_OK;
    qsort(ds_vec_data(marks), ds_vec_size(marks), sizeof(mark_t), by_row);
    for (i = kept = 0; i < ds_vec_size(marks); i++) {
        m = (mark_t *)ds_vec_at(marks, i);
        if (kept && ((mark_t *)ds_vec_at(marks, kept - 1))->row == m->row) {
            ((mark_t *)ds_vec_at(marks, kept - 1))->flags |= m->flags;
            continue;
        }
        *(mark_t *)ds_vec_at(marks, kept++) = *m;
    }
    status = own_statement(db, v, &v->read, 2);
    for (i = 0; status == DB_OK && i < kept; i++) {
        m = (mark_t *)ds_vec_at(marks, i);
        integer_value(&id, (long)m->row);
        params[0] = &id;
        memset(&row, 0, sizeof(row));
        status = run(db, v->read, params, 1, &row, 1);
        if (status != DB_OK || !row.count) { rows_free(db, &row); continue; }
        if (m->flags & MARK_REDO) {
            nulls = 0;
            for (j = n = 0; j < v->key_count; j++) {
                const db_value_t *key;
                key = &row.cells[1 + v->key_at + j];
                if (key->type == DB_NULL) { if (j < 64) nulls |= (size_t)1 << j; }
                else params[n++] = key;
            }
            s = nulls < MASKS && v->key_count <= 64 ? v->again[nulls] : NULL;
            if (!s) {
                db_sql_text_t b;
                text_init(db, &b);
                put_query(&b, v, nulls, 1, 1);
                status = prepare(db, v, 0, &b, &s);
                if (status == DB_OK && nulls < MASKS && v->key_count <= 64) v->again[nulls] = s;
            }
            memset(&again, 0, sizeof(again));
            if (status == DB_OK) status = run(db, s, params, n, &again, 1);
            if (s && !(nulls < MASKS && v->key_count <= 64)) db_finalize(s);
            if (status == DB_OK && !again.count) {
                status = own_statement(db, v, &v->cut, 1);
                params[0] = &id;
                if (status == DB_OK) status = run(db, v->cut, params, 1, NULL, 1);
            } else if (status == DB_OK) {
                status = own_statement(db, v, &v->write, 3);
                for (j = 0; j < v->columns; j++) params[j] = &again.cells[j];
                params[v->columns] = &id;
                if (status == DB_OK) status = run(db, v->write, params, v->columns + 1, NULL, 1);
            }
            rows_free(db, &again);
        } else if (m->flags & MARK_AVERAGE) {
            status = own_statement(db, v, &v->average, 4);
            for (j = n = 0; status == DB_OK && j < v->width; j++) {
                if (v->item[j] != ITEM_AVG) continue;
                status = average_of(db, &row.cells[1 + v->s_at[j]], integer_of(&row.cells[1 + v->c_at[j]]),
                                    &averages[n]);
                params[n] = &averages[n];
                n++;
            }
            params[n++] = &id;
            if (status == DB_OK) status = run(db, v->average, params, n, NULL, 1);
            for (j = 0; j + 1 < n; j++) db_value_release(db, &averages[j]);
        }
        rows_free(db, &row);
    }
    return status;
}

/* A view with HAVING holds only the groups that meet it, so the state of
 * one that does not is nowhere to adjust: each group a change touched is
 * made again, the query for that group alone with its HAVING, which
 * replaces the view's row of it, puts one in, or takes it out. */
static int same_keys(const view_t *v, const db_value_t *a, const db_value_t *b)
{
    size_t j;
    for (j = 0; j < v->key_count; j++) {
        const db_value_t *x, *y;
        x = &a[v->key_at + j];
        y = &b[v->key_at + j];
        if ((x->type == DB_NULL) != (y->type == DB_NULL)) return 0;
        if (x->type != DB_NULL && db_compare_values(x, y)) return 0;
    }
    return 1;
}

static db_status_t remake(db_t *db, view_t *v, const db_value_t *row)
{
    rows_t found, again;
    const db_value_t *params[DB_MAX_COLUMNS + 1];
    db_value_t id;
    db_stmt_t *s;
    size_t j, n, nulls;
    db_status_t status;
    nulls = 0;
    for (j = n = 0; j < v->key_count; j++) {
        if (row[v->key_at + j].type == DB_NULL) { if (j < 64) nulls |= (size_t)1 << j; }
        else params[n++] = &row[v->key_at + j];
    }
    s = nulls < MASKS && v->key_count <= 64 ? v->again[nulls] : NULL;
    status = DB_OK;
    if (!s) {
        db_sql_text_t b;
        text_init(db, &b);
        put_query(&b, v, nulls, 1, 1);
        status = prepare(db, v, 0, &b, &s);
        if (status == DB_OK && nulls < MASKS && v->key_count <= 64) v->again[nulls] = s;
    }
    memset(&again, 0, sizeof(again));
    memset(&found, 0, sizeof(found));
    if (status == DB_OK) status = run(db, s, params, n, &again, 1);
    if (s && !(nulls < MASKS && v->key_count <= 64)) db_finalize(s);
    if (status == DB_OK) status = find(db, v, row, &found);
    if (status == DB_OK && found.count) integer_value(&id, integer_of(&found.cells[0]));
    if (status == DB_OK && again.count) {
        status = own_statement(db, v, found.count ? &v->write : &v->put, found.count ? 3 : 0);
        for (j = 0; j < v->columns; j++) params[j] = &again.cells[j];
        params[v->columns] = &id;
        if (status == DB_OK) status = run(db, found.count ? v->write : v->put, params,
                                          v->columns + (found.count != 0), NULL, 1);
    } else if (status == DB_OK && found.count) {
        status = own_statement(db, v, &v->cut, 1);
        params[0] = &id;
        if (status == DB_OK) status = run(db, v->cut, params, 1, NULL, 1);
    }
    rows_free(db, &again);
    rows_free(db, &found);
    return status;
}

typedef struct touched {
    unsigned long hash;
    size_t row;
} touched_t;

static int by_hash(const void *a, const void *b)
{
    const touched_t *x, *y;
    x = (const touched_t *)a;
    y = (const touched_t *)b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    return x->row < y->row ? -1 : x->row > y->row;
}

/* Each group of the delta rows once, however many of them it has. */
static db_status_t regroup(db_t *db, view_t *v, const rows_t *delta)
{
    touched_t *t;
    size_t i, k;
    db_status_t status;
    if (!delta->count) return DB_OK;
    t = (touched_t *)db_alloc(db, delta->count * sizeof(*t));
    if (!t) return db_alloc_error(db);
    for (i = 0; i < delta->count; i++) {
        t[i].hash = db_tuple_hash(&delta->cells[i * delta->width + v->key_at], v->key_count);
        t[i].row = i;
    }
    qsort(t, delta->count, sizeof(*t), by_hash);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < delta->count; i++) {
        const db_value_t *row;
        row = &delta->cells[t[i].row * delta->width];
        for (k = i; k-- > 0 && t[k].hash == t[i].hash;)
            if (same_keys(v, row, &delta->cells[t[k].row * delta->width])) break;
        if (k < i && t[k].hash == t[i].hash) continue;
        status = remake(db, v, row);
    }
    db_free(db, t);
    return status;
}

/* Groups and DISTINCT: the delta rows of each term of the product rule,
 * positive ones first, so a count only reaches zero at its last. */
static db_status_t keep_groups(db_t *db, view_t *v, const size_t *changed, size_t count)
{
    rows_t delta;
    ds_vec_t marks;
    unsigned subset, assignment, mask, members[MAX_CHANGED];
    size_t i, size, d, pass;
    int sign, whole, ok;
    db_status_t status;
    memset(&delta, 0, sizeof(delta));
    status = DB_OK;
    for (subset = 1; status == DB_OK && subset < (1u << count); subset++) {
        for (i = size = 0, mask = 0; i < count; i++)
            if (subset & (1u << i)) {
                members[size++] = (unsigned)changed[i];
                mask |= 1u << changed[i];
            }
        status = delta_statement(db, v, mask);
        for (assignment = 0; status == DB_OK && assignment < (1u << size); assignment++) {
            for (i = d = 0, ok = 1; i < size; i++) {
                base_t *b;
                b = &v->bases[members[i]];
                if (assignment & (1u << i)) { d++; ok = ok && b->befores; }
                else ok = ok && b->afters;
            }
            if (!ok) continue;
            sign = (size & 1) ? 1 : -1;
            if (d & 1) sign = -sign;
            for (i = 0; status == DB_OK && i < size; i++)
                status = fill(db, &v->bases[members[i]], !(assignment & (1u << i)));
            if (status == DB_OK) status = run(db, v->delta[mask], NULL, 0, &delta, sign);
        }
    }
    for (i = 0; i < count; i++) empty(db, &v->bases[changed[i]]);
    if (v->having) {
        if (status == DB_OK) status = regroup(db, v, &delta);
        rows_free(db, &delta);
        return status;
    }
    ds_vec_init(&marks, sizeof(mark_t), &db->context);
    whole = 0;
    for (pass = 0; status == DB_OK && pass < 2 && !whole; pass++)
        for (i = 0; status == DB_OK && i < delta.count && !whole; i++) {
            if ((delta.signs[i] > 0) != (pass == 0)) continue;
            status = apply(db, v, &delta.cells[i * delta.width], delta.signs[i], &marks, &whole);
        }
    rows_free(db, &delta);
    if (status == DB_OK && whole) status = refresh_whole(db, v, 1);
    else if (status == DB_OK) status = finish(db, v, &marks);
    ds_vec_destroy(&marks);
    return status;
}

static db_status_t keep(db_t *db, view_t *v)
{
    size_t changed[MAX_BASES], count, i;
    int whole;
    for (i = count = 0, whole = 0; i < v->base_count; i++) {
        if (v->bases[i].whole) whole = 1;
        if (v->bases[i].whole || ds_vec_size(&v->bases[i].changes)) changed[count++] = i;
        if (v->bases[i].nullable && ds_vec_size(&v->bases[i].changes)) whole = 1;
    }
    if (!count) return DB_OK;
    if (whole || (v->kind != KIND_ROWS && count > MAX_CHANGED)) return refresh_whole(db, v, 1);
    if (v->kind == KIND_ROWS) return keep_rows(db, v, changed, count);
    return keep_groups(db, v, changed, count);
}

/* ---- the cache of views ------------------------------------------------- */

static void view_free(db_t *db, view_t *v)
{
    size_t i;
    for (i = 0; i < (1u << MAX_BASES); i++) db_finalize(v->delta[i]);
    for (i = 0; i < MAX_BASES; i++) {
        db_finalize(v->restore[i]);
        db_finalize(v->forget[i]);
        db_finalize(v->forget_all[i]);
    }
    for (i = 0; i < MASKS; i++) {
        db_finalize(v->find[i]);
        db_finalize(v->again[i]);
    }
    db_finalize(v->more);
    db_finalize(v->less);
    db_finalize(v->put);
    db_finalize(v->cut);
    db_finalize(v->read);
    db_finalize(v->write);
    db_finalize(v->average);
    db_finalize(v->count);
    for (i = 0; i < v->base_count; i++) {
        empty(db, &v->bases[i]);
        if (v->bases[i].shadow) db_table_destroy(db, v->bases[i].shadow);
        ds_vec_destroy(&v->bases[i].changes);
        db_free(db, v->bases[i].key);
        db_free(db, v->bases[i].name);
    }
    for (i = 0; i < DB_MAX_COLUMNS; i++) {
        db_free(db, v->keys[i]);
        db_free(db, v->args[i]);
    }
    db_free(db, v->more_plan);
    db_free(db, v->less_plan);
    db_free(db, v->list);
    db_free(db, v->from);
    db_free(db, v->where);
    db_free(db, v->group);
    db_free(db, v->having);
    db_free(db, v->key);
    db_free(db, v->query);
    db_free(db, v);
}

static view_t *view_new(db_t *db, const char *key, const char *query)
{
    view_t *v;
    size_t i;
    v = (view_t *)db_calloc(db, 1, sizeof(*v));
    if (!v) return NULL;
    for (i = 0; i < MAX_BASES; i++) ds_vec_init(&v->bases[i].changes, sizeof(change_t), &db->context);
    v->key = db_copy(db, key, strlen(key));
    v->query = db_copy(db, query, strlen(query));
    if (!v->key || !v->query) {
        view_free(db, v);
        return NULL;
    }
    return v;
}

static void views_free(db_t *db, struct db_ivm *c)
{
    view_t *v;
    while (c->views) {
        v = c->views;
        c->views = v->next;
        view_free(db, v);
    }
    c->valid = 0;
}

void db_ivm_free(db_t *db)
{
    if (!db->ivm) return;
    views_free(db, db->ivm);
    db_free(db, db->ivm);
    db->ivm = NULL;
}

static long cell_integer(const db_vector_t *v, size_t r);

typedef struct entry {
    char *name;
    long id;
    int populated;
} entry_t;

typedef struct entries {
    entry_t *items;
    size_t count, capacity;
} entries_t;

static db_status_t entry_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    entries_t *e;
    entry_t *grown;
    e = (entries_t *)user;
    if (e->count == e->capacity) {
        size_t capacity;
        capacity = e->capacity ? e->capacity * 2 : 8;
        grown = (entry_t *)db_calloc(db, capacity, sizeof(*grown));
        if (!grown) return db_alloc_error(db);
        if (e->count) memcpy(grown, e->items, e->count * sizeof(*grown));
        db_free(db, e->items);
        e->items = grown;
        e->capacity = capacity;
    }
    if (!b->columns[0].valid[r]) return DB_OK;
    e->items[e->count].name = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    if (!e->items[e->count].name) return db_alloc_error(db);
    e->items[e->count].id = cell_integer(&b->columns[1], r);
    e->items[e->count].populated = cell_integer(&b->columns[2], r) != 0;
    e->count++;
    return DB_OK;
}

static db_table_t *catalog_table(db_t *db, const char *key)
{
    db_table_t **found;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

/* The views as the catalog has them now: read again after any schema
 * change or change of ".incremental", but not while one is being kept. */
static db_status_t ensure_cache(db_t *db)
{
    struct db_ivm *c;
    db_table_t *h;
    entries_t entries;
    view_t *v, **tail;
    char *query;
    size_t i, j;
    db_status_t status;
    db_error_t saved;
    c = db->ivm;
    h = hidden(db);
    if (!c) {
        c = (struct db_ivm *)db_calloc(db, 1, sizeof(*c));
        if (!c) return db_alloc_error(db);
        db->ivm = c;
    }
    if (c->valid && c->ddl_serial == db->ddl_serial && c->hidden_source == (const void *)h &&
        h && c->hidden_serial == h->write_serial)
        return DB_OK;
    if (c->busy && c->valid) return DB_OK;
    views_free(db, c);
    c->serial++;
    if (!h) {
        c->valid = 1;
        c->ddl_serial = db->ddl_serial;
        c->hidden_source = NULL;
        return DB_OK;
    }
    memset(&entries, 0, sizeof(entries));
    status = db_sql_run(db, "SELECT name, id, populated FROM " HIDDEN, 1, entry_row, &entries);
    tail = &c->views;
    for (i = 0; status == DB_OK && i < entries.count; i++) {
        query = db_matview_text(db, entries.items[i].name);
        if (!query) continue;
        v = view_new(db, entries.items[i].name, query);
        db_free(db, query);
        if (!v) { status = db_alloc_error(db); break; }
        v->id = (unsigned long)entries.items[i].id;
        v->populated = entries.items[i].populated;
        *tail = v;
        tail = &v->next;
        saved = db->error;
        v->table = catalog_table(db, v->key);
        if (!v->table || analyze(db, v, 0) != DB_OK || v->columns != ds_vec_size(&v->table->columns)) {
            /* Kept from now on by nothing: REFRESH tells why. */
            v->broken = 1;
            db->error = saved;
            continue;
        }
        for (j = 0; j < v->base_count; j++) {
            status = make_shadow(db, &v->bases[j]);
            if (status != DB_OK) break;
            v->bases[j].table->ivm_serial = c->serial;
        }
    }
    for (i = 0; i < entries.count; i++) db_free(db, entries.items[i].name);
    db_free(db, entries.items);
    if (status != DB_OK) {
        views_free(db, c);
        return status;
    }
    c->valid = 1;
    c->ddl_serial = db->ddl_serial;
    c->hidden_source = h;
    c->hidden_serial = h->write_serial;
    return DB_OK;
}

static view_t *view_of(db_t *db, const char *key)
{
    view_t *v;
    for (v = db->ivm ? db->ivm->views : NULL; v; v = v->next)
        if (!strcmp(v->key, key)) return v;
    return NULL;
}

/* Whether an incremental view reads t: its changes must be kept (when the
 * views cannot be read, as if one did). */
int db_ivm_reads(db_t *db, db_table_t *t)
{
    db_error_t saved;
    if (!db_ivm_present(db)) return 0;
    saved = db->error;
    if (ensure_cache(db) != DB_OK) {
        db->error = saved;
        return 1;
    }
    return t->ivm_serial == db->ivm->serial;
}

db_status_t db_ivm_maintain(db_t *db, size_t mark)
{
    struct db_ivm *c;
    db_change_t *e;
    view_t *v;
    size_t end, i;
    db_status_t status;
    if (!db_ivm_present(db)) return DB_OK;
    end = ds_vec_size(&db->journal);
    if (end <= mark) return DB_OK;
    status = ensure_cache(db);
    if (status != DB_OK) return status;
    c = db->ivm;
    for (i = mark; i < end; i++) {
        e = (db_change_t *)ds_vec_at(&db->journal, i);
        if (e->table && e->table->ivm_serial == c->serial) break;
    }
    if (i == end) return DB_OK;
    c->busy++;
    for (v = c->views; v && status == DB_OK; v = v->next) {
        if (!v->populated || v->broken || v->keeping) continue;
        v->keeping = 1;
        status = collect(db, v, mark, end);
        if (status == DB_OK) status = keep(db, v);
        release(db, v);
        v->keeping = 0;
    }
    c->busy--;
    return status;
}

db_status_t db_ivm_keep(db_t *db, size_t mark)
{
    size_t i;
    if (!db->settings[DB_SETTING_INCREMENTAL_MAINTENANCE]) return db_ivm_maintain(db, mark);
    for (i = mark; i < ds_vec_size(&db->journal); i++) ((db_change_t *)ds_vec_at(&db->journal, i))->ivm_deferred = 1;
    return DB_OK;
}

/* The changes noted since the first one are kept together: the journal
 * from there holds each row's image before them. While they are, the
 * views' own writes keep the views over them at once. */
db_status_t db_ivm_flush(db_t *db)
{
    size_t i, first, end;
    long saved;
    db_status_t status;
    end = ds_vec_size(&db->journal);
    for (first = 0; first < end; first++)
        if (((db_change_t *)ds_vec_at(&db->journal, first))->ivm_deferred) break;
    if (first == end) return DB_OK;
    for (i = first; i < end; i++) ((db_change_t *)ds_vec_at(&db->journal, i))->ivm_deferred = 0;
    saved = db->settings[DB_SETTING_INCREMENTAL_MAINTENANCE];
    db->settings[DB_SETTING_INCREMENTAL_MAINTENANCE] = 0;
    status = db_ivm_maintain(db, first);
    db->settings[DB_SETTING_INCREMENTAL_MAINTENANCE] = saved;
    return status;
}

/* Whether the incremental view keyed key holds its query's rows now: made
 * or refreshed WITH DATA, not broken, and no change waiting for COMMIT
 * (incremental_maintenance = commit) to reach it. A reader may then read
 * it in its query's place. */
int db_ivm_current(db_t *db, const char *key)
{
    db_status_t status;
    db_error_t saved;
    const view_t *v;
    size_t i;
    if (!key || !hidden(db)) return 0;
    saved = db->error;
    status = ensure_cache(db);
    db->error = saved;
    if (status != DB_OK) return 0;
    v = view_of(db, key);
    if (!v || !v->populated || v->broken) return 0;
    for (i = 0; i < ds_vec_size(&db->journal); i++)
        if (((db_change_t *)ds_vec_at(&db->journal, i))->ivm_deferred) return 0;
    return 1;
}

/* ---- statements ---------------------------------------------------------- */

int db_is_incremental(db_t *db, const char *key)
{
    db_status_t status;
    db_error_t saved;
    if (!key || !hidden(db)) return 0;
    saved = db->error;
    status = ensure_cache(db);
    db->error = saved;
    return status == DB_OK && view_of(db, key) != NULL;
}

static db_status_t ensure_hidden(db_t *db)
{
    if (hidden(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN " (name VARCHAR(63) PRIMARY KEY, id INTEGER NOT NULL UNIQUE, "
                      "populated BOOLEAN NOT NULL)", 1, NULL, NULL);
}

/* An INTEGER cell of a result, 0 for NULL or another type; a text's bytes
 * alone (a view need not end where its text does). */
static long cell_integer(const db_vector_t *v, size_t r)
{
    char digits[32];
    size_t n;
    if (!v->valid[r]) return 0;
    if (v->integers) return v->integers[r];
    if (!v->texts) return 0;
    n = v->texts[r].size < sizeof(digits) - 1 ? v->texts[r].size : sizeof(digits) - 1;
    memcpy(digits, v->texts[r].data, n);
    digits[n] = '\0';
    return strtol(digits, NULL, 10);
}

static db_status_t number_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    (void)db;
    *(long *)user = cell_integer(&b->columns[0], r);
    return DB_OK;
}

static db_status_t mark_populated(db_t *db, const char *key, int populated)
{
    db_sql_text_t b;
    db_status_t status;
    text_init(db, &b);
    db_sql_put(&b, "UPDATE " HIDDEN " SET populated = ");
    db_sql_put(&b, populated ? "TRUE" : "FALSE");
    db_sql_put(&b, " WHERE name = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* An index the view keeps itself, named after its number. */
static db_status_t view_index(db_t *db, view_t *v, const char *suffix, size_t at, size_t count)
{
    db_sql_text_t b;
    char name[64];
    size_t i, n;
    int type;
    text_init(db, &b);
    sprintf(name, ".ivm %lu %.20s", v->id, suffix);
    db_sql_put(&b, "CREATE INDEX ");
    db_sql_quoted(&b, name, '"');
    db_sql_put(&b, " ON ");
    db_sql_qualified(&b, v->key);
    db_sql_put(&b, " (");
    for (i = n = 0; i < count && n < 8; i++) {
        type = ((const db_column_t *)ds_vec_at(&v->table->columns, at + i))->type;
        if (type >= DB_ARRAY) continue;
        if (n++) db_sql_put(&b, ", ");
        db_sql_quoted(&b, column_name(v, at + i), '"');
    }
    db_sql_put(&b, ")");
    if (!n) {
        db_free(db, b.data);
        return DB_OK;
    }
    return run_text(db, v, &b);
}

db_status_t db_ivm_create(db_stmt_t *s)
{
    db_t *db;
    view_t *v;
    db_sql_text_t b;
    db_scope_t scope;
    const char *key;
    long id;
    size_t i;
    int saved;
    db_status_t status;
    db = s->db;
    key = s->table_name;
    if (s->if_not_exists && ds_rh_map_contains(&db->catalog, &key)) return DB_OK;
    if (db->writer)
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0,
                             "incremental materialized views need a database whose rows are in memory");
    /* As CREATE TABLE: the schema's owner creates it, and its query reads
     * with the owner's privileges. */
    status = db_check_owner(db, key);
    if (status != DB_OK) return status;
    v = view_new(db, key, s->cursor_query);
    if (!v) return db_alloc_error(db);
    status = analyze(db, v, 1);
    if (status == DB_OK) status = ensure_hidden(db);
    id = 0;
    if (status == DB_OK) status = db_sql_run(db, "SELECT COALESCE(MAX(id), 0) + 1 FROM " HIDDEN, 1, number_row, &id);
    v->id = (unsigned long)id;
    text_init(db, &b);
    if (status == DB_OK) {
        /* The table: the view's columns (named by its list, else by
         * the query), then the hidden ones. */
        db_sql_put(&b, "CREATE TABLE ");
        db_sql_qualified(&b, key);
        if (s->matview_columns) {
            size_t n;
            char name[32];
            n = strlen(s->matview_columns);
            while (n && s->matview_columns[n - 1] != ')') n--;
            if (n) db_sql_add(&b, s->matview_columns, n - 1);
            for (i = 0; v->kind == KIND_GROUPS && i < v->key_count; i++) {
                sprintf(name, ".k%lu", (unsigned long)i + 1);
                db_sql_put(&b, ", ");
                db_sql_quoted(&b, name, '"');
            }
            if (v->kind != KIND_ROWS) db_sql_put(&b, ", \".n\"");
            for (i = 0; v->kind == KIND_GROUPS && i < v->width; i++) {
                if (v->item[i] == ITEM_AVG) {
                    sprintf(name, ".s%lu", (unsigned long)i + 1);
                    db_sql_put(&b, ", ");
                    db_sql_quoted(&b, name, '"');
                }
                if (v->item[i] == ITEM_SUM || v->item[i] == ITEM_AVG) {
                    sprintf(name, ".c%lu", (unsigned long)i + 1);
                    db_sql_put(&b, ", ");
                    db_sql_quoted(&b, name, '"');
                }
            }
            for (i = 0; v->kind == KIND_ROWS && i < v->base_count; i++) {
                sprintf(name, ".r%lu", (unsigned long)i + 1);
                db_sql_put(&b, ", ");
                db_sql_quoted(&b, name, '"');
            }
            db_sql_put(&b, ")");
        }
        db_matview_key_clause(s, &b);
        db_sql_put(&b, " AS (");
        put_query(&b, v, 0, 0, 1);
        db_sql_put(&b, ") WITH NO DATA");
        saved = db->internal_auth;
        db->internal_auth = 1;
        db_scope_enter(db, &scope, key);
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        db_scope_leave(db, &scope);
        db->internal_auth = saved;
    }
    db_free(db, b.data);
    if (status == DB_OK) {
        v->table = catalog_table(db, key);
        if (!v->table || ds_vec_size(&v->table->columns) != v->columns)
            status = db_fail(db, DB_ERROR, 0, "the incremental view's table differs from its query");
    }
    if (status == DB_OK && v->kind == KIND_GROUPS && v->key_count)
        status = view_index(db, v, "k", v->key_at, v->key_count);
    if (status == DB_OK && v->kind == KIND_DISTINCT) status = view_index(db, v, "k", 0, v->width);
    for (i = 0; status == DB_OK && v->kind == KIND_ROWS && i < v->base_count; i++) {
        char suffix[32];
        sprintf(suffix, "r%lu", (unsigned long)i + 1);
        status = view_index(db, v, suffix, v->r_at + i, 1);
    }
    /* A key, and a CQL view's row: one table's rows, each a view row. */
    if (status == DB_OK) status = db_matview_key(s);
    if (status == DB_OK && s->comment_text) {
        if (v->kind != KIND_ROWS || v->base_count != 1 || !s->index_parts_text)
            status = db_fail_state(db, "42601", DB_SYNTAX, 0,
                                   "a CQL view has a primary key and the rows of one table");
        else status = db_cql_view_record(db, key, v->bases[0].key, s->comment_text);
    }
    if (status == DB_OK) status = db_matview_record(db, key, s->cursor_query);
    if (status == DB_OK && !s->no_data) status = refresh_whole(db, v, 1);
    if (status == DB_OK) {
        text_init(db, &b);
        db_sql_put(&b, "INSERT INTO " HIDDEN " VALUES (");
        db_sql_quoted(&b, key, '\'');
        db_sql_put(&b, ", ");
        put_number(&b, (unsigned long)id);
        db_sql_put(&b, s->no_data ? ", FALSE)" : ", TRUE)");
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        db_free(db, b.data);
    }
    view_free(db, v);
    return status;
}

db_status_t db_ivm_refresh(db_t *db, const char *key, int no_data)
{
    view_t *v;
    db_status_t status;
    status = ensure_cache(db);
    if (status != DB_OK) return status;
    v = view_of(db, key);
    if (!v) return db_fail(db, DB_NOT_FOUND, 0, "unknown incremental materialized view");
    if (v->broken) {
        /* Say why it cannot be kept. */
        view_t *again;
        again = view_new(db, v->key, v->query);
        if (!again) return db_alloc_error(db);
        status = analyze(db, again, 0);
        view_free(db, again);
        if (status == DB_OK)
            status = db_fail_state(db, "55000", DB_STATE, 0,
                                   "the incremental view's table no longer matches its query; drop and create it");
        return status;
    }
    db->ivm->busy++;
    status = refresh_whole(db, v, !no_data);
    db->ivm->busy--;
    if (status == DB_OK && v->populated == no_data) status = mark_populated(db, key, !no_data);
    return status;
}

db_status_t db_ivm_forget(db_t *db, const char *key, int schema)
{
    db_sql_text_t b;
    db_status_t status;
    if (!hidden(db)) return DB_OK;
    text_init(db, &b);
    db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE ");
    if (schema) {
        db_sql_put(&b, "SUBSTRING(name FROM 1 FOR ");
        put_number(&b, (unsigned long)strlen(key));
        db_sql_put(&b, ") = ");
    } else db_sql_put(&b, "name = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* A table an incremental view reads keeps its name and columns. */
db_status_t db_ivm_guard(db_stmt_t *s)
{
    db_t *db;
    db_table_t *t;
    view_t *v;
    size_t i;
    db_status_t status;
    char message[192];
    db = s->db;
    if (db->internal_auth || !s->table_name || !db_ivm_present(db)) return DB_OK;
    switch (s->kind) {
    case ST_RENAME_TABLE: case ST_RENAME_COLUMN: case ST_ADD_COLUMN: case ST_DROP_COLUMN: case ST_ALTER_COLUMN:
        break;
    case ST_DROP:
        if (s->drop_view || s->drop_sequence || s->drop_schema || s->drop_module) return DB_OK;
        break;
    case ST_MATVIEW:
        if (s->matview_action != 3) return DB_OK;
        break;
    default:
        return DB_OK;
    }
    t = catalog_table(db, s->table_name);
    if (!t) return DB_OK;
    status = ensure_cache(db);
    if (status != DB_OK) return status;
    if (t->ivm_serial != db->ivm->serial) return DB_OK;
    for (v = db->ivm->views; v; v = v->next)
        for (i = 0; i < v->base_count; i++)
            if (v->bases[i].table == t) {
                sprintf(message, "the incremental materialized view %.60s reads this table; drop it first",
                        db_bare_name(v->key));
                return db_fail_state(db, "2BP01", DB_CONSTRAINT, 0, message);
            }
    return DB_OK;
}
