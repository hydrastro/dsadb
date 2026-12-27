/* MDX evaluation over a cube's star schema (mdx.h). A query is evaluated
 * in passes: each pass computes every axis and every cell from what is
 * known, and a cell not yet read is noted and taken as empty. Between
 * passes the noted cells are read, grouped by their levels into one
 * GROUP BY each, run with the session's privileges. A pass that meets
 * no unread cell is the answer: its axes and cells make the rows. */
#include "mdx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 200              /* Calculated members and named sets within one another. */
#define MAX_TUPLES 20000000UL      /* Tuples of one set. */
#define MAX_CELLS 20000000UL       /* Cells of one result. */
#define MAX_PASSES 64
#define IN_LIST_LIMIT 256          /* Keys a GROUP BY's level filter lists. */

enum { MK_ALL, MK_REAL, MK_MEASURE, MK_CALC, MK_AGG };
enum { V_EMPTY, V_INT, V_DOUBLE, V_DECIMAL, V_STRING, V_BOOL, V_MEMBER, V_TUPLE, V_SET, V_LEVEL, V_HIER, V_DIM,
       V_NULL, V_SYMBOL };

typedef struct mx_member mx_member_t;
typedef struct mx_hier mx_hier_t;
typedef struct mx_set mx_set_t;

struct mx_member {
    mx_hier_t *hier;
    mx_member_t *parent;
    int kind;
    size_t depth;                  /* All 0; a level's members its number; measures 0. */
    db_value_t key, caption, order;
    const char *key_text;          /* The key as text: how rows find members. */
    size_t key_length;
    const char *name;
    size_t name_length;
    mx_member_t **children;
    size_t child_count, child_cap;
    size_t level_index;            /* Its place in its level, in hierarchy order. */
    size_t pre, post;              /* Its place in the hierarchy, parents first or last. */
    int key_name;                  /* A sibling shares its name: its unique name uses &[key]. */
    size_t measure;                /* MK_MEASURE: the cube's measure. */
    const mdx_with_t *with;        /* MK_CALC: WITH MEMBER. */
    size_t with_index;
    mx_set_t *agg;                 /* MK_AGG: the tuples it aggregates. */
    unsigned long agg_hash;
};

struct mx_set {
    size_t arity, count, cap;
    mx_member_t **m;               /* count tuples of arity members. */
};

#define TUPLE(s, i) ((s)->m + (i) * (s)->arity)

typedef struct mx_level {
    mx_hier_t *hier;
    size_t depth;
    const char *name;
    int type;                      /* MDX_LEVEL_*. */
} mx_level_t;

typedef struct mx_dim {
    size_t index;                  /* 0: Measures; others the cube's dimension index + 1. */
    const mdx_dim_def_t *def;
    const char *name;
    mx_hier_t *hiers[MDX_MAX_HIERARCHIES];
    size_t hier_count;
} mx_dim_t;

struct mx_hier {
    size_t index;                  /* 0: Measures. */
    mx_dim_t *dim;
    const mdx_hier_def_t *def;     /* NULL: Measures. */
    size_t def_index;              /* Its place in its dimension. */
    const char *name;
    mx_level_t levels[MDX_MAX_LEVELS + 1];
    size_t level_count;            /* Below All. */
    mx_member_t all;
    int loaded;
    mx_member_t **level_members[MDX_MAX_LEVELS + 1];
    size_t level_sizes[MDX_MAX_LEVELS + 1];
    mx_member_t **calcs;           /* WITH MEMBER on the hierarchy. */
    size_t calc_count;
    mx_member_t **ordered;         /* All and every member, parents first. */
    size_t ordered_count;
};

typedef struct mx_val {
    int kind;
    long i;
    double d;
    db_value_t dec;                /* V_DECIMAL: DB_DECIMAL or DB_BIGINT. */
    const char *s;                 /* V_STRING. */
    size_t n;
    mx_member_t *m;
    mx_set_t *set;                 /* V_TUPLE: one tuple. */
    mx_level_t *level;
    mx_hier_t *hier;
    mx_dim_t *dim;
    const mdx_node_t *node;        /* V_SYMBOL: a name that names nothing (DESC, LEAVES...). */
} mx_val_t;

typedef struct mx_ctx {
    mx_member_t *m[MDX_MAX_HIERARCHIES];
} mx_ctx_t;

enum { CELL_PENDING, CELL_DONE, CELL_ROLLING };

typedef struct mx_cell {
    mx_member_t **m;               /* One coordinate per hierarchy, the measure first. */
    unsigned long hash;
    int state;
    mx_val_t value;
    struct mx_cell *next;          /* Pending cells. */
} mx_cell_t;

typedef struct mx_iter {
    const mx_set_t *set;
    size_t index;
} mx_iter_t;

/* A subselect's space (FROM (SELECT ...)): the key paths one hierarchy
 * keeps. A hierarchy loads only the rows of its dimension inside every
 * space of that dimension, and every fact query keeps only the facts
 * inside every space, so the totals are of what the space holds. */
typedef struct mx_space {
    size_t hier;                   /* The hierarchy's index. */
    size_t count;
    size_t *depths;                /* Each path's length. */
    db_value_t *keys;              /* Path i's keys from keys[i * MDX_MAX_LEVELS]. */
    struct mx_space *next;
} mx_space_t;

typedef struct mx_engine {
    db_t *db;
    db_stmt_t *stmt;
    mdx_query_t *q;
    mx_space_t *spaces;
    const mdx_cube_def_t *cube;
    mdx_pool_t pool;               /* The execution's: members, cells. */
    mdx_pool_t pass;               /* A pass's: sets, strings. */
    mx_dim_t dims[MDX_MAX_HIERARCHIES];
    size_t dim_count;
    mx_hier_t hiers[MDX_MAX_HIERARCHIES];
    size_t hier_count;
    mx_member_t **measures;
    ds_rh_map_t children;          /* (parent, key) to member. */
    ds_rh_map_t byname;            /* (parent, name) to the first member so named. */
    ds_rh_map_t cells;
    ds_rh_map_t aggs;              /* Aggregate members by their tuples. */
    ds_rh_map_t resolved;          /* An MN_ID node to what it names. */
    ds_rh_map_t parsed;            /* StrToSet's texts to their trees. */
    int maps;                      /* Which maps are made. */
    mx_cell_t *pending;
    size_t pending_count;
    int missing;
    unsigned depth;
    mx_member_t **with_members;    /* Per WITH: its member, NULL for a set. */
    mx_set_t **with_sets;          /* Per WITH SET, this pass. */
    int *with_state;
    mx_ctx_t base;
    int base_empty;                /* WHERE named an empty set. */
    mx_iter_t iters[MAX_DEPTH];
    size_t iter_count;
    const mdx_node_t *prune;       /* A NON EMPTY axis's crossjoin, read for the tuples that have facts. */
    struct pruned *pruned;         /* Crossjoins read so: the next pass reads them no more. */
    size_t passes, queries, loaded;
    db_sql_text_t log;
    size_t log_lines;
    /* The cube's aggregates: -1 one this query cannot read (not kept
     * current, or not the session's to read); the one being read. */
    int *agg_state;
    const mdx_agg_def_t *agg;
    char agg_view[MDX_MAX_NAME * 2 + 2];
    struct keymap *keymaps[MDX_MAX_HIERARCHIES];   /* By dimension: its rows by key, once read. */
} mx_engine_t;

static db_status_t eval(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out);
static db_status_t cell_value(mx_engine_t *e, const mx_ctx_t *c, mx_val_t *out);
static db_status_t load_hierarchy(mx_engine_t *e, mx_hier_t *h);
typedef struct params {
    db_value_t *values;
    size_t count, cap;
} params_t;
static db_status_t space_condition(mx_engine_t *e, db_sql_text_t *b, params_t *p, const mx_space_t *sp, int raw);

/* ---- Errors ------------------------------------------------------------- */

static db_status_t fail(mx_engine_t *e, const mdx_node_t *n, const char *message)
{
    return db_fail_state(e->db, "42804", DB_TYPE, n ? n->at : 0, message);
}

static db_status_t fail_named(mx_engine_t *e, const mdx_node_t *n, const char *what, const char *name, size_t length)
{
    char message[192];
    if (length > 120) length = 120;
    sprintf(message, "%s %.*s", what, (int)length, name);
    return db_fail_state(e->db, "42704", DB_NOT_FOUND, n ? n->at : 0, message);
}

static db_status_t memory(mx_engine_t *e)
{
    return e->db->error.code != DB_OK ? e->db->error.code : db_alloc_error(e->db);
}

static db_status_t map_error(mx_engine_t *e)
{
    e->db->allocation_error = DB_NOMEM;
    return db_alloc_error(e->db);
}

/* ---- Hashing ------------------------------------------------------------ */

static unsigned long hash_bytes(unsigned long h, const void *data, size_t n)
{
    const unsigned char *p;
    size_t i;
    p = (const unsigned char *)data;
    for (i = 0; i < n; i++) h = (h ^ p[i]) * 16777619UL;
    return h;
}

static unsigned long hash_pointers(unsigned long h, mx_member_t *const *m, size_t n)
{
    return hash_bytes(h, m, n * sizeof(*m));
}

typedef struct child_key {
    const mx_member_t *parent;
    const char *text;
    size_t length;
    int null_key;
} child_key_t;

static unsigned long child_hash(const void *key, void *user)
{
    const child_key_t *k;
    unsigned long h;
    (void)user;
    k = (const child_key_t *)key;
    h = hash_bytes(2166136261UL, &k->parent, sizeof(k->parent));
    h = hash_bytes(h, k->text, k->length);
    return h ^ (unsigned long)k->null_key;
}

static bool child_equal(const void *a, const void *b, void *user)
{
    const child_key_t *x, *y;
    (void)user;
    x = (const child_key_t *)a;
    y = (const child_key_t *)b;
    return x->parent == y->parent && x->null_key == y->null_key && x->length == y->length &&
           !memcmp(x->text, y->text, x->length);
}

static unsigned long cell_hash(const void *key, void *user)
{
    (void)user;
    return (*(mx_cell_t *const *)key)->hash;
}

static bool cell_equal(const void *a, const void *b, void *user)
{
    const mx_cell_t *x, *y;
    x = *(mx_cell_t *const *)a;
    y = *(mx_cell_t *const *)b;
    return x->hash == y->hash && !memcmp(x->m, y->m, ((mx_engine_t *)user)->hier_count * sizeof(*x->m));
}

static int same_set(const mx_set_t *a, const mx_set_t *b)
{
    return a->arity == b->arity && a->count == b->count &&
           !memcmp(a->m, b->m, a->count * a->arity * sizeof(*a->m));
}

static unsigned long agg_hash(const void *key, void *user)
{
    (void)user;
    return (*(mx_member_t *const *)key)->agg_hash;
}

static bool agg_equal(const void *a, const void *b, void *user)
{
    const mx_member_t *x, *y;
    (void)user;
    x = *(mx_member_t *const *)a;
    y = *(mx_member_t *const *)b;
    return x->agg_hash == y->agg_hash && same_set(x->agg, y->agg);
}

static unsigned long node_hash(const void *key, void *user)
{
    (void)user;
    return hash_bytes(2166136261UL, key, sizeof(const mdx_node_t *));
}

static bool node_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const mdx_node_t *const *)a == *(const mdx_node_t *const *)b;
}

static unsigned long pointer_hash(const void *key, void *user)
{
    (void)user;
    return hash_bytes(2166136261UL, key, sizeof(void *));
}

static bool pointer_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(void *const *)a == *(void *const *)b;
}

/* Tuples as keys of a temporary map: a pointer to the tuple's first
 * member; the arity is the map's user. */
static unsigned long tuple_hash(const void *key, void *user)
{
    return hash_pointers(2166136261UL, *(mx_member_t **const *)key, *(size_t *)user);
}

static bool tuple_equal(const void *a, const void *b, void *user)
{
    return !memcmp(*(mx_member_t **const *)a, *(mx_member_t **const *)b, *(size_t *)user * sizeof(mx_member_t *));
}

static db_status_t map_init(mx_engine_t *e, ds_rh_map_t *map, size_t key, size_t value,
                            ds_rh_map_hash_func_t hash, ds_rh_map_equal_func_t equal, void *user)
{
    ds_rh_map_config_t config;
    ds_rh_map_config_init(&config);
    config.key_size = key;
    config.value_size = value;
    config.hash = hash;
    config.equal = equal;
    config.user = user;
    config.context = &e->db->context;
    if (ds_rh_map_init(map, &config, 16) != DS_OK) {
        return map_error(e);
    }
    return DB_OK;
}

/* ---- Values ------------------------------------------------------------- */

static void clear(mx_val_t *v)
{
    memset(v, 0, sizeof(*v));
}

static int is_number(const mx_val_t *v)
{
    return v->kind == V_INT || v->kind == V_DOUBLE || v->kind == V_DECIMAL;
}

static double to_double(const mx_val_t *v)
{
    switch (v->kind) {
    case V_INT: return (double)v->i;
    case V_DOUBLE: return v->d;
    case V_DECIMAL: return db_to_double(&v->dec);
    case V_BOOL: return v->i ? 1.0 : 0.0;
    case V_STRING: return strtod(v->s, NULL);
    default: return 0.0;
    }
}

static void set_double(mx_val_t *v, double d)
{
    clear(v);
    if (d != d || d > 1.7976931348623157e308 || d < -1.7976931348623157e308) {
        v->kind = V_EMPTY;          /* No value for 0/0 or an overflow: empty. */
        return;
    }
    v->kind = V_DOUBLE;
    v->d = d;
}

static void set_int(mx_val_t *v, long i)
{
    clear(v);
    v->kind = V_INT;
    v->i = i;
}

/* A value read from the database: its own type kept where MDX has it. */
static db_status_t from_column(mx_engine_t *e, mdx_pool_t *pool, const db_vector_t *vec, size_t row, mx_val_t *out)
{
    db_value_t v;
    db_status_t status;
    clear(out);
    if (!vec->valid[row]) return DB_OK;
    if (vec->type == DB_DOUBLE && vec->reals) {
        set_double(out, vec->reals[row]);
        return DB_OK;
    }
    if (vec->type == DB_BIGINT) {
        char *end;
        long x;
        x = strtol(vec->texts[row].data, &end, 10);
        if (*end == '\0' && x != LONG_MAX && x != LONG_MIN) {
            set_int(out, x);
            return DB_OK;
        }
    }
    status = db_vector_cell(e->db, vec, row, &v);
    if (status != DB_OK) return status;
    switch (v.type) {
    case DB_NULL: return DB_OK;
    case DB_INTEGER: set_int(out, v.u.basic.integer); return DB_OK;
    case DB_BOOLEAN: out->kind = V_BOOL; out->i = v.u.basic.integer != 0; return DB_OK;
    case DB_DOUBLE: set_double(out, v.u.real); return DB_OK;
    case DB_BIGINT: case DB_DECIMAL: out->kind = V_DECIMAL; out->dec = v; return DB_OK;
    default: {
        db_text_t t;
        char buffer[DB_VALUE_TEXT];
        t = db_text_form(&v, buffer);
        out->kind = V_STRING;
        out->s = mdx_copy(pool, t.data, t.size);
        out->n = t.size;
        return out->s ? DB_OK : memory(e);
    }
    }
}

/* A value as text, for concatenation and the string functions. */
static db_status_t to_text(mx_engine_t *e, const mx_val_t *v, const char **out, size_t *length)
{
    char buffer[64];
    db_text_t t;
    switch (v->kind) {
    case V_EMPTY: *out = ""; *length = 0; return DB_OK;
    case V_STRING: *out = v->s; *length = v->n; return DB_OK;
    case V_INT: sprintf(buffer, "%ld", v->i); break;
    case V_BOOL: strcpy(buffer, v->i ? "True" : "False"); break;
    case V_DOUBLE: {
        db_value_t d;
        char number[DB_VALUE_TEXT];
        db_value_clear(&d);
        d.type = DB_DOUBLE;
        d.u.real = v->d;
        t = db_text_form(&d, number);
        *out = mdx_copy(&e->pass, t.data, t.size);
        *length = t.size;
        return *out ? DB_OK : memory(e);
    }
    case V_DECIMAL: {
        char number[DB_VALUE_TEXT];
        t = db_text_form(&v->dec, number);
        *out = mdx_copy(&e->pass, t.data, t.size);
        *length = t.size;
        return *out ? DB_OK : memory(e);
    }
    default:
        return db_fail_state(e->db, "42804", DB_TYPE, 0, "a value is needed, not a member or set");
    }
    *out = mdx_copy(&e->pass, buffer, strlen(buffer));
    *length = strlen(buffer);
    return *out ? DB_OK : memory(e);
}

/* MDX's comparison: an empty value is zero beside a number and the
 * empty string beside a string, collating just before them. */
static int compare_values(mx_engine_t *e, const mx_val_t *a, const mx_val_t *b)
{
    if (a->kind == V_STRING || b->kind == V_STRING) {
        const char *x, *y;
        size_t xn, yn;
        int r;
        if (to_text(e, a, &x, &xn) != DB_OK || to_text(e, b, &y, &yn) != DB_OK) return 0;
        r = memcmp(x, y, xn < yn ? xn : yn);
        if (r) return r < 0 ? -1 : 1;
        if (xn != yn) return xn < yn ? -1 : 1;
    } else {
        if (a->kind == V_INT && b->kind == V_INT) {
            if (a->i != b->i) return a->i < b->i ? -1 : 1;
        } else if (a->kind == V_DECIMAL && b->kind == V_DECIMAL) {
            int r;
            r = db_numeric_compare(&a->dec, &b->dec);
            if (r) return r < 0 ? -1 : 1;
        } else {
            double x, y;
            x = to_double(a);
            y = to_double(b);
            if (x != y) return x < y ? -1 : 1;
        }
    }
    if ((a->kind == V_EMPTY) != (b->kind == V_EMPTY)) return a->kind == V_EMPTY ? -1 : 1;
    return 0;
}

/* + - * on numbers: exact while both are, a double otherwise. */
static db_status_t arithmetic(mx_engine_t *e, int op, const mx_val_t *a, const mx_val_t *b, mx_val_t *out)
{
    mx_val_t x, y;
    if (a->kind == V_EMPTY && b->kind == V_EMPTY) {
        clear(out);
        return DB_OK;
    }
    x = *a;
    y = *b;
    if (x.kind == V_EMPTY) set_int(&x, 0);
    if (y.kind == V_EMPTY) set_int(&y, 0);
    if (x.kind == V_BOOL) set_int(&x, x.i ? 1 : 0);
    if (y.kind == V_BOOL) set_int(&y, y.i ? 1 : 0);
    if (!is_number(&x) || !is_number(&y))
        return db_fail_state(e->db, "42804", DB_TYPE, 0, "arithmetic needs numbers");
    if (op == MT_SLASH) {
        double d;
        d = to_double(&y);
        if (d == 0.0) clear(out);   /* No infinity: x / 0 is empty. */
        else set_double(out, to_double(&x) / d);
        return DB_OK;
    }
    if (x.kind == V_INT && y.kind == V_INT) {
        long r;
        if (op == MT_PLUS) {
            r = (long)((unsigned long)x.i + (unsigned long)y.i);
            if (!((x.i >= 0) == (y.i >= 0) && (r >= 0) != (x.i >= 0))) {
                set_int(out, r);
                return DB_OK;
            }
        } else if (op == MT_MINUS) {
            r = (long)((unsigned long)x.i - (unsigned long)y.i);
            if (!((x.i >= 0) != (y.i >= 0) && (r >= 0) != (x.i >= 0))) {
                set_int(out, r);
                return DB_OK;
            }
        } else {
            if (x.i == 0 || y.i == 0) {
                set_int(out, 0);
                return DB_OK;
            }
            if (!(x.i == -1 && y.i == LONG_MIN) && !(y.i == -1 && x.i == LONG_MIN)) {
                r = (long)((unsigned long)x.i * (unsigned long)y.i);
                if (r / y.i == x.i) {
                    set_int(out, r);
                    return DB_OK;
                }
            }
        }
    }
    if (x.kind != V_DOUBLE && y.kind != V_DOUBLE) {
        db_value_t p, q, r;
        db_status_t status;
        db_value_clear(&p);
        db_value_clear(&q);
        if (x.kind == V_INT) {
            p.type = DB_INTEGER;
            p.u.basic.integer = x.i;
        } else p = x.dec;
        if (y.kind == V_INT) {
            q.type = DB_INTEGER;
            q.u.basic.integer = y.i;
        } else q = y.dec;
        status = db_numeric_op(e->db, op == MT_PLUS ? OP_ADD : op == MT_MINUS ? OP_SUB : OP_MUL, &p, &q, 0, &r);
        if (status == DB_OK) {
            clear(out);
            out->kind = V_DECIMAL;
            out->dec = r;
            return DB_OK;
        }
        db_clear_error(e->db);
    }
    if (op == MT_PLUS) set_double(out, to_double(&x) + to_double(&y));
    else if (op == MT_MINUS) set_double(out, to_double(&x) - to_double(&y));
    else set_double(out, to_double(&x) * to_double(&y));
    return DB_OK;
}


/* ---- SQL the engine runs ------------------------------------------------- */

typedef db_status_t (*row_fn)(mx_engine_t *, const db_batch_t *, size_t, void *);

static void log_line(mx_engine_t *e, const char *what, const char *text)
{
    if (!e->q->explain) return;
    if (e->log_lines++) db_sql_put(&e->log, "\n");
    db_sql_put(&e->log, what);
    db_sql_put(&e->log, text);
}

/* Run b's SQL with params bound in order, each row to row. */
static db_status_t run_sql(mx_engine_t *e, db_sql_text_t *b, const db_value_t *params, size_t count, row_fn row,
                           void *user, const char *what)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t i;
    if (b->failed || !b->data) return db_alloc_error(e->db);
    e->queries++;
    log_line(e, what, b->data);
    s = NULL;
    status = db_prepare(e->db, b->data, &s);
    for (i = 0; status == DB_OK && i < count; i++) status = db_bind_cell(s, i + 1, &params[i]);
    if (status == DB_OK) {
        db_raw_doubles(s, 1);
        status = db_execute(s);
    }
    while (status == DB_OK && (status = db_next(s, &batch)) == DB_ROW) {
        status = DB_OK;
        for (i = 0; status == DB_OK && i < batch->row_count; i++) status = row(e, batch, i, user);
    }
    if (status == DB_DONE) status = DB_OK;
    db_finalize(s);
    return status;
}

static void put_expr(db_sql_text_t *b, const char *expr)
{
    db_sql_put(b, "(");
    db_sql_put(b, expr);
    db_sql_put(b, ")");
}

/* ---- The cube's hierarchies ---------------------------------------------- */

typedef struct name_key {
    const mx_member_t *parent;
    const char *name;
    size_t length;
} name_key_t;

