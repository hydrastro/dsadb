/* CREATE CUBE and DROP CUBE: a cube's definition, kept as the canonical
 * text of its CREATE CUBE in the hidden table ".cubes" (journaled like
 * any row, so the log, snapshots and dumps carry it), and read back for
 * each MDX query that names it. */
#include "mdx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CUBE_CATALOG "\"public\".\".cubes\""

static int present(db_t *db)
{
    const char *key;
    key = ".cubes";
    return ds_rh_map_contains(&db->catalog, &key);
}

typedef db_status_t (*catalog_row_t)(db_t *, const db_batch_t *, size_t, void *);

/* The catalog's own statements: bound values, never spliced. */
static db_status_t catalog_sql(db_t *db, const char *sql, const char **values, size_t count,
                               catalog_row_t receive, void *user)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t i;
    int saved;
    saved = db->internal_auth;
    db->internal_auth = 1;
    s = NULL;
    status = db_prepare(db, sql, &s);
    for (i = 0; status == DB_OK && i < count; ++i)
        status = values[i] ? db_bind_text(s, i + 1, values[i], strlen(values[i])) : db_bind_null(s, i + 1);
    if (status == DB_OK) status = db_execute(s);
    while (status == DB_OK && receive && (status = db_next(s, &batch)) == DB_ROW) {
        status = DB_OK;
        for (i = 0; status == DB_OK && i < batch->row_count; ++i) status = receive(db, batch, i, user);
    }
    if (status == DB_DONE) status = DB_OK;
    db_finalize(s);
    db->internal_auth = saved;
    return status;
}

/* ---- Reading CREATE CUBE ------------------------------------------------ */

typedef struct ddl {
    mdx_lex_t lex;
    mdx_pool_t *pool;
    db_t *db;
} ddl_t;

static int failed(ddl_t *d)
{
    return d->lex.status != DB_OK;
}

static int syntax(ddl_t *d, const char *message)
{
    mdx_syntax(&d->lex, message);
    return 0;
}

static int keyword(ddl_t *d, const char *word)
{
    if (failed(d)) return 0;
    if (!mdx_take(&d->lex, word)) {
        char message[64];
        size_t i;
        strcpy(message, "expected ");
        for (i = 0; word[i]; i++) message[9 + i] = (char)(word[i] >= 'a' && word[i] <= 'z' ? word[i] - 32 : word[i]);
        message[9 + i] = '\0';
        return syntax(d, message);
    }
    return 1;
}

static int punct(ddl_t *d, int token, const char *message)
{
    if (failed(d)) return 0;
    if (d->lex.token != token) return syntax(d, message);
    mdx_next(&d->lex);
    return 1;
}

/* An identifier: folded to lower case unless quoted. */
static char *name(ddl_t *d, const char *what)
{
    char *out, message[64];
    size_t i;
    if (failed(d)) return NULL;
    if (d->lex.token != MT_NAME && d->lex.token != MT_QUOTED) {
        sprintf(message, "expected %s", what);
        syntax(d, message);
        return NULL;
    }
    if (!d->lex.length || d->lex.length > MDX_MAX_NAME || memchr(d->lex.value, '\0', d->lex.length) ||
        d->lex.value[0] == '.') {
        syntax(d, d->lex.length > MDX_MAX_NAME ? "name too long" : "invalid name");
        return NULL;
    }
    out = mdx_copy(d->pool, d->lex.value, d->lex.length);
    if (!out) {
        d->lex.status = d->db->error.code;
        return NULL;
    }
    if (d->lex.token == MT_NAME)
        for (i = 0; out[i]; i++)
            if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] + 32);
    mdx_next(&d->lex);
    return out;
}

static char *quote(ddl_t *d, const char *text)
{
    char *out;
    size_t i, n;
    out = (char *)mdx_alloc(d->pool, 2 * strlen(text) + 3);
    if (!out) {
        d->lex.status = d->db->error.code;
        return NULL;
    }
    n = 0;
    out[n++] = '"';
    for (i = 0; text[i]; i++) {
        if (text[i] == '"') out[n++] = '"';
        out[n++] = text[i];
    }
    out[n++] = '"';
    out[n] = '\0';
    return out;
}

/* A relation: name or schema.name, as quoted SQL. */
static char *relation(ddl_t *d)
{
    char *first, *second, *a, *b, *out;
    first = name(d, "a table's name");
    if (!first) return NULL;
    second = NULL;
    if (d->lex.token == MT_DOT) {
        mdx_next(&d->lex);
        second = name(d, "a table's name");
        if (!second) return NULL;
    }
    a = quote(d, first);
    if (!a) return NULL;
    if (!second) return a;
    b = quote(d, second);
    if (!b) return NULL;
    out = (char *)mdx_alloc(d->pool, strlen(a) + strlen(b) + 2);
    if (!out) {
        d->lex.status = d->db->error.code;
        return NULL;
    }
    sprintf(out, "%s.%s", a, b);
    return out;
}

/* KEY a or KEY (a, b): quoted column names. */
static int columns(ddl_t *d, char **out, size_t *count)
{
    int list;
    char *n;
    *count = 0;
    list = d->lex.token == MT_LPAREN;
    if (list) mdx_next(&d->lex);
    do {
        if (*count == MDX_MAX_KEYS) return syntax(d, "too many key columns");
        n = name(d, "a column's name");
        if (!n) return 0;
        out[*count] = quote(d, n);
        if (!out[*count]) return 0;
        (*count)++;
        if (!list || d->lex.token != MT_COMMA) break;
        mdx_next(&d->lex);
    } while (!failed(d));
    if (list) return punct(d, MT_RPAREN, "expected , or )");
    return !failed(d);
}

static int stops(ddl_t *d, const char *const *words)
{
    size_t i;
    for (i = 0; words && words[i]; i++)
        if (mdx_word(&d->lex, words[i])) return 1;
    return 0;
}

/* An SQL expression up to , or ) or one of words, outside parentheses
 * and brackets: its tokens as written, each run of space and comments
 * one space, so it splices into SQL as one balanced piece. */
static int type_clause(const ddl_t *d);

static char *expression(ddl_t *d, const char *const *words, const char *what)
{
    db_sql_text_t b;
    size_t depth, tokens;
    char *out, message[64];
    memset(&b, 0, sizeof(b));
    b.db = d->db;
    depth = 0;
    tokens = 0;
    while (!failed(d)) {
        int t;
        t = d->lex.token;
        if (t == MT_END) break;
        if (!depth && (t == MT_COMMA || t == MT_RPAREN || stops(d, words) || (tokens && type_clause(d)))) break;
        if (t == MT_SEMI || t == MT_PARAM) {
            syntax(d, t == MT_SEMI ? "unexpected ;" : "parameters cannot appear in a cube");
            break;
        }
        if (t == MT_LPAREN || t == MT_LBRACKET) depth++;
        else if (t == MT_RPAREN || t == MT_RBRACKET) depth--;
        if (tokens && d->lex.spaced) db_sql_add(&b, " ", 1);
        db_sql_add(&b, d->lex.text + d->lex.start, d->lex.end - d->lex.start);
        tokens++;
        mdx_next(&d->lex);
    }
    if (!failed(d) && depth) syntax(d, "unbalanced parentheses");
    if (!failed(d) && !tokens) {
        sprintf(message, "expected %s", what);
        syntax(d, message);
    }
    if (!failed(d) && b.failed) d->lex.status = db_alloc_error(d->db);
    if (failed(d)) {
        db_free(d->db, b.data);
        return NULL;
    }
    out = mdx_copy(d->pool, b.data, b.size);
    db_free(d->db, b.data);
    if (!out) d->lex.status = d->db->error.code;
    return out;
}