static unsigned long name_hash(const void *key, void *user)
{
    const name_key_t *k;
    unsigned long h;
    size_t i;
    (void)user;
    k = (const name_key_t *)key;
    h = hash_bytes(2166136261UL, &k->parent, sizeof(k->parent));
    for (i = 0; i < k->length; i++) {
        unsigned char c;
        c = (unsigned char)k->name[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        h = (h ^ c) * 16777619UL;
    }
    return h;
}

static bool name_equal(const void *a, const void *b, void *user)
{
    const name_key_t *x, *y;
    (void)user;
    x = (const name_key_t *)a;
    y = (const name_key_t *)b;
    return x->parent == y->parent && mdx_same(x->name, x->length, y->name, y->length);
}

#define MAP_CHILDREN 1
#define MAP_BYNAME 2
#define MAP_CELLS 4
#define MAP_AGGS 8
#define MAP_RESOLVED 16
#define MAP_PARSED 32

typedef struct text_key {
    const char *text;
    size_t length;
} text_key_t;

static unsigned long text_hash(const void *key, void *user)
{
    const text_key_t *k;
    (void)user;
    k = (const text_key_t *)key;
    return hash_bytes(2166136261UL, k->text, k->length);
}

static bool text_equal(const void *a, const void *b, void *user)
{
    const text_key_t *x, *y;
    (void)user;
    x = (const text_key_t *)a;
    y = (const text_key_t *)b;
    return x->length == y->length && !memcmp(x->text, y->text, x->length);
}

static db_status_t setup(mx_engine_t *e)
{
    const mdx_cube_def_t *c;
    mx_dim_t *d;
    mx_hier_t *h;
    size_t i, j, k;
    db_status_t status;
    c = e->cube;
    status = map_init(e, &e->children, sizeof(child_key_t), sizeof(mx_member_t *), child_hash, child_equal, NULL);
    if (status != DB_OK) return status;
    e->maps |= MAP_CHILDREN;
    status = map_init(e, &e->byname, sizeof(name_key_t), sizeof(mx_member_t *), name_hash, name_equal, NULL);
    if (status != DB_OK) return status;
    e->maps |= MAP_BYNAME;
    status = map_init(e, &e->cells, sizeof(mx_cell_t *), sizeof(mx_cell_t *), cell_hash, cell_equal, e);
    if (status != DB_OK) return status;
    e->maps |= MAP_CELLS;
    status = map_init(e, &e->aggs, sizeof(mx_member_t *), sizeof(mx_member_t *), agg_hash, agg_equal, NULL);
    if (status != DB_OK) return status;
    e->maps |= MAP_AGGS;
    status = map_init(e, &e->resolved, sizeof(const mdx_node_t *), sizeof(mx_val_t), node_hash, node_equal, NULL);
    if (status != DB_OK) return status;
    e->maps |= MAP_RESOLVED;
    status = map_init(e, &e->parsed, sizeof(text_key_t), sizeof(mdx_node_t *), text_hash, text_equal, NULL);
    if (status != DB_OK) return status;
    e->maps |= MAP_PARSED;
    d = &e->dims[0];
    d->index = 0;
    d->name = "Measures";
    d->hiers[0] = &e->hiers[0];
    d->hier_count = 1;
    h = &e->hiers[0];
    h->index = 0;
    h->dim = d;
    h->name = "Measures";
    h->levels[0].hier = h;
    h->levels[0].name = "MeasuresLevel";
    h->loaded = 1;
    e->measures = (mx_member_t **)mdx_alloc(&e->pool, c->measure_count * sizeof(*e->measures));
    if (!e->measures) return memory(e);
    for (i = 0; i < c->measure_count; i++) {
        mx_member_t *m;
        m = (mx_member_t *)mdx_alloc(&e->pool, sizeof(*m));
        if (!m) return memory(e);
        m->hier = h;
        m->kind = MK_MEASURE;
        m->measure = i;
        m->name = c->measures[i].name;
        m->name_length = strlen(m->name);
        m->key_text = m->name;
        m->key_length = m->name_length;
        m->level_index = m->pre = m->post = i;
        e->measures[i] = m;
    }
    h->level_members[0] = e->measures;
    h->level_sizes[0] = c->measure_count;
    h->ordered = e->measures;
    h->ordered_count = c->measure_count;
    k = 1;
    for (i = 0; i < c->dim_count; i++) {
        d = &e->dims[i + 1];
        d->index = i + 1;
        d->def = &c->dims[i];
        d->name = d->def->name;
        for (j = 0; j < d->def->hier_count; j++) {
            size_t l;
            h = &e->hiers[k];
            h->index = k;
            h->dim = d;
            h->def = &d->def->hiers[j];
            h->def_index = j;
            h->name = h->def->name;
            h->level_count = h->def->level_count;
            h->levels[0].hier = h;
            h->levels[0].name = "(All)";
            for (l = 0; l < h->level_count; l++) {
                h->levels[l + 1].hier = h;
                h->levels[l + 1].depth = l + 1;
                h->levels[l + 1].name = h->def->levels[l].name;
                h->levels[l + 1].type = h->def->levels[l].type;
            }
            h->all.hier = h;
            h->all.kind = MK_ALL;
            h->all.name = "All";
            h->all.name_length = 3;
            h->all.key_text = "";
            d->hiers[d->hier_count++] = h;
            k++;
        }
    }
    e->hier_count = k;
    e->dim_count = c->dim_count + 1;
    if (c->agg_count) {
        e->agg_state = (int *)mdx_alloc(&e->pool, c->agg_count * sizeof(*e->agg_state));
        if (!e->agg_state) return memory(e);
        memset(e->agg_state, 0, c->agg_count * sizeof(*e->agg_state));
    }
    return DB_OK;
}

typedef struct loading {
    mx_hier_t *h;
    size_t count;
} loading_t;

static db_status_t keep_value(mx_engine_t *e, const db_value_t *v, db_value_t *out)
{
    *out = *v;
    if (db_is_string(v->type)) {
        char *copy;
        copy = mdx_copy(&e->pool, v->u.basic.text.data, v->u.basic.text.size);
        if (!copy) return memory(e);
        out->u.basic.text.data = copy;
    }
    return DB_OK;
}

static db_status_t add_child(mx_engine_t *e, mx_member_t *parent, mx_member_t *child)
{
    if (parent->child_count == parent->child_cap) {
        mx_member_t **grown;
        size_t cap;
        cap = parent->child_cap ? parent->child_cap * 2 : 4;
        grown = (mx_member_t **)mdx_alloc(&e->pool, cap * sizeof(*grown));
        if (!grown) return memory(e);
        if (parent->child_count) memcpy(grown, parent->children, parent->child_count * sizeof(*grown));
        parent->children = grown;
        parent->child_cap = cap;
    }
    parent->children[parent->child_count++] = child;
    return DB_OK;
}

static db_status_t member_row(mx_engine_t *e, const db_batch_t *b, size_t row, void *user)
{
    loading_t *L;
    mx_hier_t *h;
    mx_member_t *parent;
    size_t d, col;
    db_status_t status;
    L = (loading_t *)user;
    h = L->h;
    parent = &h->all;
    col = 0;
    for (d = 1; d <= h->level_count; d++) {
        const mdx_level_def_t *lv;
        db_value_t key, caption, order;
        child_key_t ck;
        mx_member_t **found, *m;
        char buffer[DB_VALUE_TEXT];
        db_text_t text;
        lv = &h->def->levels[d - 1];
        status = db_vector_cell(e->db, &b->columns[col++], row, &key);
        if (status != DB_OK) return status;
        caption = key;
        order = key;
        if (lv->caption) {
            status = db_vector_cell(e->db, &b->columns[col++], row, &caption);
            if (status != DB_OK) return status;
        }
        if (lv->order) {
            status = db_vector_cell(e->db, &b->columns[col++], row, &order);
            if (status != DB_OK) return status;
        }
        if (key.type == DB_NULL) {
            text.data = "";
            text.size = 0;
        } else text = db_text_form(&key, buffer);
        ck.parent = parent;
        ck.text = text.data;
        ck.length = text.size;
        ck.null_key = key.type == DB_NULL;
        found = (mx_member_t **)ds_rh_map_get(&e->children, &ck);
        if (found) {
            parent = *found;
            continue;
        }
        m = (mx_member_t *)mdx_alloc(&e->pool, sizeof(*m));
        if (!m) return memory(e);
        m->hier = h;
        m->parent = parent;
        m->kind = MK_REAL;
        m->depth = d;
        status = keep_value(e, &key, &m->key);
        if (status == DB_OK) status = keep_value(e, &caption, &m->caption);
        if (status == DB_OK) status = keep_value(e, &order, &m->order);
        if (status != DB_OK) return status;
        m->key_text = mdx_copy(&e->pool, text.data, text.size);
        if (!m->key_text) return memory(e);
        m->key_length = text.size;
        if (m->caption.type != DB_NULL) {
            db_text_t t;
            t = db_text_form(&m->caption, buffer);
            m->name = mdx_copy(&e->pool, t.data, t.size);
            m->name_length = t.size;
        } else if (key.type != DB_NULL) {
            m->name = m->key_text;
            m->name_length = m->key_length;
        } else {
            m->name = "#null";
            m->name_length = 5;
        }
        if (!m->name) return memory(e);
        ck.text = m->key_text;
        if (ds_rh_map_put(&e->children, &ck, &m) != DS_OK) {
            return map_error(e);
        }
        status = add_child(e, parent, m);
        if (status != DB_OK) return status;
        L->count++;
        parent = m;
    }
    if (DB_INTERRUPTED(e->db)) return DB_CANCELLED;
    return DB_OK;
}

static int compare_order(const db_value_t *a, const db_value_t *b)
{
    if (a->type == DB_NULL || b->type == DB_NULL) return (a->type == DB_NULL) - (b->type == DB_NULL);
    return db_compare_values(a, b);
}

/* Siblings by their level's ORDER BY, then their keys; NULL last. */
static int sibling_order(const void *x, const void *y)
{
    const mx_member_t *a, *b;
    int r;
    a = *(mx_member_t *const *)x;
    b = *(mx_member_t *const *)y;
    r = compare_order(&a->order, &b->order);
    if (r) return r;
    r = compare_order(&a->key, &b->key);
    if (r) return r;
    if (a->key_length != b->key_length) return a->key_length < b->key_length ? -1 : 1;
    return memcmp(a->key_text, b->key_text, a->key_length);
}

static void sort_members(mx_member_t *m)
{
    size_t i;
    if (m->child_count > 1) qsort(m->children, m->child_count, sizeof(*m->children), sibling_order);
    for (i = 0; i < m->child_count; i++) sort_members(m->children[i]);
}

typedef struct numbering {
    size_t pre, post;
    size_t at[MDX_MAX_LEVELS + 1];
} numbering_t;

static db_status_t number_members(mx_engine_t *e, mx_hier_t *h, mx_member_t *m, numbering_t *n)
{
    size_t i;
    db_status_t status;
    m->pre = n->pre++;
    h->ordered[m->pre] = m;
    m->level_index = n->at[m->depth];
    h->level_members[m->depth][n->at[m->depth]++] = m;
    if (m->kind == MK_REAL) {
        name_key_t k;
        mx_member_t **first;
        k.parent = m->parent;
        k.name = m->name;
        k.length = m->name_length;
        first = (mx_member_t **)ds_rh_map_get(&e->byname, &k);
        if (first) {
            (*first)->key_name = 1;
            m->key_name = 1;
        } else if (ds_rh_map_put(&e->byname, &k, &m) != DS_OK) {
            return map_error(e);
        }
    }
    for (i = 0; i < m->child_count; i++) {
        status = number_members(e, h, m->children[i], n);
        if (status != DB_OK) return status;
    }
    m->post = n->post++;
    return DB_OK;
}

static void count_levels(const mx_member_t *m, size_t *sizes)
{
    size_t i;
    sizes[m->depth]++;
    for (i = 0; i < m->child_count; i++) count_levels(m->children[i], sizes);
}

/* A hierarchy's members: every key path of its dimension's rows. */
static db_status_t load_hierarchy(mx_engine_t *e, mx_hier_t *h)
{
    db_sql_text_t b;
    loading_t L;
    numbering_t n;
    db_status_t status;
    size_t i, total;
    char what[MDX_MAX_NAME + 32];
    if (h->loaded) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    db_sql_put(&b, "SELECT DISTINCT ");
    for (i = 0; i < h->level_count; i++) {
        const mdx_level_def_t *lv;
        lv = &h->def->levels[i];
        if (i) db_sql_put(&b, ", ");
        put_expr(&b, lv->key);
        if (lv->caption) {
            db_sql_put(&b, ", ");
            put_expr(&b, lv->caption);
        }
        if (lv->order) {
            db_sql_put(&b, ", ");
            put_expr(&b, lv->order);
        }
    }
    db_sql_put(&b, " FROM ");
    db_sql_put(&b, h->dim->def->table ? h->dim->def->table : e->cube->fact);
    L.h = h;
    L.count = 0;
    sprintf(what, "members of [%.60s].[%.60s]: ", h->dim->name, h->name);
    {
        /* A subselect's space of this dimension: only its rows' members. */
        const mx_space_t *sp;
        params_t p;
        size_t tests;
        memset(&p, 0, sizeof(p));
        status = DB_OK;
        for (sp = e->spaces, tests = 0; status == DB_OK && sp; sp = sp->next) {
            if (e->hiers[sp->hier].dim != h->dim) continue;
            db_sql_put(&b, tests++ ? " AND " : " WHERE ");
            status = space_condition(e, &b, &p, sp, 1);
        }
        if (status == DB_OK) status = run_sql(e, &b, p.values, p.count, member_row, &L, what);
    }
    db_free(e->db, b.data);
    if (status != DB_OK) return status;
    sort_members(&h->all);
    memset(&n, 0, sizeof(n));
    memset(h->level_sizes, 0, sizeof(h->level_sizes));
    count_levels(&h->all, h->level_sizes);
    total = 0;
    for (i = 0; i <= h->level_count; i++) {
        total += h->level_sizes[i];
        h->level_members[i] = (mx_member_t **)mdx_alloc(&e->pool, (h->level_sizes[i] + 1) * sizeof(mx_member_t *));
        if (!h->level_members[i]) return memory(e);
    }
    h->ordered = (mx_member_t **)mdx_alloc(&e->pool, total * sizeof(mx_member_t *));
    if (!h->ordered) return memory(e);
    h->ordered_count = total;
    status = number_members(e, h, &h->all, &n);
    if (status != DB_OK) return status;
    h->loaded = 1;
    return DB_OK;
}

/* ---- Members ------------------------------------------------------------- */

static mx_member_t *default_member(mx_engine_t *e, mx_hier_t *h)
{
    return h->index ? &h->all : e->measures[0];
}

static mx_member_t *parent_of(mx_member_t *m)
{
    if (m->kind == MK_REAL || m->kind == MK_CALC) return m->parent;
    return NULL;
}

static mx_member_t *ancestor_at(mx_member_t *m, size_t depth)
{
    while (m && m->depth > depth) m = parent_of(m);
    return m && m->depth == depth ? m : NULL;
}

static int is_ancestor(const mx_member_t *a, mx_member_t *m)
{
    for (m = parent_of(m); m; m = parent_of(m))
        if (m == a) return 1;
    return 0;
}

/* The members of m's level n before it (after it when n < 0), in
 * hierarchy order; NULL past the level's ends. */
static mx_member_t *lag(mx_member_t *m, long n)
{
    mx_hier_t *h;
    long at;
    if (!n) return m;
    if (m->kind != MK_REAL && m->kind != MK_MEASURE) return NULL;
    h = m->hier;
    at = (long)m->level_index - n;
    if (at < 0 || at >= (long)h->level_sizes[m->depth]) return NULL;
    return h->level_members[m->depth][at];
}

static void siblings_of(mx_member_t *m, mx_member_t ***out, size_t *count)
{
    mx_member_t *p;
    if (m->kind == MK_MEASURE) {
        *out = m->hier->level_members[0];
        *count = m->hier->level_sizes[0];
        return;
    }
    p = parent_of(m);
    if (!p) {
        *out = NULL;
        *count = 0;
        return;
    }
    *out = p->children;
    *count = p->child_count;
}

static int is_leaf(const mx_member_t *m)
{
    if (m->kind == MK_ALL) return !m->hier->level_count;
    if (m->kind == MK_REAL) return !m->child_count;
    return 1;
}

static void put_bracketed(db_sql_text_t *b, const char *text, size_t length, int key)
{
    size_t i;
    db_sql_put(b, key ? "&[" : "[");
    for (i = 0; i < length; i++) {
        if (text[i] == ']') db_sql_add(b, "]", 1);
        db_sql_add(b, text + i, 1);
    }
    db_sql_put(b, "]");
}

static void put_hierarchy_name(db_sql_text_t *b, const mx_hier_t *h)
{
    put_bracketed(b, h->dim->name, strlen(h->dim->name), 0);
    if (h->index && (h->def_index || !mdx_same(h->name, strlen(h->name), h->dim->name, strlen(h->dim->name)))) {
        db_sql_put(b, ".");
        put_bracketed(b, h->name, strlen(h->name), 0);
    }
}

static void put_unique_name(db_sql_text_t *b, const mx_member_t *m)
{
    const mx_member_t *path[MDX_MAX_LEVELS + 2];
    size_t n;
    if (m->kind == MK_AGG) {
        db_sql_put(b, "Aggregate(...)");
        return;
    }
    put_hierarchy_name(b, m->hier);
    if (m->kind == MK_ALL) {
        db_sql_put(b, ".[All]");
        return;
    }
    n = 0;
    while (m && m->kind != MK_ALL && n < MDX_MAX_LEVELS + 2) {
        path[n++] = m;
        m = parent_of((mx_member_t *)m);
    }
    while (n--) {
        db_sql_put(b, ".");
        if (path[n]->kind == MK_REAL && path[n]->key_name)
            put_bracketed(b, path[n]->key_text, path[n]->key_length, 1);
        else put_bracketed(b, path[n]->name, path[n]->name_length, 0);
    }
}

/* ---- Names ---------------------------------------------------------------- */

static int seg_is(const mdx_seg_t *s, const char *name)
{
    return !s->key && mdx_same(s->name, s->length, name, strlen(name));
}

static void path_text(const mdx_seg_t *segs, size_t count, char *out, size_t size)
{
    size_t i, n, k;
    n = 0;
    for (i = 0; i < count && n + 8 < size; i++) {
        if (i) out[n++] = '.';
        if (segs[i].key) out[n++] = '&';
        out[n++] = '[';
        for (k = 0; k < segs[i].length && n + 4 < size; k++) out[n++] = segs[i].name[k];
        out[n++] = ']';
    }
    out[n] = '\0';
}

static db_status_t unknown(mx_engine_t *e, const mdx_node_t *n, const mdx_seg_t *segs, size_t count, const char *what)
{
    char text[160];
    path_text(segs, count, text, sizeof(text));
    return fail_named(e, n, what, text, strlen(text));
}

static mx_member_t *find_calc(mx_hier_t *h, const mx_member_t *parent, const mdx_seg_t *s)
{
    size_t i;
    if (s->key) return NULL;
    for (i = h->calc_count; i-- > 0;)
        if (h->calcs[i]->parent == parent && mdx_same(h->calcs[i]->name, h->calcs[i]->name_length, s->name, s->length))
            return h->calcs[i];
    return NULL;
}

static mx_member_t *child_by(mx_engine_t *e, mx_member_t *parent, const mdx_seg_t *s)
{
    mx_member_t **found;
    if (s->key) {
        child_key_t k;
        k.parent = parent;
        k.text = s->name;
        k.length = s->length;
        k.null_key = 0;
        found = (mx_member_t **)ds_rh_map_get(&e->children, &k);
        if (!found && (seg_is(s, "#null") || !s->length)) {
            k.text = "";
            k.length = 0;
            k.null_key = 1;
            found = (mx_member_t **)ds_rh_map_get(&e->children, &k);
        }
    } else {
        name_key_t k;
        k.parent = parent;
        k.name = s->name;
        k.length = s->length;
        found = (mx_member_t **)ds_rh_map_get(&e->byname, &k);
    }
    return found ? *found : NULL;
}

static mx_member_t *level_member(mx_hier_t *h, size_t depth, const mdx_seg_t *s)
{
    size_t i;
    for (i = 0; i < h->level_sizes[depth]; i++) {
        mx_member_t *m;
        m = h->level_members[depth][i];
        if (s->key ? (m->key_length == s->length && !memcmp(m->key_text, s->name, s->length)) :
                     mdx_same(m->name, m->name_length, s->name, s->length))
            return m;
    }
    return NULL;
}

static db_status_t named_set(mx_engine_t *e, const mdx_node_t *n, size_t index, mx_val_t *out);

/* What a name names: a dimension, hierarchy, level, member or named set;
 * a bare word that names nothing is a symbol (ASC, LEAVES...). */
static db_status_t resolve(mx_engine_t *e, const mdx_node_t *n, mx_val_t *out)
{
    const mdx_seg_t *segs;
    size_t count, i, k;
    mx_val_t cur;
    db_status_t status;
    void *memo;
    memo = ds_rh_map_get(&e->resolved, &n);
    if (memo) {
        *out = *(mx_val_t *)memo;
        return DB_OK;
    }
    segs = n->segs;
    count = n->seg_count;
    clear(&cur);
    if (count == 1 && !segs[0].key)
        for (i = e->q->with_count; i-- > 0;) {
            const mdx_with_t *w;
            w = &e->q->withs[i];
            if (w->set && w->seg_count == 1 &&
                mdx_same(w->segs[0].name, w->segs[0].length, segs[0].name, segs[0].length))
                return named_set(e, n, i, out);
        }
    if (segs[0].key) return unknown(e, n, segs, 1, "unknown name");
    if (seg_is(&segs[0], "measures")) {
        cur.kind = V_HIER;
        cur.hier = &e->hiers[0];
    } else {
        for (i = 1; i < e->dim_count; i++)
            if (mdx_same(e->dims[i].name, strlen(e->dims[i].name), segs[0].name, segs[0].length)) {
                cur.kind = V_DIM;
                cur.dim = &e->dims[i];
                break;
            }
        if (cur.kind == V_EMPTY) {
            mx_hier_t *only;
            only = NULL;
            for (i = 1; i < e->hier_count; i++)
                if (mdx_same(e->hiers[i].name, strlen(e->hiers[i].name), segs[0].name, segs[0].length)) {
                    if (only) return unknown(e, n, segs, 1, "ambiguous hierarchy");
                    only = &e->hiers[i];
                }
            if (only) {
                cur.kind = V_HIER;
                cur.hier = only;
            }
        }
        if (cur.kind == V_EMPTY) {
            if (count == 1 && !segs[0].quoted) {
                cur.kind = V_SYMBOL;
                cur.node = n;
                goto done;
            }
            return unknown(e, n, segs, 1, "unknown dimension or hierarchy");
        }
    }
    for (k = 1; k < count; k++) {
        const mdx_seg_t *s;
        s = &segs[k];
        if (cur.kind == V_DIM) {
            mx_dim_t *d;
            int named;
            d = cur.dim;
            cur.kind = V_HIER;
            cur.hier = d->hiers[0];
            named = 0;
            for (i = 0; !s->key && !named && i < d->hier_count; i++)
                if (mdx_same(d->hiers[i]->name, strlen(d->hiers[i]->name), s->name, s->length)) {
                    cur.hier = d->hiers[i];
                    named = 1;
                }
            if (named) continue;
        }
        if (cur.kind == V_HIER) {
            mx_hier_t *h;
            mx_member_t *m;
            h = cur.hier;
            if (!h->index) {
                m = find_calc(h, NULL, s);
                for (i = 0; !m && !s->key && i < e->cube->measure_count; i++)
                    if (mdx_same(e->measures[i]->name, e->measures[i]->name_length, s->name, s->length))
                        m = e->measures[i];
                if (!m) return unknown(e, n, segs, k + 1, "unknown measure");
                cur.kind = V_MEMBER;
                cur.m = m;
                continue;
            }
            if (!s->key) {
                for (i = 1; i <= h->level_count; i++)
                    if (mdx_same(h->levels[i].name, strlen(h->levels[i].name), s->name, s->length)) break;
                if (i <= h->level_count) {
                    cur.kind = V_LEVEL;
                    cur.level = &h->levels[i];
                    continue;
                }
                if (seg_is(s, "all") || seg_is(s, "(all)")) {
                    cur.kind = V_MEMBER;
                    cur.m = &h->all;
                    continue;
                }
                m = find_calc(h, &h->all, s);
                if (m) {
                    cur.kind = V_MEMBER;
                    cur.m = m;
                    continue;
                }
            }
            status = load_hierarchy(e, h);
            if (status != DB_OK) return status;
            m = child_by(e, &h->all, s);
            for (i = 2; !m && i <= h->level_count; i++) m = level_member(h, i, s);
            if (!m) return unknown(e, n, segs, k + 1, "unknown member");
            cur.kind = V_MEMBER;
            cur.m = m;
            continue;
        }
        if (cur.kind == V_LEVEL) {
            mx_member_t *m;
            status = load_hierarchy(e, cur.level->hier);
            if (status != DB_OK) return status;
            m = level_member(cur.level->hier, cur.level->depth, s);
            if (!m) return unknown(e, n, segs, k + 1, "unknown member");
            cur.kind = V_MEMBER;
            cur.m = m;
            continue;
        }
        if (cur.kind == V_MEMBER) {
            mx_member_t *m;
            m = find_calc(cur.m->hier, cur.m, s);
            if (!m && (cur.m->kind == MK_REAL || cur.m->kind == MK_ALL)) {
                status = load_hierarchy(e, cur.m->hier);
                if (status != DB_OK) return status;
                m = child_by(e, cur.m, s);
            }
            if (!m) return unknown(e, n, segs, k + 1, "unknown member");
            cur.m = m;
            continue;
        }
        return unknown(e, n, segs, k + 1, "unknown name");
    }
done:
    if (ds_rh_map_put(&e->resolved, &n, &cur) != DS_OK) {
        return map_error(e);
    }
    *out = cur;
    return DB_OK;
}

/* WITH MEMBER: its hierarchy and parent from its name. */
static db_status_t define_members(mx_engine_t *e)
{
    size_t i;
    db_status_t status;
    e->with_members = (mx_member_t **)mdx_alloc(&e->pool, (e->q->with_count + 1) * sizeof(*e->with_members));
    e->with_sets = (mx_set_t **)mdx_alloc(&e->pool, (e->q->with_count + 1) * sizeof(*e->with_sets));
    e->with_state = (int *)mdx_alloc(&e->pool, (e->q->with_count + 1) * sizeof(*e->with_state));
    if (!e->with_members || !e->with_sets || !e->with_state) return memory(e);
    for (i = 0; i < e->q->with_count; i++) {
        const mdx_with_t *w;
        mdx_node_t prefix;
        const mdx_node_t *key;
        mx_val_t owner;
        mx_member_t *m, *parent, **grown, *hidden;
        mx_hier_t *h;
        const mdx_seg_t *last;
        w = &e->q->withs[i];
        if (w->set) {
            if (w->seg_count != 1 || w->segs[0].key)
                return db_fail_state(e->db, "42601", DB_SYNTAX, w->at, "a named set's name is one name");
            continue;
        }
        if (w->seg_count < 2 || w->segs[w->seg_count - 1].key)
            return db_fail_state(e->db, "42601", DB_SYNTAX, w->at,
                                 "a calculated member's name needs its hierarchy: [Measures].[name]");
        memset(&prefix, 0, sizeof(prefix));
        prefix.kind = MN_ID;
        prefix.at = w->at;
        prefix.segs = w->segs;
        prefix.seg_count = w->seg_count - 1;
        status = resolve(e, &prefix, &owner);
        key = &prefix;
        ds_rh_map_remove(&e->resolved, &key, NULL);
        if (status != DB_OK) return status;
        parent = NULL;
        if (owner.kind == V_DIM) h = owner.dim->hiers[0];
        else if (owner.kind == V_HIER) h = owner.hier;
        else if (owner.kind == V_MEMBER && owner.m->kind != MK_MEASURE && owner.m->kind != MK_AGG) {
            h = owner.m->hier;
            parent = owner.m;
        } else
            return db_fail_state(e->db, "42804", DB_TYPE, w->at,
                                 "a calculated member belongs to a hierarchy or a member");
        if (h->index && !parent) parent = &h->all;
        last = &w->segs[w->seg_count - 1];
        m = (mx_member_t *)mdx_alloc(&e->pool, sizeof(*m));
        if (!m) return memory(e);
        m->hier = h;
        m->parent = parent;
        m->kind = MK_CALC;
        m->depth = parent ? parent->depth + 1 : 0;
        m->name = last->name;
        m->name_length = last->length;
        m->key_text = last->name;
        m->key_length = last->length;
        m->with = w;
        m->with_index = i;
        if (parent) {
            m->pre = parent->pre;
            m->post = parent->post;
        } else m->pre = m->post = e->cube->measure_count + i;
        e->with_members[i] = m;
        hidden = find_calc(h, parent, last);
        if (hidden && hidden->with_index < e->q->cube_withs && i >= e->q->cube_withs) {
            /* The query's member in place of the cube's of that name. */
            size_t j;
            m->pre = hidden->pre;
            m->post = hidden->post;
            for (j = 0; j < h->calc_count; j++)
                if (h->calcs[j] == hidden) h->calcs[j] = m;
            continue;
        }
        grown = (mx_member_t **)mdx_alloc(&e->pool, (h->calc_count + 1) * sizeof(*grown));
        if (!grown) return memory(e);
        if (h->calc_count) memcpy(grown, h->calcs, h->calc_count * sizeof(*grown));
        grown[h->calc_count++] = m;
        h->calcs = grown;
    }
    return DB_OK;
}

/* ---- Sets ------------------------------------------------------------------ */

static mx_set_t *new_set(mx_engine_t *e, size_t arity, size_t cap)
{
    mx_set_t *s;
    s = (mx_set_t *)mdx_alloc(&e->pass, sizeof(*s));
    if (!s) return NULL;
    s->arity = arity;
    if (cap && arity) {
        s->m = (mx_member_t **)mdx_alloc(&e->pass, cap * arity * sizeof(*s->m));
        if (!s->m) return NULL;
        s->cap = cap;
    }
    return s;
}

static db_status_t set_error(mx_engine_t *e, const mdx_node_t *n)
{
    return fail(e, n, "the tuples of a set need the same hierarchies in the same order");
}

/* Append a tuple: the first one fixes the set's hierarchies. */
static db_status_t push(mx_engine_t *e, mx_set_t *s, mx_member_t *const *t, size_t arity, const mdx_node_t *n)
{
    size_t j;
    if (!s->count && !s->arity) s->arity = arity;
    if (arity != s->arity) return set_error(e, n);
    if (s->count)
        for (j = 0; j < arity; j++)
            if (s->m[j]->hier != t[j]->hier) return set_error(e, n);
    if (s->count == s->cap) {
        mx_member_t **grown;
        size_t cap;
        if (s->count >= MAX_TUPLES) return fail(e, n, "a set has too many tuples");
        cap = s->cap ? s->cap * 2 : 8;
        grown = (mx_member_t **)mdx_alloc(&e->pass, cap * s->arity * sizeof(*grown));
        if (!grown) return memory(e);
        if (s->count) memcpy(grown, s->m, s->count * s->arity * sizeof(*grown));
        s->m = grown;
        s->cap = cap;
    }
    memcpy(TUPLE(s, s->count), t, arity * sizeof(*t));
    s->count++;
    return DB_OK;
}

static db_status_t push_members(mx_engine_t *e, mx_set_t *s, mx_member_t **members, size_t count, const mdx_node_t *n)
{
    size_t i;
    db_status_t status;
    for (i = 0; i < count; i++) {
        status = push(e, s, &members[i], 1, n);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t tuple_map(mx_engine_t *e, ds_rh_map_t *map, size_t *arity)
{
    return map_init(e, map, sizeof(mx_member_t **), 1, tuple_hash, tuple_equal, arity);
}

static int map_has(ds_rh_map_t *map, mx_member_t **t)
{
    return ds_rh_map_contains(map, &t);
}

static db_status_t map_add(mx_engine_t *e, ds_rh_map_t *map, mx_member_t **t, int *added)
{
    bool inserted;
    if (!ds_rh_map_emplace(map, &t, &inserted)) return map_error(e);
    if (added) *added = inserted;
    return DB_OK;
}

/* Tuples of a without repeats, and (except, intersect) of b or not. */
static db_status_t combine(mx_engine_t *e, const mx_set_t *a, const mx_set_t *b, int op, int all, const mdx_node_t *n,
                           mx_set_t **out)
{
    ds_rh_map_t seen, other;
    size_t arity, i;
    mx_set_t *s;
    db_status_t status;
    arity = a->count ? a->arity : b ? b->arity : 0;
    if (b && a->count && b->count) {
        size_t j;
        if (a->arity != b->arity) return set_error(e, n);
        for (j = 0; j < a->arity; j++)
            if (a->m[j]->hier != b->m[j]->hier) return set_error(e, n);
    }
    s = new_set(e, arity, a->count + (op == MDX_F_UNION && b ? b->count : 0));
    if (!s) return memory(e);
    status = tuple_map(e, &seen, &arity);
    if (status != DB_OK) return status;
    status = tuple_map(e, &other, &arity);
    if (status != DB_OK) {
        ds_rh_map_destroy(&seen);
        return status;
    }
    if (b && op != MDX_F_UNION)
        for (i = 0; status == DB_OK && i < b->count; i++) status = map_add(e, &other, TUPLE(b, i), NULL);
    for (i = 0; status == DB_OK && i < a->count; i++) {
        int added;
        mx_member_t **t;
        t = TUPLE(a, i);
        if (op == MDX_F_EXCEPT && map_has(&other, t)) continue;
        if (op == MDX_F_INTERSECT && !map_has(&other, t)) continue;
        added = 1;
        if (!all) status = map_add(e, &seen, t, &added);
        if (status == DB_OK && added) status = push(e, s, t, arity, n);
    }
    if (op == MDX_F_UNION && b)
        for (i = 0; status == DB_OK && i < b->count; i++) {
            int added;
            mx_member_t **t;
            t = TUPLE(b, i);
            added = 1;
            if (!all) status = map_add(e, &seen, t, &added);
            if (status == DB_OK && added) status = push(e, s, t, arity, n);
        }
    ds_rh_map_destroy(&seen);
    ds_rh_map_destroy(&other);
    if (status == DB_OK) *out = s;
    return status;
}

static db_status_t crossjoin(mx_engine_t *e, const mx_set_t *a, const mx_set_t *b, const mdx_node_t *n, mx_set_t **out)
{
    mx_set_t *s;
    size_t i, j, k, arity;
    mx_member_t *t[MDX_MAX_HIERARCHIES];
    db_status_t status;
    if (!a->count || !b->count) {
        *out = new_set(e, a->arity + b->arity, 0);
        return *out ? DB_OK : memory(e);
    }
    arity = a->arity + b->arity;
    if (arity > MDX_MAX_HIERARCHIES) return fail(e, n, "a tuple has too many members");
    for (j = 0; j < a->arity; j++)
        for (k = 0; k < b->arity; k++)
            if (a->m[j]->hier == b->m[k]->hier) return fail(e, n, "a crossjoin names a hierarchy twice");
    if ((double)a->count * (double)b->count > (double)MAX_TUPLES) return fail(e, n, "a crossjoin has too many tuples");
    s = new_set(e, arity, a->count * b->count);
    if (!s) return memory(e);
    for (i = 0; i < a->count; i++)
        for (j = 0; j < b->count; j++) {
            memcpy(t, TUPLE(a, i), a->arity * sizeof(*t));
            memcpy(t + a->arity, TUPLE(b, j), b->arity * sizeof(*t));
            status = push(e, s, t, arity, n);
            if (status != DB_OK) return status;
        }
    *out = s;
    return DB_OK;
}

/* A stable merge sort of positions, by a comparison with context. */
typedef int (*order_fn)(void *user, size_t a, size_t b);

static void merge_sort(size_t *at, size_t *tmp, size_t n, order_fn cmp, void *user)
{
    size_t half, i, j, k;
    if (n < 2) return;
    half = n / 2;
    merge_sort(at, tmp, half, cmp, user);
    merge_sort(at + half, tmp, n - half, cmp, user);
    i = 0;
    j = half;
    k = 0;
    while (i < half && j < n) tmp[k++] = cmp(user, at[j], at[i]) < 0 ? at[j++] : at[i++];
    while (i < half) tmp[k++] = at[i++];
    while (j < n) tmp[k++] = at[j++];
    memcpy(at, tmp, n * sizeof(*at));
}

static size_t *positions(mx_engine_t *e, size_t n, size_t **tmp)
{
    size_t *at, i;
    at = (size_t *)mdx_alloc(&e->pass, (2 * n + 1) * sizeof(*at));
    if (!at) return NULL;
    for (i = 0; i < n; i++) at[i] = i;
    *tmp = at + n;
    return at;
}

static mx_set_t *reorder(mx_engine_t *e, const mx_set_t *s, const size_t *at, size_t count)
{
    mx_set_t *r;
    size_t i;
    r = new_set(e, s->arity, count);
    if (!r) return NULL;
    for (i = 0; i < count; i++) memcpy(TUPLE(r, i), TUPLE(s, at[i]), s->arity * sizeof(*r->m));
    r->count = count;
    return r;
}

/* Hierarchy order: parents before children (after, with post), and a
 * calculated member after its parent, in WITH's order. */
static int member_order(const mx_member_t *a, const mx_member_t *b, int post)
{
    size_t x, y;
    if (a == b) return 0;
    if (a->hier != b->hier) return a->hier->index < b->hier->index ? -1 : 1;
    x = post ? a->post : a->pre;
    y = post ? b->post : b->pre;
    if (x != y) return x < y ? -1 : 1;
    if ((a->kind == MK_CALC) != (b->kind == MK_CALC)) return a->kind == MK_CALC ? 1 : -1;
    if (a->with_index != b->with_index) return a->with_index < b->with_index ? -1 : 1;
    return 0;
}

typedef struct hier_sort {
    const mx_set_t *s;
    int post;
} hier_sort_t;

static int hierarchy_order(void *user, size_t a, size_t b)
{
    hier_sort_t *h;
    size_t j;
    h = (hier_sort_t *)user;
    for (j = 0; j < h->s->arity; j++) {
        int r;
        r = member_order(TUPLE(h->s, a)[j], TUPLE(h->s, b)[j], h->post);
        if (r) return r;
    }
    return 0;
}

static db_status_t hierarchize(mx_engine_t *e, const mx_set_t *s, int post, mx_set_t **out)
{
    size_t *at, *tmp;
    hier_sort_t h;
    at = positions(e, s->count, &tmp);
    if (!at) return memory(e);
    h.s = s;
    h.post = post;
    merge_sort(at, tmp, s->count, hierarchy_order, &h);
    *out = reorder(e, s, at, s->count);
    return *out ? DB_OK : memory(e);
}

/* Descendants of m at depth (DESCENDANTS' flags as bits: 1 before the
 * level, 2 at it, 4 after it), parents first. */
#define DESC_BEFORE 1
#define DESC_SELF 2
#define DESC_AFTER 4
#define DESC_LEAVES 8

static db_status_t descend(mx_engine_t *e, mx_set_t *s, mx_member_t *m, size_t depth, int flags, const mdx_node_t *n)
{
    size_t i;
    db_status_t status;
    int take;
    if (flags & DESC_LEAVES) take = is_leaf(m) && m->depth <= depth;
    else take = m->depth < depth ? (flags & DESC_BEFORE) != 0 : m->depth == depth ? (flags & DESC_SELF) != 0 :
                                                                                     (flags & DESC_AFTER) != 0;
    if (take) {
        status = push(e, s, &m, 1, n);
        if (status != DB_OK) return status;
    }
    if (m->depth >= depth && !(flags & DESC_AFTER) && !(flags & DESC_LEAVES)) return DB_OK;
    if (m->kind == MK_ALL) {
        status = load_hierarchy(e, m->hier);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < m->child_count; i++) {
        status = descend(e, s, m->children[i], depth, flags, n);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* ---- Cells ------------------------------------------------------------------ */

static db_status_t base_cell(mx_engine_t *e, const mx_ctx_t *c, mx_val_t *out)
{
    mx_cell_t probe, *p, *cell, **found;
    probe.m = (mx_member_t **)c->m;
    probe.hash = hash_pointers(2166136261UL, c->m, e->hier_count);
    p = &probe;
    found = (mx_cell_t **)ds_rh_map_get(&e->cells, &p);
    if (found) {
        if ((*found)->state == CELL_DONE) *out = (*found)->value;
        else clear(out);
        return DB_OK;
    }
    if (e->pending_count >= MAX_CELLS)
        return db_fail_state(e->db, "54000", DB_LIMIT, 0, "an MDX query reads too many cells");
    cell = (mx_cell_t *)mdx_alloc(&e->pool, sizeof(*cell));
    if (!cell) return memory(e);
    cell->m = (mx_member_t **)mdx_alloc(&e->pool, e->hier_count * sizeof(*cell->m));
    if (!cell->m) return memory(e);
    memcpy(cell->m, c->m, e->hier_count * sizeof(*cell->m));
    cell->hash = probe.hash;
    cell->state = CELL_PENDING;
    cell->next = e->pending;
    e->pending = cell;
    e->pending_count++;
    if (ds_rh_map_put(&e->cells, &cell, &cell) != DS_OK) {
        return map_error(e);
    }
    e->missing = 1;
    clear(out);
    return DB_OK;
}

static db_status_t eval_value(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out);

/* The value at a context: the calculated member of the highest solve
 * order computes it (the last defined among equals), else the cube. */
static db_status_t cell_value(mx_engine_t *e, const mx_ctx_t *c, mx_val_t *out)
{
    mx_member_t *best;
    size_t h;
    db_status_t status;
    best = NULL;
    for (h = 0; h < e->hier_count; h++) {
        mx_member_t *m;
        m = c->m[h];
        if (m->kind == MK_CALC &&
            (!best || m->with->solve_order > best->with->solve_order ||
             (m->with->solve_order == best->with->solve_order && m->with_index > best->with_index)))
            best = m;
    }
    if (best) {
        if (++e->depth > MAX_DEPTH) {
            e->depth--;
            return db_fail_state(e->db, "54001", DB_LIMIT, best->with->at,
                                 "calculated members refer to one another too deeply");
        }
        status = eval_value(e, best->with->formula, c, out);
        e->depth--;
        return status;
    }
    if (e->base_empty) {
        clear(out);
        return DB_OK;
    }
    return base_cell(e, c, out);
}

/* ---- Reading cells: one GROUP BY per shape of noted cells ------------------- */

typedef struct group {
    mx_cell_t **cells;
    size_t count;
    int *measures;                 /* Measures the cells want. */
    int grouped[MDX_MAX_HIERARCHIES];  /* Hierarchies grouped by (else fixed or free). */
    mx_member_t *fixed[MDX_MAX_HIERARCHIES];
    ds_rh_map_t wanted[MDX_MAX_HIERARCHIES];   /* Members of grouped hierarchies the cells name. */
    int wanted_made[MDX_MAX_HIERARCHIES];
    size_t grouped_list[MDX_MAX_HIERARCHIES];
    size_t grouped_count;
    size_t *measure_list;
    size_t measure_list_count;
    size_t depth;                  /* Its levels, summed: finer shapes first. */
    size_t depths[MDX_MAX_HIERARCHIES];  /* A grouped hierarchy's depth. */
    struct group **absorbed;       /* Coarser shapes this one's rows roll up into. */
    size_t absorbed_count;
    int is_absorbed;
    size_t *column_of;             /* A measure's column among the values read. */
} group_t;



static db_status_t param(mx_engine_t *e, params_t *p, const db_value_t *v)
{
    if (p->count == p->cap) {
        db_value_t *grown;
        size_t cap;
        cap = p->cap ? p->cap * 2 : 16;
        grown = (db_value_t *)mdx_alloc(&e->pass, cap * sizeof(*grown));
        if (!grown) return memory(e);
        if (p->count) memcpy(grown, p->values, p->count * sizeof(*grown));
        p->values = grown;
        p->cap = cap;
    }
    p->values[p->count++] = *v;
    return DB_OK;
}

typedef struct shape_sort {
    mx_engine_t *e;
    mx_cell_t **cells;
} shape_sort_t;

/* Shapes: each hierarchy's depth, or its aggregate member. */
static int shape_order(void *user, size_t a, size_t b)
{
    mx_engine_t *e;
    mx_cell_t **cells;
    size_t h;
    e = ((shape_sort_t *)user)->e;
    cells = ((shape_sort_t *)user)->cells;
    for (h = 1; h < e->hier_count; h++) {
        const mx_member_t *x, *y;
        x = cells[a]->m[h];
        y = cells[b]->m[h];
        if ((x->kind == MK_AGG) != (y->kind == MK_AGG)) return x->kind == MK_AGG ? 1 : -1;
        if (x->kind == MK_AGG) {
            if (x != y) return (size_t)x < (size_t)y ? -1 : 1;
        } else if (x->depth != y->depth) return x->depth < y->depth ? -1 : 1;
    }
    return 0;
}

static void level_column(mx_engine_t *e, db_sql_text_t *b, const mx_hier_t *h, size_t level)
{
    char name[48];
    if (e->agg) {
        /* An aggregate's view holds each level it keeps. */
        sprintf(name, "\"mdx$a\".\"mdx$h%lul%lu\"", (unsigned long)h->index, (unsigned long)level);
        db_sql_put(b, name);
    } else if (h->dim->def->table) {
        sprintf(name, "\"mdx$d%lu\".\"mdx$h%lul%lu\"", (unsigned long)h->dim->index, (unsigned long)h->index,
                (unsigned long)level);
        db_sql_put(b, name);
    } else put_expr(b, h->def->levels[level - 1].key);
}

/* A space's paths as one test: their levels' joined columns, or (raw) the
 * levels' expressions over the dimension's own table, against the keys. */
static db_status_t space_condition(mx_engine_t *e, db_sql_text_t *b, params_t *p, const mx_space_t *sp, int raw)
{
    const mx_hier_t *h;
    size_t i, l;
    db_status_t status;
    h = &e->hiers[sp->hier];
    db_sql_put(b, sp->count ? "(" : "(FALSE");
    for (i = 0; i < sp->count; i++) {
        db_sql_put(b, i ? " OR (" : "(");
        if (!sp->depths[i]) db_sql_put(b, "TRUE");
        for (l = 1; l <= sp->depths[i]; l++) {
            const db_value_t *k;
            k = &sp->keys[i * MDX_MAX_LEVELS + l - 1];
            if (l > 1) db_sql_put(b, " AND ");
            if (raw) {
                db_sql_put(b, "(");
                put_expr(b, h->def->levels[l - 1].key);
                db_sql_put(b, ")");
            } else level_column(e, b, h, l);
            if (k->type == DB_NULL) db_sql_put(b, " IS NULL");
            else {
                db_sql_put(b, " = ?");
                status = param(e, p, k);
                if (status != DB_OK) return status;
            }
        }
        db_sql_put(b, ")");
    }
    db_sql_put(b, ")");
    return DB_OK;
}

/* m's key path: one test per level, its keys as parameters. */
static db_status_t path_condition(mx_engine_t *e, db_sql_text_t *b, params_t *p, mx_member_t *m)
{
    size_t l;
    db_status_t status;
    int first;
    first = 1;
    for (l = 1; l <= m->depth; l++) {
        mx_member_t *a;
        a = ancestor_at(m, l);
        if (!first) db_sql_put(b, " AND ");
        first = 0;
        level_column(e, b, m->hier, l);
        if (a->key.type == DB_NULL) db_sql_put(b, " IS NULL");
        else {
            db_sql_put(b, " = ?");
            status = param(e, p, &a->key);
            if (status != DB_OK) return status;
        }
    }
    if (first) db_sql_put(b, "TRUE");
    return DB_OK;
}

/* Members of one level, keys without NULL: their key paths IN a list. */
static int listable(const mx_set_t *s)
{
    size_t i;
    if (s->arity != 1 || !s->count || s->m[0]->kind != MK_REAL) return 0;
    for (i = 0; i < s->count; i++) {
        const mx_member_t *m;
        if (s->m[i]->kind != MK_REAL || s->m[i]->depth != s->m[0]->depth) return 0;
        for (m = s->m[i]; m && m->kind == MK_REAL; m = m->parent)
            if (m->key.type == DB_NULL) return 0;
    }
    return 1;
}

static db_status_t aggregate_condition(mx_engine_t *e, db_sql_text_t *b, params_t *p, const mx_member_t *agg,
                                       unsigned depth)
{
    size_t i, j;
    db_status_t status;
    const mx_set_t *s;
    s = agg->agg;
    if (depth > 8) return db_fail_state(e->db, "54001", DB_LIMIT, 0, "aggregates nest too deeply");
    if (listable(s)) {
        size_t d, l;
        mx_hier_t *h;
        d = s->m[0]->depth;
        h = s->m[0]->hier;
        db_sql_put(b, d > 1 ? "((" : "(");
        for (l = 1; l <= d; l++) {
            if (l > 1) db_sql_put(b, ", ");
            level_column(e, b, h, l);
        }
        db_sql_put(b, d > 1 ? ") IN (" : " IN (");
        for (i = 0; i < s->count; i++) {
            if (i) db_sql_put(b, ", ");
            if (d > 1) db_sql_put(b, "(");
            for (l = 1; l <= d; l++) {
                db_sql_put(b, l > 1 ? ", ?" : "?");
                status = param(e, p, &ancestor_at(s->m[i], l)->key);
                if (status != DB_OK) return status;
            }
            if (d > 1) db_sql_put(b, ")");
        }
        db_sql_put(b, "))");
        return DB_OK;
    }
    db_sql_put(b, "(");
    for (i = 0; i < s->count; i++) {
        if (i) db_sql_put(b, " OR ");
        db_sql_put(b, "(");
        for (j = 0; j < s->arity; j++) {
            mx_member_t *m;
            m = TUPLE(s, i)[j];
            if (j) db_sql_put(b, " AND ");
            if (m->kind == MK_AGG) status = aggregate_condition(e, b, p, m, depth + 1);
            else status = path_condition(e, b, p, m);
            if (status != DB_OK) return status;
        }
        db_sql_put(b, ")");
    }
    if (!s->count) db_sql_put(b, "FALSE");
    db_sql_put(b, ")");
    return DB_OK;
}

/* Hierarchies an aggregate member constrains, to join their tables. */
static void aggregate_dims(const mx_member_t *agg, int *dims, unsigned depth)
{
    size_t i, j;
    if (depth > 8) return;
    for (i = 0; i < agg->agg->count; i++)
        for (j = 0; j < agg->agg->arity; j++) {
            const mx_member_t *m;
            m = TUPLE(agg->agg, i)[j];
            if (m->kind == MK_AGG) aggregate_dims(m, dims, depth + 1);
            else if (m->kind != MK_ALL) dims[m->hier->dim->index] = 1;
        }
}

typedef struct reading {
    group_t *g;
    mx_member_t **probe;
    mx_member_t **rolled;          /* Scratch: a coarser shape's coordinates. */
} reading_t;

static mx_member_t *member_from_row(mx_engine_t *e, mx_hier_t *h, const db_batch_t *b, size_t row, size_t *col,
                                    size_t depth, db_status_t *status)
{
    mx_member_t *m;
    size_t l;
    m = &h->all;
    for (l = 1; l <= depth; l++) {
        db_value_t v;
        child_key_t k;
        mx_member_t **found;
        char buffer[DB_VALUE_TEXT];
        db_text_t text;
        *status = db_vector_cell(e->db, &b->columns[(*col)++], row, &v);
        if (*status != DB_OK) return NULL;
        if (!m) continue;
        if (v.type == DB_NULL) {
            text.data = "";
            text.size = 0;
        } else text = db_text_form(&v, buffer);
        k.parent = m;
        k.text = text.data;
        k.length = text.size;
        k.null_key = v.type == DB_NULL;
        found = (mx_member_t **)ds_rh_map_get(&e->children, &k);
        m = found ? *found : NULL;
    }
    return m;
}

static mx_cell_t *find_cell(mx_engine_t *e, mx_member_t **probe)
{
    mx_cell_t key, *p, **found;
    key.m = probe;
    key.hash = hash_pointers(2166136261UL, probe, e->hier_count);
    p = &key;
    found = (mx_cell_t **)ds_rh_map_get(&e->cells, &p);
    return found ? *found : NULL;
}

/* A coarser shape's cell gathers a finer row's value by its measure's
 * rollup: the sum, the least or the greatest. */
static db_status_t roll_up(mx_engine_t *e, group_t *g, mx_member_t *const *members, const db_batch_t *b,
                           size_t row, size_t first_measure_column, mx_member_t **probe)
{
    size_t h, i;
    db_status_t status;
    for (h = 1; h < e->hier_count; h++) {
        mx_member_t *mine;
        mine = g->cells[0]->m[h];
        if (g->grouped[h]) probe[h] = ancestor_at(members[h], mine->depth);
        else if (mine->kind == MK_REAL && members[h] != mine) {
            /* A fixed member of the coarser shape: the row is under it or out. */
            if (ancestor_at(members[h], mine->depth) != mine) return DB_OK;
            probe[h] = mine;
        } else probe[h] = mine;
        if (!probe[h]) return DB_OK;
    }
    for (i = 0; i < g->measure_list_count; i++) {
        mx_cell_t *cell;
        mx_val_t v;
        size_t measure;
        int rollup;
        measure = g->measure_list[i];
        probe[0] = e->measures[measure];
        cell = find_cell(e, probe);
        if (!cell || cell->state == CELL_DONE) continue;
        status = from_column(e, &e->pool, &b->columns[first_measure_column + g->column_of[measure]], row, &v);
        if (status != DB_OK) return status;
        if (cell->state == CELL_PENDING) {
            cell->state = CELL_ROLLING;
            cell->value = v;
            continue;
        }
        if (v.kind == V_EMPTY) continue;
        if (cell->value.kind == V_EMPTY) {
            cell->value = v;
            continue;
        }
        rollup = e->cube->measures[measure].rollup;
        if (rollup == MDX_ROLLUP_SUM) {
            status = arithmetic(e, MT_PLUS, &cell->value, &v, &cell->value);
            if (status != DB_OK) return status;
        } else if (rollup == MDX_ROLLUP_MIN ? compare_values(e, &v, &cell->value) < 0 :
                                              compare_values(e, &v, &cell->value) > 0)
            cell->value = v;
    }
    return DB_OK;
}

static db_status_t cell_row(mx_engine_t *e, const db_batch_t *b, size_t row, void *user)
{
    reading_t *r;
    group_t *g;
    size_t i, col;
    db_status_t status;
    mx_member_t **probe;
    int own;
    r = (reading_t *)user;
    g = r->g;
    probe = r->probe;
    col = 0;
    status = DB_OK;
    own = 1;
    for (i = 0; i < g->grouped_count; i++) {
        size_t h;
        mx_member_t *m;
        h = g->grouped_list[i];
        m = member_from_row(e, &e->hiers[h], b, row, &col, g->depths[h], &status);
        if (status != DB_OK) return status;
        if (!m) return DB_OK;
        if (!g->wanted_made[h] || !ds_rh_map_contains(&g->wanted[h], &m)) own = 0;
        probe[h] = m;
    }
    for (i = 0; i < g->absorbed_count; i++) {
        memcpy(r->rolled, probe, e->hier_count * sizeof(*probe));
        status = roll_up(e, g->absorbed[i], probe, b, row, col, r->rolled);
        if (status != DB_OK) return status;
    }
    for (i = 0; own && i < g->measure_list_count; i++) {
        mx_cell_t *cell;
        mx_val_t v;
        probe[0] = e->measures[g->measure_list[i]];
        status = from_column(e, &e->pool, &b->columns[col + g->column_of[g->measure_list[i]]], row, &v);
        if (status != DB_OK) return status;
        cell = find_cell(e, probe);
        if (!cell) {
            cell = (mx_cell_t *)mdx_alloc(&e->pool, sizeof(*cell));
            if (!cell) return memory(e);
            cell->m = (mx_member_t **)mdx_alloc(&e->pool, e->hier_count * sizeof(*cell->m));
            if (!cell->m) return memory(e);
            memcpy(cell->m, probe, e->hier_count * sizeof(*probe));
            cell->hash = hash_pointers(2166136261UL, probe, e->hier_count);
            if (ds_rh_map_put(&e->cells, &cell, &cell) != DS_OK) return map_error(e);
        }
        cell->value = v;
        cell->state = CELL_DONE;
        e->loaded++;
    }
    if (DB_INTERRUPTED(e->db)) return DB_CANCELLED;
    return DB_OK;
}

/* FROM the fact, joined to each dimension a coordinate constrains (dims),
 * WHERE every fixed member's and aggregate's test; grouped hierarchies
 * (grouped[h]) are left to the caller. *filters counts the tests. Left
 * joins the dimensions left[d] names that no test reads; captions adds
 * the levels' captions to the joined columns. */
/* WHERE: each fixed coordinate's member or aggregate, then every
 * subselect's space (the facts inside it alone). */
static db_status_t put_where(mx_engine_t *e, db_sql_text_t *b, params_t *p, mx_member_t *const *coords,
                             const int *grouped, size_t *filters)
{
    size_t h;
    const mx_space_t *sp;
    db_status_t status;
    *filters = 0;
    for (h = 1; h < e->hier_count; h++) {
        mx_member_t *m;
        m = coords[h];
        if (m->kind == MK_ALL || grouped[h]) continue;
        db_sql_put(b, (*filters)++ ? " AND " : " WHERE ");
        if (m->kind == MK_AGG) status = aggregate_condition(e, b, p, m, 0);
        else {
            db_sql_put(b, "(");
            status = path_condition(e, b, p, m);
            db_sql_put(b, ")");
        }
        if (status != DB_OK) return status;
    }
    for (sp = e->spaces; sp; sp = sp->next) {
        db_sql_put(b, (*filters)++ ? " AND " : " WHERE ");
        status = space_condition(e, b, p, sp, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t put_joins(mx_engine_t *e, db_sql_text_t *b, params_t *p, mx_member_t *const *coords,
                             const int *grouped, const int *left, int captions, size_t *filters)
{
    int dims[MDX_MAX_HIERARCHIES];
    size_t h, d, l;
    char text[64];
    memset(dims, 0, sizeof(dims));
    for (h = 1; h < e->hier_count; h++) {
        mx_member_t *m;
        m = coords[h];
        if (m->kind == MK_AGG) aggregate_dims(m, dims, 0);
        else if (m->kind != MK_ALL || grouped[h]) dims[e->hiers[h].dim->index] = 1;
    }
    {
        const mx_space_t *sp;
        for (sp = e->spaces; sp; sp = sp->next) dims[e->hiers[sp->hier].dim->index] = 1;
    }
    db_sql_put(b, " FROM ");
    db_sql_put(b, e->cube->fact);
    db_sql_put(b, " AS \"mdx$f\"");
    for (d = 1; d < e->dim_count; d++) {
        const mdx_dim_def_t *def;
        mx_dim_t *dim;
        size_t k, j;
        dim = &e->dims[d];
        def = dim->def;
        if ((!dims[d] && !(left && left[d])) || !def->table) continue;
        /* A dimension only RETURN reads keeps the facts it has no row for. */
        db_sql_put(b, dims[d] ? " JOIN (SELECT " : " LEFT JOIN (SELECT ");
        for (k = 0; k < def->key_count; k++) {
            if (k) db_sql_put(b, ", ");
            db_sql_put(b, def->dim_keys[k]);
            sprintf(text, " AS \"mdx$j%lu\"", (unsigned long)k);
            db_sql_put(b, text);
        }
        for (j = 0; j < dim->hier_count; j++) {
            mx_hier_t *hh;
            hh = dim->hiers[j];
            for (l = 1; l <= hh->level_count; l++) {
                db_sql_put(b, ", ");
                put_expr(b, hh->def->levels[l - 1].key);
                sprintf(text, " AS \"mdx$h%lul%lu\"", (unsigned long)hh->index, (unsigned long)l);
                db_sql_put(b, text);
                if (captions && hh->def->levels[l - 1].caption) {
                    db_sql_put(b, ", ");
                    put_expr(b, hh->def->levels[l - 1].caption);
                    sprintf(text, " AS \"mdx$h%luc%lu\"", (unsigned long)hh->index, (unsigned long)l);
                    db_sql_put(b, text);
                }
            }
        }
        db_sql_put(b, " FROM ");
        db_sql_put(b, def->table);
        sprintf(text, ") AS \"mdx$d%lu\" ON ", (unsigned long)d);
        db_sql_put(b, text);
        for (k = 0; k < def->key_count; k++) {
            if (k) db_sql_put(b, " AND ");
            db_sql_put(b, "\"mdx$f\".");
            db_sql_put(b, def->fact_keys[k]);
            sprintf(text, " = \"mdx$d%lu\".\"mdx$j%lu\"", (unsigned long)d, (unsigned long)k);
            db_sql_put(b, text);
        }
    }
    return put_where(e, b, p, coords, grouped, filters);
}

static db_status_t put_source(mx_engine_t *e, db_sql_text_t *b, params_t *p, mx_member_t *const *coords,
                              const int *grouped, size_t *filters)
{
    return put_joins(e, b, p, coords, grouped, NULL, 0, filters);
}

/* A grouped hierarchy's first level, kept to the keys of tops when they
 * are few. */
static db_status_t put_tops(mx_engine_t *e, db_sql_text_t *b, params_t *p, mx_hier_t *h, mx_member_t **tops,
                            size_t count, size_t *filters)
{
    size_t k, values;
    int nulls;
    db_status_t status;
    if (count > IN_LIST_LIMIT || count >= h->level_sizes[1]) return DB_OK;
    db_sql_put(b, (*filters)++ ? " AND (" : " WHERE (");
    level_column(e, b, h, 1);
    db_sql_put(b, " IN (");
    values = 0;
    nulls = 0;
    for (k = 0; k < count; k++) {
        if (tops[k]->key.type == DB_NULL) {
            nulls = 1;
            continue;
        }
        db_sql_put(b, values++ ? ", ?" : "?");
        status = param(e, p, &tops[k]->key);
        if (status != DB_OK) return status;
    }
    if (!values) db_sql_put(b, "NULL");
    db_sql_put(b, ")");
    if (nulls) {
        db_sql_put(b, " OR ");
        level_column(e, b, h, 1);
        db_sql_put(b, " IS NULL");
    }
    db_sql_put(b, ")");
    return DB_OK;
}

/* The distinct first-level ancestors of members (at most limit + 1). */
static db_status_t tops_of(mx_engine_t *e, mx_member_t *const *members, size_t count, size_t stride,
                           mx_member_t ***out, size_t *found)
{
    ds_rh_map_t seen;
    mx_member_t **list;
    size_t i;
    db_status_t status;
    *found = 0;
    status = map_init(e, &seen, sizeof(mx_member_t *), 1, pointer_hash, pointer_equal, NULL);
    if (status != DB_OK) return status;
    list = (mx_member_t **)mdx_alloc(&e->pass, (IN_LIST_LIMIT + 2) * sizeof(*list));
    if (!list) {
        ds_rh_map_destroy(&seen);
        return memory(e);
    }
    for (i = 0; i < count && *found <= IN_LIST_LIMIT; i++) {
        mx_member_t *top;
        bool inserted;
        top = ancestor_at(members[i * stride], 1);
        if (!top) continue;
        if (!ds_rh_map_emplace(&seen, &top, &inserted)) {
            ds_rh_map_destroy(&seen);
            return map_error(e);
        }
        if (inserted) list[(*found)++] = top;
    }
    ds_rh_map_destroy(&seen);
    *out = list;
    return DB_OK;
}

/* The measures of the shape and of those rolled up from it. */
static db_status_t group_measures(mx_engine_t *e, group_t *g)
{
    size_t i, k;
    int *wanted;
    wanted = (int *)mdx_alloc(&e->pass, (e->cube->measure_count + 1) * sizeof(int));
    g->column_of = (size_t *)mdx_alloc(&e->pass, (e->cube->measure_count + 1) * sizeof(size_t));
    if (!wanted || !g->column_of) return memory(e);
    memset(wanted, 0, (e->cube->measure_count + 1) * sizeof(int));
    for (i = 0; i < g->measure_list_count; i++) wanted[g->measure_list[i]] = 1;
    for (k = 0; k < g->absorbed_count; k++) {
        g->absorbed[k]->column_of = g->column_of;
        for (i = 0; i < g->absorbed[k]->measure_list_count; i++) wanted[g->absorbed[k]->measure_list[i]] = 1;
    }
    g->measure_list_count = 0;
    for (i = 0; i < e->cube->measure_count; i++)
        if (wanted[i]) {
            g->column_of[i] = g->measure_list_count;
            g->measure_list[g->measure_list_count++] = i;
        }
    return DB_OK;
}

/* The levels a coordinate's condition reads, and the dimensions it joins;
 * *other for a kind no SQL condition is written for. */
static void member_needs(const mx_member_t *m, size_t *need, int *dims, int *other, unsigned depth)
{
    size_t i, j;
    if (m->kind == MK_ALL) return;
    if (m->kind == MK_REAL) {
        if (m->depth > need[m->hier->index]) need[m->hier->index] = m->depth;
        if (m->hier->dim->def->table) dims[m->hier->dim->index] = 1;
        return;
    }
    if (m->kind == MK_AGG && depth <= 8) {
        for (i = 0; i < m->agg->count; i++)
            for (j = 0; j < m->agg->arity; j++) member_needs(TUPLE(m->agg, i)[j], need, dims, other, depth + 1);
        return;
    }
    *other = 1;
}

/* An aggregate that holds the group's cells: every level its grouping,
 * conditions and subselects read, the very dimensions they join (a
 * dimension the facts are not joined to keeps the facts it has no row
 * for, which the aggregate's inner join drops), measures that roll up,
 * and a view kept current. The one of fewest levels; e->agg, or NULL. */
static size_t choose_aggregate(mx_engine_t *e, group_t *g)
{
    size_t need[MDX_MAX_HIERARCHIES], h, i, k, best, best_levels, levels;
    int dims[MDX_MAX_HIERARCHIES], adims[MDX_MAX_HIERARCHIES], other, fits;
    const mx_space_t *sp;
    const mdx_cube_def_t *c;
    c = e->cube;
    e->agg = NULL;
    if (!c->agg_count) return 0;
    for (i = 0; i < g->measure_list_count; i++)
        if (c->measures[g->measure_list[i]].rollup == MDX_ROLLUP_NONE) return 0;
    memset(need, 0, sizeof(need));
    memset(dims, 0, sizeof(dims));
    other = 0;
    for (h = 1; h < e->hier_count; h++) {
        if (g->grouped[h]) {
            if (g->depths[h] > need[h]) need[h] = g->depths[h];
            if (e->hiers[h].dim->def->table) dims[e->hiers[h].dim->index] = 1;
        } else member_needs(g->cells[0]->m[h], need, dims, &other, 0);
    }
    for (sp = e->spaces; sp; sp = sp->next) {
        for (i = 0; i < sp->count; i++)
            if (sp->depths[i] > need[sp->hier]) need[sp->hier] = sp->depths[i];
        if (e->hiers[sp->hier].dim->def->table) dims[e->hiers[sp->hier].dim->index] = 1;
    }
    if (other) return 0;
    for (;;) {
        best = c->agg_count;
        best_levels = 0;
        for (k = 0; k < c->agg_count; k++) {
            const mdx_agg_def_t *a;
            if (e->agg_state[k] < 0) continue;
            a = &c->aggs[k];
            memset(adims, 0, sizeof(adims));
            for (h = 1, fits = 1, levels = 0; h < e->hier_count && fits; h++) {
                if (need[h] > a->depth[h]) fits = 0;
                levels += a->depth[h];
                if (a->depth[h] && e->hiers[h].dim->def->table) adims[e->hiers[h].dim->index] = 1;
            }
            if (!fits || memcmp(adims, dims, sizeof(dims))) continue;
            if (best == c->agg_count || levels < best_levels) {
                best = k;
                best_levels = levels;
            }
        }
        if (best == c->agg_count) return 0;
        mdx_aggregate_view(c, &c->aggs[best], e->agg_view, sizeof(e->agg_view));
        if (!e->agg_state[best]) e->agg_state[best] = db_ivm_current(e->db, e->agg_view) ? 1 : -1;
        if (e->agg_state[best] > 0) break;
    }
    e->agg = &c->aggs[best];
    return best;
}

static db_status_t read_group_sql(mx_engine_t *e, group_t *g);

/* ---- Cells from the facts grouped by their keys ------------------------ */

/* A dimension's rows by an integer key: each of its hierarchies' leaf
 * members. A cell query whose hierarchies are such dimensions' groups the
 * facts by the keys alone, one table (which column mirrors answer), and
 * the rows map to members here and roll up to the cells. */
typedef struct keymap {
    int state;                     /* 1 read; -1 not to use (keys not integers, or repeated). */
    ds_rh_map_t rows;              /* long key to its row. */
    int made;
    mx_member_t **leaves;          /* row * hiers + j: the dimension's j-th hierarchy. */
    size_t count, cap, hiers;
} keymap_t;

#define KEYS_MAX_GROUPS 65536      /* Key combinations a query may group by. */

/* The rows of the cube's fact table when it is one of the catalog's in
 * memory (its relation as cube.c writes it: "name" or "schema"."name"),
 * else 0. */
static size_t fact_rows(mx_engine_t *e)
{
    char parts[2][MDX_MAX_NAME + 1], key[2 * MDX_MAX_NAME + 2];
    const char *p, *k;
    db_table_t **found;
    size_t n, count;
    p = e->cube->fact;
    for (count = 0; count < 2 && *p == '"'; count++) {
        for (p++, n = 0; *p && !(p[0] == '"' && p[1] != '"'); p++) {
            if (p[0] == '"') p++;
            if (n == MDX_MAX_NAME) return 0;
            parts[count][n++] = *p;
        }
        parts[count][n] = '\0';
        if (*p++ != '"') return 0;
        if (*p != '.') {
            count++;
            break;
        }
        p++;
    }
    if (*p || !count) return 0;
    if (count == 2 && strcmp(parts[0], "public")) sprintf(key, "%s.%s", parts[0], parts[1]);
    else strcpy(key, parts[count - 1]);
    k = key;
    found = (db_table_t **)ds_rh_map_get(&e->db->catalog, &k);
    if (!found || (*found)->disk || (*found)->view_text) return 0;
    return ds_vec_size(&(*found)->rows);
}

static unsigned long long_hash(const void *key, void *user)
{
    (void)user;
    return hash_bytes(2166136261UL, key, sizeof(long));
}

static bool long_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const long *)a == *(const long *)b;
}

static void keymaps_free(mx_engine_t *e)
{
    size_t d;
    for (d = 0; d < MDX_MAX_HIERARCHIES; d++)
        if (e->keymaps[d] && e->keymaps[d]->made) {
            ds_rh_map_destroy(&e->keymaps[d]->rows);
            e->keymaps[d]->made = 0;
        }
}

static db_status_t keymap_row(mx_engine_t *e, const db_batch_t *b, size_t row, void *user)
{
    keymap_t *k;
    db_value_t key;
    mx_dim_t *dim;
    size_t col, j, at;
    bool inserted;
    long value;
    db_status_t status;
    dim = (mx_dim_t *)user;
    k = e->keymaps[dim->index];
    if (k->state < 0) return DB_OK;
    status = db_vector_cell(e->db, &b->columns[0], row, &key);
    if (status != DB_OK) return status;
    if (key.type == DB_NULL) return DB_OK;
    /* Keys by value as a long: an INTEGER's, a BIGINT's (its digits, not
     * the word they share), so that INTEGER and BIGINT keys meet as the
     * join's equality has them. Any other key (a DECIMAL, a DOUBLE, a
     * BIGINT past a long): the join reads them. */
    if (!db_value_exact_long(&key, &value)) {
        k->state = -1;
        return DB_OK;
    }
    if (k->count == k->cap) {
        mx_member_t **grown;
        size_t cap;
        cap = k->cap ? k->cap * 2 : 256;
        grown = (mx_member_t **)mdx_alloc(&e->pool, cap * k->hiers * sizeof(*grown));
        if (!grown) return memory(e);
        if (k->count) memcpy(grown, k->leaves, k->count * k->hiers * sizeof(*grown));
        k->leaves = grown;
        k->cap = cap;
    }
    at = k->count;
    if (!ds_rh_map_emplace(&k->rows, &value, &inserted)) return map_error(e);
    if (!inserted) {
        /* A key two rows have: the join would count the facts twice. */
        k->state = -1;
        return DB_OK;
    }
    *(size_t *)ds_rh_map_get(&k->rows, &value) = at;
    col = 1;
    for (j = 0; j < dim->hier_count; j++) {
        mx_hier_t *h;
        h = dim->hiers[j];
        k->leaves[at * k->hiers + j] = member_from_row(e, h, b, row, &col, h->level_count, &status);
        if (status != DB_OK) return status;
    }
    k->count++;
    return DB_OK;
}

/* The dimension's rows by key, read once a query: its key, then every
 * level of each hierarchy, as the members were read. */
static keymap_t *keymap_of(mx_engine_t *e, mx_dim_t *dim, db_status_t *status)
{
    keymap_t *k;
    db_sql_text_t b;
    size_t j, l;
    *status = DB_OK;
    k = e->keymaps[dim->index];
    if (k) return k->state > 0 ? k : NULL;
    k = (keymap_t *)mdx_alloc(&e->pool, sizeof(*k));
    if (!k) {
        *status = memory(e);
        return NULL;
    }
    memset(k, 0, sizeof(*k));
    e->keymaps[dim->index] = k;
    k->state = -1;
    if (!dim->def->table || dim->def->key_count != 1) return NULL;
    *status = map_init(e, &k->rows, sizeof(long), sizeof(size_t), long_hash, long_equal, NULL);
    if (*status != DB_OK) return NULL;
    k->made = 1;
    k->hiers = dim->hier_count;
    k->state = 1;
    /* Every hierarchy's members, so each row finds its leaves. */
    for (j = 0; j < dim->hier_count; j++)
        if (!dim->hiers[j]->loaded) {
            *status = load_hierarchy(e, dim->hiers[j]);
            if (*status != DB_OK) return NULL;
        }
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    db_sql_put(&b, "SELECT ");
    db_sql_put(&b, dim->def->dim_keys[0]);
    for (j = 0; j < dim->hier_count; j++)
        for (l = 0; l < dim->hiers[j]->level_count; l++) {
            db_sql_put(&b, ", ");
            put_expr(&b, dim->hiers[j]->def->levels[l].key);
        }
    db_sql_put(&b, " FROM ");
    db_sql_put(&b, dim->def->table);
    *status = run_sql(e, &b, NULL, 0, keymap_row, dim, "keys of a dimension: ");
    db_free(e->db, b.data);
    if (*status != DB_OK || k->state < 0) return NULL;
    return k;
}

typedef struct keyed {
    group_t *g;
    keymap_t *maps[MDX_MAX_HIERARCHIES];
    mx_dim_t *dims[MDX_MAX_HIERARCHIES];
    size_t dim_count;
    mx_dim_t *valued[MDX_MAX_HIERARCHIES]; /* Degenerate dimensions: by their levels' values. */
    size_t valued_count, columns;  /* columns: the keys' and the values', before the measures. */
    mx_member_t **members;         /* A row's leaf members, by hierarchy. */
    mx_member_t **probe;
    int fallback;                  /* A fact key not an integer's: the join reads them. */
} keyed_t;

static int same_key(const db_value_t *a, const db_value_t *b)
{
    if (a->type == DB_NULL || b->type == DB_NULL) return a->type == b->type;
    return !db_compare_values(a, b);
}

/* Whether the row's members are inside an aggregate member's tuples. */
static int inside_aggregate(const mx_member_t *agg, mx_member_t *const *members, unsigned depth)
{
    size_t i, j;
    if (depth > 8) return 0;
    for (i = 0; i < agg->agg->count; i++) {
        for (j = 0; j < agg->agg->arity; j++) {
            const mx_member_t *m;
            m = TUPLE(agg->agg, i)[j];
            if (m->kind == MK_ALL) continue;
            if (m->kind == MK_AGG) {
                if (!inside_aggregate(m, members, depth + 1)) break;
            } else if (!members[m->hier->index] || ancestor_at(members[m->hier->index], m->depth) != m) break;
        }
        if (j == agg->agg->arity) return 1;
    }
    return 0;
}

static int inside_space(const mx_space_t *sp, mx_member_t *leaf)
{
    size_t i, l;
    if (!leaf) return 0;
    for (i = 0; i < sp->count; i++) {
        for (l = 1; l <= sp->depths[i]; l++) {
            const mx_member_t *a;
            a = ancestor_at(leaf, l);
            if (!a || !same_key(&a->key, &sp->keys[i * MDX_MAX_LEVELS + l - 1])) break;
        }
        if (l > sp->depths[i]) return 1;
    }
    return 0;
}

/* The level expressions of the degenerate dimensions read, each
 * hierarchy's from its coarsest, after the keys (when comma). */
static void put_valued_levels(db_sql_text_t *b, keyed_t *x, int comma)
{
    size_t i, j, l;
    for (i = 0; i < x->valued_count; i++)
        for (j = 0; j < x->valued[i]->hier_count; j++) {
            mx_hier_t *hier;
            hier = x->valued[i]->hiers[j];
            for (l = 0; l < hier->level_count; l++) {
                if (comma) db_sql_put(b, ", ");
                comma = 1;
                put_expr(b, hier->def->levels[l].key);
                x->columns++;
            }
        }
}

static db_status_t keyed_row(mx_engine_t *e, const db_batch_t *b, size_t row, void *user)
{
    keyed_t *x;
    group_t *g;
    size_t i, j, h;
    db_status_t status;
    const mx_space_t *sp;
    x = (keyed_t *)user;
    g = x->g;
    for (i = 0; i < x->dim_count; i++) {
        db_value_t key;
        const size_t *at;
        long value;
        status = db_vector_cell(e->db, &b->columns[i], row, &key);
        if (status != DB_OK) return status;
        /* A fact without a key: the join drops it. A key of another type
         * (a column's values share theirs, so this is its first one, and
         * nothing is counted yet): the join reads them all instead. */
        if (key.type == DB_NULL) return DB_OK;
        if (key.type != DB_INTEGER && key.type != DB_BIGINT) {
            x->fallback = 1;
            return DB_DONE;
        }
        /* A BIGINT past a long: no row's key, as they all fit. */
        if (!db_value_exact_long(&key, &value)) return DB_OK;
        at = (const size_t *)ds_rh_map_get(&x->maps[i]->rows, &value);
        if (!at) return DB_OK;
        for (j = 0; j < x->dims[i]->hier_count; j++)
            x->members[x->dims[i]->hiers[j]->index] = x->maps[i]->leaves[*at * x->maps[i]->hiers + j];
    }
    {
        /* A degenerate dimension's leaves, by their levels' values as the
         * hierarchy was read (outside a subselect's space: none). */
        size_t col;
        col = x->dim_count;
        for (i = 0; i < x->valued_count; i++)
            for (j = 0; j < x->valued[i]->hier_count; j++) {
                mx_hier_t *hier;
                hier = x->valued[i]->hiers[j];
                x->members[hier->index] = member_from_row(e, hier, b, row, &col, hier->level_count, &status);
                if (status != DB_OK) return status;
                if (!x->members[hier->index]) return DB_OK;
            }
    }
    for (h = 1; h < e->hier_count; h++) {
        mx_member_t *m;
        m = g->cells[0]->m[h];
        if (g->grouped[h] || m->kind == MK_ALL) continue;
        if (!x->members[h]) return DB_OK;
        if (m->kind == MK_AGG ? !inside_aggregate(m, x->members, 0) : ancestor_at(x->members[h], m->depth) != m)
            return DB_OK;
    }
    for (sp = e->spaces; sp; sp = sp->next)
        if (!inside_space(sp, x->members[sp->hier])) return DB_OK;
    for (h = 1; h < e->hier_count; h++)
        if (g->grouped[h] && !x->members[h]) return DB_OK;
    memcpy(x->probe, g->cells[0]->m, e->hier_count * sizeof(*x->probe));
    status = roll_up(e, g, x->members, b, row, x->columns, x->probe);
    for (i = 0; status == DB_OK && i < g->absorbed_count; i++) {
        memcpy(x->probe, g->absorbed[i]->cells[0]->m, e->hier_count * sizeof(*x->probe));
        status = roll_up(e, g->absorbed[i], x->members, b, row, x->columns, x->probe);
    }
    if (status == DB_OK && DB_INTERRUPTED(e->db)) status = DB_CANCELLED;
    return status;
}

/* The group's cells from the facts grouped by the keys of the dimensions
 * it reads: when every hierarchy it reads is a dimension table's with an
 * integer key of its own (the rows' leaf members known by key) or, beside
 * one, a degenerate dimension's (by its levels' values, the facts' own),
 * every measure rolls up, and the key combinations are few. *done 0: read
 * it as before. */
static db_status_t read_group_keys(mx_engine_t *e, group_t *g, int *done)
{
    mx_member_t *fixed[MDX_MAX_HIERARCHIES];
    size_t need[MDX_MAX_HIERARCHIES], h, i, d, groups;
    int dims[MDX_MAX_HIERARCHIES], other;
    const mx_space_t *sp;
    keyed_t x;
    db_sql_text_t b;
    db_status_t status;
    char text[64];
    *done = 0;
    /* Fewer facts (mdx_key_grouping), or no column mirrors: the join costs
     * no more. */
    if (!e->db->settings[DB_SETTING_MDX_KEY_GROUPING] || !e->db->settings[DB_SETTING_COLUMNAR_SCANS] ||
        fact_rows(e) < (size_t)e->db->settings[DB_SETTING_MDX_KEY_GROUPING]) return DB_OK;
    for (i = 0; i < g->measure_list_count; i++)
        if (e->cube->measures[g->measure_list[i]].rollup == MDX_ROLLUP_NONE) return DB_OK;
    memset(need, 0, sizeof(need));
    memset(dims, 0, sizeof(dims));
    other = 0;
    for (h = 1; h < e->hier_count; h++) {
        if (g->grouped[h]) {
            need[h] = g->depths[h];
            dims[e->hiers[h].dim->index] = 1;
        } else member_needs(g->cells[0]->m[h], need, dims, &other, 0);
    }
    /* A degenerate dimension's levels read (member_needs marks the
     * dimension tables only, which aggregates join). */
    for (h = 1; h < e->hier_count; h++)
        if (need[h]) dims[e->hiers[h].dim->index] = 1;
    for (sp = e->spaces; sp; sp = sp->next) dims[e->hiers[sp->hier].dim->index] = 1;
    if (other) return DB_OK;
    memset(&x, 0, sizeof(x));
    x.g = g;
    groups = 1;
    for (d = 1; d < e->dim_count; d++) {
        if (!dims[d]) continue;
        if (!e->dims[d].def->table) {
            /* Degenerate: its hierarchies' leaves, as many groups. */
            size_t j;
            for (j = 0; j < e->dims[d].hier_count; j++) {
                mx_hier_t *hier;
                hier = e->dims[d].hiers[j];
                if (!hier->loaded) {
                    status = load_hierarchy(e, hier);
                    if (status != DB_OK) return status;
                }
                groups *= hier->level_sizes[hier->level_count] ? hier->level_sizes[hier->level_count] : 1;
                if (groups > KEYS_MAX_GROUPS) return DB_OK;
            }
            x.valued[x.valued_count++] = &e->dims[d];
            continue;
        }
        if (x.dim_count == MDX_MAX_KEYS) return DB_OK;
        x.maps[x.dim_count] = keymap_of(e, &e->dims[d], &status);
        if (status != DB_OK) return status;
        if (!x.maps[x.dim_count]) return DB_OK;
        groups *= x.maps[x.dim_count]->count ? x.maps[x.dim_count]->count : 1;
        if (groups > KEYS_MAX_GROUPS) return DB_OK;
        x.dims[x.dim_count++] = &e->dims[d];
    }
    /* Degenerate dimensions alone: the facts' own GROUP BY, its
     * conditions in WHERE, has no join to spare. */
    if (!x.dim_count) return DB_OK;
    x.members = (mx_member_t **)mdx_alloc(&e->pass, e->hier_count * sizeof(*x.members));
    x.probe = (mx_member_t **)mdx_alloc(&e->pass, e->hier_count * sizeof(*x.probe));
    if (!x.members || !x.probe) return memory(e);
    memset(x.members, 0, e->hier_count * sizeof(*x.members));
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    db_sql_put(&b, "SELECT ");
    for (i = 0; i < x.dim_count; i++) {
        if (i) db_sql_put(&b, ", ");
        db_sql_put(&b, "\"mdx$f\".");
        db_sql_put(&b, x.dims[i]->def->fact_keys[0]);
    }
    x.columns = x.dim_count;
    put_valued_levels(&b, &x, x.dim_count > 0);
    for (i = 0; i < g->measure_list_count; i++) {
        db_sql_put(&b, ", ");
        put_expr(&b, e->cube->measures[g->measure_list[i]].expr);
    }
    db_sql_put(&b, " FROM ");
    db_sql_put(&b, e->cube->fact);
    db_sql_put(&b, " AS \"mdx$f\" GROUP BY ");
    for (i = 0; i < x.dim_count; i++) {
        if (i) db_sql_put(&b, ", ");
        db_sql_put(&b, "\"mdx$f\".");
        db_sql_put(&b, x.dims[i]->def->fact_keys[0]);
    }
    {
        size_t columns;
        columns = x.columns;
        put_valued_levels(&b, &x, x.dim_count > 0);
        x.columns = columns;
    }
    for (h = 1; h < e->hier_count; h++) {
        fixed[h] = g->fixed[h];
        if (!g->grouped[h] && g->cells[0]->m[h]->kind == MK_REAL) g->fixed[h] = g->cells[0]->m[h];
    }
    sprintf(text, "cells by keys (pass %lu): ", (unsigned long)e->passes);
    status = run_sql(e, &b, NULL, 0, keyed_row, &x, text);
    db_free(e->db, b.data);
    if (status == DB_OK && x.fallback) {
        /* The first fact key told: nothing was counted. */
        for (h = 1; h < e->hier_count; h++) g->fixed[h] = fixed[h];
        return DB_OK;
    }
    *done = 1;
    return status;
}

/* A group's cells: from an aggregate when one holds them, else (or when
 * the session may not read it) from the facts, grouped by their keys
 * when that can answer them. */
static db_status_t read_group(mx_engine_t *e, group_t *g)
{
    size_t index;
    db_status_t status;
    int done;
    status = group_measures(e, g);
    if (status != DB_OK) return status;
    index = choose_aggregate(e, g);
    if (!e->agg) {
        status = read_group_keys(e, g, &done);
        if (status != DB_OK || done) return status;
    }
    status = read_group_sql(e, g);
    if (e->agg && (status == DB_DENIED || status == DB_NOT_FOUND)) {
        e->agg_state[index] = -1;
        e->agg = NULL;
        db_clear_error(e->db);
        status = read_group_sql(e, g);
    }
    e->agg = NULL;
    return status;
}

static db_status_t read_group_sql(mx_engine_t *e, group_t *g)
{
    db_sql_text_t b;
    params_t p;
    mx_cell_t *first;
    size_t h, i, l, k, filters, measures;
    db_status_t status;
    reading_t r;
    char text[64];
    first = g->cells[0];
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    memset(&p, 0, sizeof(p));
    db_sql_put(&b, "SELECT ");
    for (i = 0; i < g->grouped_count; i++) {
        mx_hier_t *hh;
        hh = &e->hiers[g->grouped_list[i]];
        for (l = 1; l <= g->depths[hh->index]; l++) {
            if (i || l > 1) db_sql_put(&b, ", ");
            level_column(e, &b, hh, l);
        }
    }
    for (measures = 0; measures < g->measure_list_count; measures++) {
        size_t m;
        m = g->measure_list[measures];
        if (measures || g->grouped_count) db_sql_put(&b, ", ");
        if (e->agg) {
            /* The aggregate's partial values, combined. */
            int rollup;
            rollup = e->cube->measures[m].rollup;
            sprintf(text, "%s(\"mdx$a\".\"mdx$m%lu\")", rollup == MDX_ROLLUP_MIN ? "MIN" :
                    rollup == MDX_ROLLUP_MAX ? "MAX" : "SUM", (unsigned long)m);
            db_sql_put(&b, text);
        } else put_expr(&b, e->cube->measures[m].expr);
    }
    for (h = 1; h < e->hier_count; h++)
        if (!g->grouped[h] && first->m[h]->kind == MK_REAL) g->fixed[h] = first->m[h];
    if (e->agg) {
        db_sql_put(&b, " FROM \"public\".");
        db_sql_quoted(&b, e->agg_view, '"');
        db_sql_put(&b, " AS \"mdx$a\"");
        status = put_where(e, &b, &p, first->m, g->grouped, &filters);
    } else status = put_source(e, &b, &p, first->m, g->grouped, &filters);
    for (i = 0; status == DB_OK && i < g->grouped_count; i++) {
        mx_member_t **tops, **column;
        size_t count, total, x;
        int open;
        tops = NULL;
        count = 0;
        h = g->grouped_list[i];
        /* Narrowed to the first level's keys every shape it serves names;
         * a shape that wants the hierarchy whole leaves it whole. */
        open = 0;
        total = g->count;
        for (k = 0; k < g->absorbed_count; k++) {
            if (g->absorbed[k]->cells[0]->m[h]->kind == MK_ALL) open = 1;
            total += g->absorbed[k]->count;
        }
        if (open) continue;
        column = (mx_member_t **)mdx_alloc(&e->pass, total * sizeof(*column));
        if (!column) {
            status = memory(e);
            break;
        }
        x = 0;
        for (k = 0; k < g->count; k++) column[x++] = g->cells[k]->m[h];
        for (k = 0; k < g->absorbed_count; k++) {
            size_t c;
            for (c = 0; c < g->absorbed[k]->count; c++) column[x++] = g->absorbed[k]->cells[c]->m[h];
        }
        status = tops_of(e, column, x, 1, &tops, &count);
        if (status == DB_OK) status = put_tops(e, &b, &p, &e->hiers[h], tops, count, &filters);
    }
    if (status != DB_OK) goto done;
    if (g->grouped_count) {
        db_sql_put(&b, " GROUP BY ");
        for (i = 0; i < g->grouped_count; i++) {
            mx_hier_t *hh;
            hh = &e->hiers[g->grouped_list[i]];
            for (l = 1; l <= g->depths[hh->index]; l++) {
                if (i || l > 1) db_sql_put(&b, ", ");
                level_column(e, &b, hh, l);
            }
        }
    } else db_sql_put(&b, " HAVING COUNT(*) > 0");  /* No fact row: an empty cell, not COUNT's 0. */
    r.g = g;
    r.probe = (mx_member_t **)mdx_alloc(&e->pass, e->hier_count * sizeof(*r.probe));
    r.rolled = (mx_member_t **)mdx_alloc(&e->pass, e->hier_count * sizeof(*r.rolled));
    if (!r.probe || !r.rolled) {
        status = memory(e);
        goto done;
    }
    memcpy(r.probe, first->m, e->hier_count * sizeof(*r.probe));
    sprintf(text, "cells (pass %lu): ", (unsigned long)e->passes);
    status = run_sql(e, &b, p.values, p.count, cell_row, &r, text);
done:
    db_free(e->db, b.data);
    return status;
}

/* ---- NON EMPTY crossjoins --------------------------------------------------- */

typedef struct existing {
    size_t arity;
    mx_hier_t *hiers[MDX_MAX_HIERARCHIES];
    size_t depths[MDX_MAX_HIERARCHIES];
    ds_rh_map_t *found;            /* Tuples with facts. */
    mx_member_t **store;           /* Their members, arity each. */
    size_t count, cap;
} existing_t;

static db_status_t existing_row(mx_engine_t *e, const db_batch_t *b, size_t row, void *user)
{
    existing_t *x;
    mx_member_t *t[MDX_MAX_HIERARCHIES];
    size_t j, col;
    db_status_t status;
    bool inserted;
    x = (existing_t *)user;
    col = 0;
    status = DB_OK;
    for (j = 0; j < x->arity; j++) {
        t[j] = member_from_row(e, x->hiers[j], b, row, &col, x->depths[j], &status);
        if (status != DB_OK) return status;
        if (!t[j]) return DB_OK;
    }
    if (x->count == x->cap) {
        mx_member_t **grown;
        size_t cap;
        cap = x->cap ? x->cap * 2 : 256;
        /* The map's keys point into the store: a new block, the old kept. */
        grown = (mx_member_t **)mdx_alloc(&e->pass, cap * x->arity * sizeof(*grown));
        if (!grown) return memory(e);
        x->store = grown;
        x->cap = cap;
        x->count = 0;
    }
    memcpy(x->store + x->count * x->arity, t, x->arity * sizeof(*t));
    {
        mx_member_t **key;
        key = x->store + x->count * x->arity;
        if (!ds_rh_map_emplace(x->found, &key, &inserted)) return map_error(e);
        if (inserted) x->count++;
    }
    if (DB_INTERRUPTED(e->db)) return DB_CANCELLED;
    return DB_OK;
}

/* a * b, only the tuples some fact row has under the WHERE: the rest are
 * empty for every measure of the cube, so NON EMPTY would drop them. */
static db_status_t pruned_crossjoin(mx_engine_t *e, const mx_set_t *a, const mx_set_t *b, const mdx_node_t *n,
                                    int *done, mx_set_t **out)
{
    existing_t x;
    ds_rh_map_t found;
    db_sql_text_t sql;
    params_t p;
    int grouped[MDX_MAX_HIERARCHIES];
    size_t j, i, filters, arity;
    mx_set_t *s;
    db_status_t status;
    *done = 0;
    arity = a->arity + b->arity;
    if (!a->count || !b->count || arity > MDX_MAX_HIERARCHIES) return DB_OK;
    if (!e->db->settings[DB_SETTING_MDX_CROSSJOIN_PRUNING] ||
        (double)a->count * (double)b->count < (double)e->db->settings[DB_SETTING_MDX_CROSSJOIN_PRUNING])
        return DB_OK;
    memset(&x, 0, sizeof(x));
    memset(grouped, 0, sizeof(grouped));
    x.arity = arity;
    for (j = 0; j < arity; j++) {
        const mx_set_t *from;
        size_t at, k;
        from = j < a->arity ? a : b;
        at = j < a->arity ? j : j - a->arity;
        x.hiers[j] = from->m[at]->hier;
        x.depths[j] = from->m[at]->depth;
        if (!x.hiers[j]->index || grouped[x.hiers[j]->index]) return DB_OK;
        grouped[x.hiers[j]->index] = 1;
        for (k = 0; k < from->count; k++) {
            const mx_member_t *m;
            m = TUPLE(from, k)[at];
            if (m->kind != MK_REAL || m->depth != x.depths[j]) return DB_OK;
        }
    }
    for (j = 1; j < e->hier_count; j++)
        if (!grouped[j] && e->base.m[j]->kind != MK_ALL && e->base.m[j]->kind != MK_REAL &&
            e->base.m[j]->kind != MK_AGG)
            return DB_OK;
    memset(&sql, 0, sizeof(sql));
    sql.db = e->db;
    memset(&p, 0, sizeof(p));
    db_sql_put(&sql, "SELECT DISTINCT ");
    for (j = 0; j < arity; j++) {
        size_t l;
        for (l = 1; l <= x.depths[j]; l++) {
            if (j || l > 1) db_sql_put(&sql, ", ");
            level_column(e, &sql, x.hiers[j], l);
        }
    }
    status = put_source(e, &sql, &p, e->base.m, grouped, &filters);
    for (j = 0; status == DB_OK && j < arity; j++) {
        const mx_set_t *from;
        mx_member_t **tops;
        size_t count, at;
        from = j < a->arity ? a : b;
        at = j < a->arity ? j : j - a->arity;
        tops = NULL;
        count = 0;
        status = tops_of(e, from->m + at, from->count, from->arity, &tops, &count);
        if (status == DB_OK) status = put_tops(e, &sql, &p, x.hiers[j], tops, count, &filters);
    }
    if (status != DB_OK) {
        db_free(e->db, sql.data);
        return status;
    }
    status = map_init(e, &found, sizeof(mx_member_t **), 1, tuple_hash, tuple_equal, &x.arity);
    if (status != DB_OK) {
        db_free(e->db, sql.data);
        return status;
    }
    x.found = &found;
    status = run_sql(e, &sql, p.values, p.count, existing_row, &x, "facts of a NON EMPTY crossjoin: ");
    db_free(e->db, sql.data);
    s = NULL;
    if (status == DB_OK) {
        s = new_set(e, arity, 0);
        if (!s) status = memory(e);
    }
    /* In crossjoin order: a's tuples, each with b's that have facts. */
    for (i = 0; status == DB_OK && i < a->count; i++) {
        mx_member_t *t[MDX_MAX_HIERARCHIES];
        size_t k;
        memcpy(t, TUPLE(a, i), a->arity * sizeof(*t));
        for (k = 0; status == DB_OK && k < b->count; k++) {
            mx_member_t **key;
            memcpy(t + a->arity, TUPLE(b, k), b->arity * sizeof(*t));
            key = t;
            if (ds_rh_map_contains(&found, &key)) status = push(e, s, t, arity, n);
        }
        if (status == DB_OK && !(i & 63) && DB_INTERRUPTED(e->db)) status = DB_CANCELLED;
    }
    ds_rh_map_destroy(&found);
    if (status != DB_OK) return status;
    *out = s;
    *done = 1;
    return DB_OK;
}

typedef struct pruned {
    struct pruned *next;
    const mdx_node_t *node;
    mx_set_t *a, *b, *result;
    mx_member_t **base;
} pruned_t;

static mx_set_t *keep_set(mx_engine_t *e, const mx_set_t *s)
{
    mx_set_t *copy;
    copy = (mx_set_t *)mdx_alloc(&e->pool, sizeof(*copy));
    if (!copy) return NULL;
    *copy = *s;
    copy->cap = s->count;
    copy->m = (mx_member_t **)mdx_alloc(&e->pool, (s->count * s->arity + 1) * sizeof(*copy->m));
    if (!copy->m) return NULL;
    memcpy(copy->m, s->m, s->count * s->arity * sizeof(*copy->m));
    return copy;
}

static db_status_t joined(mx_engine_t *e, const mx_set_t *a, const mx_set_t *b, const mdx_node_t *n, mx_set_t **out)
{
    db_status_t status;
    pruned_t *p;
    int done;
    if (n != e->prune) return crossjoin(e, a, b, n, out);
    /* The same sets under the same WHERE as a pass before: its answer. */
    for (p = e->pruned; p; p = p->next)
        if (p->node == n && same_set(p->a, a) && same_set(p->b, b) &&
            !memcmp(p->base, e->base.m, e->hier_count * sizeof(*p->base))) {
            *out = p->result;
            return DB_OK;
        }
    status = pruned_crossjoin(e, a, b, n, &done, out);
    if (status != DB_OK || !done) return status != DB_OK ? status : crossjoin(e, a, b, n, out);
    p = (pruned_t *)mdx_alloc(&e->pool, sizeof(*p));
    if (!p) return memory(e);
    p->node = n;
    p->a = keep_set(e, a);
    p->b = keep_set(e, b);
    p->result = keep_set(e, *out);
    p->base = (mx_member_t **)mdx_alloc(&e->pool, e->hier_count * sizeof(*p->base));
    if (!p->a || !p->b || !p->result || !p->base) return memory(e);
    memcpy(p->base, e->base.m, e->hier_count * sizeof(*p->base));
    p->next = e->pruned;
    e->pruned = p;
    *out = p->result;
    return DB_OK;
}

/* Read every noted cell; those no row gives are empty. */
/* Whether fine's rows give every cell of coarse: each hierarchy as fine
 * or finer, the same aggregates, a fixed member only where fine has it or
 * groups under it, All only over the fact's own columns. */
static int covers(mx_engine_t *e, const group_t *fine, const group_t *coarse)
{
    size_t h;
    for (h = 1; h < e->hier_count; h++) {
        const mx_member_t *f, *c;
        f = fine->cells[0]->m[h];
        c = coarse->cells[0]->m[h];
        if (f->kind == MK_AGG || c->kind == MK_AGG) {
            if (f != c) return 0;
            continue;
        }
        if (c->kind == MK_ALL) {
            /* A dimension table's join leaves out facts whose key it lacks,
             * which its All member counts: only a fact's own columns roll
             * up to All. */
            if (f->kind != MK_ALL && (!fine->grouped[h] || e->hiers[h].dim->def->table)) return 0;
            continue;
        }
        if (fine->grouped[h]) {
            if (fine->depths[h] < c->depth) return 0;
            continue;
        }
        if (coarse->grouped[h] || f != c) return 0;
    }
    return 1;
}

static int rollupable(const mx_engine_t *e, const group_t *g)
{
    size_t i;
    for (i = 0; i < g->measure_list_count; i++)
        if (e->cube->measures[g->measure_list[i]].rollup == MDX_ROLLUP_NONE) return 0;
    return 1;
}

static int finer_first(void *user, size_t a, size_t b)
{
    group_t **groups;
    groups = (group_t **)user;
    return groups[a]->depth > groups[b]->depth ? -1 : groups[a]->depth < groups[b]->depth;
}

/* Read every noted cell; those no row gives are empty. A coarser shape
 * whose every cell a finer one's rows give is rolled up from them: one
 * scan for a hierarchy's levels, its All and its members. */
static db_status_t read_pending(mx_engine_t *e)
{
    mx_cell_t **cells, *c;
    group_t **groups, **ordered, **roots;
    size_t *at, *tmp, n, i, start, group_count, root_count, k, h;
    shape_sort_t sort_user;
    db_status_t status;
    n = e->pending_count;
    cells = (mx_cell_t **)mdx_alloc(&e->pass, (n + 1) * sizeof(*cells));
    if (!cells) return memory(e);
    i = 0;
    for (c = e->pending; c; c = c->next) cells[i++] = c;
    e->pending = NULL;
    e->pending_count = 0;
    at = positions(e, n, &tmp);
    groups = (group_t **)mdx_alloc(&e->pass, (n + 1) * sizeof(*groups));
    if (!at || !groups) return memory(e);
    sort_user.e = e;
    sort_user.cells = cells;
    merge_sort(at, tmp, n, shape_order, &sort_user);
    status = DB_OK;
    group_count = 0;
    for (start = 0; status == DB_OK && start < n;) {
        size_t end;
        group_t *g;
        end = start + 1;
        while (end < n && !shape_order(&sort_user, at[start], at[end])) end++;
        g = (group_t *)mdx_alloc(&e->pass, sizeof(*g));
        if (!g) return memory(e);
        g->cells = (mx_cell_t **)mdx_alloc(&e->pass, (end - start) * sizeof(*g->cells));
        g->measures = (int *)mdx_alloc(&e->pass, e->cube->measure_count * sizeof(int));
        g->measure_list = (size_t *)mdx_alloc(&e->pass, e->cube->measure_count * sizeof(size_t));
        g->absorbed = (group_t **)mdx_alloc(&e->pass, (n + 1) * sizeof(*g->absorbed));
        if (!g->cells || !g->measures || !g->measure_list || !g->absorbed) return memory(e);
        for (k = start; k < end; k++) {
            g->cells[g->count++] = cells[at[k]];
            g->measures[cells[at[k]]->m[0]->measure] = 1;
        }
        for (k = 0; k < e->cube->measure_count; k++)
            if (g->measures[k]) g->measure_list[g->measure_list_count++] = k;
        for (h = 1; status == DB_OK && h < e->hier_count; h++) {
            mx_member_t *m;
            m = g->cells[0]->m[h];
            if (m->kind == MK_REAL) g->depth += m->depth;
            if (m->kind != MK_REAL) continue;
            for (k = 1; k < g->count && g->cells[k]->m[h] == m; k++) {}
            if (k == g->count) {
                g->fixed[h] = m;
                continue;
            }
            g->grouped[h] = 1;
            g->depths[h] = m->depth;
            g->grouped_list[g->grouped_count++] = h;
            status = map_init(e, &g->wanted[h], sizeof(mx_member_t *), 1, pointer_hash, pointer_equal, NULL);
            if (status != DB_OK) break;
            g->wanted_made[h] = 1;
            for (k = 0; status == DB_OK && k < g->count; k++) {
                mx_member_t *w;
                bool inserted;
                w = g->cells[k]->m[h];
                if (!ds_rh_map_emplace(&g->wanted[h], &w, &inserted)) status = map_error(e);
            }
        }
        groups[group_count++] = g;
        start = end;
    }
    /* Finest shapes first; each later one rolls up from one that covers it. */
    ordered = (group_t **)mdx_alloc(&e->pass, (group_count + 1) * sizeof(*ordered));
    roots = (group_t **)mdx_alloc(&e->pass, (group_count + 1) * sizeof(*roots));
    at = positions(e, group_count, &tmp);
    if (!ordered || !roots || !at) status = memory(e);
    root_count = 0;
    if (status == DB_OK) {
        merge_sort(at, tmp, group_count, finer_first, groups);
        for (i = 0; i < group_count; i++) ordered[i] = groups[at[i]];
        for (i = 0; i < group_count; i++) {
            group_t *g;
            g = ordered[i];
            if (rollupable(e, g))
                for (k = 0; k < root_count; k++)
                    if (covers(e, roots[k], g)) {
                        roots[k]->absorbed[roots[k]->absorbed_count++] = g;
                        g->is_absorbed = 1;
                        break;
                    }
            if (!g->is_absorbed) roots[root_count++] = g;
        }
    }
    for (i = 0; status == DB_OK && i < root_count; i++) status = read_group(e, roots[i]);
    for (i = 0; i < group_count; i++) {
        group_t *g;
        g = groups[i];
        for (h = 1; h < e->hier_count; h++)
            if (g->wanted_made[h]) ds_rh_map_destroy(&g->wanted[h]);
        for (k = 0; k < g->count; k++) {
            if (g->cells[k]->state == CELL_PENDING) clear(&g->cells[k]->value);
            if (g->cells[k]->state != CELL_DONE) {
                g->cells[k]->state = CELL_DONE;
                e->loaded++;
            }
        }
    }
    return status;
}

/* ---- Conversions ----------------------------------------------------------- */

static void apply(mx_ctx_t *c, mx_member_t *const *t, size_t arity)
{
    size_t j, k;
    for (j = 0; j < arity; j++) {
        mx_member_t *m;
        m = t[j];
        if (m->kind == MK_AGG) {
            for (k = 0; k < m->agg->arity; k++) c->m[m->agg->m[k]->hier->index] = m;
        } else c->m[m->hier->index] = m;
    }
}

static mx_hier_t *hierarchy_of(const mx_val_t *v)
{
    if (v->kind == V_HIER) return v->hier;
    if (v->kind == V_DIM) return v->dim->hiers[0];
    if (v->kind == V_LEVEL) return v->level->hier;
    if (v->kind == V_MEMBER) return v->m->hier;
    return NULL;
}

/* A value where MDX reads one: a member or tuple stands for its cell. */
static db_status_t to_scalar(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *v)
{
    mx_ctx_t at;
    switch (v->kind) {
    case V_MEMBER:
        at = *c;
        apply(&at, &v->m, 1);
        return cell_value(e, &at, v);
    case V_TUPLE:
        at = *c;
        apply(&at, v->set->m, v->set->arity);
        return cell_value(e, &at, v);
    case V_SET:
        if (v->set->count != 1) {
            if (!v->set->count) {
                clear(v);
                return DB_OK;
            }
            return fail(e, n, "a set of more than one tuple is not a value");
        }
        at = *c;
        apply(&at, v->set->m, v->set->arity);
        return cell_value(e, &at, v);
    case V_HIER:
    case V_DIM:
        return cell_value(e, c, v);
    case V_NULL:
        clear(v);
        return DB_OK;
    case V_LEVEL:
        return fail(e, n, "a level is not a value");
    case V_SYMBOL:
        return fail_named(e, n, "unknown name", n->segs ? n->segs[0].name : "", n->segs ? n->segs[0].length : 0);
    default:
        return DB_OK;
    }
}

static db_status_t eval_value(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    db_status_t status;
    status = eval(e, n, c, out);
    if (status != DB_OK) return status;
    return to_scalar(e, n, c, out);
}

static db_status_t to_set(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *v, mx_set_t **out)
{
    mx_set_t *s;
    mx_member_t *m;
    db_status_t status;
    switch (v->kind) {
    case V_SET:
    case V_TUPLE:
        *out = v->set;
        return DB_OK;
    case V_NULL:
        *out = new_set(e, v->hier ? 1 : 0, 0);
        return *out ? DB_OK : memory(e);
    case V_MEMBER:
        m = v->m;
        break;
    case V_HIER:
    case V_DIM:
        m = c->m[hierarchy_of(v)->index];
        break;
    case V_LEVEL:
        status = load_hierarchy(e, v->level->hier);
        if (status != DB_OK) return status;
        s = new_set(e, 1, 0);
        if (!s) return memory(e);
        if (v->level->depth == 0 && v->level->hier->index) m = &v->level->hier->all, status = push(e, s, &m, 1, n);
        else status = push_members(e, s, v->level->hier->level_members[v->level->depth],
                                   v->level->hier->level_sizes[v->level->depth], n);
        *out = s;
        return status;
    case V_SYMBOL:
        return fail_named(e, n, "unknown name", n->segs[0].name, n->segs[0].length);
    default:
        return fail(e, n, "a set is needed");
    }
    s = new_set(e, 1, 1);
    if (!s) return memory(e);
    s->m[0] = m;
    s->count = 1;
    *out = s;
    return DB_OK;
}

static db_status_t eval_set(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_set_t **out)
{
    mx_val_t v;
    db_status_t status;
    status = eval(e, n, c, &v);
    if (status != DB_OK) return status;
    return to_set(e, n, c, &v, out);
}

/* A member, or NULL for a null member. */
static db_status_t to_member(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, const mx_val_t *v,
                             mx_member_t **out)
{
    switch (v->kind) {
    case V_MEMBER: *out = v->m; return DB_OK;
    case V_NULL: *out = NULL; return DB_OK;
    case V_HIER: case V_DIM: *out = c->m[hierarchy_of(v)->index]; return DB_OK;
    case V_TUPLE: case V_SET:
        if (v->set->arity == 1 && v->set->count == 1) {
            *out = v->set->m[0];
            return DB_OK;
        }
        if (!v->set->count) {
            *out = NULL;
            return DB_OK;
        }
        return fail(e, n, "a member is needed, not a tuple");
    case V_SYMBOL:
        return fail_named(e, n, "unknown name", n->segs[0].name, n->segs[0].length);
    default:
        return fail(e, n, "a member is needed");
    }
}

static db_status_t eval_member(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_member_t **out)
{
    mx_val_t v;
    db_status_t status;
    status = eval(e, n, c, &v);
    if (status != DB_OK) return status;
    return to_member(e, n, c, &v, out);
}

static db_status_t eval_number(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, double *out, int *empty)
{
    mx_val_t v;
    db_status_t status;
    status = eval_value(e, n, c, &v);
    if (status != DB_OK) return status;
    if (v.kind == V_STRING) {
        char *end;
        *out = strtod(v.s, &end);
        if (end == v.s) return fail(e, n, "a number is needed");
    } else *out = to_double(&v);
    if (empty) *empty = v.kind == V_EMPTY;
    return DB_OK;
}

static db_status_t eval_long(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, long *out)
{
    double d;
    db_status_t status;
    status = eval_number(e, n, c, &d, NULL);
    if (status != DB_OK) return status;
    if (d > 2e9 || d < -2e9) return fail(e, n, "a count out of range");
    *out = (long)(d < 0 ? -floor(-d + 0.5) : floor(d + 0.5));
    return DB_OK;
}

static int truth(const mx_val_t *v)
{
    switch (v->kind) {
    case V_BOOL: case V_INT: return v->i != 0;
    case V_DOUBLE: return v->d != 0.0;
    case V_DECIMAL: return db_to_double(&v->dec) != 0.0;
    case V_STRING: return v->n != 0;
    default: return 0;
    }
}

static db_status_t eval_bool(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, int *out)
{
    mx_val_t v;
    db_status_t status;
    status = eval_value(e, n, c, &v);
    if (status != DB_OK) return status;
    *out = truth(&v);
    return DB_OK;
}

static db_status_t eval_text(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, const char **out, size_t *length)
{
    mx_val_t v;
    db_status_t status;
    status = eval_value(e, n, c, &v);
    if (status != DB_OK) return status;
    return to_text(e, &v, out, length);
}

static db_status_t eval_level(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_level_t **out)
{
    mx_val_t v;
    db_status_t status;
    status = eval(e, n, c, &v);
    if (status != DB_OK) return status;
    if (v.kind == V_LEVEL) *out = v.level;
    else if (v.kind == V_MEMBER) *out = &v.m->hier->levels[v.m->depth <= v.m->hier->level_count ? v.m->depth : 0];
    else return fail(e, n, "a level is needed");
    return DB_OK;
}

static int symbol(const mdx_node_t *n, const char *word)
{
    return n && n->kind == MN_ID && n->seg_count == 1 && !n->segs[0].quoted && seg_is(&n->segs[0], word);
}

/* The level of a type, or with type 0 any typed level; NULL if none. */
static mx_level_t *typed_level(mx_hier_t *h, int type)
{
    size_t l;
    for (l = 1; h->def && l <= h->level_count; l++)
        if (type ? h->levels[l].type == type : h->levels[l].type != MDX_LEVEL_REGULAR) return &h->levels[l];
    return NULL;
}

static db_status_t no_level_type(mx_engine_t *e, const mdx_node_t *n, int type)
{
    char message[96];
    sprintf(message, "no hierarchy here has a level of TYPE %s", mdx_level_types[type]);
    return db_fail_state(e->db, "42704", DB_NOT_FOUND, n ? n->at : 0, message);
}

static int absent(const mdx_node_t *n, size_t i)
{
    return i >= n->arg_count || n->args[i]->kind == MN_MISSING;
}

static void set_member(mx_val_t *out, mx_member_t *m, mx_hier_t *h)
{
    clear(out);
    if (m) {
        out->kind = V_MEMBER;
        out->m = m;
    } else {
        out->kind = V_NULL;
        out->hier = h;
    }
}

static db_status_t set_text(mx_engine_t *e, mx_val_t *out, const char *text, size_t length)
{
    clear(out);
    out->kind = V_STRING;
    out->s = mdx_copy(&e->pass, text, length);
    out->n = length;
    return out->s ? DB_OK : memory(e);
}

static void set_bool(mx_val_t *out, int b)
{
    clear(out);
    out->kind = V_BOOL;
    out->i = b != 0;
}

/* A database value as MDX holds it. */
static db_status_t from_value(mx_engine_t *e, const db_value_t *v, mx_val_t *out)
{
    clear(out);
    switch (v->type) {
    case DB_NULL: return DB_OK;
    case DB_INTEGER: set_int(out, v->u.basic.integer); return DB_OK;
    case DB_BOOLEAN: set_bool(out, (int)v->u.basic.integer); return DB_OK;
    case DB_DOUBLE: set_double(out, v->u.real); return DB_OK;
    case DB_BIGINT: case DB_DECIMAL: out->kind = V_DECIMAL; out->dec = *v; return DB_OK;
    default: {
        db_text_t t;
        char buffer[DB_VALUE_TEXT];
        t = db_text_form(v, buffer);
        return set_text(e, out, t.data, t.size);
    }
    }
}

/* ---- Iterating sets ---------------------------------------------------------- */

/* expr's value (the cell's without one) at c with tuple i of s. */
static db_status_t value_at(mx_engine_t *e, const mx_set_t *s, size_t i, const mdx_node_t *expr, const mx_ctx_t *c,
                            mx_val_t *out)
{
    mx_ctx_t at;
    db_status_t status;
    at = *c;
    apply(&at, TUPLE(s, i), s->arity);
    if (!expr) return cell_value(e, &at, out);
    if (e->iter_count == MAX_DEPTH) return fail(e, expr, "sets iterate within one another too deeply");
    e->iters[e->iter_count].set = s;
    e->iters[e->iter_count].index = i;
    e->iter_count++;
    status = eval_value(e, expr, &at, out);
    e->iter_count--;
    return status;
}

static db_status_t values_of(mx_engine_t *e, const mx_set_t *s, const mdx_node_t *expr, const mx_ctx_t *c,
                             mx_val_t **out)
{
    mx_val_t *v;
    size_t i;
    db_status_t status;
    v = (mx_val_t *)mdx_alloc(&e->pass, (s->count + 1) * sizeof(*v));
    if (!v) return memory(e);
    for (i = 0; i < s->count; i++) {
        status = value_at(e, s, i, expr, c, &v[i]);
        if (status != DB_OK) return status;
    }
    *out = v;
    return DB_OK;
}

typedef struct value_sort {
    mx_engine_t *e;
    const mx_val_t *values;
    int descending;
} value_sort_t;

static int value_order(void *user, size_t a, size_t b)
{
    value_sort_t *v;
    int r;
    v = (value_sort_t *)user;
    r = compare_values(v->e, &v->values[a], &v->values[b]);
    return v->descending ? -r : r;
}

/* Order's ASC and DESC: members sorted among their siblings, by their
 * own values, a parent before its descendants. */
typedef struct tree_sort {
    mx_engine_t *e;
    const mx_set_t *s;
    const mdx_node_t *expr;
    const mx_ctx_t *c;
    int descending;
    ds_rh_map_t values;            /* Member to its value. */
    db_status_t status;
} tree_sort_t;

static const mx_val_t *member_value(tree_sort_t *t, mx_member_t *m)
{
    mx_val_t *found, v;
    mx_set_t one;
    mx_member_t *slot[1];
    found = (mx_val_t *)ds_rh_map_get(&t->values, &m);
    if (found) return found;
    slot[0] = m;
    one.arity = 1;
    one.count = one.cap = 1;
    one.m = slot;
    if (t->status == DB_OK) t->status = value_at(t->e, &one, 0, t->expr, t->c, &v);
    if (t->status != DB_OK) clear(&v);
    if (ds_rh_map_put(&t->values, &m, &v) != DS_OK && t->status == DB_OK) t->status = map_error(t->e);
    found = (mx_val_t *)ds_rh_map_get(&t->values, &m);
    return found;
}

static int tree_order(void *user, size_t a, size_t b)
{
    tree_sort_t *t;
    mx_member_t *x, *y, *px[MDX_MAX_LEVELS + 2], *py[MDX_MAX_LEVELS + 2];
    mx_val_t first;
    size_t nx, ny, k;
    t = (tree_sort_t *)user;
    x = TUPLE(t->s, a)[0];
    y = TUPLE(t->s, b)[0];
    if (x == y) return 0;
    nx = ny = 0;
    for (; x && nx < MDX_MAX_LEVELS + 2; x = parent_of(x)) px[nx++] = x;
    for (; y && ny < MDX_MAX_LEVELS + 2; y = parent_of(y)) py[ny++] = y;
    /* From the top down to where the paths part. */
    for (k = 1; k <= nx && k <= ny; k++) {
        mx_member_t *u, *w;
        const mx_val_t *vu, *vw;
        int r;
        u = px[nx - k];
        w = py[ny - k];
        if (u == w) continue;
        /* A copy: the second lookup may grow the map under the first. */
        vu = member_value(t, u);
        if (!vu) return 0;
        first = *vu;
        vw = member_value(t, w);
        if (!vw) return 0;
        r = compare_values(t->e, &first, vw);
        if (r) return t->descending ? -r : r;
        return member_order(u, w, 0);
    }
    return nx < ny ? -1 : nx > ny ? 1 : 0;
}

static db_status_t order_set(mx_engine_t *e, const mdx_node_t *n, const mx_set_t *s, const mdx_node_t *expr,
                             const mx_ctx_t *c, int descending, int breaking, mx_set_t **out)
{
    size_t *at, *tmp;
    db_status_t status;
    at = positions(e, s->count, &tmp);
    if (!at) return memory(e);
    if (!breaking && s->arity == 1 && s->count && s->m[0]->hier->index) {
        tree_sort_t t;
        t.e = e;
        t.s = s;
        t.expr = expr;
        t.c = c;
        t.descending = descending;
        t.status = DB_OK;
        status = map_init(e, &t.values, sizeof(mx_member_t *), sizeof(mx_val_t), pointer_hash, pointer_equal, NULL);
        if (status != DB_OK) return status;
        merge_sort(at, tmp, s->count, tree_order, &t);
        ds_rh_map_destroy(&t.values);
        if (t.status != DB_OK) return t.status;
    } else {
        value_sort_t v;
        mx_val_t *values;
        status = values_of(e, s, expr, c, &values);
        if (status != DB_OK) return status;
        v.e = e;
        v.values = values;
        v.descending = descending;
        merge_sort(at, tmp, s->count, value_order, &v);
    }
    (void)n;
    *out = reorder(e, s, at, s->count);
    return *out ? DB_OK : memory(e);
}

/* TopCount and its kin: by value, then the first n, or as many as reach
 * a sum or a share of the total. */
static db_status_t top(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, int fn, mx_set_t **out)
{
    mx_set_t *s;
    mx_val_t *values;
    size_t *at, *tmp, take, i;
    value_sort_t v;
    db_status_t status;
    int bottom;
    double limit;
    status = eval_set(e, n->args[0], c, &s);
    if (status != DB_OK) return status;
    bottom = fn == MDX_F_BOTTOMCOUNT || fn == MDX_F_BOTTOMSUM || fn == MDX_F_BOTTOMPERCENT;
    status = eval_number(e, n->args[1], c, &limit, NULL);
    if (status != DB_OK) return status;
    if ((fn == MDX_F_TOPCOUNT || fn == MDX_F_BOTTOMCOUNT) && absent(n, 2)) {
        /* Without a value: the set's first (last) tuples. */
        take = limit <= 0 ? 0 : limit >= (double)s->count ? s->count : (size_t)limit;
        at = positions(e, s->count, &tmp);
        if (!at) return memory(e);
        if (fn == MDX_F_BOTTOMCOUNT)
            for (i = 0; i < s->count; i++) at[i] = s->count - 1 - i;
        *out = reorder(e, s, at, take);
        return *out ? DB_OK : memory(e);
    }
    status = values_of(e, s, n->args[2], c, &values);
    if (status != DB_OK) return status;
    at = positions(e, s->count, &tmp);
    if (!at) return memory(e);
    v.e = e;
    v.values = values;
    v.descending = !bottom;
    merge_sort(at, tmp, s->count, value_order, &v);
    if (fn == MDX_F_TOPCOUNT || fn == MDX_F_BOTTOMCOUNT)
        take = limit <= 0 ? 0 : limit >= (double)s->count ? s->count : (size_t)limit;
    else {
        double total, running;
        if (fn == MDX_F_TOPPERCENT || fn == MDX_F_BOTTOMPERCENT) {
            total = 0;
            for (i = 0; i < s->count; i++) total += to_double(&values[i]);
            limit = total * limit / 100.0;
        }
        running = 0;
        for (take = 0; take < s->count && (take == 0 || running < limit); take++) {
            if (limit <= 0 && take == 0 && fn != MDX_F_TOPSUM && fn != MDX_F_BOTTOMSUM) break;
            running += to_double(&values[at[take]]);
        }
    }
    *out = reorder(e, s, at, take);
    return *out ? DB_OK : memory(e);
}

/* Sum, Avg, Min, Max, Median, Var, VarP, Stdev, StdevP over a set. */
static int number_order(const void *x, const void *y)
{
    double a, b;
    a = *(const double *)x;
    b = *(const double *)y;
    return (a > b) - (a < b);
}

static db_status_t statistic(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, int fn, mx_val_t *out)
{
    mx_set_t *s;
    mx_val_t *values, acc;
    size_t i, count;
    double sum, mean, var;
    double *numbers;
    db_status_t status;
    status = eval_set(e, n->args[0], c, &s);
    if (status != DB_OK) return status;
    status = values_of(e, s, absent(n, 1) ? NULL : n->args[1], c, &values);
    if (status != DB_OK) return status;
    clear(out);
    clear(&acc);
    count = 0;
    if (fn == MDX_F_SUM) {
        for (i = 0; i < s->count; i++) {
            if (values[i].kind == V_EMPTY) continue;
            if (values[i].kind == V_STRING) continue;
            status = arithmetic(e, MT_PLUS, &acc, &values[i], &acc);
            if (status != DB_OK) return status;
        }
        *out = acc;
        return DB_OK;
    }
    if (fn == MDX_F_MIN || fn == MDX_F_MAX) {
        for (i = 0; i < s->count; i++) {
            int r;
            if (values[i].kind == V_EMPTY) continue;
            if (!count++) {
                *out = values[i];
                continue;
            }
            r = compare_values(e, &values[i], out);
            if (fn == MDX_F_MIN ? r < 0 : r > 0) *out = values[i];
        }
        return DB_OK;
    }
    numbers = (double *)mdx_alloc(&e->pass, (s->count + 1) * sizeof(double));
    if (!numbers) return memory(e);
    sum = 0;
    for (i = 0; i < s->count; i++) {
        if (values[i].kind == V_EMPTY || !is_number(&values[i])) continue;
        numbers[count] = to_double(&values[i]);
        sum += numbers[count++];
    }
    if (!count) return DB_OK;
    mean = sum / (double)count;
    if (fn == MDX_F_AVG) {
        set_double(out, mean);
        return DB_OK;
    }
    if (fn == MDX_F_MEDIAN) {
        qsort(numbers, count, sizeof(double), number_order);
        set_double(out, count % 2 ? numbers[count / 2] : (numbers[count / 2 - 1] + numbers[count / 2]) / 2.0);
        return DB_OK;
    }
    var = 0;
    for (i = 0; i < count; i++) var += (numbers[i] - mean) * (numbers[i] - mean);
    if (fn == MDX_F_VAR || fn == MDX_F_STDEV) {
        if (count < 2) return DB_OK;
        var /= (double)(count - 1);
    } else var /= (double)count;
    set_double(out, fn == MDX_F_STDEV || fn == MDX_F_STDEVP ? sqrt(var) : var);
    return DB_OK;
}

/* Aggregate: the cube's own aggregate over the set's cells as one slice
 * (each fact row once), read by SQL; over calculated members, their
 * values combined by the measure's rollup. */
static db_status_t aggregate_member(mx_engine_t *e, const mx_set_t *s, mx_member_t **out)
{
    mx_member_t probe, *p, **found, *m;
    mx_set_t *copy;
    probe.agg = (mx_set_t *)s;
    probe.agg_hash = hash_pointers(2166136261UL + s->arity, s->m, s->count * s->arity);
    p = &probe;
    found = (mx_member_t **)ds_rh_map_get(&e->aggs, &p);
    if (found) {
        *out = *found;
        return DB_OK;
    }
    m = (mx_member_t *)mdx_alloc(&e->pool, sizeof(*m));
    copy = (mx_set_t *)mdx_alloc(&e->pool, sizeof(*copy));
    if (!m || !copy) return memory(e);
    copy->arity = s->arity;
    copy->count = copy->cap = s->count;
    copy->m = (mx_member_t **)mdx_alloc(&e->pool, (s->count * s->arity + 1) * sizeof(*copy->m));
    if (!copy->m) return memory(e);
    memcpy(copy->m, s->m, s->count * s->arity * sizeof(*copy->m));
    m->kind = MK_AGG;
    m->hier = s->m[0]->hier;
    m->agg = copy;
    m->agg_hash = probe.agg_hash;
    m->name = "Aggregate";
    m->name_length = 9;
    m->key_text = "";
    if (ds_rh_map_put(&e->aggs, &m, &m) != DS_OK) return map_error(e);
    *out = m;
    return DB_OK;
}

static db_status_t aggregate(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_set_t *s;
    mx_ctx_t at;
    mx_member_t *agg;
    size_t i, j;
    int calculated;
    db_status_t status;
    status = eval_set(e, n->args[0], c, &s);
    if (status != DB_OK) return status;
    clear(out);
    if (!s->count) return DB_OK;
    calculated = 0;
    for (i = 0; i < s->count * s->arity; i++)
        if (s->m[i]->kind == MK_CALC || s->m[i]->kind == MK_MEASURE) calculated = 1;
    if (!absent(n, 1) || calculated) {
        /* Values combined: by the current measure's rollup. */
        mx_val_t *values;
        int rollup;
        mx_member_t *measure;
        status = values_of(e, s, absent(n, 1) ? NULL : n->args[1], c, &values);
        if (status != DB_OK) return status;
        measure = c->m[0];
        rollup = measure->kind == MK_MEASURE ? e->cube->measures[measure->measure].rollup : MDX_ROLLUP_SUM;
        if (rollup == MDX_ROLLUP_NONE)
            return fail(e, n, "Aggregate cannot combine this measure's values; use Sum or a set of real members");
        for (i = 0; i < s->count; i++) {
            if (values[i].kind == V_EMPTY) continue;
            if (out->kind == V_EMPTY) {
                *out = values[i];
                continue;
            }
            if (rollup == MDX_ROLLUP_SUM) status = arithmetic(e, MT_PLUS, out, &values[i], out);
            else if (rollup == MDX_ROLLUP_MIN ? compare_values(e, &values[i], out) < 0 :
                                                compare_values(e, &values[i], out) > 0)
                *out = values[i];
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    if (s->count == 1) return value_at(e, s, 0, NULL, c, out);
    status = aggregate_member(e, s, &agg);
    if (status != DB_OK) return status;
    at = *c;
    for (j = 0; j < s->arity; j++) at.m[s->m[j]->hier->index] = agg;
    return cell_value(e, &at, out);
}

/* ---- Expressions -------------------------------------------------------------- */

#define TRY(x) do { status = (x); if (status != DB_OK) return status; } while (0)

static db_status_t range(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_member_t *a, *b, *one;
    mx_hier_t *h;
    mx_set_t *s;
    size_t start, end, depth;
    db_status_t status;
    TRY(eval_member(e, n->args[0], c, &a));
    TRY(eval_member(e, n->args[1], c, &b));
    one = a ? a : b;
    if (!one) return fail(e, n, "a range needs a member");
    if (a && b && (a->hier != b->hier || a->depth != b->depth))
        return fail(e, n, "a range's members must belong to one level");
    if ((a && a->kind != MK_REAL && a->kind != MK_MEASURE && a->kind != MK_ALL) ||
        (b && b->kind != MK_REAL && b->kind != MK_MEASURE && b->kind != MK_ALL))
        return fail(e, n, "a range's members must be the hierarchy's own");
    h = one->hier;
    TRY(load_hierarchy(e, h));
    depth = one->depth;
    s = new_set(e, 1, 0);
    if (!s) return memory(e);
    clear(out);
    out->kind = V_SET;
    out->set = s;
    if (one->kind == MK_ALL) return push(e, s, &one, 1, n);
    start = a ? a->level_index : 0;
    end = b ? b->level_index : h->level_sizes[depth] - 1;
    if (start > end) {
        size_t t;
        t = start;
        start = end;
        end = t;
    }
    return push_members(e, s, h->level_members[depth] + start, end - start + 1, n);
}

static int same_tuple(const mx_val_t *a, const mx_val_t *b)
{
    if (a->kind == V_MEMBER && b->kind == V_MEMBER) return a->m == b->m;
    if (a->kind == V_NULL || b->kind == V_NULL) return a->kind == b->kind;
    if ((a->kind == V_TUPLE || a->kind == V_SET) && (b->kind == V_TUPLE || b->kind == V_SET))
        return same_set(a->set, b->set);
    if (a->kind == V_MEMBER && (b->kind == V_TUPLE || b->kind == V_SET))
        return b->set->count == 1 && b->set->arity == 1 && b->set->m[0] == a->m;
    if (b->kind == V_MEMBER && (a->kind == V_TUPLE || a->kind == V_SET))
        return a->set->count == 1 && a->set->arity == 1 && a->set->m[0] == b->m;
    if (a->kind == V_LEVEL && b->kind == V_LEVEL) return a->level == b->level;
    if ((a->kind == V_HIER || a->kind == V_DIM) && (b->kind == V_HIER || b->kind == V_DIM))
        return hierarchy_of(a) == hierarchy_of(b);
    return 0;
}

static db_status_t concat(mx_engine_t *e, const mx_val_t *a, const mx_val_t *b, mx_val_t *out)
{
    const char *x, *y;
    size_t xn, yn;
    char *s;
    db_status_t status;
    if (a->kind == V_EMPTY && b->kind == V_EMPTY) {
        clear(out);
        return DB_OK;
    }
    TRY(to_text(e, a, &x, &xn));
    TRY(to_text(e, b, &y, &yn));
    s = (char *)mdx_alloc(&e->pass, xn + yn + 1);
    if (!s) return memory(e);
    memcpy(s, x, xn);
    memcpy(s + xn, y, yn);
    clear(out);
    out->kind = V_STRING;
    out->s = s;
    out->n = xn + yn;
    return DB_OK;
}

static db_status_t binary(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_val_t a, b;
    db_status_t status;
    int op, r;
    op = n->op;
    if (op == MDX_OP_AND || op == MDX_OP_OR || op == MDX_OP_XOR) {
        int x, y;
        TRY(eval_bool(e, n->args[0], c, &x));
        if (op == MDX_OP_AND && !x) {
            set_bool(out, 0);
            return DB_OK;
        }
        if (op == MDX_OP_OR && x) {
            set_bool(out, 1);
            return DB_OK;
        }
        TRY(eval_bool(e, n->args[1], c, &y));
        set_bool(out, op == MDX_OP_XOR ? x != y : y);
        return DB_OK;
    }
    if (op == MT_COLON) return range(e, n, c, out);
    TRY(eval(e, n->args[0], c, &a));
    if (op == MDX_OP_IS) {
        if (n->args[1]->kind == MN_NULL) {
            set_bool(out, a.kind == V_NULL || a.kind == V_EMPTY);
            return DB_OK;
        }
        TRY(eval(e, n->args[1], c, &b));
        set_bool(out, same_tuple(&a, &b));
        return DB_OK;
    }
    TRY(eval(e, n->args[1], c, &b));
    if ((op == MT_PLUS || op == MT_MINUS || op == MT_STAR) && (a.kind == V_SET || b.kind == V_SET)) {
        mx_set_t *x, *y, *s;
        TRY(to_set(e, n->args[0], c, &a, &x));
        TRY(to_set(e, n->args[1], c, &b, &y));
        if (op == MT_STAR) status = joined(e, x, y, n, &s);
        else status = combine(e, x, y, op == MT_PLUS ? MDX_F_UNION : MDX_F_EXCEPT, 0, n, &s);
        if (status != DB_OK) return status;
        clear(out);
        out->kind = V_SET;
        out->set = s;
        return DB_OK;
    }
    TRY(to_scalar(e, n->args[0], c, &a));
    TRY(to_scalar(e, n->args[1], c, &b));
    switch (op) {
    case MT_CONCAT:
        return concat(e, &a, &b, out);
    case MT_PLUS:
        if (a.kind == V_STRING || b.kind == V_STRING) return concat(e, &a, &b, out);
        return arithmetic(e, op, &a, &b, out);
    case MT_MINUS: case MT_STAR: case MT_SLASH:
        return arithmetic(e, op, &a, &b, out);
    default:
        r = compare_values(e, &a, &b);
        if (a.kind == V_EMPTY || b.kind == V_EMPTY) {
            /* Empty is zero or "" beside the other operand. */
            mx_val_t za, zb;
            za = a;
            zb = b;
            if (za.kind == V_EMPTY) {
                if (zb.kind == V_STRING) {
                    za.kind = V_STRING;
                    za.s = "";
                    za.n = 0;
                } else set_int(&za, 0);
            }
            if (zb.kind == V_EMPTY) {
                if (za.kind == V_STRING) {
                    zb.kind = V_STRING;
                    zb.s = "";
                    zb.n = 0;
                } else set_int(&zb, 0);
            }
            r = compare_values(e, &za, &zb);
        }
        switch (op) {
        case MT_EQ: set_bool(out, r == 0); break;
        case MT_NE: set_bool(out, r != 0); break;
        case MT_LT: set_bool(out, r < 0); break;
        case MT_GT: set_bool(out, r > 0); break;
        case MT_LE: set_bool(out, r <= 0); break;
        case MT_GE: set_bool(out, r >= 0); break;
        default: return fail(e, n, "unknown operator");
        }
        return DB_OK;
    }
}

static db_status_t negate(mx_engine_t *e, const mx_val_t *a, mx_val_t *out)
{
    if (a->kind == V_EMPTY) {
        clear(out);
        return DB_OK;
    }
    if (a->kind == V_INT && a->i != LONG_MIN) {
        set_int(out, -a->i);
        return DB_OK;
    }
    if (a->kind == V_DECIMAL) {
        db_value_t r;
        if (db_numeric_op(e->db, OP_NEG, &a->dec, &a->dec, 0, &r) == DB_OK) {
            clear(out);
            out->kind = V_DECIMAL;
            out->dec = r;
            return DB_OK;
        }
        db_clear_error(e->db);
    }
    if (!is_number(a)) return db_fail_state(e->db, "42804", DB_TYPE, 0, "arithmetic needs numbers");
    set_double(out, -to_double(a));
    return DB_OK;
}

static db_status_t member_of(mx_engine_t *e, const mdx_node_t *n, size_t i, const mx_ctx_t *c, mx_member_t **out)
{
    db_status_t status;
    TRY(eval_member(e, n->args[i], c, out));
    if (*out && (*out)->kind != MK_AGG) TRY(load_hierarchy(e, (*out)->hier));
    return DB_OK;
}

/* The member at path's child positions from a, as m sits under its
 * ancestor at a's depth. */
static mx_member_t *cousin(mx_member_t *m, mx_member_t *a)
{
    size_t path[MDX_MAX_LEVELS + 2], n, i, k;
    mx_member_t *x, *p;
    if (!m || !a || m->kind != MK_REAL || (a->kind != MK_REAL && a->kind != MK_ALL) || a->hier != m->hier ||
        a->depth > m->depth)
        return NULL;
    n = 0;
    for (x = m; x->depth > a->depth; x = x->parent) {
        p = x->parent;
        for (k = 0; k < p->child_count && p->children[k] != x; k++) {}
        path[n++] = k;
    }
    x = a;
    for (i = n; i-- > 0;) {
        if (path[i] >= x->child_count) return NULL;
        x = x->children[path[i]];
    }
    return x;
}

static mx_member_t *edge_descendant(mx_member_t *m, size_t depth, int last)
{
    while (m && m->depth < depth) {
        if (!m->child_count) return NULL;
        m = m->children[last ? m->child_count - 1 : 0];
    }
    return m && m->depth == depth ? m : NULL;
}

static db_status_t level_range(mx_engine_t *e, const mdx_node_t *n, mx_member_t *from, mx_member_t *to, mx_val_t *out)
{
    mx_set_t *s;
    db_status_t status;
    s = new_set(e, 1, 0);
    if (!s) return memory(e);
    clear(out);
    out->kind = V_SET;
    out->set = s;
    if (!from || !to) return DB_OK;
    if (from->level_index > to->level_index) return DB_OK;
    TRY(push_members(e, s, from->hier->level_members[from->depth] + from->level_index,
                     to->level_index - from->level_index + 1, n));
    return DB_OK;
}

static db_status_t periods_to_date(mx_engine_t *e, const mdx_node_t *n, mx_level_t *level, mx_member_t *m,
                                   mx_val_t *out)
{
    mx_member_t *a, *first;
    if (!m || m->kind != MK_REAL || level->hier != m->hier || level->depth > m->depth)
        return level_range(e, n, NULL, NULL, out);
    a = level->depth ? ancestor_at(m, level->depth) : &m->hier->all;
    first = edge_descendant(a, m->depth, 0);
    return level_range(e, n, first, m, out);
}

static db_status_t set_value(mx_val_t *out, mx_set_t *s)
{
    clear(out);
    out->kind = V_SET;
    out->set = s;
    return DB_OK;
}

static db_status_t descendants(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_set_t *from, *s;
    size_t i, depth;
    int flags, by_level;
    mx_level_t *level;
    long distance;
    db_status_t status;
    TRY(eval_set(e, n->args[0], c, &from));
    if (from->count && from->arity != 1) return fail(e, n, "Descendants needs members");
    s = new_set(e, 1, 0);
    if (!s) return memory(e);
    flags = DESC_SELF;
    if (!absent(n, 2)) {
        const mdx_node_t *f;
        f = n->args[2];
        if (symbol(f, "self")) flags = DESC_SELF;
        else if (symbol(f, "after")) flags = DESC_AFTER;
        else if (symbol(f, "before")) flags = DESC_BEFORE;
        else if (symbol(f, "before_and_after")) flags = DESC_BEFORE | DESC_AFTER;
        else if (symbol(f, "self_and_after")) flags = DESC_SELF | DESC_AFTER;
        else if (symbol(f, "self_and_before")) flags = DESC_SELF | DESC_BEFORE;
        else if (symbol(f, "self_before_after")) flags = DESC_SELF | DESC_BEFORE | DESC_AFTER;
        else if (symbol(f, "leaves")) flags = DESC_LEAVES;
        else return fail(e, f, "unknown Descendants flag");
    }
    by_level = 0;
    level = NULL;
    distance = 0;
    if (!absent(n, 1)) {
        mx_val_t v;
        TRY(eval(e, n->args[1], c, &v));
        if (v.kind == V_LEVEL) {
            level = v.level;
            by_level = 1;
        } else {
            TRY(to_scalar(e, n->args[1], c, &v));
            if (!is_number(&v)) return fail(e, n->args[1], "Descendants needs a level or a distance");
            distance = (long)to_double(&v);
            if (distance < 0) return fail(e, n->args[1], "a distance cannot be negative");
            by_level = 2;
        }
    }
    for (i = 0; i < from->count; i++) {
        mx_member_t *m;
        m = from->m[i];
        if (m->kind == MK_AGG) continue;
        TRY(load_hierarchy(e, m->hier));
        if (by_level == 1) {
            if (level->hier != m->hier) return fail(e, n, "the level belongs to another hierarchy");
            depth = level->depth;
        } else if (by_level == 2) depth = m->depth + (size_t)distance;
        else depth = (flags & DESC_LEAVES) ? (size_t)-1 : m->depth;
        if (!by_level && !absent(n, 2) && !(flags & DESC_LEAVES)) depth = m->depth;
        if (!by_level && absent(n, 2)) flags = DESC_SELF | DESC_BEFORE | DESC_AFTER;
        if (depth < m->depth && !(flags & DESC_LEAVES)) continue;
        TRY(descend(e, s, m, depth, flags, n));
    }
    return set_value(out, s);
}

/* Order's and Union's trailing flags. */
static int trailing_all(const mdx_node_t *n, size_t *count)
{
    *count = n->arg_count;
    if (*count > 2 && symbol(n->args[*count - 1], "all")) {
        (*count)--;
        return 1;
    }
    return 0;
}

static db_status_t member_text(mx_engine_t *e, const mx_val_t *v, int unique, mx_val_t *out)
{
    db_sql_text_t b;
    db_status_t status;
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    switch (v->kind) {
    case V_MEMBER:
        if (unique) put_unique_name(&b, v->m);
        else db_sql_add(&b, v->m->name, v->m->name_length);
        break;
    case V_LEVEL:
        if (unique) {
            put_hierarchy_name(&b, v->level->hier);
            db_sql_put(&b, ".");
            put_bracketed(&b, v->level->name, strlen(v->level->name), 0);
        } else db_sql_put(&b, v->level->name);
        break;
    case V_HIER:
        if (unique) put_hierarchy_name(&b, v->hier);
        else db_sql_put(&b, v->hier->name);
        break;
    case V_DIM:
        if (unique) put_bracketed(&b, v->dim->name, strlen(v->dim->name), 0);
        else db_sql_put(&b, v->dim->name);
        break;
    case V_NULL:
        break;
    default:
        db_free(e->db, b.data);
        return db_fail_state(e->db, "42804", DB_TYPE, 0, "a name belongs to a member, level, hierarchy or dimension");
    }
    if (b.failed) {
        db_free(e->db, b.data);
        return db_alloc_error(e->db);
    }
    status = set_text(e, out, b.data ? b.data : "", b.size);
    db_free(e->db, b.data);
    return status;
}

static db_status_t set_text_of(mx_engine_t *e, const mx_set_t *s, size_t only, mx_val_t *out)
{
    db_sql_text_t b;
    size_t i, j, first, last;
    db_status_t status;
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    first = only == (size_t)-1 ? 0 : only;
    last = only == (size_t)-1 ? s->count : only + 1;
    if (only == (size_t)-1) db_sql_put(&b, "{");
    for (i = first; i < last && i < s->count; i++) {
        if (i > first) db_sql_put(&b, ", ");
        if (s->arity > 1) db_sql_put(&b, "(");
        for (j = 0; j < s->arity; j++) {
            if (j) db_sql_put(&b, ", ");
            put_unique_name(&b, TUPLE(s, i)[j]);
        }
        if (s->arity > 1) db_sql_put(&b, ")");
    }
    if (only == (size_t)-1) db_sql_put(&b, "}");
    if (b.failed) {
        db_free(e->db, b.data);
        return db_alloc_error(e->db);
    }
    status = set_text(e, out, b.data ? b.data : "", b.size);
    db_free(e->db, b.data);
    return status;
}

static db_status_t parse_text(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, const mdx_node_t **out)
{
    const char *text;
    size_t length;
    text_key_t k;
    mdx_node_t **found, *tree;
    db_status_t status;
    TRY(eval_text(e, n->args[0], c, &text, &length));
    k.text = text;
    k.length = length;
    found = (mdx_node_t **)ds_rh_map_get(&e->parsed, &k);
    if (found) {
        *out = *found;
        return DB_OK;
    }
    tree = NULL;
    status = mdx_parse_expression(e->db, &e->pool, text, length, &tree);
    if (status != DB_OK) return status;
    k.text = mdx_copy(&e->pool, text, length);
    if (!k.text) return memory(e);
    if (ds_rh_map_put(&e->parsed, &k, &tree) != DS_OK) return map_error(e);
    *out = tree;
    return DB_OK;
}

static int vba_round_half_even(double x, double *out)
{
    double f, r;
    f = floor(x);
    r = x - f;
    if (r > 0.5) *out = f + 1;
    else if (r < 0.5) *out = f;
    else *out = fmod(f, 2.0) == 0.0 ? f : f + 1;
    return 1;
}

/* ---- Regressions, drills and existence ----------------------------------------- */

/* Correlation, Covariance, CovarianceN and the LinReg functions over the
 * set's points: y by the first expression, x by the second (or the
 * cells' values in the context), a point kept when both are numbers.
 * LinRegPoint's first argument is the x whose y it gives. */
static db_status_t regression(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, int fn, mx_val_t *out)
{
    mx_set_t *s;
    mx_val_t *ys, *xs;
    size_t i, count, first;
    double x0, sx, sy, mx, my, sxx, syy, sxy, slope, sse;
    int x0_empty;
    db_status_t status;
    clear(out);
    first = fn == MDX_F_LINREGPOINT ? 1 : 0;
    x0 = 0;
    x0_empty = 0;
    if (first) TRY(eval_number(e, n->args[0], c, &x0, &x0_empty));
    TRY(eval_set(e, n->args[first], c, &s));
    TRY(values_of(e, s, n->args[first + 1], c, &ys));
    TRY(values_of(e, s, absent(n, first + 2) ? NULL : n->args[first + 2], c, &xs));
    sx = sy = 0;
    count = 0;
    for (i = 0; i < s->count; i++) {
        if (!is_number(&xs[i]) || !is_number(&ys[i])) continue;
        sx += to_double(&xs[i]);
        sy += to_double(&ys[i]);
        count++;
    }
    if (!count) return DB_OK;
    mx = sx / (double)count;
    my = sy / (double)count;
    sxx = syy = sxy = 0;
    for (i = 0; i < s->count; i++) {
        double dx, dy;
        if (!is_number(&xs[i]) || !is_number(&ys[i])) continue;
        dx = to_double(&xs[i]) - mx;
        dy = to_double(&ys[i]) - my;
        sxx += dx * dx;
        syy += dy * dy;
        sxy += dx * dy;
    }
    switch (fn) {
    case MDX_F_COVARIANCE:
        set_double(out, sxy / (double)count);
        return DB_OK;
    case MDX_F_COVARIANCEN:
        if (count > 1) set_double(out, sxy / (double)(count - 1));
        return DB_OK;
    case MDX_F_CORRELATION:
        if (sxx > 0 && syy > 0) set_double(out, sxy / sqrt(sxx * syy));
        return DB_OK;
    default:
        break;
    }
    /* y = slope * x + intercept, by least squares. */
    if (!(sxx > 0)) return DB_OK;
    slope = sxy / sxx;
    switch (fn) {
    case MDX_F_LINREGSLOPE:
        set_double(out, slope);
        break;
    case MDX_F_LINREGINTERCEPT:
        set_double(out, my - slope * mx);
        break;
    case MDX_F_LINREGPOINT:
        if (!x0_empty) set_double(out, slope * x0 + my - slope * mx);
        break;
    case MDX_F_LINREGR2:
        if (syy > 0) set_double(out, sxy * sxy / (sxx * syy));
        break;
    default:
        /* LinRegVariance: the residuals' squares over n - 2. */
        sse = syy - slope * sxy;
        if (count > 2) set_double(out, sse > 0 ? sse / (double)(count - 2) : 0.0);
        break;
    }
    return DB_OK;
}

/* DistinctCount: the set's distinct tuples whose cells are not empty. */
static db_status_t distinct_count(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_set_t *s;
    ds_rh_map_t seen;
    size_t i, arity;
    long count;
    db_status_t status;
    TRY(eval_set(e, n->args[0], c, &s));
    arity = s->arity;
    TRY(map_init(e, &seen, sizeof(mx_member_t **), 1, tuple_hash, tuple_equal, &arity));
    count = 0;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < s->count; i++) {
        mx_member_t **key;
        mx_val_t v;
        bool inserted;
        key = TUPLE(s, i);
        if (!ds_rh_map_emplace(&seen, &key, &inserted)) {
            status = map_error(e);
            break;
        }
        if (!inserted) continue;
        status = value_at(e, s, i, NULL, c, &v);
        if (status == DB_OK && v.kind != V_EMPTY) count++;
    }
    ds_rh_map_destroy(&seen);
    if (status != DB_OK) return status;
    set_int(out, count);
    return DB_OK;
}

/* What a drill reads: the set, the member drilled in each tuple (pos),
 * the second set's members (chosen), and for the Top and Bottom kinds the
 * children kept (keep) by which value (expr), the top (which > 0) or the
 * bottom (which < 0). */
typedef struct drill {
    const mx_ctx_t *c;
    const mdx_node_t *n, *expr;
    ds_rh_map_t *chosen;
    size_t pos;
    int which, recursive;
    double keep;
    mx_set_t *out;
} drill_t;

/* A tuple's children (its member at d->pos's), each in the tuple's
 * place, after it: all, or the top or bottom keep by value in that
 * order; with RECURSIVE a chosen child's children after it in turn. */
static db_status_t drill_down(mx_engine_t *e, drill_t *d, mx_member_t *const *t, size_t arity, size_t level)
{
    mx_member_t *m, *tuple[MDX_MAX_HIERARCHIES];
    mx_set_t *kids;
    size_t k;
    db_status_t status;
    m = t[d->pos];
    TRY(load_hierarchy(e, m->hier));
    kids = new_set(e, arity, m->child_count);
    if (!kids) return memory(e);
    for (k = 0; k < m->child_count; k++) {
        memcpy(tuple, t, arity * sizeof(*tuple));
        tuple[d->pos] = m->children[k];
        TRY(push(e, kids, tuple, arity, d->n));
    }
    if (d->which && kids->count) {
        mx_val_t *values;
        size_t *at, *tmp, take;
        value_sort_t v;
        TRY(values_of(e, kids, d->expr, d->c, &values));
        at = positions(e, kids->count, &tmp);
        if (!at) return memory(e);
        v.e = e;
        v.values = values;
        v.descending = d->which > 0;
        merge_sort(at, tmp, kids->count, value_order, &v);
        take = d->keep <= 0 ? 0 : d->keep >= (double)kids->count ? kids->count : (size_t)d->keep;
        kids = reorder(e, kids, at, take);
        if (!kids) return memory(e);
    }
    for (k = 0; k < kids->count; k++) {
        mx_member_t *child;
        TRY(push(e, d->out, TUPLE(kids, k), arity, d->n));
        child = TUPLE(kids, k)[d->pos];
        if (d->recursive && d->chosen && level < MDX_MAX_LEVELS && child->child_count &&
            ds_rh_map_contains(d->chosen, &child))
            TRY(drill_down(e, d, TUPLE(kids, k), arity, level + 1));
    }
    return DB_OK;
}

/* A set's members as a map, for the drills' second sets. */
static db_status_t member_map(mx_engine_t *e, const mx_set_t *s, ds_rh_map_t *out)
{
    size_t i;
    db_status_t status;
    TRY(map_init(e, out, sizeof(mx_member_t *), 1, pointer_hash, pointer_equal, NULL));
    for (i = 0; i < s->count * s->arity; i++) {
        bool inserted;
        if (!ds_rh_map_emplace(out, &s->m[i], &inserted)) {
            ds_rh_map_destroy(out);
            return map_error(e);
        }
    }
    return DB_OK;
}

/* The place of a second set's hierarchy in a first set's tuples; the
 * first set's arity when it has none. */
static size_t drill_position(const mx_set_t *s, const mx_set_t *which)
{
    size_t j;
    if (!s->count || !which->count) return s->arity;
    for (j = 0; j < s->arity; j++)
        if (TUPLE(s, 0)[j]->hier == which->m[0]->hier) return j;
    return s->arity;
}

/* DrilldownLevel, DrilldownMember and their Top and Bottom kinds,
 * DrillupLevel, DrillupMember and ToggleDrillState. */
static db_status_t drill_set(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    const mdx_node_t *const *a;
    mx_set_t *s, *which, *t;
    ds_rh_map_t chosen;
    drill_t d;
    size_t i, j, depth;
    int fn, by_level, made;
    db_status_t status;
    a = (const mdx_node_t *const *)n->args;
    fn = n->fn;
    TRY(eval_set(e, a[0], c, &s));
    t = new_set(e, s->arity, 0);
    if (!t) return memory(e);
    if (!s->count) return set_value(out, t);
    memset(&d, 0, sizeof(d));
    d.c = c;
    d.n = n;
    d.out = t;
    by_level = fn == MDX_F_DRILLDOWNLEVEL || fn == MDX_F_DRILLDOWNLEVELTOP || fn == MDX_F_DRILLDOWNLEVELBOTTOM;
    d.which = fn == MDX_F_DRILLDOWNLEVELTOP || fn == MDX_F_DRILLDOWNMEMBERTOP ? 1 :
              fn == MDX_F_DRILLDOWNLEVELBOTTOM || fn == MDX_F_DRILLDOWNMEMBERBOTTOM ? -1 : 0;
    depth = 0;
    made = 0;
    if (fn == MDX_F_DRILLUPLEVEL) {
        /* At or above the level named (the set itself when none of its
         * members is at it), or one above the set's lowest. */
        size_t pos;
        int at_level;
        pos = 0;
        at_level = 0;
        if (!absent(n, 1)) {
            mx_level_t *level;
            TRY(eval_level(e, a[1], c, &level));
            for (pos = 0; pos < s->arity && TUPLE(s, 0)[pos]->hier != level->hier; pos++) {}
            if (pos == s->arity) return set_value(out, s);
            depth = level->depth;
            for (i = 0; i < s->count; i++)
                if (TUPLE(s, i)[pos]->depth == depth) at_level = 1;
            if (!at_level) return set_value(out, s);
        } else {
            for (i = 0; i < s->count; i++)
                if (TUPLE(s, i)[0]->depth > depth) depth = TUPLE(s, i)[0]->depth;
            if (!depth) return set_value(out, s);
            depth--;
        }
        for (i = 0; i < s->count; i++)
            if (TUPLE(s, i)[pos]->depth <= depth) TRY(push(e, t, TUPLE(s, i), s->arity, n));
        return set_value(out, t);
    }
    if (by_level) {
        const mdx_node_t *level_arg;
        if (d.which) {
            TRY(eval_number(e, a[1], c, &d.keep, NULL));
            level_arg = absent(n, 2) ? NULL : a[2];
            d.expr = absent(n, 3) || symbol(a[3], "include_calc_members") ? NULL : a[3];
        } else level_arg = absent(n, 1) ? NULL : a[1];
        if (level_arg) {
            mx_level_t *level;
            TRY(eval_level(e, level_arg, c, &level));
            depth = level->depth;
        } else
            for (i = 0; i < s->count; i++)
                if (TUPLE(s, i)[0]->depth > depth && TUPLE(s, i)[0]->kind != MK_CALC) depth = TUPLE(s, i)[0]->depth;
    } else {
        TRY(eval_set(e, a[1], c, &which));
        TRY(member_map(e, which, &chosen));
        made = 1;
        d.chosen = &chosen;
        if (fn == MDX_F_DRILLDOWNMEMBERTOP || fn == MDX_F_DRILLDOWNMEMBERBOTTOM) {
            status = eval_number(e, a[2], c, &d.keep, NULL);
            d.expr = absent(n, 3) || symbol(a[3], "recursive") || symbol(a[3], "include_calc_members") ? NULL : a[3];
            for (j = 3; j < n->arg_count; j++)
                if (!absent(n, j) && symbol(a[j], "recursive")) d.recursive = 1;
        } else {
            status = DB_OK;
            d.recursive = !absent(n, 2) && symbol(a[2], "recursive");
        }
        if (status != DB_OK) {
            ds_rh_map_destroy(&chosen);
            return status;
        }
        if (fn == MDX_F_DRILLUPMEMBER || fn == MDX_F_TOGGLEDRILLSTATE) {
            d.pos = drill_position(s, which);
            if (d.pos == s->arity) {
                ds_rh_map_destroy(&chosen);
                return set_value(out, s);
            }
        }
    }
    status = DB_OK;
    for (i = 0; status == DB_OK && i < s->count; i++) {
        mx_member_t *m;
        int drilled;
        m = TUPLE(s, i)[d.pos];
        status = push(e, t, TUPLE(s, i), s->arity, n);
        if (status != DB_OK) break;
        if (m->kind != MK_REAL && m->kind != MK_ALL) continue;
        if (by_level ? m->depth != depth : !ds_rh_map_contains(&chosen, &m)) continue;
        /* Drilled already: a descendant follows it. */
        drilled = i + 1 < s->count && is_ancestor(m, TUPLE(s, i + 1)[d.pos]);
        if (fn == MDX_F_DRILLUPMEMBER || (fn == MDX_F_TOGGLEDRILLSTATE && drilled)) {
            while (i + 1 < s->count && is_ancestor(m, TUPLE(s, i + 1)[d.pos])) i++;
            continue;
        }
        if (fn != MDX_F_TOGGLEDRILLSTATE && i + 1 < s->count && parent_of(TUPLE(s, i + 1)[d.pos]) == m) continue;
        status = load_hierarchy(e, m->hier);
        if (status == DB_OK && m->child_count) status = drill_down(e, &d, TUPLE(s, i), s->arity, 0);
    }
    if (made) ds_rh_map_destroy(&chosen);
    if (status != DB_OK) return status;
    return set_value(out, t);
}

/* Exists: the rows tuples are read against, each of arity members (one
 * per hierarchy read, at its depth). */
typedef struct exists_rows {
    size_t arity;
    mx_hier_t *hiers[MDX_MAX_HIERARCHIES];
    size_t depths[MDX_MAX_HIERARCHIES];
    mx_member_t **rows;
    size_t count, cap;
} exists_rows_t;

static db_status_t exists_row(mx_engine_t *e, const db_batch_t *b, size_t row, void *user)
{
    exists_rows_t *x;
    mx_member_t *t[MDX_MAX_HIERARCHIES];
    size_t j, col;
    db_status_t status;
    x = (exists_rows_t *)user;
    col = 0;
    status = DB_OK;
    for (j = 0; j < x->arity; j++) {
        t[j] = member_from_row(e, x->hiers[j], b, row, &col, x->depths[j], &status);
        if (status != DB_OK) return status;
        if (!t[j]) return DB_OK;
    }
    if (x->count == x->cap) {
        mx_member_t **grown;
        size_t cap;
        cap = x->cap ? x->cap * 2 : 256;
        grown = (mx_member_t **)mdx_alloc(&e->pass, cap * x->arity * sizeof(*grown));
        if (!grown) return memory(e);
        if (x->count) memcpy(grown, x->rows, x->count * x->arity * sizeof(*grown));
        x->rows = grown;
        x->cap = cap;
    }
    memcpy(x->rows + x->count * x->arity, t, x->arity * sizeof(*t));
    x->count++;
    if (DB_INTERRUPTED(e->db)) return DB_CANCELLED;
    return DB_OK;
}

/* A tuple is under row r: each of its members of a hierarchy read is the
 * row's member or its ancestor (All, the measures and calculated members
 * ask nothing). */
static int under_row(mx_member_t *const *t, size_t arity, const exists_rows_t *x, size_t r)
{
    size_t j, k;
    for (j = 0; j < arity; j++) {
        const mx_member_t *m;
        m = t[j];
        if (m->kind != MK_REAL) continue;
        for (k = 0; k < x->arity && x->hiers[k] != m->hier; k++) {}
        if (k < x->arity && ancestor_at(x->rows[r * x->arity + k], m->depth) != m) return 0;
    }
    return 1;
}

/* The rows of the facts (dim NULL) or of one dimension's table, with the
 * levels of the hierarchies the sets name (of that dimension), down to
 * the deepest member of each. */
static db_status_t exists_read(mx_engine_t *e, const mx_set_t *a, const mx_set_t *b, mx_dim_t *dim,
                               exists_rows_t *x)
{
    db_sql_text_t sql;
    params_t p;
    mx_member_t *coords[MDX_MAX_HIERARCHIES];
    int grouped[MDX_MAX_HIERARCHIES];
    size_t h, i, j, l, filters;
    const mx_set_t *sets[2];
    db_status_t status;
    memset(x, 0, sizeof(*x));
    memset(grouped, 0, sizeof(grouped));
    sets[0] = a;
    sets[1] = b;
    for (h = 1; h < e->hier_count; h++) {
        size_t deepest;
        mx_hier_t *hh;
        hh = &e->hiers[h];
        coords[h] = &hh->all;
        if (dim && hh->dim != dim) continue;
        deepest = 0;
        for (i = 0; i < 2; i++)
            for (j = 0; sets[i] && j < sets[i]->count * sets[i]->arity; j++)
                if (sets[i]->m[j]->hier == hh && sets[i]->m[j]->kind == MK_REAL && sets[i]->m[j]->depth > deepest)
                    deepest = sets[i]->m[j]->depth;
        if (!deepest) continue;
        TRY(load_hierarchy(e, hh));
        x->hiers[x->arity] = hh;
        x->depths[x->arity] = deepest;
        x->arity++;
        grouped[h] = 1;
    }
    if (!x->arity) return DB_OK;
    memset(&sql, 0, sizeof(sql));
    sql.db = e->db;
    memset(&p, 0, sizeof(p));
    db_sql_put(&sql, "SELECT DISTINCT ");
    for (j = 0; j < x->arity; j++)
        for (l = 1; l <= x->depths[j]; l++) {
            if (j || l > 1) db_sql_put(&sql, ", ");
            if (dim) {
                db_sql_put(&sql, "(");
                put_expr(&sql, x->hiers[j]->def->levels[l - 1].key);
                db_sql_put(&sql, ")");
            } else level_column(e, &sql, x->hiers[j], l);
        }
    if (dim) {
        db_sql_put(&sql, " FROM ");
        db_sql_put(&sql, dim->def->table ? dim->def->table : e->cube->fact);
        status = DB_OK;
    } else status = put_source(e, &sql, &p, coords, grouped, &filters);
    if (status == DB_OK) status = run_sql(e, &sql, p.values, p.count, exists_row, x, "rows of Exists: ");
    db_free(e->db, sql.data);
    return status;
}

/* Exists(set1 [, set2 [, measure group]]): set1's tuples that are under
 * some row together with some tuple of set2: a row of the facts with a
 * measure group named (whatever its measures hold), else a row of each
 * dimension the two sets share. */
static db_status_t exists(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    const mdx_node_t *const *a;
    mx_set_t *s, *which, *t;
    exists_rows_t rows[MDX_MAX_HIERARCHIES];
    size_t spaces, d, i, k, r;
    int facts;
    unsigned char *union_rows;
    db_status_t status;
    a = (const mdx_node_t *const *)n->args;
    TRY(eval_set(e, a[0], c, &s));
    which = NULL;
    if (!absent(n, 1)) TRY(eval_set(e, a[1], c, &which));
    facts = !absent(n, 2);
    if (facts) {
        const char *name;
        size_t length;
        TRY(eval_text(e, a[2], c, &name, &length));
    }
    t = new_set(e, s->arity, 0);
    if (!t) return memory(e);
    if (!s->count || (which && !which->count)) return set_value(out, t);
    if (!which && !facts) return set_value(out, s);
    spaces = 0;
    if (facts) TRY(exists_read(e, s, which, NULL, &rows[spaces++]));
    else
        for (d = 1; d < e->dim_count; d++) {
            int in_a, in_b;
            in_a = in_b = 0;
            for (k = 0; k < s->arity; k++)
                if (TUPLE(s, 0)[k]->hier->dim == &e->dims[d]) in_a = 1;
            for (k = 0; k < which->arity; k++)
                if (TUPLE(which, 0)[k]->hier->dim == &e->dims[d]) in_b = 1;
            if (in_a && in_b) {
                TRY(exists_read(e, s, which, &e->dims[d], &rows[spaces]));
                if (rows[spaces].arity) spaces++;
            }
        }
    if (!spaces) return set_value(out, s);
    union_rows = NULL;
    if (spaces == 1) {
        /* One space: the rows under some tuple of set2, then set1's under one of them. */
        union_rows = (unsigned char *)mdx_alloc(&e->pass, rows[0].count + 1);
        if (!union_rows) return memory(e);
        for (r = 0; r < rows[0].count; r++) {
            union_rows[r] = !which;
            for (k = 0; which && k < which->count && !union_rows[r]; k++)
                if (under_row(TUPLE(which, k), which->arity, &rows[0], r)) union_rows[r] = 1;
        }
    }
    for (i = 0; i < s->count; i++) {
        int found;
        found = 0;
        if (spaces == 1) {
            for (r = 0; r < rows[0].count && !found; r++)
                if (union_rows[r] && under_row(TUPLE(s, i), s->arity, &rows[0], r)) found = 1;
        } else
            for (k = 0; k < which->count && !found; k++) {
                found = 1;
                for (d = 0; d < spaces && found; d++) {
                    found = 0;
                    for (r = 0; r < rows[d].count && !found; r++)
                        if (under_row(TUPLE(s, i), s->arity, &rows[d], r) &&
                            under_row(TUPLE(which, k), which->arity, &rows[d], r))
                            found = 1;
                }
            }
        if (found) TRY(push(e, t, TUPLE(s, i), s->arity, n));
        if (!(i & 63) && DB_INTERRUPTED(e->db)) return DB_CANCELLED;
    }
    return set_value(out, t);
}

/* LinkMember: the member of another hierarchy whose levels' keys are the
 * member's. */
static db_status_t link_member(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_member_t *m, *path[MDX_MAX_LEVELS + 1], *at;
    mx_hier_t *h;
    mx_val_t v;
    size_t d, k;
    db_status_t status;
    TRY(eval_member(e, n->args[0], c, &m));
    TRY(eval(e, n->args[1], c, &v));
    h = v.kind == V_DIM ? v.dim->hiers[0] : v.kind == V_HIER ? v.hier : NULL;
    if (!h) return fail(e, n->args[1], "LinkMember needs a hierarchy");
    clear(out);
    if (!m || (m->kind != MK_REAL && m->kind != MK_ALL) || m->depth > h->level_count) {
        set_member(out, NULL, h);
        return DB_OK;
    }
    TRY(load_hierarchy(e, h));
    for (at = m; at && at->depth; at = parent_of(at)) path[at->depth] = at;
    at = &h->all;
    for (d = 1; at && d <= m->depth; d++) {
        mx_member_t *next;
        next = NULL;
        for (k = 0; k < at->child_count && !next; k++)
            if (at->children[k]->key_length == path[d]->key_length &&
                !memcmp(at->children[k]->key_text, path[d]->key_text, path[d]->key_length) &&
                (at->children[k]->key.type == DB_NULL) == (path[d]->key.type == DB_NULL))
                next = at->children[k];
        at = next;
    }
    set_member(out, at, h);
    return DB_OK;
}

/* Leaves: a hierarchy's (or a dimension's first) members without
 * children, or a member's descendants that have none, in the
 * hierarchy's order. */
static db_status_t leaves(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_val_t v;
    mx_hier_t *h;
    mx_member_t *under;
    mx_set_t *s;
    size_t i;
    db_status_t status;
    TRY(eval(e, n->args[0], c, &v));
    if (v.kind == V_TUPLE && v.set->arity == 1) {
        v.kind = V_MEMBER;
        v.m = v.set->m[0];
    }
    under = v.kind == V_MEMBER ? v.m : NULL;
    h = v.kind == V_MEMBER ? (v.m ? v.m->hier : NULL) : v.kind == V_DIM ? v.dim->hiers[0] :
        v.kind == V_HIER ? v.hier : NULL;
    if (!h || (under && under->kind != MK_REAL && under->kind != MK_ALL))
        return fail(e, n->args[0], "Leaves needs a hierarchy, a dimension or a member");
    TRY(load_hierarchy(e, h));
    s = new_set(e, 1, 0);
    if (!s) return memory(e);
    for (i = 0; i < h->ordered_count; i++) {
        mx_member_t *m;
        m = h->ordered[i];
        if (m->child_count || (under && m != under && !is_ancestor(under, m))) continue;
        TRY(push(e, s, &m, 1, n));
    }
    return set_value(out, s);
}

/* Root: the All members of a dimension's hierarchies, or of the cube's. */
static db_status_t root(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_member_t *t[MDX_MAX_HIERARCHIES];
    mx_dim_t *dim;
    mx_set_t *s;
    size_t h, count;
    db_status_t status;
    dim = NULL;
    if (!absent(n, 0)) {
        mx_val_t v;
        mx_hier_t *hh;
        TRY(eval(e, n->args[0], c, &v));
        hh = v.kind == V_DIM ? NULL : hierarchy_of(&v);
        dim = v.kind == V_DIM ? v.dim : hh ? hh->dim : NULL;
        if (!dim || !dim->index) return fail(e, n->args[0], "Root needs a dimension");
    }
    count = 0;
    for (h = 1; h < e->hier_count; h++)
        if (!dim || e->hiers[h].dim == dim) t[count++] = &e->hiers[h].all;
    s = new_set(e, count, 1);
    if (!s) return memory(e);
    TRY(push(e, s, t, count, n));
    clear(out);
    out->kind = V_TUPLE;
    out->set = s;
    return DB_OK;
}

static db_status_t call(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    mx_val_t v, w;
    mx_member_t *m, *p;
    mx_set_t *s, *t;
    mx_hier_t *h;
    size_t i, j, count;
    db_status_t status;
    const mdx_node_t *const *a;
    a = (const mdx_node_t *const *)n->args;
    clear(out);
    switch (n->fn) {
    case MDX_F_MEMBERS:
    case MDX_F_ALLMEMBERS:
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_DIM) {
            v.kind = V_HIER;
            v.hier = v.dim->hiers[0];
        }
        if (v.kind == V_HIER) {
            h = v.hier;
            TRY(load_hierarchy(e, h));
            s = new_set(e, 1, h->ordered_count + h->calc_count);
            if (!s) return memory(e);
            TRY(push_members(e, s, h->ordered, h->ordered_count, n));
            if (n->fn == MDX_F_ALLMEMBERS && h->calc_count) {
                TRY(push_members(e, s, h->calcs, h->calc_count, n));
                TRY(hierarchize(e, s, 0, &s));
            }
            return set_value(out, s);
        }
        if (v.kind == V_LEVEL) {
            mx_level_t *l;
            l = v.level;
            h = l->hier;
            TRY(load_hierarchy(e, h));
            s = new_set(e, 1, h->level_sizes[l->depth]);
            if (!s) return memory(e);
            TRY(push_members(e, s, h->level_members[l->depth], h->level_sizes[l->depth], n));
            if (n->fn == MDX_F_ALLMEMBERS && h->calc_count) {
                for (i = 0; i < h->calc_count; i++)
                    if (h->calcs[i]->depth == l->depth) TRY(push(e, s, &h->calcs[i], 1, n));
                TRY(hierarchize(e, s, 0, &s));
            }
            return set_value(out, s);
        }
        return fail(e, n, "Members needs a hierarchy or a level");
    case MDX_F_CHILDREN:
        TRY(member_of(e, n, 0, c, &m));
        s = new_set(e, 1, 0);
        if (!s) return memory(e);
        if (m && (m->kind == MK_ALL || m->kind == MK_REAL)) TRY(push_members(e, s, m->children, m->child_count, n));
        return set_value(out, s);
    case MDX_F_PARENT:
        TRY(member_of(e, n, 0, c, &m));
        set_member(out, m ? parent_of(m) : NULL, m ? m->hier : NULL);
        return DB_OK;
    case MDX_F_CURRENTMEMBER:
    case MDX_F_DEFAULTMEMBER:
        TRY(eval(e, a[0], c, &v));
        h = hierarchy_of(&v);
        if (!h || v.kind == V_LEVEL) return fail(e, n, "CurrentMember needs a hierarchy");
        set_member(out, n->fn == MDX_F_CURRENTMEMBER ? c->m[h->index] : default_member(e, h), h);
        return DB_OK;
    case MDX_F_FIRSTCHILD:
    case MDX_F_LASTCHILD:
        TRY(member_of(e, n, 0, c, &m));
        p = NULL;
        if (m && (m->kind == MK_ALL || m->kind == MK_REAL) && m->child_count)
            p = m->children[n->fn == MDX_F_FIRSTCHILD ? 0 : m->child_count - 1];
        set_member(out, p, m ? m->hier : NULL);
        return DB_OK;
    case MDX_F_FIRSTSIBLING:
    case MDX_F_LASTSIBLING:
    case MDX_F_SIBLINGS: {
        mx_member_t **list;
        TRY(member_of(e, n, 0, c, &m));
        if (!m) {
            set_member(out, NULL, NULL);
            return DB_OK;
        }
        siblings_of(m, &list, &count);
        if (n->fn == MDX_F_SIBLINGS) {
            s = new_set(e, 1, count ? count : 1);
            if (!s) return memory(e);
            if (count) TRY(push_members(e, s, list, count, n));
            else TRY(push(e, s, &m, 1, n));
            return set_value(out, s);
        }
        set_member(out, count ? list[n->fn == MDX_F_FIRSTSIBLING ? 0 : count - 1] : m, m->hier);
        return DB_OK;
    }
    case MDX_F_PREVMEMBER:
    case MDX_F_NEXTMEMBER:
    case MDX_F_LAG:
    case MDX_F_LEAD: {
        long k;
        TRY(member_of(e, n, 0, c, &m));
        k = n->fn == MDX_F_PREVMEMBER ? 1 : n->fn == MDX_F_NEXTMEMBER ? -1 : 0;
        if (n->fn == MDX_F_LAG || n->fn == MDX_F_LEAD) {
            TRY(eval_long(e, a[1], c, &k));
            if (n->fn == MDX_F_LEAD) k = -k;
        }
        set_member(out, m ? lag(m, k) : NULL, m ? m->hier : NULL);
        return DB_OK;
    }
    case MDX_F_ANCESTOR:
    case MDX_F_ANCESTORS: {
        size_t depth;
        TRY(member_of(e, n, 0, c, &m));
        TRY(eval(e, a[1], c, &v));
        depth = 0;
        p = NULL;
        if (m) {
            if (v.kind == V_LEVEL) {
                if (v.level->hier != m->hier) return fail(e, n, "the level belongs to another hierarchy");
                depth = v.level->depth;
                p = depth <= m->depth ? ancestor_at(m, depth) : NULL;
            } else {
                double d;
                TRY(to_scalar(e, a[1], c, &v));
                d = to_double(&v);
                if (d < 0) return fail(e, a[1], "a distance cannot be negative");
                p = (size_t)d <= m->depth ? ancestor_at(m, m->depth - (size_t)d) : NULL;
                if (m->kind == MK_MEASURE) p = d == 0 ? m : NULL;
            }
        }
        if (n->fn == MDX_F_ANCESTOR) {
            set_member(out, p, m ? m->hier : NULL);
            return DB_OK;
        }
        s = new_set(e, 1, 1);
        if (!s) return memory(e);
        if (p) TRY(push(e, s, &p, 1, n));
        return set_value(out, s);
    }
    case MDX_F_ASCENDANTS:
        TRY(member_of(e, n, 0, c, &m));
        s = new_set(e, 1, 0);
        if (!s) return memory(e);
        for (; m; m = parent_of(m)) TRY(push(e, s, &m, 1, n));
        return set_value(out, s);
    case MDX_F_DESCENDANTS:
        return descendants(e, n, c, out);
    case MDX_F_COUSIN:
        TRY(member_of(e, n, 0, c, &m));
        TRY(member_of(e, n, 1, c, &p));
        set_member(out, cousin(m, p), m ? m->hier : NULL);
        return DB_OK;
    case MDX_F_PARALLELPERIOD:
    case MDX_F_OPENINGPERIOD:
    case MDX_F_CLOSINGPERIOD:
    case MDX_F_PERIODSTODATE: {
        mx_level_t *level;
        long k;
        size_t mi;
        TRY(eval_level(e, a[0], c, &level));
        h = level->hier;
        TRY(load_hierarchy(e, h));
        k = 1;
        mi = n->fn == MDX_F_PARALLELPERIOD ? 2 : 1;
        if (n->fn == MDX_F_PARALLELPERIOD && !absent(n, 1)) TRY(eval_long(e, a[1], c, &k));
        if (!absent(n, mi)) TRY(member_of(e, n, mi, c, &m));
        else m = c->m[h->index];
        if (m && m->hier != h) return fail(e, n, "the member belongs to another hierarchy");
        if (n->fn == MDX_F_PERIODSTODATE) return periods_to_date(e, n, level, m, out);
        p = NULL;
        if (m && (m->kind == MK_REAL || m->kind == MK_ALL)) {
            if (n->fn == MDX_F_PARALLELPERIOD) {
                mx_member_t *anc;
                anc = level->depth <= m->depth ? ancestor_at(m, level->depth) : NULL;
                p = anc ? cousin(m, lag(anc, k)) : NULL;
            } else p = level->depth >= m->depth ? edge_descendant(m, level->depth, n->fn == MDX_F_CLOSINGPERIOD) : NULL;
        }
        set_member(out, p, h);
        return DB_OK;
    }
    case MDX_F_LASTPERIODS: {
        long k;
        mx_member_t *from, *to;
        TRY(eval_long(e, a[0], c, &k));
        TRY(member_of(e, n, 1, c, &m));
        if (!m || (m->kind != MK_REAL && m->kind != MK_MEASURE) || !k) return level_range(e, n, NULL, NULL, out);
        if (k > 0) {
            from = lag(m, k - 1);
            if (!from) from = m->hier->level_members[m->depth][0];
            to = m;
        } else {
            from = m;
            to = lag(m, k + 1);
            if (!to) to = m->hier->level_members[m->depth][m->hier->level_sizes[m->depth] - 1];
        }
        return level_range(e, n, from, to, out);
    }
    case MDX_F_YTD:
    case MDX_F_QTD:
    case MDX_F_MTD:
    case MDX_F_WTD: {
        mx_level_t *level;
        size_t k;
        int want;
        want = n->fn == MDX_F_YTD ? MDX_LEVEL_YEARS : n->fn == MDX_F_QTD ? MDX_LEVEL_QUARTERS :
               n->fn == MDX_F_MTD ? MDX_LEVEL_MONTHS : MDX_LEVEL_WEEKS;
        if (absent(n, 0)) {
            /* The current member of the first hierarchy with such a level. */
            for (k = 1; k < e->hier_count && !typed_level(&e->hiers[k], want); k++) {}
            if (k == e->hier_count) return no_level_type(e, n, want);
            m = c->m[k];
        } else TRY(member_of(e, n, 0, c, &m));
        if (!m) return level_range(e, n, NULL, NULL, out);
        level = typed_level(m->hier, want);
        /* Ytd on a hierarchy without types: its first level. */
        if (!level && want == MDX_LEVEL_YEARS && !typed_level(m->hier, 0))
            level = &m->hier->levels[m->hier->level_count ? 1 : 0];
        if (!level) return no_level_type(e, n, want);
        return periods_to_date(e, n, level, m, out);
    }
    case MDX_F_LEVEL:
        TRY(member_of(e, n, 0, c, &m));
        if (!m) return fail(e, n, "a null member has no level");
        clear(out);
        out->kind = V_LEVEL;
        out->level = &m->hier->levels[m->depth <= m->hier->level_count ? m->depth : m->hier->level_count];
        return DB_OK;
    case MDX_F_LEVELS:
        TRY(eval(e, a[0], c, &v));
        h = hierarchy_of(&v);
        if (!h || v.kind == V_LEVEL) return fail(e, n, "Levels needs a hierarchy");
        TRY(eval_value(e, a[1], c, &w));
        clear(out);
        out->kind = V_LEVEL;
        if (w.kind == V_STRING) {
            for (i = 0; i <= h->level_count; i++)
                if (mdx_same(h->levels[i].name, strlen(h->levels[i].name), w.s, w.n)) break;
            if (i > h->level_count) return fail_named(e, n, "unknown level", w.s, w.n);
        } else {
            double d;
            d = to_double(&w);
            if (d < 0 || d > (double)h->level_count) return fail(e, n, "no level has that number");
            i = (size_t)d;
        }
        out->level = &h->levels[i];
        return DB_OK;
    case MDX_F_HIERARCHY:
    case MDX_F_DIMENSION:
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_NULL) return fail(e, n, "a null member has no hierarchy");
        h = hierarchy_of(&v);
        if (!h) return fail(e, n, "a member, level or hierarchy is needed");
        clear(out);
        if (n->fn == MDX_F_HIERARCHY) {
            out->kind = V_HIER;
            out->hier = h;
        } else {
            out->kind = V_DIM;
            out->dim = h->dim;
        }
        return DB_OK;
    case MDX_F_NAME:
    case MDX_F_CAPTION:
    case MDX_F_UNIQUENAME:
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_TUPLE && v.set->arity == 1) {
            v.kind = V_MEMBER;
            v.m = v.set->m[0];
        }
        return member_text(e, &v, n->fn == MDX_F_UNIQUENAME, out);
    case MDX_F_ORDINAL:
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_LEVEL) set_int(out, (long)v.level->depth);
        else if (v.kind == V_MEMBER) set_int(out, (long)v.m->depth);
        else return fail(e, n, "Ordinal needs a level");
        return DB_OK;
    case MDX_F_VALUE:
        return eval_value(e, a[0], c, out);
    case MDX_F_MEMBERVALUE:
    case MDX_F_KEY:
        TRY(member_of(e, n, 0, c, &m));
        if (!m) return DB_OK;
        if (m->kind == MK_REAL) return from_value(e, n->fn == MDX_F_KEY ? &m->key : &m->caption, out);
        if (m->kind == MK_ALL) {
            if (n->fn == MDX_F_KEY) set_int(out, 0);
            else return set_text(e, out, m->name, m->name_length);
            return DB_OK;
        }
        return set_text(e, out, m->name, m->name_length);
    case MDX_F_PROPERTIES: {
        const char *name;
        size_t length;
        TRY(member_of(e, n, 0, c, &m));
        TRY(eval_text(e, a[1], c, &name, &length));
        if (!m) return DB_OK;
        if (mdx_same(name, length, "KEY", 3) || mdx_same(name, length, "MEMBER_KEY", 10)) {
            if (m->kind == MK_REAL) return from_value(e, &m->key, out);
            return set_text(e, out, m->name, m->name_length);
        }
        if (mdx_same(name, length, "NAME", 4) || mdx_same(name, length, "MEMBER_NAME", 11) ||
            mdx_same(name, length, "CAPTION", 7) || mdx_same(name, length, "MEMBER_CAPTION", 14)) {
            v.kind = V_MEMBER;
            v.m = m;
            return member_text(e, &v, 0, out);
        }
        if (mdx_same(name, length, "UNIQUE_NAME", 11) || mdx_same(name, length, "MEMBER_UNIQUE_NAME", 18)) {
            v.kind = V_MEMBER;
            v.m = m;
            return member_text(e, &v, 1, out);
        }
        if (mdx_same(name, length, "MEMBER_VALUE", 12)) {
            if (m->kind == MK_REAL) return from_value(e, &m->caption, out);
            return set_text(e, out, m->name, m->name_length);
        }
        if (mdx_same(name, length, "LEVEL_NUMBER", 12)) {
            set_int(out, (long)m->depth);
            return DB_OK;
        }
        if (mdx_same(name, length, "CHILDREN_CARDINALITY", 20)) {
            set_int(out, (long)m->child_count);
            return DB_OK;
        }
        return fail_named(e, n, "unknown member property", name, length);
    }
    case MDX_F_ITEM: {
        long k;
        TRY(eval(e, a[0], c, &v));
        TRY(eval_long(e, a[1], c, &k));
        if (v.kind == V_MEMBER) {
            set_member(out, k == 0 ? v.m : NULL, v.m->hier);
            return DB_OK;
        }
        if (v.kind == V_TUPLE) {
            set_member(out, k >= 0 && (size_t)k < v.set->arity ? v.set->m[k] : NULL, NULL);
            return DB_OK;
        }
        TRY(to_set(e, a[0], c, &v, &s));
        if (k < 0 || (size_t)k >= s->count) {
            set_member(out, NULL, NULL);
            return DB_OK;
        }
        t = new_set(e, s->arity, 1);
        if (!t) return memory(e);
        memcpy(t->m, TUPLE(s, k), s->arity * sizeof(*t->m));
        t->count = 1;
        clear(out);
        out->kind = V_TUPLE;
        out->set = t;
        return DB_OK;
    }
    case MDX_F_NAMED_CHILD:
        TRY(member_of(e, n, 0, c, &m));
        if (!m) return fail(e, n, "a null member has no children");
        p = find_calc(m->hier, m, &a[1]->segs[0]);
        if (!p && (m->kind == MK_REAL || m->kind == MK_ALL)) p = child_by(e, m, &a[1]->segs[0]);
        if (!p) return fail_named(e, a[1], "unknown member", a[1]->segs[0].name, a[1]->segs[0].length);
        set_member(out, p, m->hier);
        return DB_OK;
    case MDX_F_COUNT:
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_HIER || v.kind == V_DIM) {
            set_int(out, (long)hierarchy_of(&v)->level_count + (hierarchy_of(&v)->index ? 1 : 0));
            return DB_OK;
        }
        TRY(to_set(e, a[0], c, &v, &s));
        if (!absent(n, 1) && symbol(a[1], "excludeempty")) {
            long k;
            k = 0;
            for (i = 0; i < s->count; i++) {
                TRY(value_at(e, s, i, NULL, c, &w));
                if (w.kind != V_EMPTY) k++;
            }
            set_int(out, k);
            return DB_OK;
        }
        if (!absent(n, 1) && !symbol(a[1], "includeempty"))
            return fail(e, a[1], "expected EXCLUDEEMPTY or INCLUDEEMPTY");
        set_int(out, (long)s->count);
        return DB_OK;
    case MDX_F_CROSSJOIN:
    case MDX_F_NONEMPTYCROSSJOIN:
        TRY(eval_set(e, a[0], c, &s));
        for (i = 1; i < n->arg_count; i++) {
            TRY(eval_set(e, a[i], c, &t));
            if (i + 1 == n->arg_count) TRY(joined(e, s, t, n, &s));
            else TRY(crossjoin(e, s, t, n, &s));
        }
        if (n->fn == MDX_F_NONEMPTYCROSSJOIN) {
            t = new_set(e, s->arity, 0);
            if (!t) return memory(e);
            for (i = 0; i < s->count; i++) {
                TRY(value_at(e, s, i, NULL, c, &w));
                if (w.kind != V_EMPTY) TRY(push(e, t, TUPLE(s, i), s->arity, n));
            }
            s = t;
        }
        return set_value(out, s);
    case MDX_F_UNION: {
        int all;
        all = trailing_all(n, &count);
        TRY(eval_set(e, a[0], c, &s));
        if (count == 1) return set_value(out, s);
        for (i = 1; i < count; i++) {
            TRY(eval_set(e, a[i], c, &t));
            TRY(combine(e, s, t, MDX_F_UNION, all, n, &s));
        }
        return set_value(out, s);
    }
    case MDX_F_EXCEPT:
    case MDX_F_INTERSECT: {
        int all;
        all = trailing_all(n, &count);
        TRY(eval_set(e, a[0], c, &s));
        TRY(eval_set(e, a[1], c, &t));
        TRY(combine(e, s, t, n->fn, all, n, &s));
        return set_value(out, s);
    }
    case MDX_F_DISTINCT:
        TRY(eval_set(e, a[0], c, &s));
        TRY(combine(e, s, NULL, MDX_F_UNION, 0, n, &s));
        return set_value(out, s);
    case MDX_F_HIERARCHIZE:
        TRY(eval_set(e, a[0], c, &s));
        if (!absent(n, 1) && !symbol(a[1], "post")) return fail(e, a[1], "expected POST");
        TRY(hierarchize(e, s, !absent(n, 1), &s));
        return set_value(out, s);
    case MDX_F_ORDER: {
        int descending, breaking;
        TRY(eval_set(e, a[0], c, &s));
        descending = breaking = 0;
        if (!absent(n, 2)) {
            if (symbol(a[2], "desc")) descending = 1;
            else if (symbol(a[2], "basc")) breaking = 1;
            else if (symbol(a[2], "bdesc")) descending = breaking = 1;
            else if (!symbol(a[2], "asc")) return fail(e, a[2], "expected ASC, DESC, BASC or BDESC");
        }
        TRY(order_set(e, n, s, a[1], c, descending, breaking, &s));
        return set_value(out, s);
    }
    case MDX_F_TOPCOUNT: case MDX_F_BOTTOMCOUNT: case MDX_F_TOPSUM: case MDX_F_BOTTOMSUM:
    case MDX_F_TOPPERCENT: case MDX_F_BOTTOMPERCENT:
        TRY(top(e, n, c, n->fn, &s));
        return set_value(out, s);
    case MDX_F_FILTER:
        TRY(eval_set(e, a[0], c, &s));
        t = new_set(e, s->arity, 0);
        if (!t) return memory(e);
        for (i = 0; i < s->count; i++) {
            TRY(value_at(e, s, i, a[1], c, &w));
            if (truth(&w)) TRY(push(e, t, TUPLE(s, i), s->arity, n));
        }
        return set_value(out, t);
    case MDX_F_HEAD:
    case MDX_F_TAIL:
    case MDX_F_SUBSET: {
        long start, k;
        size_t *at, *tmp;
        TRY(eval_set(e, a[0], c, &s));
        start = 0;
        k = 1;
        if (n->fn == MDX_F_SUBSET) {
            TRY(eval_long(e, a[1], c, &start));
            k = (long)s->count;
            if (!absent(n, 2)) TRY(eval_long(e, a[2], c, &k));
        } else if (!absent(n, 1)) TRY(eval_long(e, a[1], c, &k));
        if (start < 0) start = 0;
        if (k < 0) k = 0;
        if ((size_t)start > s->count) start = (long)s->count;
        if ((size_t)k > s->count - (size_t)start) k = (long)(s->count - (size_t)start);
        if (n->fn == MDX_F_TAIL) start = (long)(s->count - (size_t)k);
        at = positions(e, s->count, &tmp);
        if (!at) return memory(e);
        t = reorder(e, s, at + start, (size_t)k);
        if (!t) return memory(e);
        return set_value(out, t);
    }
    case MDX_F_NONEMPTY: {
        mx_set_t *with;
        TRY(eval_set(e, a[0], c, &s));
        with = NULL;
        if (!absent(n, 1)) TRY(eval_set(e, a[1], c, &with));
        t = new_set(e, s->arity, 0);
        if (!t) return memory(e);
        for (i = 0; i < s->count; i++) {
            int found;
            found = 0;
            if (!with) {
                TRY(value_at(e, s, i, NULL, c, &w));
                found = w.kind != V_EMPTY;
            } else
                for (j = 0; j < with->count && !found; j++) {
                    mx_ctx_t at;
                    at = *c;
                    apply(&at, TUPLE(with, j), with->arity);
                    TRY(value_at(e, s, i, NULL, &at, &w));
                    found = w.kind != V_EMPTY;
                }
            if (found) TRY(push(e, t, TUPLE(s, i), s->arity, n));
        }
        return set_value(out, t);
    }
    case MDX_F_GENERATE: {
        int all, text;
        db_sql_text_t b;
        const char *delimiter;
        size_t delimiter_length;
        all = !absent(n, 2) && symbol(a[2], "all");
        TRY(eval_set(e, a[0], c, &s));
        t = new_set(e, 0, 0);
        if (!t) return memory(e);
        text = 0;
        memset(&b, 0, sizeof(b));
        b.db = e->db;
        delimiter = "";
        delimiter_length = 0;
        for (i = 0; i < s->count; i++) {
            mx_ctx_t at;
            at = *c;
            apply(&at, TUPLE(s, i), s->arity);
            if (e->iter_count == MAX_DEPTH) return fail(e, n, "sets iterate within one another too deeply");
            e->iters[e->iter_count].set = s;
            e->iters[e->iter_count].index = i;
            e->iter_count++;
            status = eval(e, a[1], &at, &v);
            if (status == DB_OK && (v.kind == V_STRING || is_number(&v) || v.kind == V_EMPTY)) {
                const char *piece;
                size_t length;
                if (!text && i == 0 && !absent(n, 2) && !all) {
                    status = eval_text(e, a[2], c, &delimiter, &delimiter_length);
                }
                text = 1;
                if (status == DB_OK) status = to_text(e, &v, &piece, &length);
                if (status == DB_OK) {
                    if (i) db_sql_add(&b, delimiter, delimiter_length);
                    db_sql_add(&b, piece, length);
                }
            } else if (status == DB_OK) {
                mx_set_t *one;
                status = to_set(e, a[1], &at, &v, &one);
                if (status == DB_OK) status = combine(e, t, one, MDX_F_UNION, 1, n, &t);
            }
            e->iter_count--;
            if (status != DB_OK) {
                db_free(e->db, b.data);
                return status;
            }
        }
        if (text) {
            if (b.failed) {
                db_free(e->db, b.data);
                return db_alloc_error(e->db);
            }
            status = set_text(e, out, b.data ? b.data : "", b.size);
            db_free(e->db, b.data);
            return status;
        }
        db_free(e->db, b.data);
        if (!all) TRY(combine(e, t, NULL, MDX_F_UNION, 0, n, &t));
        return set_value(out, t);
    }
    case MDX_F_EXTRACT: {
        size_t where[MDX_MAX_HIERARCHIES], k;
        mx_member_t *tuple[MDX_MAX_HIERARCHIES];
        TRY(eval_set(e, a[0], c, &s));
        k = n->arg_count - 1;
        for (j = 0; j < k; j++) {
            TRY(eval(e, a[j + 1], c, &v));
            h = hierarchy_of(&v);
            if (!h || v.kind == V_MEMBER || v.kind == V_LEVEL) return fail(e, a[j + 1], "Extract needs hierarchies");
            for (i = 0; s->count && i < s->arity && s->m[i]->hier != h; i++) {}
            if (s->count && i == s->arity) return fail(e, a[j + 1], "the set has no such hierarchy");
            where[j] = i;
        }
        t = new_set(e, k, 0);
        if (!t) return memory(e);
        for (i = 0; i < s->count; i++) {
            for (j = 0; j < k; j++) tuple[j] = TUPLE(s, i)[where[j]];
            TRY(push(e, t, tuple, k, n));
        }
        TRY(combine(e, t, NULL, MDX_F_UNION, 0, n, &t));
        return set_value(out, t);
    }
    case MDX_F_DRILLDOWNLEVEL: case MDX_F_DRILLDOWNMEMBER: case MDX_F_DRILLDOWNLEVELTOP:
    case MDX_F_DRILLDOWNLEVELBOTTOM: case MDX_F_DRILLDOWNMEMBERTOP: case MDX_F_DRILLDOWNMEMBERBOTTOM:
    case MDX_F_DRILLUPLEVEL: case MDX_F_DRILLUPMEMBER: case MDX_F_TOGGLEDRILLSTATE:
        return drill_set(e, n, c, out);
    case MDX_F_EXISTS:
        return exists(e, n, c, out);
    case MDX_F_UNORDER:
        TRY(eval_set(e, a[0], c, &s));
        return set_value(out, s);
    case MDX_F_LINKMEMBER:
        return link_member(e, n, c, out);
    case MDX_F_LEAVES:
        return leaves(e, n, c, out);
    case MDX_F_ROOT:
        return root(e, n, c, out);
    case MDX_F_ADDCALCULATEDMEMBERS:
    case MDX_F_STRIPCALCULATEDMEMBERS:
        TRY(eval_set(e, a[0], c, &s));
        t = new_set(e, s->arity, 0);
        if (!t) return memory(e);
        for (i = 0; i < s->count; i++) {
            int calculated;
            calculated = 0;
            for (j = 0; j < s->arity; j++)
                if (TUPLE(s, i)[j]->kind == MK_CALC) calculated = 1;
            if (!calculated || n->fn == MDX_F_ADDCALCULATEDMEMBERS) TRY(push(e, t, TUPLE(s, i), s->arity, n));
        }
        if (n->fn == MDX_F_ADDCALCULATEDMEMBERS && s->count && s->arity == 1) {
            h = s->m[0]->hier;
            for (i = 0; i < h->calc_count; i++) {
                int level;
                level = 0;
                for (j = 0; j < s->count && !level; j++) level = s->m[j]->depth == h->calcs[i]->depth;
                if (level) TRY(push(e, t, &h->calcs[i], 1, n));
            }
            TRY(combine(e, t, NULL, MDX_F_UNION, 0, n, &t));
        }
        return set_value(out, t);
    case MDX_F_STRTOSET:
    case MDX_F_STRTOMEMBER:
    case MDX_F_STRTOTUPLE:
    case MDX_F_STRTOVALUE: {
        const mdx_node_t *tree;
        tree = NULL;
        TRY(parse_text(e, n, c, &tree));
        if (n->fn == MDX_F_STRTOSET) {
            TRY(eval_set(e, tree, c, &s));
            return set_value(out, s);
        }
        if (n->fn == MDX_F_STRTOMEMBER) {
            TRY(eval_member(e, tree, c, &m));
            set_member(out, m, NULL);
            return DB_OK;
        }
        if (n->fn == MDX_F_STRTOVALUE) return eval_value(e, tree, c, out);
        TRY(eval(e, tree, c, out));
        if (out->kind == V_MEMBER) {
            t = new_set(e, 1, 1);
            if (!t) return memory(e);
            t->m[0] = out->m;
            t->count = 1;
            out->kind = V_TUPLE;
            out->set = t;
        }
        if (out->kind != V_TUPLE) return fail(e, n, "the text is not a tuple");
        return DB_OK;
    }
    case MDX_F_SETTOSTR:
        TRY(eval_set(e, a[0], c, &s));
        return set_text_of(e, s, (size_t)-1, out);
    case MDX_F_TUPLETOSTR:
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_NULL) return set_text(e, out, "", 0);
        TRY(to_set(e, a[0], c, &v, &s));
        return set_text_of(e, s, 0, out);
    case MDX_F_SUM: case MDX_F_AVG: case MDX_F_MIN: case MDX_F_MAX: case MDX_F_MEDIAN:
    case MDX_F_VAR: case MDX_F_VARP: case MDX_F_STDEV: case MDX_F_STDEVP:
        return statistic(e, n, c, n->fn, out);
    case MDX_F_CORRELATION: case MDX_F_COVARIANCE: case MDX_F_COVARIANCEN: case MDX_F_LINREGINTERCEPT:
    case MDX_F_LINREGSLOPE: case MDX_F_LINREGR2: case MDX_F_LINREGVARIANCE: case MDX_F_LINREGPOINT:
        return regression(e, n, c, n->fn, out);
    case MDX_F_DISTINCTCOUNT:
        return distinct_count(e, n, c, out);
    case MDX_F_VALIDMEASURE:
        return eval_value(e, a[0], c, out);
    case MDX_F_USERNAME: {
        const char *user;
        user = db_current_user(e->db);
        if (!user) user = "";
        return set_text(e, out, user, strlen(user));
    }
    case MDX_F_ERROR: {
        const char *text;
        size_t length;
        char message[256];
        text = "Error";
        length = 5;
        if (!absent(n, 0)) TRY(eval_text(e, a[0], c, &text, &length));
        if (length > sizeof(message) - 1) length = sizeof(message) - 1;
        memcpy(message, text, length);
        message[length] = '\0';
        return db_fail_state(e->db, "P0001", DB_CONSTRAINT, n->at, message);
    }
    case MDX_F_AGGREGATE:
        return aggregate(e, n, c, out);
    case MDX_F_RANK: {
        mx_set_t *one;
        size_t at;
        TRY(eval(e, a[0], c, &v));
        if (v.kind == V_NULL) {
            set_int(out, 0);
            return DB_OK;
        }
        TRY(to_set(e, a[0], c, &v, &one));
        TRY(eval_set(e, a[1], c, &s));
        if (one->count != 1) return fail(e, n, "Rank needs a tuple");
        for (at = 0; at < s->count; at++)
            if (s->arity == one->arity && !memcmp(TUPLE(s, at), one->m, s->arity * sizeof(*s->m))) break;
        if (at == s->count) {
            set_int(out, 0);
            return DB_OK;
        }
        if (absent(n, 2)) {
            set_int(out, (long)at + 1);
            return DB_OK;
        }
        {
            mx_val_t *values;
            long rank;
            TRY(values_of(e, s, a[2], c, &values));
            rank = 1;
            for (i = 0; i < s->count; i++)
                if (compare_values(e, &values[i], &values[at]) > 0) rank++;
            set_int(out, rank);
        }
        return DB_OK;
    }
    case MDX_F_IIF: {
        int b;
        TRY(eval_bool(e, a[0], c, &b));
        return eval(e, a[b ? 1 : 2], c, out);
    }
    case MDX_F_ISEMPTY:
        TRY(eval_value(e, a[0], c, &v));
        set_bool(out, v.kind == V_EMPTY);
        return DB_OK;
    case MDX_F_COALESCEEMPTY:
        for (i = 0; i < n->arg_count; i++) {
            TRY(eval_value(e, a[i], c, out));
            if (out->kind != V_EMPTY) return DB_OK;
        }
        return DB_OK;
    case MDX_F_ISLEAF:
        TRY(member_of(e, n, 0, c, &m));
        set_bool(out, m && is_leaf(m));
        return DB_OK;
    case MDX_F_ISANCESTOR:
        TRY(member_of(e, n, 0, c, &m));
        TRY(member_of(e, n, 1, c, &p));
        set_bool(out, m && p && is_ancestor(m, p));
        return DB_OK;
    case MDX_F_ISSIBLING:
        TRY(member_of(e, n, 0, c, &m));
        TRY(member_of(e, n, 1, c, &p));
        set_bool(out, m && p && m->hier == p->hier && parent_of(m) == parent_of(p) &&
                          (parent_of(m) || m == p || (m->kind == MK_MEASURE && p->kind == MK_MEASURE)));
        return DB_OK;
    case MDX_F_ISGENERATION: {
        long k;
        TRY(member_of(e, n, 0, c, &m));
        TRY(eval_long(e, a[1], c, &k));
        set_bool(out, m && (m->kind == MK_REAL || m->kind == MK_ALL) && (long)(m->hier->level_count - m->depth) == k);
        return DB_OK;
    }
    case MDX_F_ABS: case MDX_F_INT: case MDX_F_SQRT: case MDX_F_EXP: case MDX_F_LN: case MDX_F_CDBL:
    case MDX_F_CINT: case MDX_F_ROUND: case MDX_F_POWER: {
        double x, y;
        int empty;
        TRY(eval_number(e, a[0], c, &x, &empty));
        if (empty && n->fn != MDX_F_CDBL && n->fn != MDX_F_CINT) return DB_OK;
        switch (n->fn) {
        case MDX_F_ABS:
            TRY(eval_value(e, a[0], c, &v));
            if (v.kind == V_INT && v.i != LONG_MIN) set_int(out, v.i < 0 ? -v.i : v.i);
            else if (v.kind == V_DECIMAL && to_double(&v) < 0) return negate(e, &v, out);
            else if (v.kind == V_DECIMAL) *out = v;
            else set_double(out, fabs(x));
            return DB_OK;
        case MDX_F_INT: set_double(out, floor(x)); break;
        case MDX_F_SQRT:
            if (x < 0) return fail(e, n, "the square root of a negative number");
            set_double(out, sqrt(x));
            break;
        case MDX_F_EXP: set_double(out, exp(x)); break;
        case MDX_F_LN:
            if (x <= 0) return fail(e, n, "the logarithm of a number not above zero");
            set_double(out, log(x));
            break;
        case MDX_F_CDBL: set_double(out, x); break;
        case MDX_F_CINT:
            vba_round_half_even(x, &y);
            if (y > 2147483647.0 || y < -2147483648.0) return fail(e, n, "CInt overflow");
            set_int(out, (long)y);
            break;
        case MDX_F_ROUND: {
            long digits;
            double scale;
            digits = 0;
            if (!absent(n, 1)) TRY(eval_long(e, a[1], c, &digits));
            if (digits < 0 || digits > 15) return fail(e, n, "Round takes 0 to 15 digits");
            scale = pow(10.0, (double)digits);
            vba_round_half_even(x * scale, &y);
            set_double(out, y / scale);
            break;
        }
        case MDX_F_POWER:
            TRY(eval_number(e, a[1], c, &y, NULL));
            set_double(out, pow(x, y));
            break;
        default: break;
        }
        return DB_OK;
    }
    case MDX_F_LEN: case MDX_F_UCASE: case MDX_F_LCASE: case MDX_F_TRIM: case MDX_F_CSTR:
    case MDX_F_LEFT: case MDX_F_RIGHT: case MDX_F_MID: {
        const char *x;
        size_t xn;
        long k, start;
        char *copy;
        TRY(eval_text(e, a[0], c, &x, &xn));
        switch (n->fn) {
        case MDX_F_LEN: set_int(out, (long)xn); return DB_OK;
        case MDX_F_CSTR: return set_text(e, out, x, xn);
        case MDX_F_TRIM:
            while (xn && (*x == ' ' || *x == '\t')) x++, xn--;
            while (xn && (x[xn - 1] == ' ' || x[xn - 1] == '\t')) xn--;
            return set_text(e, out, x, xn);
        case MDX_F_UCASE:
        case MDX_F_LCASE:
            TRY(set_text(e, out, x, xn));
            copy = (char *)out->s;
            for (i = 0; i < xn; i++) {
                if (n->fn == MDX_F_UCASE && copy[i] >= 'a' && copy[i] <= 'z') copy[i] = (char)(copy[i] - 32);
                if (n->fn == MDX_F_LCASE && copy[i] >= 'A' && copy[i] <= 'Z') copy[i] = (char)(copy[i] + 32);
            }
            return DB_OK;
        case MDX_F_LEFT:
        case MDX_F_RIGHT:
            TRY(eval_long(e, a[1], c, &k));
            if (k < 0) return fail(e, n, "a negative length");
            if ((size_t)k > xn) k = (long)xn;
            return set_text(e, out, n->fn == MDX_F_LEFT ? x : x + xn - (size_t)k, (size_t)k);
        default:
            TRY(eval_long(e, a[1], c, &start));
            if (start < 1) return fail(e, n, "Mid's start counts from 1");
            k = (long)xn;
            if (!absent(n, 2)) TRY(eval_long(e, a[2], c, &k));
            if (k < 0) return fail(e, n, "a negative length");
            if ((size_t)start > xn) return set_text(e, out, "", 0);
            if ((size_t)k > xn - (size_t)(start - 1)) k = (long)(xn - (size_t)(start - 1));
            return set_text(e, out, x + start - 1, (size_t)k);
        }
    }
    case MDX_F_INSTR: {
        const char *x, *y;
        size_t xn, yn, k;
        long start;
        start = 1;
        if (n->arg_count == 3) {
            TRY(eval_long(e, a[0], c, &start));
            TRY(eval_text(e, a[1], c, &x, &xn));
            TRY(eval_text(e, a[2], c, &y, &yn));
        } else {
            TRY(eval_text(e, a[0], c, &x, &xn));
            TRY(eval_text(e, a[1], c, &y, &yn));
        }
        if (start < 1) return fail(e, n, "InStr's start counts from 1");
        for (k = (size_t)start - 1; k + yn <= xn; k++)
            if (!memcmp(x + k, y, yn)) {
                set_int(out, (long)k + 1);
                return DB_OK;
            }
        set_int(out, 0);
        return DB_OK;
    }
    case MDX_F_CURRENT:
    case MDX_F_CURRENTORDINAL:
        TRY(eval_set(e, a[0], c, &s));
        for (i = e->iter_count; i-- > 0;)
            if (e->iters[i].set == s) {
                if (n->fn == MDX_F_CURRENTORDINAL) {
                    set_int(out, (long)e->iters[i].index);
                    return DB_OK;
                }
                t = new_set(e, s->arity, 1);
                if (!t) return memory(e);
                memcpy(t->m, TUPLE(s, e->iters[i].index), s->arity * sizeof(*t->m));
                t->count = 1;
                out->kind = V_TUPLE;
                out->set = t;
                return DB_OK;
            }
        return fail(e, n, "Current needs a named set that is being iterated");
    case MDX_F_DATAMEMBER:
        TRY(member_of(e, n, 0, c, &m));
        set_member(out, m, NULL);
        return DB_OK;
    default:
        return fail(e, n, "the function is not supported");
    }
}

static db_status_t eval(mx_engine_t *e, const mdx_node_t *n, const mx_ctx_t *c, mx_val_t *out)
{
    db_status_t status;
    size_t i;
    clear(out);
    switch (n->kind) {
    case MN_NUMBER:
        if (n->integral) set_int(out, n->integer);
        else set_double(out, n->number);
        return DB_OK;
    case MN_STRING:
        out->kind = V_STRING;
        out->s = n->text;
        out->n = n->length;
        return DB_OK;
    case MN_NULL:
        out->kind = V_NULL;
        return DB_OK;
    case MN_BOOL:
        set_bool(out, n->boolean);
        return DB_OK;
    case MN_MISSING:
        return DB_OK;
    case MN_ID:
        return resolve(e, n, out);
    case MN_SET: {
        mx_set_t *s;
        s = new_set(e, 0, 0);
        if (!s) return memory(e);
        for (i = 0; i < n->arg_count; i++) {
            mx_val_t v;
            mx_set_t *part;
            size_t k;
            TRY(eval(e, n->args[i], c, &v));
            if (v.kind == V_NULL) continue;
            if (v.kind != V_SET && v.kind != V_TUPLE && v.kind != V_MEMBER && v.kind != V_HIER && v.kind != V_DIM)
                return fail(e, n->args[i], "a set holds members, tuples or sets");
            TRY(to_set(e, n->args[i], c, &v, &part));
            for (k = 0; k < part->count; k++) TRY(push(e, s, TUPLE(part, k), part->arity, n->args[i]));
        }
        return set_value(out, s);
    }
    case MN_TUPLE: {
        mx_set_t *s;
        s = new_set(e, n->arg_count, 1);
        if (!s) return memory(e);
        if (n->arg_count > MDX_MAX_HIERARCHIES) return fail(e, n, "a tuple has too many members");
        for (i = 0; i < n->arg_count; i++) {
            mx_member_t *m;
            size_t k;
            TRY(eval_member(e, n->args[i], c, &m));
            if (!m) {
                out->kind = V_NULL;
                return DB_OK;
            }
            for (k = 0; k < i; k++)
                if (s->m[k]->hier == m->hier) return fail(e, n, "a tuple names a hierarchy twice");
            s->m[i] = m;
        }
        s->count = 1;
        out->kind = V_TUPLE;
        out->set = s;
        return DB_OK;
    }
    case MN_UNARY:
        if (n->op == MDX_OP_NOT) {
            int b;
            TRY(eval_bool(e, n->args[0], c, &b));
            set_bool(out, !b);
            return DB_OK;
        } else {
            mx_val_t v;
            TRY(eval_value(e, n->args[0], c, &v));
            return negate(e, &v, out);
        }
    case MN_BINARY:
        return binary(e, n, c, out);
    case MN_CASE: {
        mx_val_t operand, w;
        size_t at, pairs;
        at = 0;
        if (n->case_operand) TRY(eval_value(e, n->args[at++], c, &operand));
        pairs = (n->arg_count - at - (size_t)n->case_else) / 2;
        for (i = 0; i < pairs; i++, at += 2) {
            int hit;
            if (n->case_operand) {
                TRY(eval_value(e, n->args[at], c, &w));
                hit = compare_values(e, &operand, &w) == 0;
            } else TRY(eval_bool(e, n->args[at], c, &hit));
            if (hit) return eval(e, n->args[at + 1], c, out);
        }
        if (n->case_else) return eval(e, n->args[n->arg_count - 1], c, out);
        return DB_OK;
    }
    case MN_CALL:
        if (++e->depth > MAX_DEPTH * 4) {
            e->depth--;
            return fail(e, n, "expressions nest too deeply");
        }
        status = call(e, n, c, out);
        e->depth--;
        return status;
    default:
        return fail(e, n, "unknown expression");
    }
}

/* A WITH SET, once a pass, in the slicer's context. */
static db_status_t named_set(mx_engine_t *e, const mdx_node_t *n, size_t index, mx_val_t *out)
{
    db_status_t status;
    mx_set_t *s;
    if (e->with_state[index] == 2) return set_value(out, e->with_sets[index]);
    if (e->with_state[index] == 1) return fail(e, n, "a named set refers to itself");
    e->with_state[index] = 1;
    status = eval_set(e, e->q->withs[index].formula, &e->base, &s);
    e->with_state[index] = status == DB_OK ? 2 : 0;
    if (status != DB_OK) return status;
    e->with_sets[index] = s;
    return set_value(out, s);
}

/* ---- Passes ---------------------------------------------------------------------- */

typedef struct pass_result {
    mx_set_t *axes[MDX_MAX_AXES];
    size_t *kept[MDX_MAX_AXES];    /* Positions of the tuples NON EMPTY keeps. */
    size_t kept_count[MDX_MAX_AXES];
    mx_val_t *grid;                /* rows by columns of the full axes. */
    size_t rows, cols;
} pass_result_t;

/* WHERE: its tuple sets the base context; a set of several tuples is
 * their aggregate. */
static db_status_t slice(mx_engine_t *e, int *used)
{
    mx_val_t v;
    mx_set_t *s;
    size_t h, j;
    db_status_t status;
    for (h = 0; h < e->hier_count; h++) e->base.m[h] = default_member(e, &e->hiers[h]);
    e->base_empty = 0;
    if (!e->q->slicer) return DB_OK;
    TRY(eval(e, e->q->slicer, &e->base, &v));
    if (v.kind == V_NULL) {
        e->base_empty = 1;
        return DB_OK;
    }
    TRY(to_set(e, e->q->slicer, &e->base, &v, &s));
    if (!s->count) {
        e->base_empty = 1;
        return DB_OK;
    }
    for (j = 0; j < s->arity; j++) used[s->m[j]->hier->index] = 1;
    if (s->count == 1) {
        apply(&e->base, s->m, s->arity);
        return DB_OK;
    }
    {
        mx_member_t *agg;
        for (j = 0; j < s->count * s->arity; j++)
            if (s->m[j]->kind != MK_REAL && s->m[j]->kind != MK_ALL)
                return fail(e, e->q->slicer, "a WHERE set of several tuples holds only the cube's own members");
        TRY(aggregate_member(e, s, &agg));
        for (j = 0; j < s->arity; j++) e->base.m[s->m[j]->hier->index] = agg;
    }
    return DB_OK;
}

static db_status_t run_pass(mx_engine_t *e, pass_result_t *r)
{
    int used[MDX_MAX_HIERARCHIES];
    size_t k, n, row, col, i, j, at;
    size_t sizes[MDX_MAX_AXES], idx[MDX_MAX_AXES];
    unsigned char *keep[MDX_MAX_AXES];
    db_status_t status;
    memset(used, 0, sizeof(used));
    memset(r, 0, sizeof(*r));
    TRY(slice(e, used));
    n = e->q->axis_count;
    for (k = 0; k < n; k++) {
        mx_set_t *s;
        e->prune = NULL;
        if (k + 1 == n && e->q->axes[k].non_empty && !e->base_empty) {
            /* The last axis's crossjoin, under NON EMPTY: its tuples
             * without facts are empty in every cell when no calculated
             * member could fill them. */
            size_t a, t;
            int calculated;
            calculated = 0;
            for (i = 0; i < e->hier_count; i++)
                if (e->base.m[i]->kind == MK_CALC) calculated = 1;
            for (a = 0; a < k && !calculated; a++)
                for (t = 0; t < r->axes[a]->count * r->axes[a]->arity; t++)
                    if (r->axes[a]->m[t]->kind == MK_CALC) calculated = 1;
            if (!calculated) e->prune = e->q->axes[k].set;
        }
        status = eval_set(e, e->q->axes[k].set, &e->base, &s);
        e->prune = NULL;
        if (status != DB_OK) return status;
        r->axes[k] = s;
        sizes[k] = s->count;
        if (e->q->drillthrough && s->count > 1)
            return fail(e, e->q->axes[k].set, "DRILLTHROUGH reads one cell: an axis holds several tuples");
        for (j = 0; s->count && j < s->arity; j++) {
            mx_hier_t *h;
            h = s->m[j]->hier;
            if (s->m[j]->kind == MK_AGG) return fail(e, e->q->axes[k].set, "an axis cannot hold an aggregate");
            if (used[h->index]) {
                char message[MDX_MAX_NAME * 2 + 64];
                sprintf(message, "the hierarchy [%.60s].[%.60s] is used twice by the axes and WHERE", h->dim->name,
                        h->name);
                return db_fail_state(e->db, "42P10", DB_SYNTAX, e->q->axes[k].at, message);
            }
            used[h->index] = 1;
        }
    }
    if (e->q->drillthrough) return DB_OK;  /* Its rows, not its cell's value. */
    r->cols = n ? sizes[0] : 1;
    r->rows = 1;
    for (k = 1; k < n; k++) {
        if (sizes[k] && r->rows > MAX_CELLS / sizes[k])
            return db_fail_state(e->db, "54000", DB_LIMIT, 0, "an MDX result has too many cells");
        r->rows *= sizes[k];
    }
    if (r->cols && r->rows > MAX_CELLS / r->cols)
        return db_fail_state(e->db, "54000", DB_LIMIT, 0, "an MDX result has too many cells");
    r->grid = (mx_val_t *)mdx_alloc(&e->pass, (r->rows * r->cols + 1) * sizeof(*r->grid));
    if (!r->grid) return memory(e);
    for (k = 0; k < n; k++) {
        keep[k] = (unsigned char *)mdx_alloc(&e->pass, sizes[k] + 1);
        if (!keep[k]) return memory(e);
    }
    at = 0;
    for (row = 0; row < r->rows; row++) {
        mx_ctx_t base;
        size_t rest;
        base = e->base;
        rest = row;
        for (k = 1; k < n; k++) {
            idx[k] = rest % sizes[k];
            rest /= sizes[k];
            apply(&base, TUPLE(r->axes[k], idx[k]), r->axes[k]->arity);
        }
        for (col = 0; col < r->cols; col++, at++) {
            mx_ctx_t c;
            mx_val_t *v;
            c = base;
            if (n) apply(&c, TUPLE(r->axes[0], col), r->axes[0]->arity);
            v = &r->grid[at];
            TRY(cell_value(e, &c, v));
            if (v->kind == V_SET || v->kind == V_TUPLE || v->kind == V_MEMBER || v->kind == V_LEVEL ||
                v->kind == V_HIER || v->kind == V_DIM || v->kind == V_SYMBOL)
                return fail(e, NULL, "a cell's value is not a number or a string");
            if (v->kind == V_NULL) clear(v);
            if (v->kind != V_EMPTY) {
                if (n) keep[0][col] = 1;
                for (k = 1; k < n; k++) keep[k][idx[k]] = 1;
            }
            if (!(at & 1023) && DB_INTERRUPTED(e->db)) return DB_CANCELLED;
        }
    }
    for (k = 0; k < n; k++) {
        r->kept[k] = (size_t *)mdx_alloc(&e->pass, (sizes[k] + 1) * sizeof(size_t));
        if (!r->kept[k]) return memory(e);
        for (i = 0; i < sizes[k]; i++)
            if (!e->q->axes[k].non_empty || keep[k][i]) r->kept[k][r->kept_count[k]++] = i;
    }
    return DB_OK;
}

/* ---- The rows ------------------------------------------------------------------- */

typedef struct header {
    size_t axis, position;         /* The axis and its tuples' member. */
    mx_hier_t *hier;
    size_t level;                  /* 1.. for levels; 0 for Measures. */
    char *name;
} header_t;

static db_status_t column_name(mx_engine_t *e, const mx_set_t *s, size_t i, int unique, char **out)
{
    db_sql_text_t b;
    size_t j;
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    if (unique && s->arity > 1) db_sql_put(&b, "(");
    for (j = 0; j < s->arity; j++) {
        const mx_member_t *m;
        m = TUPLE(s, i)[j];
        if (j) db_sql_put(&b, unique ? ", " : " / ");
        if (unique) put_unique_name(&b, m);
        else db_sql_add(&b, m->name, m->name_length);
    }
    if (unique && s->arity > 1) db_sql_put(&b, ")");
    db_sql_add(&b, "", 0);
    if (b.failed) {
        db_free(e->db, b.data);
        return db_alloc_error(e->db);
    }
    *out = b.data;
    return DB_OK;
}

static db_status_t header_name(mx_engine_t *e, const header_t *hd, char **out)
{
    db_sql_text_t b;
    const mx_hier_t *h;
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    h = hd->hier;
    if (!h->index) db_sql_put(&b, "measures");
    else {
        db_sql_put(&b, h->dim->name);
        if (h->def_index || !mdx_same(h->name, strlen(h->name), h->dim->name, strlen(h->dim->name))) {
            db_sql_put(&b, ".");
            db_sql_put(&b, h->name);
        }
        db_sql_put(&b, ".");
        db_sql_put(&b, hd->level <= h->level_count ? h->levels[hd->level].name : "member");
    }
    db_sql_add(&b, "", 0);
    if (b.failed) {
        db_free(e->db, b.data);
        return db_alloc_error(e->db);
    }
    *out = b.data;
    return DB_OK;
}

/* A header cell: the member's ancestor at the column's level. */
static void header_value(const header_t *hd, mx_member_t *m, db_value_t *out, int *text_name)
{
    db_value_clear(out);
    *text_name = 0;
    if (!hd->hier->index) {
        *text_name = 1;
        return;
    }
    if (m->kind == MK_ALL || m->depth < hd->level) return;
    while (m && m->depth > hd->level) m = parent_of(m);
    if (!m || m->depth != hd->level) return;
    if (m->kind == MK_REAL) *out = m->caption;
    else *text_name = 1;
}

static int type_of(const mx_val_t *v)
{
    switch (v->kind) {
    case V_INT: return DB_BIGINT;
    case V_DOUBLE: return DB_DOUBLE;
    case V_DECIMAL: return DB_DECIMAL;
    case V_STRING: return DB_TEXT;
    case V_BOOL: return DB_BOOLEAN;
    default: return DB_NULL;
    }
}

static int unify(int a, int b)
{
    if (a == DB_NULL) return b;
    if (b == DB_NULL || a == b) return a;
    if (a == DB_TEXT || b == DB_TEXT) return DB_TEXT;
    if (a == DB_DOUBLE || b == DB_DOUBLE) return DB_DOUBLE;
    if (a == DB_DECIMAL || b == DB_DECIMAL) return DB_DECIMAL;
    return DB_BIGINT;
}

static db_status_t own_text(mx_engine_t *e, const char *text, size_t length, db_value_t *out)
{
    char *copy;
    db_value_clear(out);
    copy = db_copy(e->db, text, length);
    if (!copy) return db_alloc_error(e->db);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = length;
    return DB_OK;
}

static db_status_t cell_out(mx_engine_t *e, const mx_val_t *v, int type, db_value_t *out)
{
    db_value_clear(out);
    if (v->kind == V_EMPTY || v->kind == V_NULL) return DB_OK;
    if (type == DB_TEXT) {
        const char *text;
        size_t length;
        db_status_t status;
        status = to_text(e, v, &text, &length);
        if (status != DB_OK) return status;
        return own_text(e, text, length, out);
    }
    if (type == DB_BOOLEAN) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = v->i != 0;
        return DB_OK;
    }
    if (type == DB_DOUBLE) {
        out->type = DB_DOUBLE;
        out->u.real = to_double(v);
        return DB_OK;
    }
    if (v->kind == V_DECIMAL) *out = v->dec;
    else {
        out->type = DB_INTEGER;
        out->u.basic.integer = v->kind == V_BOOL ? v->i != 0 : v->i;
    }
    db_widen(out, type);
    return DB_OK;
}

static db_status_t header_out(mx_engine_t *e, const header_t *hd, mx_member_t *m, int type, db_value_t *out)
{
    db_value_t v;
    int text_name;
    header_value(hd, m, &v, &text_name);
    if (text_name) {
        mx_member_t *at;
        at = m;
        while (at && at->depth > hd->level && hd->hier->index) at = parent_of(at);
        if (!at) at = m;
        return own_text(e, at->name, at->name_length, out);
    }
    if (v.type == DB_NULL) {
        db_value_clear(out);
        return DB_OK;
    }
    if (type == DB_TEXT && v.type != DB_TEXT) {
        char buffer[DB_VALUE_TEXT];
        db_text_t t;
        t = db_text_form(&v, buffer);
        return own_text(e, t.data, t.size, out);
    }
    if (db_is_string(v.type)) return own_text(e, v.u.basic.text.data, v.u.basic.text.size, out);
    *out = v;
    return DB_OK;
}

static db_status_t build(mx_engine_t *e, pass_result_t *r)
{
    header_t *headers;
    size_t header_count, header_cap, n, k, j, i, width, rows, col, row;
    int *types, *mixed;
    char **names;
    db_result_set_t *rs;
    db_status_t status;
    int unique;
    size_t idx[MDX_MAX_AXES];
    n = e->q->axis_count;
    header_cap = 0;
    for (k = 1; k < n; k++) header_cap += r->axes[k]->arity * (MDX_MAX_LEVELS + 1);
    headers = (header_t *)mdx_alloc(&e->pass, (header_cap + 1) * sizeof(*headers));
    if (!headers) return memory(e);
    header_count = 0;
    for (k = n; k-- > 1;) {
        mx_set_t *s;
        s = r->axes[k];
        if (!s->count) continue;
        for (j = 0; j < s->arity; j++) {
            mx_hier_t *h;
            size_t depth, l;
            h = s->m[j]->hier;
            if (!h->index) {
                headers[header_count].axis = k;
                headers[header_count].position = j;
                headers[header_count].hier = h;
                headers[header_count].level = 0;
                header_count++;
                continue;
            }
            depth = 0;
            for (i = 0; i < r->kept_count[k]; i++) {
                mx_member_t *m;
                m = TUPLE(s, r->kept[k][i])[j];
                if (m->depth > depth) depth = m->depth;
            }
            if (!depth) depth = 1;
            for (l = 1; l <= depth; l++) {
                headers[header_count].axis = k;
                headers[header_count].position = j;
                headers[header_count].hier = h;
                headers[header_count].level = l;
                header_count++;
            }
        }
    }
    width = header_count + (n ? r->kept_count[0] : 1);
    rows = 1;
    for (k = 1; k < n; k++) rows *= r->kept_count[k];
    rs = (db_result_set_t *)db_calloc(e->db, 1, sizeof(*rs));
    if (!rs) return db_alloc_error(e->db);
    rs->width = width;
    rs->names = (char **)db_calloc(e->db, width ? width : 1, sizeof(char *));
    rs->types = (db_type_t *)db_calloc(e->db, width ? width : 1, sizeof(db_type_t));
    rs->rows = (db_value_t **)db_calloc(e->db, rows ? rows : 1, sizeof(db_value_t *));
    if (!rs->names || !rs->types || !rs->rows) {
        db_result_sets_free(e->db, rs);
        return db_alloc_error(e->db);
    }
    e->stmt->result_sets = rs;
    e->stmt->result_count = 1;
    types = (int *)mdx_alloc(&e->pass, (width + 1) * sizeof(int));
    mixed = (int *)mdx_alloc(&e->pass, (width + 1) * sizeof(int));
    names = rs->names;
    if (!types || !mixed) return memory(e);
    unique = e->db->settings[DB_SETTING_MDX_COLUMN_NAMES] == 1;
    for (j = 0; j < header_count; j++) TRY(header_name(e, &headers[j], &names[j]));
    for (col = 0; col < width - header_count; col++) {
        if (n) TRY(column_name(e, r->axes[0], r->kept[0][col], unique, &names[header_count + col]));
        else {
            const mx_member_t *m;
            m = e->base.m[0];
            names[header_count] = db_copy(e->db, m->name, m->name_length);
            if (!names[header_count]) return db_alloc_error(e->db);
        }
    }
    /* Types: a column's values' common type. */
    for (j = 0; j < width; j++) types[j] = DB_NULL;
    for (row = 0; row < rows; row++) {
        size_t rest, grid_row;
        rest = row;
        grid_row = 0;
        for (k = n; k-- > 1;) {
            size_t below;
            below = 1;
            for (i = 1; i < k; i++) below *= r->kept_count[i];
            idx[k] = r->kept[k][rest / below];
            rest %= below;
        }
        for (k = n; k-- > 1;) grid_row = grid_row * r->axes[k]->count + idx[k];
        for (j = 0; j < header_count; j++) {
            const header_t *hd;
            db_value_t v;
            int text_name, vt;
            hd = &headers[j];
            header_value(hd, TUPLE(r->axes[hd->axis], idx[hd->axis])[hd->position], &v, &text_name);
            vt = text_name ? DB_TEXT : (int)v.type;
            if (vt == DB_NULL) continue;
            if (types[j] == DB_NULL) types[j] = vt;
            else if (types[j] != vt) mixed[j] = 1;
        }
        for (col = 0; col < width - header_count; col++) {
            size_t c0;
            c0 = n ? r->kept[0][col] : 0;
            types[header_count + col] = unify(types[header_count + col], type_of(&r->grid[grid_row * r->cols + c0]));
        }
    }
    for (j = 0; j < width; j++) {
        if (j < header_count) rs->types[j] = mixed[j] || types[j] == DB_NULL ? DB_TEXT : (db_type_t)types[j];
        else rs->types[j] = types[j] == DB_NULL ? DB_BIGINT : (db_type_t)types[j];
    }
    for (row = 0; row < rows; row++) {
        size_t rest, grid_row;
        db_value_t *out;
        rest = row;
        grid_row = 0;
        for (k = n; k-- > 1;) {
            size_t below;
            below = 1;
            for (i = 1; i < k; i++) below *= r->kept_count[i];
            idx[k] = r->kept[k][rest / below];
            rest %= below;
        }
        for (k = n; k-- > 1;) grid_row = grid_row * r->axes[k]->count + idx[k];
        out = (db_value_t *)db_calloc(e->db, width ? width : 1, sizeof(db_value_t));
        if (!out) return db_alloc_error(e->db);
        rs->rows[rs->count++] = out;
        for (j = 0; j < header_count; j++) {
            const header_t *hd;
            hd = &headers[j];
            TRY(header_out(e, hd, TUPLE(r->axes[hd->axis], idx[hd->axis])[hd->position], (int)rs->types[j], &out[j]));
        }
        for (col = 0; col < width - header_count; col++) {
            size_t c0;
            c0 = n ? r->kept[0][col] : 0;
            TRY(cell_out(e, &r->grid[grid_row * r->cols + c0], (int)rs->types[header_count + col],
                         &out[header_count + col]));
        }
    }
    return DB_OK;
}