/* The bare column an expression is, folded as a name would be, or NULL. */
static char *bare_column(ddl_t *d, const char *expr)
{
    mdx_lex_t l;
    char *out;
    size_t i;
    mdx_lex_init(&l, d->db, d->pool, expr, strlen(expr), 1);
    if (l.token != MT_NAME && l.token != MT_QUOTED) return NULL;
    out = l.value;
    if (l.token == MT_NAME)
        for (i = 0; out[i]; i++)
            if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] + 32);
    if (mdx_next(&l) != MT_END || l.status != DB_OK) return NULL;
    if (!out[0] || strlen(out) > MDX_MAX_NAME || out[0] == '.') return NULL;
    return out;
}

/* TYPE followed by one of its words: a stop for a level's expressions,
 * so that a column called type still reads as one. */
static int type_clause(const ddl_t *d)
{
    mdx_lex_t look;
    size_t i;
    if (!mdx_word(&d->lex, "type")) return 0;
    look = d->lex;
    mdx_next(&look);
    for (i = 1; mdx_level_types[i]; i++)
        if (mdx_word(&look, mdx_level_types[i])) return 1;
    return 0;
}

static int level(ddl_t *d, mdx_level_def_t *lv)
{
    static const char *const key_stops[] = {"as", "caption", "order", NULL};
    static const char *const other_stops[] = {"caption", "order", NULL};
    lv->key = expression(d, key_stops, "a level's key");
    if (!lv->key) return 0;
    if (mdx_take(&d->lex, "as")) {
        lv->name = name(d, "a level's name");
        if (!lv->name) return 0;
    } else {
        lv->name = bare_column(d, lv->key);
        if (failed(d)) return 0;
        if (!lv->name) return syntax(d, "a level made from an expression needs AS and a name");
    }
    while (!failed(d)) {
        if (mdx_take(&d->lex, "caption")) {
            if (lv->caption) return syntax(d, "CAPTION is given twice");
            lv->caption = expression(d, other_stops, "a caption");
        } else if (mdx_take(&d->lex, "order")) {
            if (!keyword(d, "by")) return 0;
            if (lv->order) return syntax(d, "ORDER BY is given twice");
            lv->order = expression(d, other_stops, "an ordering");
        } else if (type_clause(d)) {
            size_t i;
            mdx_next(&d->lex);
            if (lv->type) return syntax(d, "TYPE is given twice");
            for (i = 1; mdx_level_types[i] && !mdx_word(&d->lex, mdx_level_types[i]); i++) {}
            lv->type = (int)i;
            mdx_next(&d->lex);
        } else break;
    }
    return !failed(d);
}

static int levels(ddl_t *d, mdx_hier_def_t *h)
{
    size_t i, last;
    if (!keyword(d, "levels") || !punct(d, MT_LPAREN, "expected (")) return 0;
    do {
        if (h->level_count == MDX_MAX_LEVELS) return syntax(d, "too many levels in a hierarchy");
        if (!level(d, &h->levels[h->level_count])) return 0;
        h->level_count++;
        if (d->lex.token != MT_COMMA) break;
        mdx_next(&d->lex);
    } while (!failed(d));
    /* Typed levels go from coarse to fine, each type once. */
    for (i = last = 0; !failed(d) && i < h->level_count; i++) {
        if (!h->levels[i].type) continue;
        if ((size_t)h->levels[i].type <= last) return syntax(d, "level types go from YEARS down to SECONDS, each once");
        last = (size_t)h->levels[i].type;
    }
    return punct(d, MT_RPAREN, "expected , or )");
}

static int dimension(ddl_t *d, mdx_dim_def_t *dim)
{
    mdx_hier_def_t hiers[MDX_MAX_HIERARCHIES];
    size_t count;
    dim->name = name(d, "a dimension's name");
    if (!dim->name) return 0;
    if (mdx_take(&d->lex, "from")) {
        size_t n;
        dim->table = relation(d);
        if (!dim->table || !keyword(d, "key") || !columns(d, dim->fact_keys, &dim->key_count)) return 0;
        if (!keyword(d, "references") || !columns(d, dim->dim_keys, &n)) return 0;
        if (n != dim->key_count) return syntax(d, "KEY and REFERENCES name different numbers of columns");
    }
    memset(hiers, 0, sizeof(hiers));
    count = 0;
    if (mdx_word(&d->lex, "levels")) {
        hiers[0].name = dim->name;
        if (!levels(d, &hiers[0])) return 0;
        count = 1;
    } else {
        while (!failed(d) && mdx_take(&d->lex, "hierarchy")) {
            if (count == MDX_MAX_HIERARCHIES - 1) return syntax(d, "too many hierarchies");
            hiers[count].name = name(d, "a hierarchy's name");
            if (!hiers[count].name || !levels(d, &hiers[count])) return 0;
            count++;
        }
        if (!failed(d) && !count) return syntax(d, "expected LEVELS or HIERARCHY");
    }
    if (failed(d)) return 0;
    dim->hiers = (mdx_hier_def_t *)mdx_alloc(d->pool, count * sizeof(*dim->hiers));
    if (!dim->hiers) {
        d->lex.status = d->db->error.code;
        return 0;
    }
    memcpy(dim->hiers, hiers, count * sizeof(*hiers));
    dim->hier_count = count;
    return 1;
}

/* SUM(x), COUNT(x), MIN(x), MAX(x) as a whole: values of disjoint cells
 * combine by their sum, least or greatest. */
static int rollup(db_t *db, mdx_pool_t *pool, const char *expr)
{
    mdx_lex_t l;
    int kind;
    size_t depth;
    mdx_lex_init(&l, db, pool, expr, strlen(expr), 1);
    if (l.token != MT_NAME) return MDX_ROLLUP_NONE;
    if (mdx_word(&l, "sum") || mdx_word(&l, "count")) kind = MDX_ROLLUP_SUM;
    else if (mdx_word(&l, "min")) kind = MDX_ROLLUP_MIN;
    else if (mdx_word(&l, "max")) kind = MDX_ROLLUP_MAX;
    else return MDX_ROLLUP_NONE;
    if (mdx_next(&l) != MT_LPAREN) return MDX_ROLLUP_NONE;
    mdx_next(&l);
    if (mdx_word(&l, "distinct")) return MDX_ROLLUP_NONE;
    depth = 1;
    while (l.token != MT_END && l.status == DB_OK) {
        if (l.token == MT_LPAREN) depth++;
        else if (l.token == MT_RPAREN && !--depth) break;
        mdx_next(&l);
    }
    if (l.status != DB_OK || l.token != MT_RPAREN) return MDX_ROLLUP_NONE;
    mdx_next(&l);
    if (l.token != MT_END) return MDX_ROLLUP_NONE;
    return kind;
}

/* The column a measure aggregates, for DRILLTHROUGH: x of SUM(x), MIN(x),
 * MAX(x), AVG(x) or COUNT(x), 1 for COUNT(*), NULL for anything else. */
static char *argument(db_t *db, mdx_pool_t *pool, const char *expr, int *failed_memory)
{
    mdx_lex_t l;
    size_t depth, from, to;
    int count;
    char *out;
    *failed_memory = 0;
    mdx_lex_init(&l, db, pool, expr, strlen(expr), 1);
    if (l.token != MT_NAME) return NULL;
    count = mdx_word(&l, "count");
    if (!count && !mdx_word(&l, "sum") && !mdx_word(&l, "min") && !mdx_word(&l, "max") && !mdx_word(&l, "avg"))
        return NULL;
    if (mdx_next(&l) != MT_LPAREN) return NULL;
    mdx_next(&l);
    if (mdx_word(&l, "distinct") || mdx_word(&l, "all")) return NULL;
    if (count && l.token == MT_STAR) {
        if (mdx_next(&l) != MT_RPAREN || mdx_next(&l) != MT_END) return NULL;
        from = 0;
        to = 1;
        expr = "1";
    } else {
        from = to = l.start;
        depth = 1;
        while (l.token != MT_END && l.status == DB_OK) {
            if (l.token == MT_LPAREN) depth++;
            else if (l.token == MT_RPAREN && !--depth) break;
            to = l.end;
            mdx_next(&l);
        }
        if (l.status != DB_OK || l.token != MT_RPAREN || to == from) return NULL;
        if (mdx_next(&l) != MT_END) return NULL;
    }
    out = mdx_copy(pool, expr + from, to - from);
    if (!out) *failed_memory = 1;
    return out;
}

static int duplicate(const char *a, const char *b)
{
    return mdx_same(a, strlen(a), b, strlen(b));
}

static int check_names(ddl_t *d, mdx_cube_def_t *c)
{
    size_t i, j, k, m, hierarchies;
    hierarchies = 1;
    for (i = 0; i < c->dim_count; i++) {
        mdx_dim_def_t *dim;
        dim = &c->dims[i];
        if (duplicate(dim->name, "measures")) return syntax(d, "a dimension cannot be named Measures");
        for (j = 0; j < i; j++)
            if (duplicate(dim->name, c->dims[j].name)) return syntax(d, "two dimensions have the same name");
        hierarchies += dim->hier_count;
        for (j = 0; j < dim->hier_count; j++) {
            mdx_hier_def_t *h;
            h = &dim->hiers[j];
            for (k = 0; k < j; k++)
                if (duplicate(h->name, dim->hiers[k].name)) return syntax(d, "two hierarchies have the same name");
            for (k = 0; k < h->level_count; k++) {
                if (duplicate(h->levels[k].name, "all")) return syntax(d, "a level cannot be named All");
                for (m = 0; m < k; m++)
                    if (duplicate(h->levels[k].name, h->levels[m].name))
                        return syntax(d, "two levels of a hierarchy have the same name");
            }
        }
    }
    if (hierarchies > MDX_MAX_HIERARCHIES) return syntax(d, "too many hierarchies in a cube");
    for (i = 0; i < c->measure_count; i++)
        for (j = 0; j < i; j++)
            if (duplicate(c->measures[i].name, c->measures[j].name))
                return syntax(d, "two measures have the same name");
    for (i = 0; i < c->calc_count; i++) {
        for (j = 0; j < c->measure_count; j++)
            if (duplicate(c->calcs[i].name, c->measures[j].name)) return syntax(d, "two measures have the same name");
        for (j = 0; j < i; j++)
            if (duplicate(c->calcs[i].name, c->calcs[j].name)) return syntax(d, "two measures have the same name");
    }
    for (i = 0; i < c->agg_count; i++) {
        mdx_agg_def_t *a;
        a = &c->aggs[i];
        for (j = 0; j < i; j++)
            if (duplicate(a->name, c->aggs[j].name)) return syntax(d, "two aggregates have the same name");
        if (strlen(c->name) + strlen(a->name) + 1 > 63) return syntax(d, "a cube's and its aggregate's names are "
                                                                         "too long together (63 bytes)");
        for (j = 0; j < a->count; j++) {
            const mdx_dim_def_t *dim;
            const mdx_hier_def_t *h;
            size_t number, x;
            dim = NULL;
            for (k = 0, number = 1; k < c->dim_count; number += c->dims[k++].hier_count)
                if (duplicate(c->dims[k].name, a->dims[j])) {
                    dim = &c->dims[k];
                    break;
                }
            if (!dim) return syntax(d, "an aggregate names a dimension the cube lacks");
            h = NULL;
            for (x = 0; x < dim->hier_count; x++)
                if (a->hiers[j] ? duplicate(dim->hiers[x].name, a->hiers[j])
                                : dim->hier_count == 1 || duplicate(dim->hiers[x].name, dim->name)) {
                    h = &dim->hiers[x];
                    break;
                }
            if (!h) return syntax(d, a->hiers[j] ? "an aggregate names a hierarchy the dimension lacks"
                                                 : "name the hierarchy: dimension.hierarchy.level");
            number += x;
            for (m = 0; m < h->level_count && !duplicate(h->levels[m].name, a->levels[j]); m++) {}
            if (m == h->level_count) return syntax(d, "an aggregate names a level the hierarchy lacks");
            if (a->depth[number]) return syntax(d, "an aggregate names a hierarchy twice");
            a->depth[number] = (unsigned char)(m + 1);
            a->dims[j] = dim->name;
            a->hiers[j] = h->name;
            a->levels[j] = h->levels[m].name;
        }
    }
    return 1;
}