static db_status_t explain_line(mx_engine_t *e, db_result_set_t *rs, const char *text, size_t length)
{
    db_value_t *row;
    row = (db_value_t *)db_calloc(e->db, 1, sizeof(db_value_t));
    if (!row) return db_alloc_error(e->db);
    rs->rows[rs->count++] = row;
    return own_text(e, text, length, row);
}

/* EXPLAIN: what the query read, a line each. */
static db_status_t explain(mx_engine_t *e)
{
    db_result_set_t *rs;
    const char *at, *end;
    size_t lines;
    char summary[160];
    db_status_t status;
    sprintf(summary, "MDX: %lu pass%s, %lu SQL quer%s, %lu cells read", (unsigned long)e->passes,
            e->passes == 1 ? "" : "es", (unsigned long)e->queries, e->queries == 1 ? "y" : "ies",
            (unsigned long)e->loaded);
    lines = 1;
    for (at = e->log.data; at && at < e->log.data + e->log.size; at++)
        if (*at == '\n') lines++;
    if (e->log.size) lines++;
    rs = (db_result_set_t *)db_calloc(e->db, 1, sizeof(*rs));
    if (!rs) return db_alloc_error(e->db);
    rs->width = 1;
    rs->names = (char **)db_calloc(e->db, 1, sizeof(char *));
    rs->types = (db_type_t *)db_calloc(e->db, 1, sizeof(db_type_t));
    rs->rows = (db_value_t **)db_calloc(e->db, lines, sizeof(db_value_t *));
    if (!rs->names || !rs->types || !rs->rows) {
        db_result_sets_free(e->db, rs);
        return db_alloc_error(e->db);
    }
    e->stmt->result_sets = rs;
    e->stmt->result_count = 1;
    rs->names[0] = db_copy(e->db, "plan", 4);
    if (!rs->names[0]) return db_alloc_error(e->db);
    rs->types[0] = DB_TEXT;
    status = explain_line(e, rs, summary, strlen(summary));
    for (at = e->log.data; status == DB_OK && at && e->log.size && at < e->log.data + e->log.size; at = end + 1) {
        end = memchr(at, '\n', (size_t)(e->log.data + e->log.size - at));
        if (!end) end = e->log.data + e->log.size;
        status = explain_line(e, rs, at, (size_t)(end - at));
    }
    return status;
}