static void canonical(db_sql_text_t *b, const mdx_cube_def_t *c)
{
    size_t i, j, k;
    db_sql_put(b, "CREATE CUBE ");
    mdx_put_name(b, c->name);
    db_sql_put(b, " ON ");
    db_sql_put(b, c->fact);
    db_sql_put(b, " (");
    for (i = 0; i < c->dim_count; i++) {
        const mdx_dim_def_t *dim;
        dim = &c->dims[i];
        if (i) db_sql_put(b, ", ");
        db_sql_put(b, "DIMENSION ");
        mdx_put_name(b, dim->name);
        if (dim->table) {
            db_sql_put(b, " FROM ");
            db_sql_put(b, dim->table);
            db_sql_put(b, " KEY (");
            for (k = 0; k < dim->key_count; k++) {
                if (k) db_sql_put(b, ", ");
                db_sql_put(b, dim->fact_keys[k]);
            }
            db_sql_put(b, ") REFERENCES (");
            for (k = 0; k < dim->key_count; k++) {
                if (k) db_sql_put(b, ", ");
                db_sql_put(b, dim->dim_keys[k]);
            }
            db_sql_put(b, ")");
        }
        for (j = 0; j < dim->hier_count; j++) {
            const mdx_hier_def_t *h;
            h = &dim->hiers[j];
            db_sql_put(b, " HIERARCHY ");
            mdx_put_name(b, h->name);
            db_sql_put(b, " LEVELS (");
            for (k = 0; k < h->level_count; k++) {
                const mdx_level_def_t *lv;
                lv = &h->levels[k];
                if (k) db_sql_put(b, ", ");
                db_sql_put(b, lv->key);
                db_sql_put(b, " AS ");
                mdx_put_name(b, lv->name);
                if (lv->caption) {
                    db_sql_put(b, " CAPTION ");
                    db_sql_put(b, lv->caption);
                }
                if (lv->order) {
                    db_sql_put(b, " ORDER BY ");
                    db_sql_put(b, lv->order);
                }
                if (lv->type) {
                    db_sql_put(b, " TYPE ");
                    db_sql_put(b, mdx_level_types[lv->type]);
                }
            }
            db_sql_put(b, ")");
        }
    }
    for (i = 0; i < c->measure_count; i++) {
        if (i || c->dim_count) db_sql_put(b, ", ");
        db_sql_put(b, "MEASURE ");
        mdx_put_name(b, c->measures[i].name);
        db_sql_put(b, " AS ");
        db_sql_put(b, c->measures[i].expr);
    }
    for (i = 0; i < c->calc_count; i++) {
        char number[32];
        db_sql_put(b, ", CALCULATED MEASURE ");
        mdx_put_name(b, c->calcs[i].name);
        db_sql_put(b, " AS ");
        db_sql_text_literal(b, c->calcs[i].formula, strlen(c->calcs[i].formula));
        if (c->calcs[i].solve_order) {
            sprintf(number, " SOLVE_ORDER %ld", c->calcs[i].solve_order);
            db_sql_put(b, number);
        }
    }
    for (i = 0; i < c->agg_count; i++) {
        const mdx_agg_def_t *a;
        a = &c->aggs[i];
        db_sql_put(b, ", AGGREGATE ");
        mdx_put_name(b, a->name);
        db_sql_put(b, " (");
        for (j = 0; j < a->count; j++) {
            if (j) db_sql_put(b, ", ");
            mdx_put_name(b, a->dims[j]);
            db_sql_put(b, ".");
            mdx_put_name(b, a->hiers[j]);
            db_sql_put(b, ".");
            mdx_put_name(b, a->levels[j]);
        }
        db_sql_put(b, ")");
    }
    db_sql_put(b, ")");
}

void mdx_aggregate_view(const mdx_cube_def_t *c, const mdx_agg_def_t *a, char *out, size_t size)
{
    size_t n, m;
    n = strlen(c->name);
    m = strlen(a->name);
    if (n + m + 2 > size) {
        out[0] = '\0';
        return;
    }
    memcpy(out, c->name, n);
    out[n] = '$';
    memcpy(out + n + 1, a->name, m + 1);
}

/* The aggregate's dimension tables are joined directly, as an incremental
 * view needs (no derived tables): "mdx$f" the facts, "mdx$d<N>" the N-th
 * dimension; levels and measures read their columns unqualified. */
void mdx_aggregate_query(const mdx_cube_def_t *c, const mdx_agg_def_t *a, db_sql_text_t *b)
{
    size_t i, j, k, l, number, levels;
    char text[64];
    db_sql_put(b, "SELECT ");
    levels = 0;
    for (i = 0, number = 1; i < c->dim_count; i++)
        for (j = 0; j < c->dims[i].hier_count; j++, number++)
            for (l = 1; l <= a->depth[number]; l++) {
                if (levels++) db_sql_put(b, ", ");
                db_sql_put(b, "(");
                db_sql_put(b, c->dims[i].hiers[j].levels[l - 1].key);
                sprintf(text, ") AS \"mdx$h%lul%lu\"", (unsigned long)number, (unsigned long)l);
                db_sql_put(b, text);
            }
    db_sql_put(b, levels ? ", COUNT(*) AS \"mdx$n\"" : "COUNT(*) AS \"mdx$n\"");
    for (i = 0; i < c->measure_count; i++) {
        if (c->measures[i].rollup == MDX_ROLLUP_NONE) continue;
        db_sql_put(b, ", ");
        db_sql_put(b, c->measures[i].expr);
        sprintf(text, " AS \"mdx$m%lu\"", (unsigned long)i);
        db_sql_put(b, text);
    }
    db_sql_put(b, " FROM ");
    db_sql_put(b, c->fact);
    db_sql_put(b, " AS \"mdx$f\"");
    for (i = 0, number = 1; i < c->dim_count; i++) {
        const mdx_dim_def_t *dim;
        int kept;
        dim = &c->dims[i];
        for (j = 0, kept = 0; j < dim->hier_count; j++) kept |= a->depth[number + j] != 0;
        number += dim->hier_count;
        if (!kept || !dim->table) continue;
        db_sql_put(b, " JOIN ");
        db_sql_put(b, dim->table);
        sprintf(text, " AS \"mdx$d%lu\" ON ", (unsigned long)i + 1);
        db_sql_put(b, text);
        for (k = 0; k < dim->key_count; k++) {
            if (k) db_sql_put(b, " AND ");
            db_sql_put(b, "\"mdx$f\".");
            db_sql_put(b, dim->fact_keys[k]);
            sprintf(text, " = \"mdx$d%lu\".", (unsigned long)i + 1);
            db_sql_put(b, text);
            db_sql_put(b, dim->dim_keys[k]);
        }
    }
    if (!levels) return;
    db_sql_put(b, " GROUP BY ");
    levels = 0;
    for (i = 0, number = 1; i < c->dim_count; i++)
        for (j = 0; j < c->dims[i].hier_count; j++, number++)
            for (l = 1; l <= a->depth[number]; l++) {
                if (levels++) db_sql_put(b, ", ");
                db_sql_put(b, "(");
                db_sql_put(b, c->dims[i].hiers[j].levels[l - 1].key);
                db_sql_put(b, ")");
            }
}

void mdx_put_name(db_sql_text_t *b, const char *name)
{
    db_sql_quoted(b, name, '"');
}

db_status_t mdx_cube_parse(db_t *db, mdx_pool_t *pool, const char *text, size_t size, size_t base,
                           mdx_cube_def_t **out, int *if_not_exists)
{
    ddl_t d;
    mdx_cube_def_t *c;
    mdx_dim_def_t dims[MDX_MAX_HIERARCHIES];
    mdx_measure_def_t *measures, *grown;
    mdx_calc_def_t *calcs, *more;
    mdx_agg_def_t *aggs;
    size_t cap, calc_cap, agg_cap;
    db_sql_text_t b;
    *out = NULL;
    if (if_not_exists) *if_not_exists = 0;
    memset(&d, 0, sizeof(d));
    d.pool = pool;
    d.db = db;
    mdx_lex_init(&d.lex, db, pool, text, size, 1);
    d.lex.base = base;
    c = (mdx_cube_def_t *)mdx_alloc(pool, sizeof(*c));
    if (!c) return db->error.code;
    if (mdx_word(&d.lex, "if")) {
        mdx_next(&d.lex);
        if (!keyword(&d, "not") || !keyword(&d, "exists")) return d.lex.status;
        if (if_not_exists) *if_not_exists = 1;
    }
    c->name = name(&d, "the cube's name");
    if (!c->name || !keyword(&d, "on")) return d.lex.status;
    c->fact = relation(&d);
    if (!c->fact || !punct(&d, MT_LPAREN, "expected (")) return d.lex.status;
    memset(dims, 0, sizeof(dims));
    measures = NULL;
    calcs = NULL;
    aggs = NULL;
    cap = calc_cap = agg_cap = 0;
    do {
        if (mdx_take(&d.lex, "dimension")) {
            if (c->dim_count == MDX_MAX_HIERARCHIES - 1) return mdx_syntax(&d.lex, "too many dimensions");
            if (c->measure_count || c->calc_count) return mdx_syntax(&d.lex, "dimensions come before measures");
            if (!dimension(&d, &dims[c->dim_count])) return d.lex.status;
            c->dim_count++;
        } else if (mdx_take(&d.lex, "measure")) {
            static const char *const none[] = {NULL};
            mdx_measure_def_t *m;
            int out_of_memory;
            if (c->measure_count == cap) {
                cap = cap ? cap * 2 : 8;
                grown = (mdx_measure_def_t *)mdx_alloc(pool, cap * sizeof(*grown));
                if (!grown) return db->error.code;
                if (c->measure_count) memcpy(grown, measures, c->measure_count * sizeof(*measures));
                measures = grown;
            }
            m = &measures[c->measure_count];
            m->name = name(&d, "a measure's name");
            if (!m->name || !keyword(&d, "as")) return d.lex.status;
            m->expr = expression(&d, none, "the measure's aggregate");
            if (!m->expr) return d.lex.status;
            m->rollup = rollup(db, pool, m->expr);
            m->argument = argument(db, pool, m->expr, &out_of_memory);
            if (out_of_memory) return db->error.code;
            c->measure_count++;
        } else if (mdx_take(&d.lex, "calculated")) {
            /* CALCULATED MEASURE name AS 'MDX' [SOLVE_ORDER n]: every query's. */
            mdx_calc_def_t *k;
            mdx_node_t *tree;
            size_t at;
            db_status_t status;
            if (!keyword(&d, "measure")) return d.lex.status;
            if (c->calc_count == calc_cap) {
                calc_cap = calc_cap ? calc_cap * 2 : 4;
                more = (mdx_calc_def_t *)mdx_alloc(pool, calc_cap * sizeof(*more));
                if (!more) return db->error.code;
                if (c->calc_count) memcpy(more, calcs, c->calc_count * sizeof(*calcs));
                calcs = more;
            }
            k = &calcs[c->calc_count];
            k->name = name(&d, "a measure's name");
            if (!k->name || !keyword(&d, "as")) return d.lex.status;
            if (d.lex.token != MT_STRING) return mdx_syntax(&d.lex, "expected the MDX formula as a string");
            if (memchr(d.lex.value, '\0', d.lex.length)) return mdx_syntax(&d.lex, "the formula holds a NUL");
            at = d.lex.start;
            k->formula = d.lex.value;
            status = mdx_parse_expression(db, pool, k->formula, d.lex.length, &tree);
            if (status != DB_OK) {
                /* Where in the string literal (exact without doubled quotes). */
                if (db->error.offset <= d.lex.length) db->error.offset += base + at + 1;
                else db->error.offset = base + at;
                return status;
            }
            mdx_next(&d.lex);
            if (mdx_take(&d.lex, "solve_order")) {
                int negative;
                negative = d.lex.token == MT_MINUS;
                if (negative) mdx_next(&d.lex);
                if (d.lex.token != MT_NUMBER || strchr(d.lex.value, '.') || d.lex.length > 9)
                    return mdx_syntax(&d.lex, "SOLVE_ORDER needs an integer");
                k->solve_order = atol(d.lex.value) * (negative ? -1 : 1);
                mdx_next(&d.lex);
            }
            c->calc_count++;
        } else if (mdx_take(&d.lex, "aggregate")) {
            /* AGGREGATE name (dimension[.hierarchy].level, ...). */
            mdx_agg_def_t *a, *bigger;
            if (!c->measure_count) return mdx_syntax(&d.lex, "aggregates come after the measures");
            if (c->agg_count == agg_cap) {
                agg_cap = agg_cap ? agg_cap * 2 : 4;
                bigger = (mdx_agg_def_t *)mdx_alloc(pool, agg_cap * sizeof(*bigger));
                if (!bigger) return db->error.code;
                if (c->agg_count) memcpy(bigger, aggs, c->agg_count * sizeof(*aggs));
                aggs = bigger;
            }
            a = &aggs[c->agg_count];
            memset(a, 0, sizeof(*a));
            a->name = name(&d, "an aggregate's name");
            if (!a->name || !punct(&d, MT_LPAREN, "expected (")) return d.lex.status;
            do {
                char *parts[3];
                size_t n;
                if (a->count == MDX_MAX_HIERARCHIES) return mdx_syntax(&d.lex, "too many levels in an aggregate");
                for (n = 0;;) {
                    parts[n] = name(&d, "dimension.level or dimension.hierarchy.level");
                    if (!parts[n++]) return d.lex.status;
                    if (d.lex.token != MT_DOT || n == 3) break;
                    mdx_next(&d.lex);
                }
                if (n < 2) return mdx_syntax(&d.lex, "expected dimension.level or dimension.hierarchy.level");
                a->dims[a->count] = parts[0];
                a->hiers[a->count] = n == 3 ? parts[1] : NULL;
                a->levels[a->count] = parts[n - 1];
                a->count++;
                if (d.lex.token != MT_COMMA) break;
                mdx_next(&d.lex);
            } while (!failed(&d));
            if (!punct(&d, MT_RPAREN, "expected , or )")) return d.lex.status;
            c->agg_count++;
        } else return mdx_syntax(&d.lex, "expected DIMENSION, MEASURE, CALCULATED MEASURE or AGGREGATE");
        if (d.lex.token != MT_COMMA) break;
        mdx_next(&d.lex);
    } while (!failed(&d));
    if (!punct(&d, MT_RPAREN, "expected , or )")) return d.lex.status;
    while (d.lex.token == MT_SEMI) mdx_next(&d.lex);
    if (d.lex.token != MT_END) return mdx_syntax(&d.lex, "unexpected text after the cube");
    if (!c->measure_count) return mdx_syntax(&d.lex, "a cube needs a measure");
    c->measures = measures;
    c->calcs = calcs;
    c->aggs = aggs;
    if (c->dim_count) {
        c->dims = (mdx_dim_def_t *)mdx_alloc(pool, c->dim_count * sizeof(*c->dims));
        if (!c->dims) return db->error.code;
        memcpy(c->dims, dims, c->dim_count * sizeof(*dims));
    }
    if (!check_names(&d, c)) return d.lex.status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    canonical(&b, c);
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    c->text = mdx_copy(pool, b.data, b.size);
    db_free(db, b.data);
    if (!c->text) return db->error.code;
    *out = c;
    return DB_OK;
}