/* ---- DRILLTHROUGH ------------------------------------------------------------ */

/* A RETURN item: a level's captions (Key(level): its keys) or the column a
 * measure aggregates. */
typedef struct drill_column {
    mx_hier_t *hier;               /* NULL: a measure. */
    size_t level;
    int key;
    size_t measure;
    char *name;
} drill_column_t;

static void caption_column(mx_engine_t *e, db_sql_text_t *b, const mx_hier_t *h, size_t level)
{
    char name[48];
    const mdx_level_def_t *def;
    def = &h->def->levels[level - 1];
    if (!def->caption) level_column(e, b, h, level);
    else if (h->dim->def->table) {
        sprintf(name, "\"mdx$d%lu\".\"mdx$h%luc%lu\"", (unsigned long)h->dim->index, (unsigned long)h->index,
                (unsigned long)level);
        db_sql_put(b, name);
    } else put_expr(b, def->caption);
}

static db_status_t drill_item(mx_engine_t *e, const mdx_node_t *n, drill_column_t *out)
{
    const mdx_node_t *target;
    mx_val_t v;
    header_t hd;
    db_status_t status;
    memset(out, 0, sizeof(*out));
    target = n;
    if (n->kind == MN_CALL && n->arg_count == 1 &&
        (n->fn == MDX_F_KEY || n->fn == MDX_F_NAME || n->fn == MDX_F_CAPTION)) {
        out->key = n->fn == MDX_F_KEY;
        target = n->args[0];
    }
    TRY(eval(e, target, &e->base, &v));
    if (v.kind == V_DIM) {
        v.kind = V_HIER;
        v.hier = v.dim->hiers[0];
    }
    if (v.kind == V_HIER && v.hier->index) {
        /* A hierarchy: its finest level, the facts' own grain. */
        v.kind = V_LEVEL;
        v.level = &v.hier->levels[v.hier->level_count];
    }
    if (v.kind == V_LEVEL && v.level->depth && v.level->hier->index) {
        char *name;
        out->hier = v.level->hier;
        out->level = v.level->depth;
        memset(&hd, 0, sizeof(hd));
        hd.hier = out->hier;
        hd.level = out->level;
        TRY(header_name(e, &hd, &name));
        if (!out->key) {
            out->name = name;
            return DB_OK;
        }
        out->name = (char *)db_calloc(e->db, strlen(name) + 6, 1);
        if (out->name) sprintf(out->name, "key(%s)", name);
        db_free(e->db, name);
        return out->name ? DB_OK : db_alloc_error(e->db);
    }
    if (v.kind == V_MEMBER && v.m->kind == MK_MEASURE && target == n) {
        const mdx_measure_def_t *def;
        def = &e->cube->measures[v.m->measure];
        if (!def->argument) {
            char message[MDX_MAX_NAME + 128];
            sprintf(message, "DRILLTHROUGH cannot RETURN the measure %.*s: %s",
                    (int)(strlen(def->name) < MDX_MAX_NAME ? strlen(def->name) : MDX_MAX_NAME), def->name,
                    "it is not SUM, MIN, MAX, AVG or COUNT of a column");
            return db_fail_state(e->db, "42804", DB_TYPE, n->at, message);
        }
        out->measure = v.m->measure;
        out->name = db_copy(e->db, def->name, strlen(def->name));
        return out->name ? DB_OK : db_alloc_error(e->db);
    }
    return fail(e, n, "DRILLTHROUGH RETURNs levels, hierarchies, Key(level), Caption(level) and the cube's own "
                      "measures");
}