/* ---- The catalog -------------------------------------------------------- */

static void lower_key(char *out, const char *name, size_t length)
{
    size_t i;
    for (i = 0; i < length; i++) out[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    out[length] = '\0';
}

typedef struct found {
    mdx_pool_t *pool;
    char *definition;
    char *owner;
} found_t;

static db_status_t found_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    found_t *f;
    const db_vector_t *v;
    f = (found_t *)u;
    v = &b->columns[0];
    if (b->column_count != 2 || v->type != DB_TEXT || !v->valid[i])
        return db_fail(db, DB_CORRUPT, 0, "invalid cube catalog row");
    f->definition = mdx_copy(f->pool, v->texts[i].data, v->texts[i].size);
    if (!f->definition) return db->error.code;
    v = &b->columns[1];
    if (v->valid[i]) {
        f->owner = mdx_copy(f->pool, v->texts[i].data, v->texts[i].size);
        if (!f->owner) return db->error.code;
    }
    return DB_OK;
}

static db_status_t lookup(db_t *db, mdx_pool_t *pool, const char *name, size_t length, found_t *out)
{
    char key[MDX_MAX_NAME + 1];
    const char *values[1];
    memset(out, 0, sizeof(*out));
    out->pool = pool;
    if (!present(db) || !length || length > MDX_MAX_NAME) return DB_OK;
    lower_key(key, name, length);
    values[0] = key;
    return catalog_sql(db, "SELECT definition, owner FROM " CUBE_CATALOG " WHERE key = ?", values, 1, found_row, out);
}

db_status_t mdx_cube_load(db_t *db, mdx_pool_t *pool, const char *name, size_t length, mdx_cube_def_t **out)
{
    found_t f;
    db_status_t status;
    *out = NULL;
    status = lookup(db, pool, name, length, &f);
    if (status != DB_OK) return status;
    if (!f.definition) return DB_NOT_FOUND;
    if (strncmp(f.definition, "CREATE CUBE ", 12))
        return db_fail(db, DB_CORRUPT, 0, "invalid cube definition");
    status = mdx_cube_parse(db, pool, f.definition + 12, strlen(f.definition + 12), 0, out, NULL);
    if (status != DB_OK && status != DB_NOMEM && status != DB_LIMIT)
        return db_fail(db, DB_CORRUPT, 0, "invalid cube definition");
    return status;
}