static db_status_t keep_cell(db_t *db, const db_value_t *value, db_value_t *out)
{
    *out = *value;
    if (db_is_string(value->type)) {
        out->u.basic.text.data = db_copy(db, value->u.basic.text.size ? value->u.basic.text.data : "",
                                         value->u.basic.text.size);
        if (!out->u.basic.text.data) {
            db_value_clear(out);
            return db_alloc_error(db);
        }
    }
    return DB_OK;
}

/* Run the SQL, its rows the statement's result set. */
static db_status_t drill_rows(mx_engine_t *e, db_sql_text_t *b, const params_t *p)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_result_set_t *rs;
    db_status_t status;
    size_t i, j, width, cap;
    if (b->failed || !b->data) return db_alloc_error(e->db);
    e->queries++;
    s = NULL;
    rs = NULL;
    status = db_prepare(e->db, b->data, &s);
    for (i = 0; status == DB_OK && i < p->count; i++) status = db_bind_cell(s, i + 1, &p->values[i]);
    if (status == DB_OK) status = db_execute(s);
    if (status == DB_OK) {
        rs = (db_result_set_t *)db_calloc(e->db, 1, sizeof(*rs));
        if (!rs) status = db_alloc_error(e->db);
    }
    if (status == DB_OK) {
        width = db_column_count(s);
        rs->width = width;
        rs->names = (char **)db_calloc(e->db, width ? width : 1, sizeof(char *));
        rs->types = (db_type_t *)db_calloc(e->db, width ? width : 1, sizeof(db_type_t));
        rs->rows = (db_value_t **)db_calloc(e->db, 16, sizeof(db_value_t *));
        if (!rs->names || !rs->types || !rs->rows) status = db_alloc_error(e->db);
        for (j = 0; status == DB_OK && j < width; j++) {
            const char *name;
            name = db_column_name(s, j);
            if (!name) name = "";
            rs->names[j] = db_copy(e->db, name, strlen(name));
            rs->types[j] = db_column_type(s, j);
            if (!rs->names[j]) status = db_alloc_error(e->db);
        }
        cap = 16;
        while (status == DB_OK && (status = db_next(s, &batch)) == DB_ROW) {
            status = DB_OK;
            for (i = 0; status == DB_OK && i < batch->row_count; i++) {
                db_value_t *row;
                if (rs->count == cap) {
                    db_value_t **grown;
                    grown = (db_value_t **)db_calloc(e->db, cap * 2, sizeof(*grown));
                    if (!grown) {
                        status = db_alloc_error(e->db);
                        break;
                    }
                    memcpy(grown, rs->rows, cap * sizeof(*grown));
                    db_free(e->db, rs->rows);
                    rs->rows = grown;
                    cap *= 2;
                }
                row = (db_value_t *)db_calloc(e->db, width ? width : 1, sizeof(db_value_t));
                if (!row) {
                    status = db_alloc_error(e->db);
                    break;
                }
                rs->rows[rs->count++] = row;
                for (j = 0; status == DB_OK && j < width; j++) {
                    db_value_t v;
                    status = db_vector_cell(e->db, &batch->columns[j], i, &v);
                    if (status == DB_OK) status = keep_cell(e->db, &v, &row[j]);
                }
            }
            if (status == DB_OK && DB_INTERRUPTED(e->db)) status = DB_CANCELLED;
        }
        if (status == DB_DONE) status = DB_OK;
    }
    db_finalize(s);
    if (status != DB_OK) {
        db_result_sets_free(e->db, rs);
        return status;
    }
    e->stmt->result_sets = rs;
    e->stmt->result_count = 1;
    return DB_OK;
}

/* The fact rows under the query's one cell: the fact's columns, or what
 * RETURN names. */
static db_status_t drill(mx_engine_t *e, pass_result_t *r)
{
    mx_ctx_t c;
    int grouped[MDX_MAX_HIERARCHIES], left[MDX_MAX_HIERARCHIES];
    drill_column_t *cols;
    db_sql_text_t b;
    params_t p;
    size_t i, k, filters;
    int empty;
    db_status_t status;
    char text[48];
    c = e->base;
    empty = e->base_empty;
    for (k = 0; k < e->q->axis_count; k++) {
        if (!r->axes[k]->count) empty = 1;
        else apply(&c, r->axes[k]->m, r->axes[k]->arity);
    }
    for (i = 1; i < e->hier_count; i++)
        if (c.m[i]->kind == MK_CALC)
            return fail(e, NULL, "DRILLTHROUGH reads a cell of the cube's own members, not a calculated one");
    memset(grouped, 0, sizeof(grouped));
    memset(left, 0, sizeof(left));
    cols = (drill_column_t *)mdx_alloc(&e->pass, (e->q->return_count + 1) * sizeof(*cols));
    if (!cols) return memory(e);
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    memset(&p, 0, sizeof(p));
    status = DB_OK;
    for (i = 0; status == DB_OK && i < e->q->return_count; i++) {
        status = drill_item(e, e->q->returns[i], &cols[i]);
        if (status == DB_OK && cols[i].hier) left[cols[i].hier->dim->index] = 1;
    }
    db_sql_put(&b, "SELECT ");
    if (!e->q->return_count) db_sql_put(&b, "\"mdx$f\".*");
    for (i = 0; status == DB_OK && i < e->q->return_count; i++) {
        if (i) db_sql_put(&b, ", ");
        if (!cols[i].hier) put_expr(&b, e->cube->measures[cols[i].measure].argument);
        else if (cols[i].key) level_column(e, &b, cols[i].hier, cols[i].level);
        else caption_column(e, &b, cols[i].hier, cols[i].level);
        db_sql_put(&b, " AS ");
        mdx_put_name(&b, cols[i].name);
    }
    if (status == DB_OK) status = put_joins(e, &b, &p, c.m, grouped, left, 1, &filters);
    if (status == DB_OK) {
        if (empty) db_sql_put(&b, filters ? " AND FALSE" : " WHERE FALSE");
        if (e->q->max_rows) {
            sprintf(text, " LIMIT %ld", e->q->max_rows);
            db_sql_put(&b, text);
        }
        if (e->q->explain) {
            e->queries++;
            log_line(e, "drillthrough: ", b.data ? b.data : "");
            status = b.failed ? db_alloc_error(e->db) : explain(e);
        } else status = drill_rows(e, &b, &p);
    }
    for (i = 0; i < e->q->return_count; i++) db_free(e->db, cols[i].name);
    db_free(e->db, b.data);
    return status;
}