static db_status_t ensure(db_t *db)
{
    if (present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " CUBE_CATALOG " (key VARCHAR(127) PRIMARY KEY, "
                      "name VARCHAR(127) NOT NULL, owner VARCHAR(127), definition TEXT NOT NULL)", 1, NULL, NULL);
}

static void put_expression(db_sql_text_t *b, const char *expr)
{
    db_sql_put(b, "(");
    db_sql_put(b, expr);
    db_sql_put(b, ")");
}

/* A level's expressions, after a comma each; in a derived table each
 * named apart (alias counts them). */
static void put_level(db_sql_text_t *b, const mdx_level_def_t *lv, int first, size_t *alias)
{
    const char *parts[3];
    char name[32];
    size_t i;
    parts[0] = lv->key;
    parts[1] = lv->caption;
    parts[2] = lv->order;
    for (i = 0; i < 3; i++) {
        if (!parts[i]) continue;
        if (!first) db_sql_put(b, ", ");
        first = 0;
        put_expression(b, parts[i]);
        if (alias) {
            sprintf(name, " AS \"mdx$v%lu\"", (unsigned long)(*alias)++);
            db_sql_put(b, name);
        }
    }
}

/* SQL that reads every column the cube names, with the session's own
 * privileges, and no rows: it fails as the cube's queries would. */
static db_status_t validate(db_t *db, const mdx_cube_def_t *c)
{
    db_sql_text_t b;
    db_status_t status;
    size_t i, j, k, groups, aliases;
    char alias[40], column[40];
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT 1");
    for (i = 0; i < c->measure_count; i++) {
        db_sql_put(&b, ", ");
        put_expression(&b, c->measures[i].expr);
    }
    db_sql_put(&b, " FROM ");
    db_sql_put(&b, c->fact);
    db_sql_put(&b, " AS \"mdx$f\"");
    for (i = 0; i < c->dim_count; i++) {
        const mdx_dim_def_t *dim;
        dim = &c->dims[i];
        if (!dim->table) continue;
        sprintf(alias, "\"mdx$d%lu\"", (unsigned long)i);
        db_sql_put(&b, " JOIN (SELECT ");
        for (k = 0; k < dim->key_count; k++) {
            if (k) db_sql_put(&b, ", ");
            db_sql_put(&b, dim->dim_keys[k]);
            sprintf(column, " AS \"mdx$j%lu\"", (unsigned long)k);
            db_sql_put(&b, column);
        }
        aliases = 0;
        for (j = 0; j < dim->hier_count; j++)
            for (k = 0; k < dim->hiers[j].level_count; k++) put_level(&b, &dim->hiers[j].levels[k], 0, &aliases);
        db_sql_put(&b, " FROM ");
        db_sql_put(&b, dim->table);
        db_sql_put(&b, ") AS ");
        db_sql_put(&b, alias);
        db_sql_put(&b, " ON ");
        for (k = 0; k < dim->key_count; k++) {
            if (k) db_sql_put(&b, " AND ");
            db_sql_put(&b, "\"mdx$f\".");
            db_sql_put(&b, dim->fact_keys[k]);
            db_sql_put(&b, " = ");
            db_sql_put(&b, alias);
            sprintf(column, ".\"mdx$j%lu\"", (unsigned long)k);
            db_sql_put(&b, column);
        }
    }
    /* Levels of the fact's own columns group its rows. */
    db_sql_put(&b, " GROUP BY ");
    groups = 0;
    for (i = 0; i < c->dim_count; i++) {
        const mdx_dim_def_t *dim;
        dim = &c->dims[i];
        if (dim->table) continue;
        for (j = 0; j < dim->hier_count; j++)
            for (k = 0; k < dim->hiers[j].level_count; k++) put_level(&b, &dim->hiers[j].levels[k], !groups++, NULL);
    }
    if (!groups) db_sql_put(&b, "()");
    db_sql_put(&b, " LIMIT 0");
    status = db_sql_run_text(db, &b, 0, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* An aggregate's view, by the session (which owns what it makes): DROP
 * MATERIALIZED VIEW IF EXISTS, or CREATE INCREMENTAL MATERIALIZED VIEW. */
static db_status_t aggregate_statement(db_t *db, const mdx_cube_def_t *c, const mdx_agg_def_t *a, int make)
{
    db_sql_text_t b;
    db_status_t status;
    char view[MDX_MAX_NAME * 2 + 2];
    mdx_aggregate_view(c, a, view, sizeof(view));
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, make ? "CREATE INCREMENTAL MATERIALIZED VIEW \"public\"." : "DROP MATERIALIZED VIEW IF EXISTS "
                                                                               "\"public\".");
    db_sql_quoted(&b, view, '"');
    if (make) {
        db_sql_put(&b, " AS ");
        mdx_aggregate_query(c, a, &b);
    }
    status = db_sql_run_text(db, &b, 0, NULL, NULL);
    db_free(db, b.data);
    return status;
}

/* The views of the aggregates of the cube text defines go. */
static db_status_t drop_aggregates(db_t *db, mdx_pool_t *pool, const char *text)
{
    mdx_cube_def_t *old;
    db_status_t status;
    size_t i;
    if (strncmp(text, "CREATE CUBE ", 12)) return db_fail(db, DB_CORRUPT, 0, "invalid cube definition");
    status = mdx_cube_parse(db, pool, text + 12, strlen(text + 12), 0, &old, NULL);
    for (i = 0; status == DB_OK && i < old->agg_count; i++) status = aggregate_statement(db, old, &old->aggs[i], 0);
    return status;
}

/* A cube's aggregates: the views of the cube it replaces go, and each is
 * made again from the facts (a view of the name from a dump too). */
static db_status_t make_aggregates(db_t *db, mdx_pool_t *pool, const mdx_cube_def_t *c, const char *old)
{
    db_status_t status;
    size_t i;
    status = old ? drop_aggregates(db, pool, old) : DB_OK;
    for (i = 0; status == DB_OK && i < c->agg_count; i++) {
        status = aggregate_statement(db, c, &c->aggs[i], 0);
        if (status == DB_OK) status = aggregate_statement(db, c, &c->aggs[i], 1);
    }
    return status;
}

static db_status_t refuse_change(db_t *db)
{
    if (db->read_only)
        return db_fail_state(db, "25006", DB_STATE, 0, "cannot change a cube in a read-only transaction");
    if (db->writer || db->read_store)
        return db_fail_state(db, "0A000", DB_STATE, 0, "cube DDL needs a resident writer");
    return DB_OK;
}

static db_status_t create(db_stmt_t *s)
{
    db_t *db;
    mdx_pool_t pool;
    mdx_cube_def_t *c;
    found_t old;
    db_status_t status;
    char key[MDX_MAX_NAME + 1];
    const char *values[4];
    int if_not_exists;
    db = s->db;
    mdx_pool_init(&pool, db);
    status = mdx_cube_parse(db, &pool, s->cube_text, strlen(s->cube_text), 0, &c, &if_not_exists);
    if (status == DB_OK) status = lookup(db, &pool, c->name, strlen(c->name), &old);
    if (status == DB_OK && old.definition) {
        if (if_not_exists) {
            mdx_pool_free(&pool);
            return DB_OK;
        }
        if (!(s->cube_flags & 2)) status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, "cube already exists");
        else if (old.owner && strcmp(old.owner, db_current_user(db)) && !db_is_owner_user(db_current_user(db)))
            status = db_fail_state(db, "42501", DB_DENIED, 0, "must be the cube's owner to replace it");
    }
    if (status == DB_OK) status = refuse_change(db);
    if (status == DB_OK) status = validate(db, c);
    if (status == DB_OK) status = ensure(db);
    if (status == DB_OK) {
        lower_key(key, c->name, strlen(c->name));
        values[0] = key;
        if (old.definition)
            status = catalog_sql(db, "DELETE FROM " CUBE_CATALOG " WHERE key = ?", values, 1, NULL, NULL);
        values[1] = c->name;
        values[2] = db_current_user(db);
        values[3] = c->text;
        if (status == DB_OK)
            status = catalog_sql(db, "INSERT INTO " CUBE_CATALOG " VALUES (?, ?, ?, ?)", values, 4, NULL, NULL);
    }
    if (status == DB_OK && (c->agg_count || (old.definition && strstr(old.definition, ", AGGREGATE "))))
        status = make_aggregates(db, &pool, c, old.definition);
    mdx_pool_free(&pool);
    return status;
}

static db_status_t drop(db_stmt_t *s)
{
    db_t *db;
    mdx_pool_t pool;
    mdx_lex_t l;
    db_status_t status;
    int if_exists;
    db = s->db;
    mdx_pool_init(&pool, db);
    mdx_lex_init(&l, db, &pool, s->cube_text, strlen(s->cube_text), 1);
    if_exists = 0;
    if (mdx_word(&l, "if")) {
        mdx_next(&l);
        if (!mdx_take(&l, "exists")) mdx_syntax(&l, "expected EXISTS");
        if_exists = 1;
    }
    status = l.status;
    while (status == DB_OK) {
        char key[MDX_MAX_NAME + 1];
        const char *values[1];
        found_t old;
        size_t i;
        if (l.token != MT_NAME && l.token != MT_QUOTED) {
            status = mdx_syntax(&l, "expected a cube's name");
            break;
        }
        if (!l.length || l.length > MDX_MAX_NAME) {
            status = mdx_syntax(&l, "invalid name");
            break;
        }
        memcpy(key, l.value, l.length);
        key[l.length] = '\0';
        if (l.token == MT_NAME)
            for (i = 0; key[i]; i++)
                if (key[i] >= 'A' && key[i] <= 'Z') key[i] = (char)(key[i] + 32);
        status = lookup(db, &pool, key, strlen(key), &old);
        if (status != DB_OK) break;
        if (!old.definition) {
            if (!if_exists) {
                status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown cube");
                break;
            }
        } else {
            if (old.owner && strcmp(old.owner, db_current_user(db)) && !db_is_owner_user(db_current_user(db))) {
                status = db_fail_state(db, "42501", DB_DENIED, 0, "must be the cube's owner to drop it");
                break;
            }
            status = refuse_change(db);
            if (status == DB_OK && strstr(old.definition, ", AGGREGATE "))
                status = drop_aggregates(db, &pool, old.definition);
            if (status != DB_OK) break;
            lower_key(key, key, strlen(key));
            values[0] = key;
            status = catalog_sql(db, "DELETE FROM " CUBE_CATALOG " WHERE key = ?", values, 1, NULL, NULL);
            if (status != DB_OK) break;
        }
        mdx_next(&l);
        if (l.token != MT_COMMA) break;
        mdx_next(&l);
    }
    if (status == DB_OK && (mdx_word(&l, "cascade") || mdx_word(&l, "restrict"))) mdx_next(&l);
    if (status == DB_OK && l.token != MT_END) status = mdx_syntax(&l, "unexpected text after the cube's name");
    mdx_pool_free(&pool);
    return status;
}

db_status_t db_cube_ddl(db_stmt_t *s)
{
    db_status_t status;
    status = (s->cube_flags & 4) ? db_mdx_session(s) : (s->cube_flags & 1) ? create(s) : drop(s);
    if (status == DB_OK) {
        /* MDX prepared against the old definition prepares again. */
        s->db->ddl_serial++;
        s->db->resolution_serial++;
    }
    return status;
}

/* Read the statement's text at prepare: its errors point into it. */
db_status_t db_cube_check(db_stmt_t *s, size_t base)
{
    mdx_pool_t pool;
    mdx_cube_def_t *c;
    db_status_t status;
    if (s->cube_flags & 4) return db_mdx_session_check(s, base);
    if (!(s->cube_flags & 1)) return DB_OK;
    mdx_pool_init(&pool, s->db);
    status = mdx_cube_parse(s->db, &pool, s->cube_text, strlen(s->cube_text), base, &c, NULL);
    mdx_pool_free(&pool);
    return status;
}

/* ---- Logical backup ----------------------------------------------------- */

typedef struct dump {
    db_dump_writer_t write;
    void *user;
} dump_t;

static db_status_t dump_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    dump_t *d;
    const db_vector_t *v;
    db_sql_text_t t;
    db_status_t status;
    int saved;
    d = (dump_t *)u;
    v = &b->columns[0];
    if (v->type != DB_TEXT || !v->valid[i]) return db_fail(db, DB_CORRUPT, 0, "invalid cube catalog row");
    memset(&t, 0, sizeof(t));
    t.db = db;
    db_sql_add(&t, v->texts[i].data, v->texts[i].size);
    db_sql_put(&t, ";\n");
    if (t.failed) {
        db_free(db, t.data);
        return db_alloc_error(db);
    }
    saved = db->internal_auth;
    db->internal_auth = 0;
    status = d->write(d->user, t.data, t.size);
    db->internal_auth = saved;
    db_free(db, t.data);
    return status;
}