static void keymaps_free(mx_engine_t *e);

static void finish(mx_engine_t *e)
{
    keymaps_free(e);
    if (e->maps & MAP_CHILDREN) ds_rh_map_destroy(&e->children);
    if (e->maps & MAP_BYNAME) ds_rh_map_destroy(&e->byname);
    if (e->maps & MAP_CELLS) ds_rh_map_destroy(&e->cells);
    if (e->maps & MAP_AGGS) ds_rh_map_destroy(&e->aggs);
    if (e->maps & MAP_RESOLVED) ds_rh_map_destroy(&e->resolved);
    if (e->maps & MAP_PARSED) ds_rh_map_destroy(&e->parsed);
    mdx_pool_free(&e->pass);
    mdx_pool_free(&e->pool);
    db_free(e->db, e->log.data);
}

static mx_engine_t *engine_new(db_stmt_t *s, mdx_query_t *q, mx_space_t *spaces)
{
    mx_engine_t *e;
    e = (mx_engine_t *)db_calloc(s->db, 1, sizeof(*e));
    if (!e) return NULL;
    e->db = s->db;
    e->stmt = s;
    e->q = q;
    e->cube = q->cube;
    e->spaces = spaces;
    mdx_pool_init(&e->pool, s->db);
    mdx_pool_init(&e->pass, s->db);
    e->log.db = s->db;
    return e;
}

/* Passes until every cell is read: the last one's axes and grid in r. */
static db_status_t passes(mx_engine_t *e, pass_result_t *r)
{
    size_t i;
    db_status_t status;
    status = setup(e);
    if (status == DB_OK) status = define_members(e);
    while (status == DB_OK) {
        if (e->passes == MAX_PASSES)
            return db_fail_state(e->db, "54000", DB_LIMIT, 0, "an MDX query needed too many passes");
        e->passes++;
        mdx_pool_free(&e->pass);
        mdx_pool_init(&e->pass, e->db);
        for (i = 0; i < e->q->with_count; i++) e->with_state[i] = 0;
        e->missing = 0;
        e->iter_count = 0;
        e->depth = 0;
        status = run_pass(e, r);
        if (status != DB_OK || !e->missing) break;
        status = read_pending(e);
    }
    return status;
}

/* A subselect's axes, read in the space of the subselects inside it: the
 * members of each hierarchy they hold (the tuples NON EMPTY keeps) become
 * a space. An axis that holds a hierarchy's All leaves it whole. The
 * subselect's WHERE is its axes' context only. */
static db_status_t sub_spaces(db_stmt_t *s, mdx_query_t *q, mdx_query_t *sub, mdx_pool_t *pool, mx_space_t **spaces)
{
    mdx_query_t pseudo;
    mx_engine_t *e;
    pass_result_t r;
    mx_space_t *mine[MDX_MAX_HIERARCHIES];
    size_t counts[MDX_MAX_HIERARCHIES], k, t, j, l;
    int whole[MDX_MAX_HIERARCHIES];
    db_status_t status;
    if (sub->sub) {
        status = sub_spaces(s, q, sub->sub, pool, spaces);
        if (status != DB_OK) return status;
    }
    pseudo = *q;
    memcpy(pseudo.axes, sub->axes, sizeof(pseudo.axes));
    pseudo.axis_count = sub->axis_count;
    pseudo.slicer = sub->slicer;
    pseudo.drillthrough = 0;
    pseudo.explain = 0;
    pseudo.returns = NULL;
    pseudo.return_count = 0;
    pseudo.max_rows = 0;
    pseudo.sub = NULL;
    e = engine_new(s, &pseudo, *spaces);
    if (!e) return db_alloc_error(s->db);
    status = passes(e, &r);
    memset(counts, 0, sizeof(counts));
    memset(whole, 0, sizeof(whole));
    memset(mine, 0, sizeof(mine));
    for (k = 0; status == DB_OK && k < pseudo.axis_count; k++)
        for (t = 0; status == DB_OK && t < r.kept_count[k]; t++)
            for (j = 0; j < r.axes[k]->arity; j++) {
                mx_member_t *m;
                m = TUPLE(r.axes[k], r.kept[k][t])[j];
                if (!m->hier->index) continue;
                if (m->kind == MK_ALL) whole[m->hier->index] = 1;
                else if (m->kind != MK_REAL) {
                    status = db_fail_state(e->db, "42804", DB_TYPE, pseudo.axes[k].at,
                                           "a subselect's axes hold the cube's own members");
                    break;
                } else counts[m->hier->index]++;
            }
    for (k = 1; status == DB_OK && k < e->hier_count; k++) {
        if (!counts[k] || whole[k]) continue;
        mine[k] = (mx_space_t *)mdx_alloc(pool, sizeof(mx_space_t));
        if (!mine[k]) { status = memory(e); break; }
        memset(mine[k], 0, sizeof(mx_space_t));
        mine[k]->hier = k;
        mine[k]->depths = (size_t *)mdx_alloc(pool, counts[k] * sizeof(size_t));
        mine[k]->keys = (db_value_t *)mdx_alloc(pool, counts[k] * MDX_MAX_LEVELS * sizeof(db_value_t));
        if (!mine[k]->depths || !mine[k]->keys) { status = memory(e); break; }
    }
    for (k = 0; status == DB_OK && k < pseudo.axis_count; k++)
        for (t = 0; status == DB_OK && t < r.kept_count[k]; t++)
            for (j = 0; status == DB_OK && j < r.axes[k]->arity; j++) {
                mx_member_t *m;
                mx_space_t *sp;
                m = TUPLE(r.axes[k], r.kept[k][t])[j];
                sp = mine[m->hier->index];
                if (!sp || m->kind != MK_REAL) continue;
                for (l = 1; status == DB_OK && l <= m->depth; l++) {
                    db_value_t *out;
                    out = &sp->keys[sp->count * MDX_MAX_LEVELS + l - 1];
                    *out = ancestor_at(m, l)->key;
                    if (db_is_string(out->type)) {
                        char *copy;
                        copy = mdx_copy(pool, out->u.basic.text.data, out->u.basic.text.size);
                        if (!copy) status = memory(e);
                        else out->u.basic.text.data = copy;
                    }
                }
                sp->depths[sp->count++] = m->depth;
            }
    for (k = 1; status == DB_OK && k < e->hier_count; k++)
        if (mine[k]) {
            mine[k]->next = *spaces;
            *spaces = mine[k];
        }
    if (e->log.failed && status == DB_OK) status = db_alloc_error(e->db);
    finish(e);
    db_free(s->db, e);
    return status;
}

db_status_t mdx_run(db_stmt_t *s, mdx_query_t *q)
{
    mx_engine_t *e;
    pass_result_t r;
    mdx_pool_t space_pool;
    mx_space_t *spaces;
    db_status_t status;
    mdx_pool_init(&space_pool, s->db);
    spaces = NULL;
    status = q->sub ? sub_spaces(s, q, q->sub, &space_pool, &spaces) : DB_OK;
    if (status != DB_OK) {
        mdx_pool_free(&space_pool);
        return status;
    }
    e = engine_new(s, q, spaces);
    if (!e) {
        mdx_pool_free(&space_pool);
        return db_alloc_error(s->db);
    }
    status = passes(e, &r);
    if (status == DB_OK) status = q->drillthrough ? drill(e, &r) : q->explain ? explain(e) : build(e, &r);
    if (e->log.failed && status == DB_OK) status = db_alloc_error(e->db);
    finish(e);
    db_free(s->db, e);
    mdx_pool_free(&space_pool);
    return status;
}