db_status_t db_cube_dump(db_t *db, db_dump_writer_t write, void *user)
{
    dump_t d;
    if (!present(db)) return DB_OK;
    d.write = write;
    d.user = user;
    return catalog_sql(db, "SELECT definition FROM " CUBE_CATALOG " ORDER BY key", NULL, 0, dump_row, &d);
}

/* ---- dsadb_cubes ---------------------------------------------------------- */

typedef struct listing {
    struct db_table *view;
    mdx_pool_t pool;
} listing_t;

static void list_add(db_sql_text_t *b, const char *name)
{
    if (b->size) db_sql_put(b, ", ");
    db_sql_put(b, name);
}

static db_status_t cube_row(db_t *db, const db_batch_t *batch, size_t i, void *u)
{
    listing_t *l;
    const db_vector_t *v;
    mdx_cube_def_t *c;
    db_sql_text_t parts[4];
    db_value_t cells[8];
    db_status_t status;
    char *definition, *owner;
    size_t j, k, m;
    l = (listing_t *)u;
    v = &batch->columns[0];
    if (v->type != DB_TEXT || !v->valid[i]) return db_fail(db, DB_CORRUPT, 0, "invalid cube catalog row");
    definition = mdx_copy(&l->pool, v->texts[i].data, v->texts[i].size);
    owner = batch->columns[1].valid[i] ? mdx_copy(&l->pool, batch->columns[1].texts[i].data,
                                                  batch->columns[1].texts[i].size) : NULL;
    if (!definition || (batch->columns[1].valid[i] && !owner)) return db->error.code;
    if (strncmp(definition, "CREATE CUBE ", 12)) return db_fail(db, DB_CORRUPT, 0, "invalid cube definition");
    status = mdx_cube_parse(db, &l->pool, definition + 12, strlen(definition + 12), 0, &c, NULL);
    if (status != DB_OK) return status == DB_NOMEM || status == DB_LIMIT ? status :
                                    db_fail(db, DB_CORRUPT, 0, "invalid cube definition");
    memset(parts, 0, sizeof(parts));
    for (j = 0; j < 4; j++) parts[j].db = db;
    for (j = 0; j < c->dim_count; j++) {
        list_add(&parts[0], c->dims[j].name);
        for (k = 0; k < c->dims[j].hier_count; k++) {
            const mdx_hier_def_t *h;
            h = &c->dims[j].hiers[k];
            if (parts[1].size) db_sql_put(&parts[1], ", ");
            db_sql_put(&parts[1], c->dims[j].name);
            db_sql_put(&parts[1], ".");
            db_sql_put(&parts[1], h->name);
            for (m = 0; m < h->level_count; m++) {
                if (parts[2].size) db_sql_put(&parts[2], ", ");
                db_sql_put(&parts[2], c->dims[j].name);
                db_sql_put(&parts[2], ".");
                db_sql_put(&parts[2], h->name);
                db_sql_put(&parts[2], ".");
                db_sql_put(&parts[2], h->levels[m].name);
            }
        }
    }
    for (j = 0; j < c->measure_count; j++) list_add(&parts[3], c->measures[j].name);
    for (j = 0; j < c->calc_count; j++) list_add(&parts[3], c->calcs[j].name);
    status = DB_OK;
    for (j = 0; j < 4; j++) {
        db_sql_add(&parts[j], "", 0);
        if (parts[j].failed) status = db_alloc_error(db);
    }
    if (status == DB_OK) {
        for (j = 0; j < 8; j++) db_value_clear(&cells[j]);
        cells[0].type = DB_TEXT;
        cells[0].u.basic.text.data = c->name;
        cells[0].u.basic.text.size = strlen(c->name);
        if (owner) {
            cells[1].type = DB_TEXT;
            cells[1].u.basic.text.data = owner;
            cells[1].u.basic.text.size = strlen(owner);
        }
        cells[2].type = DB_TEXT;
        cells[2].u.basic.text.data = c->fact;
        cells[2].u.basic.text.size = strlen(c->fact);
        for (j = 0; j < 4; j++) {
            cells[3 + j].type = DB_TEXT;
            cells[3 + j].u.basic.text.data = parts[j].data;
            cells[3 + j].u.basic.text.size = parts[j].size;
        }
        cells[7].type = DB_TEXT;
        cells[7].u.basic.text.data = definition;
        cells[7].u.basic.text.size = strlen(definition);
        status = db_info_append(db, l->view, cells);
    }
    for (j = 0; j < 4; j++) db_free(db, parts[j].data);
    return status;
}

db_status_t db_cube_rows(db_t *db, struct db_table *view)
{
    listing_t l;
    db_status_t status;
    if (!present(db)) return DB_OK;
    l.view = view;
    mdx_pool_init(&l.pool, db);
    status = catalog_sql(db, "SELECT definition, owner FROM " CUBE_CATALOG " ORDER BY key", NULL, 0, cube_row, &l);
    mdx_pool_free(&l.pool);
    return status;
}
