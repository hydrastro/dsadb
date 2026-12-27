#include "internal.h"
#include "graph_catalog.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#ifdef DSADB_OMIT_GQL
/* This build leaves GQL out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

static db_status_t omitted(db_t *db)
{
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "GQL is not in this build (OMIT=gql)");
}

db_status_t db_gql_rewrite(db_t *db, const char *sql, size_t size, char **out)
{
    size_t i = 0;
    *out = NULL;
    while (i < size && (sql[i] == ' ' || sql[i] == '\t' || sql[i] == '\n' || sql[i] == '\r')) i++;
    if (size - i > 5 && (sql[i] | 32) == 'm' && (sql[i + 1] | 32) == 'a' && (sql[i + 2] | 32) == 't' &&
        (sql[i + 3] | 32) == 'c' && (sql[i + 4] | 32) == 'h' &&
        (sql[i + 5] == ' ' || sql[i + 5] == '\t' || sql[i + 5] == '\n' || sql[i + 5] == '('))
        return omitted(db);
    return DB_OK;
}

#else

/* GQL (ISO/IEC 39075:2024) queries, compiled into the SQL/PGQ
 * GRAPH_TABLE that runs them:
 *
 *   [USE graph] MATCH [ANY [SHORTEST]] path [, path ...] [WHERE condition]
 *   [MATCH ... | OPTIONAL MATCH path [WHERE condition] | FILTER condition
 *    | LET name = value, ...] ...
 *   RETURN [DISTINCT] item [AS name], ... | * [GROUP BY ...] [ORDER BY ...]
 *   [OFFSET | SKIP n] [LIMIT n]
 *   [UNION | EXCEPT | INTERSECT [ALL | DISTINCT] | OTHERWISE query ...]
 *
 * A path is (v[:label | IS label] [{prop: value, ...}] [WHERE ...])
 * joined by -[e:label]->, <-[e:label]-, -[e:label]- or ->, <-, -, an edge
 * taking a {m,n} quantifier. Missing labels are inferred from the graph's
 * definition; anonymous elements are named; a property map and a
 * vertex's WHERE become filters, inline when GRAPH_TABLE takes them and
 * in the outer WHERE otherwise; several paths are joined on the keys of
 * the variables they share, an OPTIONAL MATCH's path left joined. RETURN
 * of a bare element variable gives its key. Both languages so run through
 * the same graph matching, privileges and row policies. Without USE the
 * database's only property graph is read. db_gql_rewrite leaves other
 * statements alone (out NULL). */

enum { T_END, T_IDENT, T_QIDENT, T_STRING, T_NUMBER, T_PARAM, T_PUNCT };

static int ci_ncmp(const char *a, const char *b, size_t n)
{
    size_t i;
    int d;
    for (i = 0; i < n; i++) {
        d = tolower((unsigned char)a[i]) - tolower((unsigned char)b[i]);
        if (d || !a[i]) return d;
    }
    return 0;
}

static int ci_cmp(const char *a, const char *b)
{
    size_t n, m;
    n = strlen(a);
    m = strlen(b);
    return n != m ? 1 : ci_ncmp(a, b, n);
}

typedef struct tok {
    int kind;
    size_t at, len;
} tok_t;

#define GQL_ELEMENTS 64
#define GQL_ARMS 32
#define GQL_PATH_ELEMENTS 17
#define GQL_PATHS 8
#define GQL_PAIRS 8
#define GQL_COLUMNS 128

typedef struct elem {
    int edge, direction;          /* Edges: '>' (->), '<' (<-), '-' (either). */
    char var[64], label[64];
    int generated, label_quoted;
    size_t label_at, label_end;   /* A label expression's tokens (a|b, !a, %), or equal. */
    size_t path;
    size_t quant_at, quant_end;   /* Token range of {m,n}, or equal. */
    size_t pair_name[GQL_PAIRS], pair_value[GQL_PAIRS], pairs;
    size_t where_at, where_end;   /* Token range of its WHERE condition. */
    int inline_pair;              /* Pair index filtered inline, or -1. */
    int inline_where;
} elem_t;

typedef struct path {
    char var[64];                 /* p = ...: its path variable, or "". */
    size_t first, count;          /* Elements first .. first + count. */
    size_t prefix_at, prefix_end; /* ANY [SHORTEST] tokens. */
    int optional;                 /* OPTIONAL MATCH: left joined, its WHERE in the join's ON. */
    int imported;                 /* After NEXT: an element returned before, matched alone by its key. */
    size_t where_at, where_end;
    /* The first path of its OPTIONAL MATCH (its own index otherwise): an
     * OPTIONAL MATCH of several paths joins them in a derived table named
     * as its first, left joined as one, so its rows are all or none. */
    size_t group;
} path_t;

typedef struct range {
    size_t at, end;
} range_t;

#define GQL_WHERES 16
#define GQL_LETS 16

/* LET name = value: the value's tokens, written wherever the name is read. */
typedef struct let {
    char name[64];
    size_t at, end;
} let_t;

typedef struct column {
    char var[64], name[64];       /* Property, or the key for a bare variable. */
    size_t path;
    int key;
} column_t;

typedef struct out {
    db_t *db;
    char *text;
    size_t size, capacity;
    int failed;
    size_t params[64], nparam;     /* Token index of each ? written, in order. */
    int params_lost;
} out_t;

#define GQL_CHANGES 32
#define GQL_FRESH 32
#define GQL_CLAUSES 16
#define GQL_IMPORTS 32

/* A name the part before NEXT returned: a value, or an element's key
 * with the element's label. */
typedef struct import {
    char name[64], label[64];
    int element, edge;
} import_t;

/* SET var:label or REMOVE var:label that the element's label refuses:
 * G2000 for each binding of it (a table is one label). */
typedef struct relabel {
    size_t elem;
    int verb;                     /* 'S' or 'R'. */
    char label[64];               /* As written. */
} relabel_t;

/* SET var.prop = value, REMOVE var.prop, DELETE var. */
typedef struct change {
    char var[64], prop[64];
    size_t value_at, value_end;   /* SET's value; equal for the others. */
    int column;                   /* The binding's "gql xN" holding the value, or -1: written in place. */
} change_t;

/* An element of an INSERT's patterns. */
typedef struct fresh {
    int edge, direction;          /* Edges: '>' (->) or '<' (<-). */
    char var[64], label[64];
    int label_quoted;
    int bound;                    /* A vertex variable of the MATCH. */
    int again;                    /* A new vertex named before in the INSERT. */
    size_t name_at[GQL_PAIRS], value_at[GQL_PAIRS], value_end[GQL_PAIRS], pairs;
    int column[GQL_PAIRS];        /* Values that read variables: their "gql xN", or -1. */
    /* No key in its map, and its key column's sequence makes them: the key
     * drawn from it once (draw: the NEXTVAL), so edges and a RETURN can
     * name the element: after a MATCH a column of the binding
     * (drawn_column), else a variable of the block, gql_kN. */
    int drawn, drawn_column;
    char draw[300];
} fresh_t;

/* A data-changing clause: INSERT, SET, REMOVE or DELETE, with its part
 * of g->changes (or of g->fresh for an INSERT). A statement's clauses
 * run in their order over the one binding the MATCH made. */
typedef struct clause {
    int verb, detach;
    size_t from, to;
} clause_t;

typedef struct gql {
    db_t *db;
    const char *sql;
    size_t size;
    tok_t *toks;
    size_t ntok;
    elem_t elems[GQL_ELEMENTS];
    size_t nelem;
    path_t paths[GQL_PATHS];
    size_t npath;
    column_t columns[GQL_COLUMNS];
    size_t ncolumn;
    db_graph_spec_t *spec;
    char graph[130];
    char graph_name[130];         /* As the catalog keeps it. */
    int verb;                     /* A data change: its first clause's 'I', 'S', 'R' or 'D'; 0 for a query. */
    clause_t clauses[GQL_CLAUSES];
    size_t nclause;
    change_t changes[GQL_CHANGES];
    size_t nchange;
    fresh_t fresh[GQL_FRESH];
    size_t nfresh;
    relabel_t relabels[GQL_CHANGES];
    size_t nrelabel;
    size_t computed;              /* The binding's "gql xN" columns. */
    range_t wheres[GQL_WHERES];   /* MATCH's WHERE and FILTER conditions, all of them hold. */
    size_t nwhere;
    let_t lets[GQL_LETS];
    size_t nlet;
    /* A path whose elements' labels are expressions, or missing and not
     * settled by the graph: each assignment of labels the path allows is
     * an arm of a UNION ALL (arm_def: the definition of each element,
     * from the path's first). One arm writes its labels in; none makes a
     * path without rows. */
    unsigned char arm_def[GQL_PATHS][GQL_ARMS][GQL_PATH_ELEMENTS];
    size_t narms[GQL_PATHS];
    int naming;                   /* 2 while an arm is written: a property its label lacks is NULL. */
    /* After NEXT: the part before's SQL, read FROM as gql_n, and what it
     * returned; then what this part returns, for a NEXT after it. */
    char *input;
    size_t input_params[64], ninput_param; /* Its ? tokens, noted again where it is written. */
    import_t imports[GQL_IMPORTS], exports[GQL_IMPORTS];
    size_t nimport, nexport;
    /* A RETURN after changes. bound_mode, after a MATCH: 1 while the
     * binding's values are written (from "gql src", the MATCH's rows), 2
     * while the RETURN and the changes are (from "gql binding", the
     * changes as its delta tables); bound_read: elements read again by key
     * once changed ("gql rN"); bound_key: elements the binding keeps the
     * key of ("gql kN"); bound_snapshot: within a LET, read as the MATCH
     * found them. bound_mode 3, INSERTs alone: the RETURN reads each new
     * element from its INSERT's delta table "gql dN", N its delta_of. */
    int bound_mode, bound_snapshot;
    unsigned char bound_read[GQL_ELEMENTS], bound_key[GQL_ELEMENTS];
    unsigned char fresh_read[GQL_FRESH]; /* New elements a RETURN after a MATCH reads ("gql fN"). */
    size_t ndelta;
    int delta_of[GQL_FRESH];
    size_t inside;                /* 1 + the group whose paths' own names are read (its join), else 0. */
} gql_t;

/* ---- tokens ---------------------------------------------------------- */

static int push_tok(gql_t *g, size_t *cap, int kind, size_t at, size_t len)
{
    tok_t *grown;
    if (g->ntok == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        grown = (tok_t *)db_alloc(g->db, *cap * sizeof(tok_t));
        if (!grown) return 0;
        if (g->ntok) memcpy(grown, g->toks, g->ntok * sizeof(tok_t));
        db_free(g->db, g->toks);
        g->toks = grown;
    }
    g->toks[g->ntok].kind = kind;
    g->toks[g->ntok].at = at;
    g->toks[g->ntok].len = len;
    g->ntok++;
    return 1;
}

static db_status_t lex(gql_t *g)
{
    const char *s;
    size_t i, j, cap;
    s = g->sql;
    cap = 0;
    i = 0;
    while (i < g->size) {
        unsigned char c;
        c = (unsigned char)s[i];
        if (isspace(c)) { i++; continue; }
        if (c == '-' && i + 1 < g->size && s[i + 1] == '-') {
            while (i < g->size && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < g->size && s[i + 1] == '*') {
            for (i += 2; i + 1 < g->size && !(s[i] == '*' && s[i + 1] == '/'); i++) {}
            i += 2;
            continue;
        }
        j = i;
        if (isalpha(c) || c == '_' || c >= 128) {
            while (j < g->size && (isalnum((unsigned char)s[j]) || s[j] == '_' || (unsigned char)s[j] >= 128)) j++;
            if (!push_tok(g, &cap, T_IDENT, i, j - i)) return db_alloc_error(g->db);
        } else if (c == '"' || c == '`') {
            for (j = i + 1; j < g->size; j++)
                if (s[j] == (char)c) {
                    if (j + 1 < g->size && s[j + 1] == (char)c) j++;
                    else break;
                }
            if (j >= g->size) return db_fail_state(g->db, "42601", DB_SYNTAX, i, "unterminated quoted name");
            j++;
            if (!push_tok(g, &cap, T_QIDENT, i, j - i)) return db_alloc_error(g->db);
        } else if (c == '\'') {
            for (j = i + 1; j < g->size; j++)
                if (s[j] == '\'') {
                    if (j + 1 < g->size && s[j + 1] == '\'') j++;
                    else break;
                }
            if (j >= g->size) return db_fail_state(g->db, "42601", DB_SYNTAX, i, "unterminated string");
            j++;
            if (!push_tok(g, &cap, T_STRING, i, j - i)) return db_alloc_error(g->db);
        } else if (isdigit(c) || (c == '.' && i + 1 < g->size && isdigit((unsigned char)s[i + 1]))) {
            while (j < g->size && (isalnum((unsigned char)s[j]) || s[j] == '.')) j++;
            if (!push_tok(g, &cap, T_NUMBER, i, j - i)) return db_alloc_error(g->db);
        } else if (c == '?') {
            if (!push_tok(g, &cap, T_PARAM, i, 1)) return db_alloc_error(g->db);
            j = i + 1;
        } else if (c == '$' && i + 1 < g->size && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            /* $name: a named parameter, written into the SQL as it is. */
            j = i + 1;
            while (j < g->size && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            if (!push_tok(g, &cap, T_PARAM, i, j - i)) return db_alloc_error(g->db);
        } else {
            static const char *const two[] = {"->", "<-", "<=", ">=", "<>", "!=", "||", "::"};
            size_t k, len;
            len = 1;
            for (k = 0; k < sizeof(two) / sizeof(two[0]); k++)
                if (i + 1 < g->size && s[i] == two[k][0] && s[i + 1] == two[k][1]) len = 2;
            /* "<-" before a digit is a comparison with a negative number. */
            if (len == 2 && s[i] == '<' && s[i + 1] == '-' && i + 2 < g->size && isdigit((unsigned char)s[i + 2]))
                len = 1;
            if (!push_tok(g, &cap, T_PUNCT, i, len)) return db_alloc_error(g->db);
            j = i + len;
        }
        i = j;
    }
    if (!push_tok(g, &cap, T_END, g->size, 0)) return db_alloc_error(g->db);
    return DB_OK;
}

static int is_kw(const gql_t *g, size_t t, const char *word)
{
    size_t n;
    n = strlen(word);
    return g->toks[t].kind == T_IDENT && g->toks[t].len == n && !ci_ncmp(g->sql + g->toks[t].at, word, n);
}

static int is_punct(const gql_t *g, size_t t, const char *p)
{
    size_t n;
    n = strlen(p);
    return g->toks[t].kind == T_PUNCT && g->toks[t].len == n && !memcmp(g->sql + g->toks[t].at, p, n);
}

static db_status_t fail(gql_t *g, size_t t, const char *message)
{
    return db_fail_state(g->db, "42601", DB_SYNTAX, g->toks[t].at, message);
}

/* A name as SQL folds it: unquoted lower case, quoted exact. */
static int name_of(const gql_t *g, size_t t, char *out, int *quoted)
{
    const tok_t *k;
    size_t i, n;
    k = &g->toks[t];
    if (quoted) *quoted = k->kind == T_QIDENT;
    if (k->kind == T_IDENT) {
        if (k->len >= 64) return 0;
        for (i = 0; i < k->len; i++) out[i] = (char)tolower((unsigned char)g->sql[k->at + i]);
        out[k->len] = '\0';
        return 1;
    }
    if (k->kind != T_QIDENT) return 0;
    for (i = k->at + 1, n = 0; i + 1 < k->at + k->len && n < 63; i++) {
        out[n++] = g->sql[i];
        if (g->sql[i] == g->sql[k->at] && g->sql[i + 1] == g->sql[k->at]) i++;
    }
    out[n] = '\0';
    return 1;
}

/* ---- output ---------------------------------------------------------- */

static void put_n(out_t *o, const char *text, size_t n)
{
    char *grown;
    size_t room;
    if (o->failed) return;
    if (o->size + n + 1 > o->capacity) {
        room = o->capacity ? o->capacity * 2 : 256;
        while (room < o->size + n + 1) room *= 2;
        grown = (char *)db_alloc(o->db, room);
        if (!grown) { o->failed = 1; return; }
        if (o->size) memcpy(grown, o->text, o->size);
        db_free(o->db, o->text);
        o->text = grown;
        o->capacity = room;
    }
    memcpy(o->text + o->size, text, n);
    o->size += n;
    o->text[o->size] = '\0';
}

static void put(out_t *o, const char *text) { put_n(o, text, strlen(text)); }

static void put_quoted(out_t *o, const char *name)
{
    put(o, "\"");
    for (; *name; name++) {
        if (*name == '"') put(o, "\"");
        put_n(o, name, 1);
    }
    put(o, "\"");
}

static void note_param(out_t *o, size_t t)
{
    if (o->nparam < sizeof(o->params) / sizeof(o->params[0])) o->params[o->nparam++] = t;
    else o->params_lost = 1;
}

static void put_tok(gql_t *g, out_t *o, size_t t)
{
    /* A ? keeps its place; a $name is the same wherever it is written. */
    if (g->toks[t].kind == T_PARAM && g->sql[g->toks[t].at] == '?') note_param(o, t);
    put_n(o, g->sql + g->toks[t].at, g->toks[t].len);
}

/* Another buffer's text, and its parameters after this one's. */
static void put_out(out_t *o, const out_t *from, size_t at, size_t n)
{
    size_t i;
    put_n(o, from->text + at, n);
    for (i = 0; i < from->nparam; i++) note_param(o, from->params[i]);
    if (from->params_lost) o->params_lost = 1;
}

/* ---- elements -------------------------------------------------------- */

static elem_t *find_var(gql_t *g, const char *var)
{
    size_t i;
    for (i = 0; i < g->nelem; i++)
        if (!strcmp(g->elems[i].var, var)) return &g->elems[i];
    return NULL;
}

/* The path a variable's properties are read from: its first one not
 * an OPTIONAL MATCH's (an element returned before NEXT has its own),
 * else its first. */
static size_t var_path(gql_t *g, const char *var)
{
    size_t i;
    elem_t *e;
    for (i = 0; i < g->nelem; i++)
        if (!strcmp(g->elems[i].var, var) &&
            (!g->paths[g->elems[i].path].optional || g->paths[g->elems[i].path].imported)) return g->elems[i].path;
    e = find_var(g, var);
    return e ? e->path : 0;
}

/* The output column for a variable's property (key: its key column). */
static db_status_t column_for(gql_t *g, const char *var, const char *name, int key, size_t *out)
{
    size_t i, p;
    p = var_path(g, var);
    /* A variable's key is one column whatever its label's key is named. */
    for (i = 0; i < g->ncolumn; i++)
        if (!strcmp(g->columns[i].var, var) && g->columns[i].key == key && g->columns[i].path == p &&
            (key || !strcmp(g->columns[i].name, name))) {
            *out = i;
            return DB_OK;
        }
    if (g->ncolumn == GQL_COLUMNS) return db_fail(g->db, DB_LIMIT, 0, "too many GQL columns");
    strcpy(g->columns[g->ncolumn].var, var);
    strcpy(g->columns[g->ncolumn].name, name);
    g->columns[g->ncolumn].key = key;
    g->columns[g->ncolumn].path = p;
    *out = g->ncolumn++;
    return DB_OK;
}

static db_status_t key_column(gql_t *g, const elem_t *e, char *key)
{
    size_t i;
    if (!e->edge) {
        for (i = 0; i < g->spec->vertices; i++)
            if (!strcmp(g->spec->vertex[i].label, e->label)) { strcpy(key, g->spec->vertex[i].id); return DB_OK; }
    } else {
        for (i = 0; i < g->spec->edges; i++)
            if (!strcmp(g->spec->edge[i].label, e->label)) { strcpy(key, g->spec->edge[i].id); return DB_OK; }
    }
    return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, "unknown graph label");
}

/* The element of a variable in a path. */
static elem_t *path_var(gql_t *g, const char *var, size_t path)
{
    size_t i;
    for (i = g->paths[path].first; i < g->paths[path].first + g->paths[path].count; i++)
        if (!strcmp(g->elems[i].var, var)) return &g->elems[i];
    return find_var(g, var);
}

/* Whether the current arm's label of the column's variable has the
 * column's property (its key always). */
static int column_here(gql_t *g, size_t c)
{
    elem_t *e;
    char column[64], key[64];
    if (g->columns[c].key) return 1;
    e = path_var(g, g->columns[c].var, g->columns[c].path);
    if (!e) return 0;
    /* The element's key reads as a property too, as GRAPH_TABLE has it. */
    if (key_column(g, e, key) != DB_OK) key[0] = '\0';
    if (db_graph_property_column(g->db, g->graph_name, e->edge, e->label, g->columns[c].name, key, column) == DB_OK)
        return 1;
    db_clear_error(g->db);
    return 0;
}

/* The name path p's columns are read through: its OPTIONAL MATCH's
 * derived table, but in the join of that table's own paths. */
static unsigned long path_alias(const gql_t *g, size_t p)
{
    if (g->inside && g->paths[p].group == g->inside - 1) return (unsigned long)p;
    return (unsigned long)g->paths[p].group;
}

static void column_name(gql_t *g, out_t *o, size_t c)
{
    char text[48];
    if (g->bound_mode == 1) sprintf(text, "gql_c%lu", (unsigned long)c);
    else if (g->bound_mode == 2) sprintf(text, "\"gql binding\".gql_c%lu", (unsigned long)c);
    else sprintf(text, "gql_p%lu.gql_c%lu", path_alias(g, g->columns[c].path), (unsigned long)c);
    put(o, text);
}

static const import_t *find_import(const gql_t *g, const char *name)
{
    size_t i;
    for (i = 0; i < g->nimport; i++)
        if (!strcmp(g->imports[i].name, name)) return &g->imports[i];
    return NULL;
}

static const let_t *find_let(const gql_t *g, const char *name)
{
    size_t i;
    for (i = 0; i < g->nlet; i++)
        if (!strcmp(g->lets[i].name, name)) return &g->lets[i];
    return NULL;
}

/* Variables of the pattern in an expression: var.prop reads a column,
 * a bare element variable its key, a LET name its value. Other text is
 * copied as written. */
static const path_t *find_path_var(const gql_t *g, const char *name);
static db_status_t put_path_value(gql_t *g, out_t *o, const path_t *p, int which);
static int quantified_path(const gql_t *g, const path_t *p);
static db_status_t put_changed(gql_t *g, out_t *o, const char *var, const char *prop, size_t c, int *done);
static int fresh_named(const gql_t *g, const char *var);
static int first_fresh(const gql_t *g, const char *var);
static db_status_t put_fresh_read(gql_t *g, out_t *o, const char *var, const char *prop);
static const db_graph_vertex_def_t *vertex_def(const gql_t *g, const char *label);
static const db_graph_edge_def_t *edge_def(const gql_t *g, const char *label);

static db_status_t put_expr(gql_t *g, out_t *o, size_t from, size_t to)
{
    size_t t, c;
    char var[64], prop[64];
    elem_t *e;
    const let_t *l;
    db_status_t status;
    for (t = from; t < to; t++) {
        if (t > from) put_n(o, g->sql + g->toks[t - 1].at + g->toks[t - 1].len,
                            g->toks[t].at - g->toks[t - 1].at - g->toks[t - 1].len);
        if (g->bound_mode == 3 && (g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) &&
            name_of(g, t, var, NULL) && first_fresh(g, var) >= 0 && !(t > from && is_punct(g, t - 1, ".")) &&
            !(t + 1 < to && is_punct(g, t + 1, "("))) {
            /* A new element, as its INSERT's delta table has it. */
            const fresh_t *f;
            const char *key;
            char column[64], text[32];
            int j;
            j = first_fresh(g, var);
            f = &g->fresh[j];
            key = f->edge ? edge_def(g, f->label)->id : vertex_def(g, f->label)->id;
            if (t + 2 < to && is_punct(g, t + 1, ".") && name_of(g, t + 2, prop, NULL)) {
                status = db_graph_property_column(g->db, g->graph_name, f->edge, f->label, prop, key, column);
                if (status != DB_OK) return status;
                t += 2;
            } else strcpy(column, key);
            sprintf(text, "\"gql d%d\".", g->delta_of[j]);
            put(o, text);
            put_quoted(o, column);
            continue;
        }
        if ((g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) && name_of(g, t, var, NULL) &&
            !find_var(g, var) && (l = find_let(g, var)) != NULL && !(t > from && is_punct(g, t - 1, ".")) &&
            !(t + 1 < to && (is_punct(g, t + 1, "(") || is_punct(g, t + 1, ".")))) {
            /* After changes, a LET's value is as the MATCH found it. */
            put(o, "(");
            g->bound_snapshot++;
            status = put_expr(g, o, l->at, l->end);
            g->bound_snapshot--;
            if (status != DB_OK) return status;
            put(o, ")");
            continue;
        }
        if (g->bound_mode == 2 && (g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) &&
            name_of(g, t, var, NULL) && !find_var(g, var) && fresh_named(g, var) &&
            !(t > from && is_punct(g, t - 1, ".")) && !(t + 1 < to && is_punct(g, t + 1, "("))) {
            /* A new element of the MATCH's INSERT: by the key its map gives. */
            int dotted;
            dotted = t + 2 < to && is_punct(g, t + 1, ".") && name_of(g, t + 2, prop, NULL);
            status = put_fresh_read(g, o, var, dotted ? prop : NULL);
            if (status != DB_OK) return status;
            if (dotted) t += 2;
            continue;
        }
        if (g->toks[t].kind == T_IDENT && t + 3 < to && is_punct(g, t + 1, "(") && is_punct(g, t + 3, ")") &&
            name_of(g, t + 2, var, NULL) && find_path_var(g, var) &&
            (is_kw(g, t, "path_length") || is_kw(g, t, "length") || is_kw(g, t, "nodes") ||
             is_kw(g, t, "edges") || is_kw(g, t, "elements"))) {
            /* PATH_LENGTH(p), LENGTH(p): its edges; NODES, EDGES and
             * ELEMENTS: those elements' keys. */
            const path_t *pv;
            size_t i, edges;
            char text[32];
            pv = find_path_var(g, var);
            if ((is_kw(g, t, "path_length") || is_kw(g, t, "length")) && quantified_path(g, pv)) {
                i = (size_t)(pv - g->paths);
                sprintf(text, "gql_p%lu.gql_pl%lu", path_alias(g, i), (unsigned long)i);
                put(o, text);
            } else if (is_kw(g, t, "path_length") || is_kw(g, t, "length")) {
                for (i = pv->first, edges = 0; i < pv->first + pv->count; i++) edges += g->elems[i].edge != 0;
                sprintf(text, "%lu", (unsigned long)edges);
                put(o, text);
            } else {
                status = put_path_value(g, o, pv, is_kw(g, t, "nodes") ? 1 : is_kw(g, t, "edges") ? 2 : 0);
                if (status != DB_OK) return status;
            }
            t += 3;
            continue;
        }
        if ((g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) && name_of(g, t, var, NULL) &&
            !find_var(g, var) && find_path_var(g, var) && !(t > from && is_punct(g, t - 1, ".")) &&
            !(t + 1 < to && (is_punct(g, t + 1, "(") || is_punct(g, t + 1, ".")))) {
            status = put_path_value(g, o, find_path_var(g, var), 0);
            if (status != DB_OK) return status;
            continue;
        }
        if ((g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) && name_of(g, t, var, NULL) &&
            !find_var(g, var) && !find_let(g, var) && find_import(g, var) && !(t > from && is_punct(g, t - 1, ".")) &&
            !(t + 1 < to && is_punct(g, t + 1, "("))) {
            /* A name the part before NEXT returned: after changes, as the
             * MATCH's rows carry it into the binding. */
            char text[48];
            if (g->bound_mode == 1 || g->bound_mode == 2) {
                sprintf(text, "%s\"gql i%lu\"", g->bound_mode == 2 ? "\"gql binding\"." : "",
                        (unsigned long)(find_import(g, var) - g->imports));
                put(o, text);
                continue;
            }
            put(o, "gql_n.");
            put_quoted(o, var);
            continue;
        }
        if ((g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) && name_of(g, t, var, NULL) &&
            (e = find_var(g, var)) != NULL && !(t > from && is_punct(g, t - 1, "."))) {
            if (t + 2 < to && is_punct(g, t + 1, ".") && name_of(g, t + 2, prop, NULL)) {
                int done;
                status = column_for(g, var, prop, 0, &c);
                if (status != DB_OK) return status;
                done = 0;
                if (g->bound_mode == 2 && !g->bound_snapshot) {
                    status = put_changed(g, o, var, prop, c, &done);
                    if (status != DB_OK) return status;
                }
                if (!done) column_name(g, o, c);
                t += 2;
                continue;
            }
            if (!(t + 1 < to && is_punct(g, t + 1, "("))) {
                char key[64];
                status = key_column(g, e, key);
                if (status == DB_OK) status = column_for(g, var, key, 1, &c);
                if (status != DB_OK) return status;
                column_name(g, o, c);
                continue;
            }
        }
        put_tok(g, o, t);
    }
    return DB_OK;
}

/* ---- parsing --------------------------------------------------------- */

static size_t skip_group(const gql_t *g, size_t t)
{
    int depth;
    depth = 0;
    for (; g->toks[t].kind != T_END; t++) {
        if (is_punct(g, t, "(") || is_punct(g, t, "[") || is_punct(g, t, "{")) depth++;
        else if (is_punct(g, t, ")") || is_punct(g, t, "]") || is_punct(g, t, "}")) {
            if (--depth == 0) return t + 1;
        }
    }
    return t;
}

/* Inside ( ) or [ ]: [var] [: label | IS label] [{k: v, ...}] [WHERE ...]. */
static db_status_t element(gql_t *g, size_t *t, int edge, const char *close)
{
    elem_t *e;
    size_t i;
    if (g->nelem == GQL_ELEMENTS) return fail(g, *t, "too many GQL pattern elements");
    e = &g->elems[g->nelem];
    memset(e, 0, sizeof(*e));
    e->edge = edge;
    e->inline_pair = -1;
    e->path = g->npath;
    if ((g->toks[*t].kind == T_IDENT && !is_kw(g, *t, "is") && !is_kw(g, *t, "where")) ||
        g->toks[*t].kind == T_QIDENT) {
        if (!name_of(g, *t, e->var, NULL)) return fail(g, *t, "name too long");
        (*t)++;
    } else {
        sprintf(e->var, "gql_%c%lu", edge ? 'e' : 'v', (unsigned long)g->nelem);
        e->generated = 1;
    }
    if (is_punct(g, *t, ":") || is_kw(g, *t, "is")) {
        int depth;
        (*t)++;
        /* A label, or an expression of them: | & ! % and parentheses. */
        e->label_at = *t;
        for (depth = 0;; (*t)++) {
            if (is_punct(g, *t, "(")) depth++;
            else if (is_punct(g, *t, ")") && depth) depth--;
            else if (!((g->toks[*t].kind == T_IDENT && !is_kw(g, *t, "where")) || g->toks[*t].kind == T_QIDENT ||
                       is_punct(g, *t, "|") || is_punct(g, *t, "&") || is_punct(g, *t, "!") ||
                       is_punct(g, *t, "%")) || (!depth && is_punct(g, *t, ")"))) break;
        }
        e->label_end = *t;
        if (e->label_end == e->label_at) return fail(g, *t, "expected a label");
        if (e->label_end == e->label_at + 1 && !is_punct(g, e->label_at, "%")) {
            if (!name_of(g, e->label_at, e->label, &e->label_quoted)) return fail(g, e->label_at, "expected a label");
            e->label_end = e->label_at;
        }
    }
    if (is_punct(g, *t, "{")) {
        (*t)++;
        while (!is_punct(g, *t, "}")) {
            if (e->pairs == GQL_PAIRS) return fail(g, *t, "too many properties in one map");
            e->pair_name[e->pairs] = *t;
            if (g->toks[*t].kind != T_IDENT && g->toks[*t].kind != T_QIDENT) return fail(g, *t, "expected a property");
            (*t)++;
            if (!is_punct(g, *t, ":")) return fail(g, *t, "expected : in a property map");
            (*t)++;
            if (g->toks[*t].kind != T_STRING && g->toks[*t].kind != T_NUMBER && g->toks[*t].kind != T_PARAM &&
                !is_kw(g, *t, "true") && !is_kw(g, *t, "false"))
                return fail(g, *t, "a property map takes literals or ?");
            e->pair_value[e->pairs++] = *t;
            (*t)++;
            if (is_punct(g, *t, ",")) (*t)++;
            else if (!is_punct(g, *t, "}")) return fail(g, *t, "expected , or } in a property map");
        }
        (*t)++;
    }
    if (is_kw(g, *t, "where")) {
        (*t)++;
        e->where_at = *t;
        i = *t;
        while (g->toks[i].kind != T_END && !is_punct(g, i, close)) {
            if (is_punct(g, i, "(") || is_punct(g, i, "[") || is_punct(g, i, "{")) i = skip_group(g, i);
            else i++;
        }
        e->where_end = i;
        *t = i;
    }
    if (!is_punct(g, *t, close)) return fail(g, *t, close[0] == ')' ? "expected ) after a vertex" : "expected ] after an edge");
    (*t)++;
    g->nelem++;
    return DB_OK;
}

static db_status_t path(gql_t *g, size_t *t)
{
    path_t *p;
    db_status_t status;
    if (g->npath == GQL_PATHS) return fail(g, *t, "too many GQL path patterns");
    p = &g->paths[g->npath];
    memset(p, 0, sizeof(*p));
    p->first = g->nelem;
    p->group = g->npath;
    /* p = ...: a path variable, the path's elements' keys in order. */
    if ((g->toks[*t].kind == T_IDENT || g->toks[*t].kind == T_QIDENT) && is_punct(g, *t + 1, "=")) {
        if (!name_of(g, *t, p->var, NULL)) return fail(g, *t, "name too long");
        *t += 2;
    }
    /* The prefix, as SQL/PGQ reads it: a search (ALL, ANY [k], ANY or ALL
     * SHORTEST, SHORTEST k [GROUP]), a mode (WALK, TRAIL, SIMPLE,
     * ACYCLIC) and PATH or PATHS, up to the path's first vertex. */
    p->prefix_at = p->prefix_end = *t;
    while (is_kw(g, *t, "any") || is_kw(g, *t, "all") || is_kw(g, *t, "shortest") || is_kw(g, *t, "walk") ||
           is_kw(g, *t, "trail") || is_kw(g, *t, "simple") || is_kw(g, *t, "acyclic") || is_kw(g, *t, "path") ||
           is_kw(g, *t, "paths") || is_kw(g, *t, "group") || is_kw(g, *t, "groups") ||
           (*t > p->prefix_at && g->toks[*t].kind == T_NUMBER)) {
        (*t)++;
        p->prefix_end = *t;
    }
    /* The path's variable may follow its prefix too (MATCH TRAIL p = ...). */
    if (!p->var[0] && p->prefix_end > p->prefix_at && (g->toks[*t].kind == T_IDENT || g->toks[*t].kind == T_QIDENT) &&
        is_punct(g, *t + 1, "=")) {
        if (!name_of(g, *t, p->var, NULL)) return fail(g, *t, "name too long");
        *t += 2;
    }
    for (;;) {
        if (!is_punct(g, *t, "(")) return fail(g, *t, "expected ( to start a vertex");
        (*t)++;
        status = element(g, t, 0, ")");
        if (status != DB_OK) return status;
        /* An edge: -[...]->, <-[...]-, -[...]-, or ->, <-, -. */
        {
            int direction;
            size_t at;
            at = *t;
            direction = 0;
            if (is_punct(g, *t, "<-")) direction = '<';
            else if (is_punct(g, *t, "-")) direction = '-';
            else if (is_punct(g, *t, "->")) direction = '>';
            else break;
            (*t)++;
            if (direction != '>' && is_punct(g, *t, "[")) {
                (*t)++;
                status = element(g, t, 1, "]");
                if (status != DB_OK) return status;
                if (direction == '<') {
                    if (!is_punct(g, *t, "-")) return fail(g, *t, "expected - after <-[...]");
                } else if (is_punct(g, *t, "->")) direction = '>';
                else if (!is_punct(g, *t, "-")) return fail(g, *t, "expected -> or - after -[...]");
                (*t)++;
            } else {
                elem_t *e;
                if (direction == '-' && is_punct(g, *t, ">")) { direction = '>'; (*t)++; }
                if (g->nelem == GQL_ELEMENTS) return fail(g, at, "too many GQL pattern elements");
                e = &g->elems[g->nelem++];
                memset(e, 0, sizeof(*e));
                e->edge = 1;
                e->inline_pair = -1;
                e->path = g->npath;
                sprintf(e->var, "gql_e%lu", (unsigned long)(g->nelem - 1));
                e->generated = 1;
            }
            g->elems[g->nelem - 1].direction = direction;
            if (is_punct(g, *t, "{")) {
                g->elems[g->nelem - 1].quant_at = *t;
                *t = skip_group(g, *t);
                g->elems[g->nelem - 1].quant_end = *t;
            } else if (is_punct(g, *t, "*") || is_punct(g, *t, "+")) {
                return fail(g, *t, "write a quantifier as {m,n}");
            }
        }
    }
    p->count = g->nelem - p->first;
    if (p->var[0]) {
        size_t i;
        for (i = 0; i < g->nelem; i++)
            if (!strcmp(g->elems[i].var, p->var)) return fail(g, *t, "a path variable names an element too");
    }
    g->npath++;
    return DB_OK;
}

/* Whether a path takes a quantified edge: its path variable's values
 * then come from its GRAPH_TABLE, which knows each path's steps
 * (ELEMENTS, NODES, EDGES and PATH_LENGTH of the variable there, as
 * gql_pe, gql_pn, gql_pd and gql_pl followed by the path's number). */
static int quantified_path(const gql_t *g, const path_t *p)
{
    size_t i;
    for (i = p->first; i < p->first + p->count; i++)
        if (g->elems[i].quant_end > g->elems[i].quant_at) return 1;
    return 0;
}

static const char *const path_functions[] = {"ELEMENTS", "NODES", "EDGES", "PATH_LENGTH"};
static const char path_suffixes[] = "endl";

static const path_t *find_path_var(const gql_t *g, const char *name)
{
    size_t i;
    for (i = 0; i < g->npath; i++)
        if (g->paths[i].var[0] && !strcmp(g->paths[i].var, name)) return &g->paths[i];
    return NULL;
}

/* A path variable's elements' keys as a JSON array: every element
 * (which 0), its vertices (1) or its edges (2). */
static db_status_t put_path_value(gql_t *g, out_t *o, const path_t *p, int which)
{
    size_t i, c, n;
    char key[64];
    db_status_t status;
    if (quantified_path(g, p)) {
        i = (size_t)(p - g->paths);
        sprintf(key, "gql_p%lu.gql_p%c%lu", path_alias(g, i), path_suffixes[which], (unsigned long)i);
        put(o, key);
        return DB_OK;
    }
    put(o, "JSON_ARRAY(");
    for (i = p->first, n = 0; i < p->first + p->count; i++) {
        if ((which == 1 && g->elems[i].edge) || (which == 2 && !g->elems[i].edge)) continue;
        status = key_column(g, &g->elems[i], key);
        if (status == DB_OK) status = column_for(g, g->elems[i].var, key, 1, &c);
        if (status != DB_OK) return status;
        if (n++) put(o, ", ");
        column_name(g, o, c);
    }
    put(o, ")");
    return DB_OK;
}

/* ---- labels ---------------------------------------------------------- */

static int label_eq(const char *stored, const elem_t *e)
{
    return e->label_quoted ? !strcmp(stored, e->label) : !ci_cmp(stored, e->label);
}

static size_t defs_of(const gql_t *g, int edge)
{
    return edge ? g->spec->edges : g->spec->vertices;
}

static const char *def_label(const gql_t *g, int edge, size_t i)
{
    return edge ? g->spec->edge[i].label : g->spec->vertex[i].label;
}

static const char *def_table(const gql_t *g, int edge, size_t i)
{
    return edge ? g->spec->edge[i].table : g->spec->vertex[i].table;
}

/* Whether table (of the element's kind) meets a label expression: names,
 * % (any label), !x, x & y, x | y and parentheses, ! binding tightest. */
static db_status_t label_or(gql_t *g, size_t *t, size_t end, int edge, const char *table, int *truth);

static db_status_t label_unary(gql_t *g, size_t *t, size_t end, int edge, const char *table, int *truth)
{
    char name[64];
    int quoted, known;
    size_t i;
    db_status_t status;
    if (*t >= end) return fail(g, *t, "expected a label");
    if (is_punct(g, *t, "!")) {
        (*t)++;
        status = label_unary(g, t, end, edge, table, truth);
        *truth = !*truth;
        return status;
    }
    if (is_punct(g, *t, "%")) {
        (*t)++;
        *truth = 1;
        return DB_OK;
    }
    if (is_punct(g, *t, "(")) {
        (*t)++;
        status = label_or(g, t, end, edge, table, truth);
        if (status != DB_OK) return status;
        if (*t >= end || !is_punct(g, *t, ")")) return fail(g, *t, "expected ) in a label expression");
        (*t)++;
        return DB_OK;
    }
    if (!name_of(g, *t, name, &quoted)) return fail(g, *t, "expected a label");
    (*t)++;
    *truth = known = 0;
    for (i = 0; i < defs_of(g, edge); i++) {
        if (quoted ? strcmp(def_label(g, edge, i), name) : ci_cmp(def_label(g, edge, i), name)) continue;
        known = 1;
        if (!strcmp(def_table(g, edge, i), table)) *truth = 1;
    }
    if (!known)
        return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, edge ? "unknown edge label" : "unknown vertex label");
    return DB_OK;
}

static db_status_t label_and(gql_t *g, size_t *t, size_t end, int edge, const char *table, int *truth)
{
    int other;
    db_status_t status;
    status = label_unary(g, t, end, edge, table, truth);
    while (status == DB_OK && *t < end && is_punct(g, *t, "&")) {
        (*t)++;
        status = label_unary(g, t, end, edge, table, &other);
        *truth = *truth && other;
    }
    return status;
}

static db_status_t label_or(gql_t *g, size_t *t, size_t end, int edge, const char *table, int *truth)
{
    int other;
    db_status_t status;
    status = label_and(g, t, end, edge, table, truth);
    while (status == DB_OK && *t < end && is_punct(g, *t, "|")) {
        (*t)++;
        status = label_and(g, t, end, edge, table, &other);
        *truth = *truth || other;
    }
    return status;
}

/* The definitions an element may take: its label's, its expression's
 * tables', or, with none, every table of its kind; a table with several
 * labels stands once, by its first. A bit per definition. */
static db_status_t element_defs(gql_t *g, const elem_t *e, unsigned int *mask)
{
    size_t i, j, t;
    int truth;
    db_status_t status;
    *mask = 0;
    if (e->label[0]) {
        for (i = 0; i < defs_of(g, e->edge); i++)
            if (label_eq(def_label(g, e->edge, i), e)) {
                *mask = 1u << i;
                return DB_OK;
            }
        return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, e->edge ? "unknown edge label" : "unknown vertex label");
    }
    for (i = 0; i < defs_of(g, e->edge); i++) {
        for (j = 0; j < i && strcmp(def_table(g, e->edge, j), def_table(g, e->edge, i)); j++) {}
        if (j < i) continue;
        truth = 1;
        if (e->label_end > e->label_at) {
            t = e->label_at;
            status = label_or(g, &t, e->label_end, e->edge, def_table(g, e->edge, i), &truth);
            if (status != DB_OK) return status;
            if (t != e->label_end) return fail(g, t, "unexpected text in a label expression");
        }
        if (truth) *mask |= 1u << i;
    }
    return DB_OK;
}

/* Whether the edge definition d joins vertex definitions l and r of the
 * elements around it, in the edge's direction. */
static int edge_fits(const gql_t *g, const elem_t *e, size_t d, size_t l, size_t r)
{
    const db_graph_edge_def_t *x;
    const char *lt, *rt;
    x = &g->spec->edge[d];
    lt = g->spec->vertex[l].table;
    rt = g->spec->vertex[r].table;
    if (e->direction != '<' && !strcmp(lt, x->src_table) && !strcmp(rt, x->dst_table)) return 1;
    if (e->direction != '>' && !strcmp(lt, x->dst_table) && !strcmp(rt, x->src_table)) return 1;
    return 0;
}

/* The definitions of path p's elements from element i on, chosen in
 * turn: one variable takes one definition, and an edge joins the
 * vertices beside it. Every complete choice is an arm of the path. */
static db_status_t choose(gql_t *g, size_t p, const unsigned int *masks, unsigned char *pick, size_t i)
{
    size_t d, j, first, end;
    elem_t *e;
    db_status_t status;
    first = g->paths[p].first;
    end = first + g->paths[p].count;
    if (i == end) {
        if (g->narms[p] == GQL_ARMS)
            return db_fail_state(g->db, "54000", DB_LIMIT, 0,
                                 "a path's labels allow more than 32 combinations: name more labels");
        memcpy(g->arm_def[p][g->narms[p]++], pick + first, g->paths[p].count);
        return DB_OK;
    }
    e = &g->elems[i];
    for (d = 0; d < defs_of(g, e->edge); d++) {
        if (!(masks[i] & (1u << d))) continue;
        for (j = first; j < i; j++)
            if (!strcmp(g->elems[j].var, e->var) && (g->elems[j].edge != e->edge || pick[j] != d)) break;
        if (j < i) continue;
        /* A vertex after an edge: the edge joins it to the one before. */
        if (!e->edge && i > first && !edge_fits(g, &g->elems[i - 1], pick[i - 1], pick[i - 2], d)) continue;
        pick[i] = (unsigned char)d;
        status = choose(g, p, masks, pick, i + 1);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* The path's arm a's labels written into its elements. */
static void use_arm(gql_t *g, size_t p, size_t a)
{
    size_t i;
    for (i = 0; i < g->paths[p].count; i++) {
        elem_t *e;
        e = &g->elems[g->paths[p].first + i];
        strcpy(e->label, def_label(g, e->edge, g->arm_def[p][a][i]));
        e->label_quoted = 1;
    }
}

/* Every element's label as stored. Written ones are checked; an
 * expression, or no label, allows each definition it matches that the
 * path's edges and variables let fit. A path's one assignment writes its
 * labels in; several make its arms (put_path), none a path of no rows.
 * Paths that share a variable join on its key and, where a label may
 * vary, on its label too. */
static db_status_t resolve_labels(gql_t *g)
{
    unsigned int masks[GQL_ELEMENTS];
    unsigned char pick[GQL_ELEMENTS];
    size_t i, p;
    db_status_t status;
    for (i = 0; i < g->nelem; i++) {
        status = element_defs(g, &g->elems[i], &masks[i]);
        if (status != DB_OK) return status;
    }
    memset(pick, 0, sizeof(pick));
    for (p = 0; p < g->npath; p++) {
        if (g->paths[p].count > GQL_PATH_ELEMENTS) return db_fail(g->db, DB_LIMIT, 0, "a GQL path is too long");
        g->narms[p] = 0;
        status = choose(g, p, masks, pick, g->paths[p].first);
        if (status != DB_OK) return status;
        if (!g->narms[p]) {
            /* No labels fit: the path has no rows, its elements a label
             * each for the names the query reads. */
            for (i = g->paths[p].first; i < g->paths[p].first + g->paths[p].count; i++) {
                strcpy(g->elems[i].label, def_label(g, g->elems[i].edge, 0));
                g->elems[i].label_quoted = 1;
            }
            continue;
        }
        use_arm(g, p, 0);
    }
    return DB_OK;
}

/* Whether a path's elements take one label each (it is a GRAPH_TABLE). */
static int one_arm(const gql_t *g, size_t p)
{
    return g->narms[p] == 1;
}

/* Whether path p's prefix searches (ANY, SHORTEST: anything but ALL)
 * while two of its arms can join the same pair of vertices: the search
 * keeps paths for each pair of end vertices, and each arm would keep its
 * own. */
static int searched_across_arms(const gql_t *g, size_t p)
{
    const path_t *path;
    size_t t, a, b, last;
    int searched;
    path = &g->paths[p];
    for (t = path->prefix_at, searched = 0; t < path->prefix_end; t++)
        if (is_kw(g, t, "any") || is_kw(g, t, "shortest")) searched = 1;
    if (!searched || path->count == 0) return 0;
    last = path->count - 1;
    for (a = 0; a < g->narms[p]; a++)
        for (b = a + 1; b < g->narms[p]; b++)
            if (g->arm_def[p][a][0] == g->arm_def[p][b][0] && g->arm_def[p][a][last] == g->arm_def[p][b][last])
                return 1;
    return 0;
}

/* ---- the SQL --------------------------------------------------------- */

static int single_value(const gql_t *g, size_t t)
{
    return g->toks[t].kind == T_STRING || g->toks[t].kind == T_NUMBER || g->toks[t].kind == T_PARAM;
}

/* A vertex's WHERE of the form var.prop = value, as GRAPH_TABLE takes. */
static int simple_where(const gql_t *g, const elem_t *e)
{
    char var[64];
    return e->where_end == e->where_at + 5 && name_of(g, e->where_at, var, NULL) && !strcmp(var, e->var) &&
           is_punct(g, e->where_at + 1, ".") && (g->toks[e->where_at + 2].kind == T_IDENT ||
                                                 g->toks[e->where_at + 2].kind == T_QIDENT) &&
           is_punct(g, e->where_at + 3, "=") && single_value(g, e->where_at + 4);
}

static void put_element(gql_t *g, out_t *o, elem_t *e)
{
    put_quoted(o, e->var);
    put(o, " IS ");
    put_quoted(o, e->label);
    /* An arm of a union filters outside its pattern (put_source). */
    if (e->edge || !one_arm(g, e->path)) return;
    if (e->pairs && single_value(g, e->pair_value[0]) && (!e->where_end || e->pair_value[0] < e->where_at)) {
        e->inline_pair = 0;
        put(o, " WHERE ");
        put_quoted(o, e->var);
        put(o, ".");
        put_tok(g, o, e->pair_name[0]);
        put(o, " = ");
        put_tok(g, o, e->pair_value[0]);
    } else if (e->where_end && simple_where(g, e)) {
        size_t t;
        e->inline_where = 1;
        put(o, " WHERE ");
        put_quoted(o, e->var);
        for (t = e->where_at + 1; t < e->where_end; t++) {
            if (t == e->where_at + 3) put(o, " ");
            put_tok(g, o, t);
            if (t == e->where_at + 3) put(o, " ");
        }
    }
}

/* A string literal. */
static void put_literal(out_t *o, const char *text)
{
    put(o, "'");
    for (; *text; text++) {
        if (*text == '\'') put(o, "''");
        else put_n(o, text, 1);
    }
    put(o, "'");
}

static void graph_table(gql_t *g, out_t *o, size_t p, const char *alias)
{
    path_t *path;
    elem_t *e;
    size_t i, t, n;
    char text[64];
    path = &g->paths[p];
    put(o, "GRAPH_TABLE (");
    put(o, g->graph);
    put(o, " MATCH ");
    if (path->var[0] && quantified_path(g, path)) {
        put_quoted(o, path->var);
        put(o, " = ");
    }
    for (t = path->prefix_at; t < path->prefix_end; t++) {
        put_tok(g, o, t);
        put(o, " ");
    }
    for (i = path->first; i < path->first + path->count; i++) {
        e = &g->elems[i];
        if (!e->edge) {
            put(o, "(");
            put_element(g, o, e);
            put(o, ")");
            continue;
        }
        put(o, e->direction == '<' ? "<-[" : "-[");
        put_element(g, o, e);
        put(o, e->direction == '>' ? "]->" : "]-");
        for (t = e->quant_at; t < e->quant_end; t++) put_tok(g, o, t);
    }
    put(o, " COLUMNS (");
    for (i = n = 0; i < g->ncolumn; i++) {
        char key[64];
        if (g->columns[i].path != p || (g->naming == 2 && !column_here(g, i))) continue;
        if (n++) put(o, ", ");
        put_quoted(o, g->columns[i].var);
        put(o, ".");
        if (g->columns[i].key && key_column(g, path_var(g, g->columns[i].var, p), key) == DB_OK) put_quoted(o, key);
        else put_quoted(o, g->columns[i].name);
        sprintf(text, " AS gql_c%lu", (unsigned long)i);
        put(o, text);
    }
    for (i = 0; path->var[0] && quantified_path(g, path) && i < 4; i++) {
        if (n++) put(o, ", ");
        put(o, path_functions[i]);
        put(o, "(");
        put_quoted(o, path->var);
        sprintf(text, ") AS gql_p%c%lu", path_suffixes[i], (unsigned long)p);
        put(o, text);
    }
    if (!n) {
        /* An arm that reads none of the columns still has rows: its first
         * vertex's key. */
        char key[64];
        e = &g->elems[path->first];
        if (key_column(g, e, key) == DB_OK) {
            put_quoted(o, e->var);
            put(o, ".");
            put_quoted(o, key);
            put(o, " AS gql_k");
        } else db_clear_error(g->db);
    }
    put(o, ")) AS ");
    put(o, alias);
}

/* Whether path p's element i is a variable another path names too. */
static int shared_var(const gql_t *g, size_t p, size_t i)
{
    size_t j;
    for (j = g->paths[p].first; j < i; j++)
        if (!strcmp(g->elems[j].var, g->elems[i].var)) return 0;
    for (j = 0; j < g->nelem; j++)
        if (g->elems[j].path != p && !strcmp(g->elems[j].var, g->elems[i].var)) return 1;
    return 0;
}

/* A path's rows: its GRAPH_TABLE, or with label alternatives a UNION ALL
 * of one per arm, each with every column of the path (NULL for a
 * property its labels lack) and each shared variable's label as gql_tN. */
static db_status_t put_path(gql_t *g, out_t *o, size_t p)
{
    size_t a, c, i, n;
    char text[64];
    if (one_arm(g, p)) {
        sprintf(text, "gql_p%lu", (unsigned long)p);
        graph_table(g, o, p, text);
        return DB_OK;
    }
    if (searched_across_arms(g, p))
        return db_fail_state(g->db, "0A000", DB_SYNTAX, g->toks[g->paths[p].prefix_at].at,
                             "a path search (ANY, SHORTEST) over label alternatives that can join the same two "
                             "vertices needs the labels written");
    put(o, "(");
    for (a = 0; a < g->narms[p] || (!a && !g->narms[p]); a++) {
        if (g->narms[p]) use_arm(g, p, a);
        g->naming = 2;
        if (a) put(o, " UNION ALL ");
        put(o, "SELECT ");
        for (c = n = 0; c < g->ncolumn; c++) {
            if (g->columns[c].path != p) continue;
            if (n++) put(o, ", ");
            if (g->narms[p] && column_here(g, c)) {
                sprintf(text, "gql_a.gql_c%lu", (unsigned long)c);
                put(o, text);
            } else put(o, "NULL");
            sprintf(text, " AS gql_c%lu", (unsigned long)c);
            put(o, text);
        }
        for (i = g->paths[p].first; i < g->paths[p].first + g->paths[p].count; i++) {
            if (!shared_var(g, p, i)) continue;
            if (n++) put(o, ", ");
            if (g->narms[p]) put_literal(o, g->elems[i].label);
            else put(o, "CAST(NULL AS TEXT)");
            sprintf(text, " AS gql_t%lu", (unsigned long)i);
            put(o, text);
        }
        for (i = 0; g->paths[p].var[0] && quantified_path(g, &g->paths[p]) && i < 4; i++) {
            if (n++) put(o, ", ");
            if (g->narms[p]) sprintf(text, "gql_a.gql_p%c%lu", path_suffixes[i], (unsigned long)p);
            else strcpy(text, "NULL");
            put(o, text);
            sprintf(text, " AS gql_p%c%lu", path_suffixes[i], (unsigned long)p);
            put(o, text);
        }
        if (g->narms[p]) {
            put(o, " FROM ");
            graph_table(g, o, p, "gql_a");
        } else put(o, " WHERE FALSE");
        g->naming = 0;
    }
    if (g->narms[p]) use_arm(g, p, 0);
    sprintf(text, ") AS gql_p%lu", (unsigned long)p);
    put(o, text);
    return DB_OK;
}

/* A shared variable's label in path p (its first element i there): its
 * one label as a literal, or the arm's column. */
static void put_label_of(gql_t *g, out_t *o, size_t p, size_t i)
{
    char text[64];
    size_t j;
    for (j = g->paths[p].first; j < i; j++)
        if (!strcmp(g->elems[j].var, g->elems[i].var)) { i = j; break; }
    if (one_arm(g, p)) {
        put_literal(o, g->elems[i].label);
        return;
    }
    sprintf(text, "gql_p%lu.gql_t%lu", path_alias(g, p), (unsigned long)i);
    put(o, text);
}

static size_t clause_end(const gql_t *g, size_t t)
{
    static const char *const stops[] = {"where", "return", "group", "order", "offset", "skip", "limit",
                                        "match", "optional", "next", "let", "filter", "union", "insert",
                                        "set", "remove", "delete", "detach", "nodetach", "except",
                                        "intersect", "otherwise"};
    size_t k;
    while (g->toks[t].kind != T_END && !is_punct(g, t, ";")) {
        if (is_punct(g, t, "(") || is_punct(g, t, "[") || is_punct(g, t, "{")) { t = skip_group(g, t); continue; }
        for (k = 0; k < sizeof(stops) / sizeof(stops[0]); k++)
            if (is_kw(g, t, stops[k])) return t;
        t++;
    }
    return t;
}

/* " FROM" the paths' GRAPH_TABLEs, joined on the keys of the variables
 * they share, and " WHERE" the conditions and the filters moved out of
 * the patterns. An OPTIONAL MATCH's path is left joined: its WHERE and
 * its moved filters go in the join's ON, so the rows before it stay. The
 * columns that extra's token ranges read are made first, since FROM
 * names them all. */
/* Path p's column of element a's key, made when it has none. */
static db_status_t path_key(gql_t *g, size_t a, size_t p, size_t *out)
{
    size_t c;
    for (c = 0; c < g->ncolumn; c++)
        if (g->columns[c].key && g->columns[c].path == p && !strcmp(g->columns[c].var, g->elems[a].var)) {
            if (out) *out = c;
            return DB_OK;
        }
    if (g->ncolumn == GQL_COLUMNS) return db_fail(g->db, DB_LIMIT, 0, "too many GQL columns");
    c = g->ncolumn++;
    strcpy(g->columns[c].var, g->elems[a].var);
    g->columns[c].name[0] = '\0';
    g->columns[c].key = 1;
    g->columns[c].path = p;
    if (out) *out = c;
    return DB_OK;
}

/* The outer condition (the WHEREs and FILTERs, the filters moved out of
 * the patterns) into cond, and each OPTIONAL MATCH path's into on[]. */
static db_status_t conditions(gql_t *g, out_t *cond, out_t *on)
{
    size_t i;
    int any_where;
    db_status_t status;
    any_where = 0;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < g->nwhere; i++) {
        if (any_where++) put(cond, " AND ");
        put(cond, "(");
        status = put_expr(g, cond, g->wheres[i].at, g->wheres[i].end);
        put(cond, ")");
    }
    for (i = 0; status == DB_OK && i < g->npath; i++) {
        if (!g->paths[i].optional || !g->paths[i].where_end) continue;
        put(&on[i], " AND (");
        status = put_expr(g, &on[i], g->paths[i].where_at, g->paths[i].where_end);
        put(&on[i], ")");
    }
    for (i = 0; status == DB_OK && i < g->nelem; i++) {
        elem_t *e;
        out_t *to;
        size_t c, k;
        e = &g->elems[i];
        to = g->paths[e->path].optional ? &on[e->path] : cond;
        /* The inline choice is made as paths are written: decide it now.
         * Arms of a union filter outside the patterns. */
        e->inline_pair = one_arm(g, e->path) && !e->edge && e->pairs && single_value(g, e->pair_value[0]) &&
                         (!e->where_end || e->pair_value[0] < e->where_at) ? 0 : -1;
        e->inline_where = one_arm(g, e->path) && !e->edge && e->inline_pair < 0 && e->where_end &&
                          simple_where(g, e);
        for (k = 0; status == DB_OK && k < e->pairs; k++) {
            char prop[64];
            if ((int)k == e->inline_pair) continue;
            if (e->quant_end > e->quant_at) {
                status = fail(g, e->pair_name[k], "filters on a quantified edge are not supported");
                break;
            }
            if (!name_of(g, e->pair_name[k], prop, NULL)) { status = fail(g, e->pair_name[k], "name too long"); break; }
            status = column_for(g, e->var, prop, 0, &c);
            if (status != DB_OK) break;
            if (to == cond) { if (any_where++) put(to, " AND "); }
            else put(to, " AND ");
            column_name(g, to, c);
            put(to, " = ");
            put_tok(g, to, e->pair_value[k]);
        }
        if (status == DB_OK && e->where_end && !e->inline_where) {
            if (e->quant_end > e->quant_at) {
                status = fail(g, e->where_at, "filters on a quantified edge are not supported");
                break;
            }
            if (to == cond) { if (any_where++) put(to, " AND "); }
            else put(to, " AND ");
            put(to, "(");
            status = put_expr(g, to, e->where_at, e->where_end);
            put(to, ")");
        }
    }
    return status;
}

/* " FROM" the paths' GRAPH_TABLEs, joined on the keys of the variables
 * they share, and " WHERE" the conditions and the filters moved out of
 * the patterns. An OPTIONAL MATCH's path is left joined: its WHERE and
 * its moved filters go in the join's ON, so the rows before it stay. The
 * columns that extra's token ranges read are made first, since FROM
 * names them all. A path with label alternatives is a UNION ALL of its
 * arms (put_path). */
static db_status_t put_source(gql_t *g, out_t *o, const range_t *extra, size_t nextra)
{
    size_t i, last, m;
    db_status_t status;
    out_t from, inner, cond, on[GQL_PATHS];
    memset(&cond, 0, sizeof(cond));
    cond.db = g->db;
    memset(on, 0, sizeof(on));
    for (i = 0; i < GQL_PATHS; i++) on[i].db = g->db;
    /* Read before FROM is written so its columns exist. */
    status = conditions(g, &cond, on);
    /* Each path after the first joins on the variables it shares: in its
     * OPTIONAL MATCH's derived table (inner) those it shares with that
     * MATCH's paths before it, in the ON of the table (from) the others. */
    memset(&from, 0, sizeof(from));
    from.db = g->db;
    memset(&inner, 0, sizeof(inner));
    inner.db = g->db;
    for (i = 1; status == DB_OK && i < g->npath; i++) {
        size_t a, b, joined, joined_in;
        for (a = g->paths[i].first, joined = joined_in = 0; a < g->paths[i].first + g->paths[i].count; a++) {
            for (b = 0; b < g->paths[i].first; b++) {
                char key[64];
                size_t left, right;
                out_t *to;
                if (strcmp(g->elems[a].var, g->elems[b].var)) continue;
                if (g->elems[a].edge != g->elems[b].edge) {
                    status = db_fail_state(g->db, "42601", DB_SYNTAX, 0, "a variable is a vertex or an edge");
                    break;
                }
                status = key_column(g, &g->elems[b], key);
                if (status == DB_OK) status = column_for(g, g->elems[b].var, key, 1, &left);
                if (status != DB_OK) break;
                if (g->ncolumn == GQL_COLUMNS) { status = db_fail(g->db, DB_LIMIT, 0, "too many GQL columns"); break; }
                right = g->ncolumn++;
                g->columns[right] = g->columns[left];
                g->columns[right].path = i;
                {
                    char text[64];
                    size_t pb;
                    to = &from;
                    if (g->paths[i].group != i && g->paths[g->columns[left].path].group == g->paths[i].group) {
                        to = &inner;
                        g->inside = g->paths[i].group + 1;
                        put(to, joined_in++ ? " AND " : "");
                    } else put(to, joined++ ? " AND " : "");
                    sprintf(text, "gql_p%lu.gql_c%lu = gql_p%lu.gql_c%lu", path_alias(g, g->columns[left].path),
                            (unsigned long)left, path_alias(g, i), (unsigned long)right);
                    put(to, text);
                    /* The same element: the same label too. */
                    pb = g->elems[b].path;
                    if (!one_arm(g, pb) || !one_arm(g, i)) {
                        put(to, " AND ");
                        put_label_of(g, to, pb, b);
                        put(to, " = ");
                        put_label_of(g, to, i, a);
                    } else if (strcmp(g->elems[a].label, g->elems[b].label)) put(to, " AND FALSE");
                    g->inside = 0;
                }
                /* Joined outside, the variable joins this OPTIONAL MATCH's
                 * earlier paths that have it inside too, so the derived
                 * table holds no product of them. */
                if (to == &from && g->paths[i].group != i) {
                    size_t b2, c1, c2;
                    char text[64];
                    for (b2 = g->paths[g->paths[i].group].first; b2 < g->paths[i].first; b2++)
                        if (!strcmp(g->elems[b2].var, g->elems[a].var)) break;
                    if (b2 < g->paths[i].first) {
                        status = path_key(g, b2, g->elems[b2].path, &c1);
                        if (status == DB_OK) status = path_key(g, a, i, &c2);
                        if (status != DB_OK) break;
                        sprintf(text, "%sgql_p%lu.gql_c%lu = gql_p%lu.gql_c%lu", joined_in++ ? " AND " : "",
                                (unsigned long)g->elems[b2].path, (unsigned long)c1, (unsigned long)i,
                                (unsigned long)c2);
                        put(&inner, text);
                    }
                }
                break;
            }
            if (status != DB_OK) break;
        }
        if (!joined) put(&from, "TRUE");
        put(&from, "\001");
        if (!joined_in) put(&inner, "TRUE");
        put(&inner, "\001");
    }
    /* Columns read by the clauses after WHERE exist before FROM is written. */
    {
        out_t scratch;
        memset(&scratch, 0, sizeof(scratch));
        scratch.db = g->db;
        for (i = 0; status == DB_OK && i < nextra; i++)
            if (extra[i].end > extra[i].at) status = put_expr(g, &scratch, extra[i].at, extra[i].end);
        db_free(g->db, scratch.text);
    }
    /* After NEXT: each path's key column of every element the part
     * before returned, to join on. */
    for (i = 0; status == DB_OK && i < g->npath; i++) {
        size_t a;
        for (a = g->paths[i].first; status == DB_OK && a < g->paths[i].first + g->paths[i].count; a++) {
            const import_t *im;
            im = find_import(g, g->elems[a].var);
            if (!im || !im->element) continue;
            status = path_key(g, a, i, NULL);
        }
    }
    /* A path with no column reads its first element's key. */
    for (i = 0; status == DB_OK && i < g->npath; i++) {
        size_t c, k;
        char key[64];
        for (k = 0; k < g->ncolumn && g->columns[k].path != i; k++) {}
        if (k < g->ncolumn) continue;
        status = key_column(g, &g->elems[g->paths[i].first], key);
        if (status == DB_OK && g->ncolumn == GQL_COLUMNS) status = db_fail(g->db, DB_LIMIT, 0, "too many GQL columns");
        if (status != DB_OK) break;
        c = g->ncolumn++;
        strcpy(g->columns[c].var, g->elems[g->paths[i].first].var);
        strcpy(g->columns[c].name, key);
        g->columns[c].key = 1;
        g->columns[c].path = i;
    }
    if (status == DB_OK) {
        const char *at, *in_at;
        put(o, " FROM ");
        if (g->input) {
            size_t k;
            put(o, "(");
            put(o, g->input);
            put(o, ") AS gql_n");
            for (k = 0; k < g->ninput_param; k++) note_param(o, g->input_params[k]);
        }
        at = from.text;
        in_at = inner.text;
        for (i = 0; i < g->npath && status == DB_OK; i = last) {
            char text[64];
            /* An OPTIONAL MATCH of several paths: one derived table of
             * their join, named as its first path, left joined as one. */
            for (last = i + 1; last < g->npath && g->paths[last].group == i; last++) {}
            if (i || g->input) put(o, g->paths[i].optional ? " LEFT JOIN " : " JOIN ");
            if (last == i + 1) {
                status = put_path(g, o, i);
                if (i) in_at = strchr(in_at, '\001') + 1;
            } else {
                put(o, "(SELECT ");
                for (m = i; m < last; m++) {
                    sprintf(text, "%sgql_p%lu.*", m > i ? ", " : "", (unsigned long)m);
                    put(o, text);
                }
                put(o, " FROM ");
                for (m = i; m < last && status == DB_OK; m++) {
                    if (m > i) put(o, " JOIN ");
                    status = put_path(g, o, m);
                    if (m > i) {
                        const char *end;
                        put(o, " ON ");
                        end = strchr(in_at, '\001');
                        put_n(o, in_at, (size_t)(end - in_at));
                    }
                    if (m) in_at = strchr(in_at, '\001') + 1;
                }
                sprintf(text, ") AS gql_p%lu", (unsigned long)i);
                put(o, text);
            }
            if (status != DB_OK) break;
            for (m = i; m < last && (i || g->input); m++) {
                size_t a, c;
                put(o, m > i ? " AND " : " ON ");
                if (m) {
                    const char *end;
                    end = strchr(at, '\001');
                    put_n(o, at, (size_t)(end - at));
                    at = end + 1;
                } else put(o, "TRUE");
                /* The elements the part before NEXT returned, by key. */
                for (a = g->paths[m].first; a < g->paths[m].first + g->paths[m].count; a++) {
                    const import_t *im;
                    im = find_import(g, g->elems[a].var);
                    if (!im || !im->element || path_key(g, a, m, &c) != DB_OK) continue;
                    put(o, " AND gql_n.");
                    put_quoted(o, im->name);
                    sprintf(text, " = gql_p%lu.gql_c%lu", path_alias(g, m), (unsigned long)c);
                    put(o, text);
                }
                if (on[m].size) put_out(o, &on[m], 0, on[m].size);
            }
        }
        if (cond.size && status == DB_OK) {
            put(o, " WHERE ");
            put_out(o, &cond, 0, cond.size);
        }
    }
    db_free(g->db, from.text);
    db_free(g->db, inner.text);
    db_free(g->db, cond.text);
    for (i = 0; i < GQL_PATHS; i++) db_free(g->db, on[i].text);
    return status;
}

/* The database's only property graph, as USE would name it. */
static db_status_t only_graph(gql_t *g, char *name)
{
    db_status_t status;
    out_t q;
    status = db_graph_only(g->db, name);
    if (status != DB_OK) return status;
    g->graph[0] = '\0';
    memset(&q, 0, sizeof(q));
    q.db = g->db;
    put_quoted(&q, name);
    if (q.failed || q.size >= sizeof(g->graph)) { db_free(g->db, q.text); return db_alloc_error(g->db); }
    strcpy(g->graph, q.text);
    db_free(g->db, q.text);
    status = db_graph_spec_get(g->db, name, &g->spec);
    if (status == DB_OK) strcpy(g->graph_name, name);
    return status;
}

/* ---- data-changing statements -----------------------------------------
 *
 *   [USE graph] INSERT pattern [, pattern ...]
 *   [USE graph] MATCH ... [WHERE ...] INSERT pattern [, ...]
 *                                   | SET var.prop = value [, ...]
 *                                   | REMOVE var.prop [, ...]
 *                                   | [DETACH | NODETACH] DELETE var [, ...]
 *
 * become one BEGIN ATOMIC block. The MATCH runs once, into the temporary
 * table "gql binding" (each variable's key, and each value that reads a
 * variable), as GQL's binding table; the change then reads that table:
 * an UPDATE or MERGE per variable SET, DELETEs (DETACH first deleting
 * the edges of the vertices it deletes, NODETACH refusing them with
 * G1001), INSERTs of each new vertex, then of each new edge, its ends
 * the keys bound or the new vertices' own. */

static int is_var_at(gql_t *g, size_t t, size_t from, size_t to)
{
    char var[64];
    return (g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) && name_of(g, t, var, NULL) &&
           find_var(g, var) != NULL && !(t > from && is_punct(g, t - 1, ".")) &&
           !(t + 1 < to && is_punct(g, t + 1, "(") && !is_punct(g, t + 1, "."));
}

/* Whether the value's tokens read a variable of the MATCH, a LET's
 * value (which reads them), or a name the part before NEXT returned. */
static int reads_vars(gql_t *g, size_t from, size_t to)
{
    size_t t;
    char var[64];
    for (t = from; t < to; t++) {
        if (is_var_at(g, t, from, to)) return 1;
        if ((g->toks[t].kind == T_IDENT || g->toks[t].kind == T_QIDENT) && name_of(g, t, var, NULL) &&
            (find_let(g, var) || find_import(g, var)) && !(t > from && is_punct(g, t - 1, ".")) &&
            !(t + 1 < to && (is_punct(g, t + 1, "(") || is_punct(g, t + 1, ".")))) return 1;
    }
    return 0;
}

/* A value's end: a , or ; at its depth, the } or ) it is inside, or at
 * its depth the word that starts the next clause (NEXT VALUE FOR is a
 * value's). */
static size_t value_end(const gql_t *g, size_t t)
{
    static const char *const stops[] = {"insert", "set", "remove", "delete", "detach", "nodetach", "return",
                                        "next", "match", "optional", "filter", "let", "union", "except",
                                        "intersect", "otherwise"};
    size_t k;
    int depth;
    for (depth = 0; g->toks[t].kind != T_END; t++) {
        if (is_punct(g, t, "(") || is_punct(g, t, "[") || is_punct(g, t, "{")) depth++;
        else if (is_punct(g, t, ")") || is_punct(g, t, "]") || is_punct(g, t, "}")) {
            if (!depth) break;
            depth--;
        } else if (!depth && (is_punct(g, t, ",") || is_punct(g, t, ";"))) break;
        else if (!depth && g->toks[t].kind == T_IDENT && !(is_kw(g, t, "next") && is_kw(g, t + 1, "value"))) {
            for (k = 0; k < sizeof(stops) / sizeof(stops[0]); k++)
                if (is_kw(g, t, stops[k])) return t;
        }
    }
    return t;
}

/* Inside ( ) or [ ] of an INSERT: [var] [: label | IS label] [{k: value, ...}]. */
static db_status_t fresh_element(gql_t *g, size_t *t, int edge, const char *close)
{
    fresh_t *f;
    if (g->nfresh == GQL_FRESH) return fail(g, *t, "too many elements to insert");
    f = &g->fresh[g->nfresh];
    memset(f, 0, sizeof(*f));
    f->edge = edge;
    if ((g->toks[*t].kind == T_IDENT && !is_kw(g, *t, "is")) || g->toks[*t].kind == T_QIDENT) {
        if (!name_of(g, *t, f->var, NULL)) return fail(g, *t, "name too long");
        (*t)++;
    }
    if (is_punct(g, *t, ":") || is_kw(g, *t, "is")) {
        (*t)++;
        if (!name_of(g, *t, f->label, &f->label_quoted)) return fail(g, *t, "expected a label");
        (*t)++;
        if (is_punct(g, *t, "&") || is_punct(g, *t, "|") || is_punct(g, *t, "!") || is_punct(g, *t, "%"))
            return fail(g, *t, "label expressions are not supported; name one label");
    }
    if (is_punct(g, *t, "{")) {
        (*t)++;
        while (!is_punct(g, *t, "}")) {
            if (f->pairs == GQL_PAIRS) return fail(g, *t, "too many properties in one map");
            if (g->toks[*t].kind != T_IDENT && g->toks[*t].kind != T_QIDENT) return fail(g, *t, "expected a property");
            f->name_at[f->pairs] = *t;
            (*t)++;
            if (!is_punct(g, *t, ":")) return fail(g, *t, "expected : in a property map");
            (*t)++;
            f->value_at[f->pairs] = *t;
            *t = value_end(g, *t);
            if (*t == f->value_at[f->pairs]) return fail(g, *t, "expected a value");
            f->value_end[f->pairs] = *t;
            f->column[f->pairs] = -1;
            f->pairs++;
            if (is_punct(g, *t, ",")) (*t)++;
            else if (!is_punct(g, *t, "}")) return fail(g, *t, "expected , or } in a property map");
        }
        (*t)++;
    }
    if (!is_punct(g, *t, close))
        return fail(g, *t, close[0] == ')' ? "expected ) after a vertex" : "expected ] after an edge");
    (*t)++;
    g->nfresh++;
    return DB_OK;
}

static db_status_t fresh_pattern(gql_t *g, size_t *t)
{
    db_status_t status;
    for (;;) {
        if (!is_punct(g, *t, "(")) return fail(g, *t, "expected ( to start a vertex");
        (*t)++;
        status = fresh_element(g, t, 0, ")");
        if (status != DB_OK) return status;
        if (is_punct(g, *t, "-") && is_punct(g, *t + 1, "[")) {
            *t += 2;
            status = fresh_element(g, t, 1, "]");
            if (status != DB_OK) return status;
            if (!is_punct(g, *t, "->")) return fail(g, *t, "an inserted edge has a direction: -[...]->");
            g->fresh[g->nfresh - 1].direction = '>';
            (*t)++;
        } else if (is_punct(g, *t, "<-") && is_punct(g, *t + 1, "[")) {
            *t += 2;
            status = fresh_element(g, t, 1, "]");
            if (status != DB_OK) return status;
            if (!is_punct(g, *t, "-")) return fail(g, *t, "expected - after <-[...]");
            g->fresh[g->nfresh - 1].direction = '<';
            (*t)++;
        } else if (is_punct(g, *t, "->") || is_punct(g, *t, "<-")) {
            if (g->nfresh == GQL_FRESH) return fail(g, *t, "too many elements to insert");
            memset(&g->fresh[g->nfresh], 0, sizeof(fresh_t));
            g->fresh[g->nfresh].edge = 1;
            g->fresh[g->nfresh].direction = is_punct(g, *t, "->") ? '>' : '<';
            g->nfresh++;
            (*t)++;
        } else if (is_punct(g, *t, "-")) {
            return fail(g, *t, "an inserted edge has a direction: -> or <-");
        } else return DB_OK;
    }
}

static const db_graph_vertex_def_t *vertex_def(const gql_t *g, const char *label)
{
    size_t i;
    for (i = 0; i < g->spec->vertices; i++)
        if (!strcmp(g->spec->vertex[i].label, label)) return &g->spec->vertex[i];
    return NULL;
}

static const db_graph_edge_def_t *edge_def(const gql_t *g, const char *label)
{
    size_t i;
    for (i = 0; i < g->spec->edges; i++)
        if (!strcmp(g->spec->edge[i].label, label)) return &g->spec->edge[i];
    return NULL;
}

/* A label as written, as the graph stores it. */
static int stored_label(const gql_t *g, int edge, char *label, int quoted)
{
    size_t i, n;
    n = edge ? g->spec->edges : g->spec->vertices;
    for (i = 0; i < n; i++) {
        const char *stored;
        stored = edge ? g->spec->edge[i].label : g->spec->vertex[i].label;
        if (quoted ? !strcmp(stored, label) : !ci_cmp(stored, label)) {
            strcpy(label, stored);
            return 1;
        }
    }
    return 0;
}

/* The table and key of an element variable of the MATCH. */
static db_status_t var_member(gql_t *g, const char *var, const char **table, const char **key, int *edge,
                              size_t *index)
{
    elem_t *e;
    e = find_var(g, var);
    if (!e) return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "a variable the MATCH does not bind");
    *index = (size_t)(e - g->elems);
    *edge = e->edge;
    if (e->edge) {
        const db_graph_edge_def_t *d;
        d = edge_def(g, e->label);
        if (!d) return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, "unknown graph label");
        *table = d->table;
        *key = d->id;
    } else {
        const db_graph_vertex_def_t *d;
        d = vertex_def(g, e->label);
        if (!d) return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, "unknown graph label");
        *table = d->table;
        *key = d->id;
    }
    return DB_OK;
}

static void put_key_name(out_t *o, size_t index)
{
    char text[32];
    sprintf(text, "\"gql k%lu\"", (unsigned long)index);
    put(o, text);
}

static void put_computed(out_t *o, int column)
{
    char text[32];
    sprintf(text, "\"gql x%d\"", column);
    put(o, text);
}

/* A drawn key: after a MATCH the binding's column (row.), else gql_kN. */
static void put_drawn(gql_t *g, out_t *o, const fresh_t *f, const char *row)
{
    char text[32];
    if (row) {
        put(o, row);
        put(o, ".");
        put_computed(o, f->drawn_column);
        return;
    }
    sprintf(text, "gql_k%lu", (unsigned long)(f - g->fresh));
    put(o, text);
}

/* name in regclass text: "schema"."name", quotes doubled. */
static void put_class_text(char *out, size_t room, const char *key)
{
    size_t i, n, schema;
    schema = db_schema_length(key);
    n = 0;
    for (i = 0; key[i] && n + 6 < room; i++) {
        if (i == 0 || (schema && i == schema + 1)) out[n++] = '"';
        if (schema && i == schema) {
            out[n++] = '"';
            out[n++] = '.';
            continue;
        }
        if (key[i] == '"') out[n++] = '"';
        if (key[i] == '\'') out[n++] = '\'';
        out[n++] = key[i];
    }
    out[n++] = '"';
    out[n] = '\0';
}

/* Whether new element f's key is drawn: its map gives none, and its key
 * column takes values from a sequence (an identity BY DEFAULT, or a
 * sequence default). */
static void draw_key(gql_t *g, fresh_t *f)
{
    const char *table, *key;
    db_table_t **found;
    const db_column_t *c;
    char name[200], text[64];
    size_t i, k;
    f->drawn = 0;
    if (f->bound || f->again) return;
    if (f->edge) {
        const db_graph_edge_def_t *d;
        d = edge_def(g, f->label);
        if (!d) return;
        table = d->table;
        key = d->id;
    } else {
        const db_graph_vertex_def_t *d;
        d = vertex_def(g, f->label);
        if (!d) return;
        table = d->table;
        key = d->id;
    }
    for (k = 0; k < f->pairs; k++) {
        char column[64];
        if (!name_of(g, f->name_at[k], text, NULL)) continue;
        if (db_graph_property_column(g->db, g->graph_name, f->edge, f->label, text, key, column) != DB_OK) {
            db_clear_error(g->db);
            continue;
        }
        if (!strcmp(column, key)) return;
    }
    found = (db_table_t **)ds_rh_map_get(&g->db->catalog, &table);
    if (!found) return;
    for (i = 0; i < ds_vec_size(&(*found)->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at(&(*found)->columns, i))->name, key)) break;
    if (i == ds_vec_size(&(*found)->columns)) return;
    c = (const db_column_t *)ds_vec_at(&(*found)->columns, i);
    name[0] = '\0';
    if ((*found)->identity && (*found)->identity_column == i && !(*found)->identity_always)
        db_identity_sequence_name(g->db, *found, name, sizeof(name));
    else if (c->clock_default == 2 && c->sequence && strlen(c->sequence) < sizeof(name)) strcpy(name, c->sequence);
    if (!name[0]) return;
    strcpy(f->draw, "NEXTVAL('");
    put_class_text(f->draw + 9, sizeof(f->draw) - 12, name);
    strcat(f->draw, "')");
    f->drawn = 1;
}

/* `IN (SELECT key FROM "gql binding")`, or through the vertex's own
 * table when the edge refers to another of its columns. */
static void put_bound_keys(out_t *o, size_t index, const char *table, const char *key, const char *referenced)
{
    put(o, " IN (SELECT ");
    if (strcmp(referenced, key)) {
        put_quoted(o, referenced);
        put(o, " FROM ");
        put_quoted(o, table);
        put(o, " WHERE ");
        put_quoted(o, key);
        put(o, " IN (SELECT ");
        put_key_name(o, index);
        put(o, " FROM \"gql binding\"))");
        return;
    }
    put_key_name(o, index);
    put(o, " FROM \"gql binding\")");
}

/* A value: in place, or its binding column. */
static db_status_t put_value(gql_t *g, out_t *o, size_t at, size_t end, int column, const char *row)
{
    if (column >= 0) {
        if (row) {
            put(o, row);
            put(o, ".");
        }
        put_computed(o, column);
        return DB_OK;
    }
    put(o, "(");
    put_expr(g, o, at, end);
    put(o, ")");
    return DB_OK;
}

/* The fresh vertex an edge's end is: the one before or after it. */
static fresh_t *end_vertex(gql_t *g, size_t edge, int after)
{
    fresh_t *v;
    size_t i;
    v = &g->fresh[after ? edge + 1 : edge - 1];
    if (!v->again) return v;
    for (i = 0; i < g->nfresh; i++)
        if (!g->fresh[i].edge && !g->fresh[i].again && !g->fresh[i].bound && !strcmp(g->fresh[i].var, v->var))
            return &g->fresh[i];
    return v;
}

/* The value of a fresh vertex's column, for an edge to it. A bound
 * vertex that is null (an OPTIONAL MATCH's) is no end: 22004. */
static db_status_t fresh_column_value(gql_t *g, out_t *o, fresh_t *v, const char *column, int match)
{
    const db_graph_vertex_def_t *d;
    size_t k;
    char prop[64], backing[64];
    db_status_t status;
    if (v->bound) {
        const char *table, *key;
        int edge;
        size_t index;
        status = var_member(g, v->var, &table, &key, &edge, &index);
        if (status != DB_OK) return status;
        put(o, "CASE WHEN \"gql m\".");
        put_key_name(o, index);
        put(o, " IS NULL THEN RAISE_ERROR('22004', 'an end of an edge to insert is null') ELSE ");
        if (!strcmp(column, key)) {
            put(o, "\"gql m\".");
            put_key_name(o, index);
        } else {
            put(o, "(SELECT ");
            put_quoted(o, column);
            put(o, " FROM ");
            put_quoted(o, table);
            put(o, " WHERE ");
            put_quoted(o, key);
            put(o, " = \"gql m\".");
            put_key_name(o, index);
            put(o, ")");
        }
        put(o, " END");
        return DB_OK;
    }
    d = vertex_def(g, v->label);
    for (k = 0; d && k < v->pairs; k++) {
        if (!name_of(g, v->name_at[k], prop, NULL)) continue;
        status = db_graph_property_column(g->db, g->graph_name, 0, v->label, prop, d->id, backing);
        if (status != DB_OK) return status;
        if (!strcmp(backing, column)) return put_value(g, o, v->value_at[k], v->value_end[k], v->column[k],
                                                       match ? "\"gql m\"" : NULL);
    }
    if (v->drawn && d && !strcmp(column, d->id)) {
        put_drawn(g, o, v, match ? "\"gql m\"" : NULL);
        return DB_OK;
    }
    return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "an edge to a new vertex needs the vertex's key property");
}

/* The labels of an INSERT's elements: written, or for an edge the only
 * one between its ends. */
static db_status_t fresh_labels(gql_t *g, int match)
{
    size_t i, j;
    for (i = 0; i < g->nfresh; i++) {
        fresh_t *f;
        f = &g->fresh[i];
        if (f->edge) continue;
        if (f->var[0] && match && find_var(g, f->var)) {
            elem_t *e;
            e = find_var(g, f->var);
            if (e->edge) return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "an edge variable where a vertex goes");
            if (f->label[0] || f->pairs)
                return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "a vertex the MATCH binds takes no label or "
                                     "properties in an INSERT");
            f->bound = 1;
            strcpy(f->label, e->label);
            continue;
        }
        for (j = 0; f->var[0] && j < i; j++)
            if (!g->fresh[j].edge && !strcmp(g->fresh[j].var, f->var)) break;
        if (f->var[0] && j < i) {
            if (f->label[0] || f->pairs)
                return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "a new vertex takes its label and properties once");
            f->again = 1;
            strcpy(f->label, g->fresh[j].label);
            f->bound = g->fresh[j].bound;
            continue;
        }
        if (f->label[0]) {
            if (!stored_label(g, 0, f->label, f->label_quoted))
                return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, "unknown vertex label");
        } else if (g->spec->vertices == 1) strcpy(f->label, g->spec->vertex[0].label);
        else return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "give a new vertex its label");
    }
    for (i = 0; i < g->nfresh; i++) {
        fresh_t *f, *a, *b;
        const char *source, *target;
        size_t found, pick;
        f = &g->fresh[i];
        if (!f->edge) continue;
        if (f->var[0] && match && find_var(g, f->var))
            return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "an INSERT makes new edges, not the MATCH's");
        a = end_vertex(g, i, 0);
        b = end_vertex(g, i, 1);
        source = vertex_def(g, f->direction == '>' ? a->label : b->label)->table;
        target = vertex_def(g, f->direction == '>' ? b->label : a->label)->table;
        if (f->label[0]) {
            const db_graph_edge_def_t *d;
            if (!stored_label(g, 1, f->label, f->label_quoted))
                return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, "unknown edge label");
            d = edge_def(g, f->label);
            if (strcmp(d->src_table, source) || strcmp(d->dst_table, target))
                return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "the edge's label joins other vertex labels");
            continue;
        }
        for (j = found = pick = 0; j < g->spec->edges; j++)
            if (!strcmp(g->spec->edge[j].src_table, source) && !strcmp(g->spec->edge[j].dst_table, target)) {
                found++;
                pick = j;
            }
        if (found != 1) return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "cannot tell an edge's label: give it one");
        strcpy(f->label, g->spec->edge[pick].label);
    }
    return DB_OK;
}

/* Whether a change of the statement writes rows of the table: a SET or
 * REMOVE of a property, a DELETE, the edges a DETACH DELETE deletes. */
static int table_touched(gql_t *g, const char *table)
{
    size_t k, i, j, index;
    const char *t, *key;
    int edge;
    for (k = 0; k < g->nclause; k++) {
        const clause_t *cl;
        cl = &g->clauses[k];
        if (cl->verb == 'I') continue;
        for (i = cl->from; i < cl->to; i++) {
            if (var_member(g, g->changes[i].var, &t, &key, &edge, &index) != DB_OK) {
                db_clear_error(g->db);
                continue;
            }
            if (!strcmp(t, table)) return 1;
            if (cl->verb != 'D' || !cl->detach || edge) continue;
            for (j = 0; j < g->spec->edges; j++)
                if (!strcmp(g->spec->edge[j].table, table) &&
                    (!strcmp(g->spec->edge[j].src_table, t) || !strcmp(g->spec->edge[j].dst_table, t))) return 1;
        }
    }
    return 0;
}

/* After a MATCH's changes, var.prop of an element whose table they
 * write: its row as they left it, read again by key, or as the MATCH
 * found it when they deleted it. */
static db_status_t put_changed(gql_t *g, out_t *o, const char *var, const char *prop, size_t c, int *done)
{
    const char *table, *key;
    char column[64], text[32];
    int edge;
    size_t index;
    db_status_t status;
    *done = 0;
    status = var_member(g, var, &table, &key, &edge, &index);
    if (status != DB_OK) return status;
    if (!table_touched(g, table)) return DB_OK;
    if (db_graph_property_column(g->db, g->graph_name, edge, g->elems[index].label, prop, key, column) != DB_OK) {
        /* No column of its own: as the MATCH found it. */
        db_clear_error(g->db);
        return DB_OK;
    }
    g->bound_read[index] = g->bound_key[index] = 1;
    sprintf(text, "\"gql r%lu\".", (unsigned long)index);
    put(o, "CASE WHEN ");
    put(o, text);
    put_quoted(o, key);
    put(o, " IS NULL THEN ");
    column_name(g, o, c);
    put(o, " ELSE ");
    put(o, text);
    put_quoted(o, column);
    put(o, " END");
    *done = 1;
    return DB_OK;
}

/* The pair of new element f's property map that gives its key, or -1;
 * its table and key column in *table and *key. */
static int fresh_key_pair(gql_t *g, const fresh_t *f, const char **table, const char **key)
{
    size_t k;
    char name[64], column[64];
    if (f->edge) {
        const db_graph_edge_def_t *d;
        d = edge_def(g, f->label);
        if (!d) return -1;
        *table = d->table;
        *key = d->id;
    } else {
        const db_graph_vertex_def_t *d;
        d = vertex_def(g, f->label);
        if (!d) return -1;
        *table = d->table;
        *key = d->id;
    }
    for (k = 0; k < f->pairs; k++) {
        if (!name_of(g, f->name_at[k], name, NULL)) continue;
        if (db_graph_property_column(g->db, g->graph_name, f->edge, f->label, name, *key, column) != DB_OK) {
            db_clear_error(g->db);
            continue;
        }
        if (!strcmp(column, *key)) return (int)k;
    }
    return -1;
}

/* After a MATCH's INSERT, a RETURN's new element var (its key) or
 * var.prop (its row read again by that key, "gql fN"): the key is the
 * one its property map gives, a value of the binding. */
static db_status_t put_fresh_read(gql_t *g, out_t *o, const char *var, const char *prop)
{
    const char *table, *key;
    char column[64], text[32];
    size_t i;
    int k;
    db_status_t status;
    for (i = 0; i < g->nfresh; i++)
        if (!g->fresh[i].bound && !g->fresh[i].again && !strcmp(g->fresh[i].var, var)) break;
    if (i == g->nfresh) return db_fail_state(g->db, "42703", DB_NOT_FOUND, 0, "unknown GQL variable");
    k = fresh_key_pair(g, &g->fresh[i], &table, &key);
    if (k < 0 && !g->fresh[i].drawn)
        return db_fail_state(g->db, "0A000", DB_SYNTAX, 0,
                             "a RETURN after a MATCH reads a new element by its key: give the key in its "
                             "property map");
    if (!prop && k < 0) {
        put_drawn(g, o, &g->fresh[i], "\"gql binding\"");
        return DB_OK;
    }
    if (!prop) return put_value(g, o, g->fresh[i].value_at[k], g->fresh[i].value_end[k], g->fresh[i].column[k],
                                "\"gql binding\"");
    status = db_graph_property_column(g->db, g->graph_name, g->fresh[i].edge, g->fresh[i].label, prop, key, column);
    if (status != DB_OK) return status;
    g->fresh_read[i] = 1;
    sprintf(text, "\"gql f%lu\".", (unsigned long)i);
    put(o, text);
    put_quoted(o, column);
    return DB_OK;
}

/* A variable only an INSERT of the statement names. */
static int fresh_named(const gql_t *g, const char *var)
{
    size_t i;
    for (i = 0; i < g->nfresh; i++)
        if (!g->fresh[i].bound && g->fresh[i].var[0] && !strcmp(g->fresh[i].var, var)) return 1;
    return 0;
}

/* The new element a variable of INSERTs alone names, or -1. */
static int first_fresh(const gql_t *g, const char *var)
{
    size_t i;
    for (i = 0; i < g->nfresh; i++)
        if (!g->fresh[i].again && g->fresh[i].var[0] && !strcmp(g->fresh[i].var, var)) return (int)i;
    return -1;
}

/* A change's statement: in a block, ended by "; "; after a MATCH whose
 * RETURN follows, a delta table of the RETURN's FROM, which runs before
 * the RETURN reads a row and joins none (on the binding's NULL). */
static void begin_change(gql_t *g, out_t *o, int old)
{
    if (g->bound_mode == 2) put(o, old ? " LEFT JOIN OLD TABLE (" : " LEFT JOIN FINAL TABLE (");
    else if (g->bound_mode == 3) put(o, g->ndelta ? " CROSS JOIN FINAL TABLE (" : " FINAL TABLE (");
}

static void end_change(gql_t *g, out_t *o, const char *key)
{
    char text[64];
    if (g->bound_mode == 3) {
        /* INSERTs alone: one row each. */
        sprintf(text, ") AS \"gql d%lu\"", (unsigned long)g->ndelta++);
        put(o, text);
        return;
    }
    if (g->bound_mode != 2) {
        put(o, "; ");
        return;
    }
    sprintf(text, ") AS \"gql d%lu\" ON \"gql d%lu\".", (unsigned long)g->ndelta, (unsigned long)g->ndelta);
    put(o, text);
    put_quoted(o, key);
    put(o, " = \"gql binding\".\"gql z\"");
    g->ndelta++;
}

/* The labels SET and REMOVE cannot change: a column of the binding for
 * each, G2000 in each row that binds its element (not a null one). */
static db_status_t put_relabels(gql_t *g, out_t *o, size_t *n)
{
    size_t i, c;
    char key[64], text[200];
    db_status_t status;
    for (i = 0; i < g->nrelabel; i++) {
        const relabel_t *r;
        const elem_t *e;
        r = &g->relabels[i];
        e = &g->elems[r->elem];
        status = key_column(g, e, key);
        if (status == DB_OK) status = column_for(g, e->var, key, 1, &c);
        if (status != DB_OK) return status;
        if ((*n)++) put(o, ", ");
        put(o, "CASE WHEN ");
        column_name(g, o, c);
        put(o, " IS NOT NULL THEN RAISE_ERROR('G2000', ");
        sprintf(text, r->verb == 'S' ? "graph type violation: a %s %s cannot also be %s"
                                     : "graph type violation: a %s %s cannot lose its label %s",
                e->label, e->edge ? "edge" : "vertex", r->label);
        put_literal(o, text);
        sprintf(text, ") END AS \"gql g%lu\"", (unsigned long)i);
        put(o, text);
    }
    return DB_OK;
}

/* The binding's columns: each variable's key and each value that reads
 * a variable, as written in the GQL. */
static db_status_t put_binding_list(gql_t *g, out_t *o)
{
    size_t i, k, n, index;
    unsigned char keyed[GQL_ELEMENTS];
    db_status_t status;
    memset(keyed, 0, sizeof(keyed));
    n = 0;
    for (i = 0; i < g->nchange; i++) {
        const char *table, *key;
        int edge;
        status = var_member(g, g->changes[i].var, &table, &key, &edge, &index);
        if (status != DB_OK) return status;
        keyed[index] = 1;
    }
    for (i = 0; i < g->nfresh; i++)
        if (g->fresh[i].bound) {
            const char *table, *key;
            int edge;
            status = var_member(g, g->fresh[i].var, &table, &key, &edge, &index);
            if (status != DB_OK) return status;
            keyed[index] = 1;
        }
    for (i = 0; i < g->nelem; i++) {
        size_t c;
        char key[64];
        if (!keyed[i]) continue;
        status = key_column(g, &g->elems[i], key);
        if (status == DB_OK) status = column_for(g, g->elems[i].var, key, 1, &c);
        if (status != DB_OK) return status;
        if (n++) put(o, ", ");
        column_name(g, o, c);
        put(o, " AS ");
        put_key_name(o, i);
    }
    for (i = 0; i < g->nchange; i++) {
        change_t *c;
        c = &g->changes[i];
        if (c->value_end == c->value_at || !reads_vars(g, c->value_at, c->value_end)) continue;
        c->column = (int)g->computed++;
        if (n++) put(o, ", ");
        put(o, "(");
        status = put_expr(g, o, c->value_at, c->value_end);
        if (status != DB_OK) return status;
        put(o, ") AS ");
        put_computed(o, c->column);
    }
    for (i = 0; i < g->nfresh; i++)
        for (k = 0; k < g->fresh[i].pairs; k++) {
            fresh_t *f;
            f = &g->fresh[i];
            if (!reads_vars(g, f->value_at[k], f->value_end[k])) continue;
            f->column[k] = (int)g->computed++;
            if (n++) put(o, ", ");
            put(o, "(");
            status = put_expr(g, o, f->value_at[k], f->value_end[k]);
            if (status != DB_OK) return status;
            put(o, ") AS ");
            put_computed(o, f->column[k]);
        }
    /* Keys drawn for the new elements, one for each binding. */
    for (i = 0; i < g->nfresh; i++)
        if (g->fresh[i].drawn) {
            g->fresh[i].drawn_column = (int)g->computed++;
            if (n++) put(o, ", ");
            put(o, g->fresh[i].draw);
            put(o, " AS ");
            put_computed(o, g->fresh[i].drawn_column);
        }
    status = put_relabels(g, o, &n);
    if (status != DB_OK) return status;
    if (!n) put(o, "1 AS \"gql one\"");
    return DB_OK;
}

/* SET and REMOVE: per variable, an UPDATE of its rows, or a MERGE when a
 * value reads the binding. */
static db_status_t put_sets(gql_t *g, out_t *o, const clause_t *cl)
{
    size_t i, j, index;
    unsigned char done[GQL_CHANGES];
    db_status_t status;
    memset(done, 0, sizeof(done));
    for (i = cl->from; i < cl->to; i++) {
        const char *table, *key;
        int edge, merge, n;
        char column[64];
        if (done[i]) continue;
        status = var_member(g, g->changes[i].var, &table, &key, &edge, &index);
        if (status != DB_OK) return status;
        for (j = i, merge = 0; j < cl->to; j++)
            if (!strcmp(g->changes[j].var, g->changes[i].var) && g->changes[j].column >= 0) merge = 1;
        begin_change(g, o, 0);
        if (merge) {
            put(o, "MERGE INTO ");
            put_quoted(o, table);
            put(o, " USING (SELECT DISTINCT ");
            put_key_name(o, index);
            for (j = i; j < cl->to; j++)
                if (!strcmp(g->changes[j].var, g->changes[i].var) && g->changes[j].column >= 0) {
                    put(o, ", ");
                    put_computed(o, g->changes[j].column);
                }
            put(o, " FROM \"gql binding\") AS \"gql m\" ON ");
            put_quoted(o, table);
            put(o, ".");
            put_quoted(o, key);
            put(o, " = \"gql m\".");
            put_key_name(o, index);
            put(o, " WHEN MATCHED THEN UPDATE SET ");
        } else {
            put(o, "UPDATE ");
            put_quoted(o, table);
            put(o, " SET ");
        }
        for (j = i, n = 0; j < cl->to; j++) {
            change_t *c;
            c = &g->changes[j];
            if (strcmp(c->var, g->changes[i].var)) continue;
            done[j] = 1;
            status = db_graph_property_column(g->db, g->graph_name, edge, find_var(g, c->var)->label, c->prop, key,
                                              column);
            if (status != DB_OK) return status;
            if (!strcmp(column, key))
                return db_fail_state(g->db, "0A000", DB_SYNTAX, 0, "a key property cannot change");
            if (n++) put(o, ", ");
            put_quoted(o, column);
            put(o, " = ");
            if (c->value_end == c->value_at) put(o, "NULL");
            else put_value(g, o, c->value_at, c->value_end, c->column, "\"gql m\"");
        }
        if (!merge) {
            put(o, " WHERE ");
            put_quoted(o, key);
            put_bound_keys(o, index, table, key, key);
        }
        end_change(g, o, key);
    }
    return DB_OK;
}

/* DELETE: the edges named, then the vertices', after their edges went
 * (DETACH) or were found to be none (NODETACH). After a MATCH whose
 * RETURN follows, each is a delta table and NODETACH's check is the
 * vertices' DELETE's: RAISE_ERROR when one has an edge. */
static void put_edges_of(out_t *o, const db_graph_edge_def_t *d, size_t index, const char *table, const char *key)
{
    int from, to;
    from = !strcmp(d->src_table, table);
    to = !strcmp(d->dst_table, table);
    if (from) {
        put_quoted(o, d->src);
        put_bound_keys(o, index, table, key, d->src_id);
    }
    if (from && to) put(o, " OR ");
    if (to) {
        put_quoted(o, d->dst);
        put_bound_keys(o, index, table, key, d->dst_id);
    }
}

static db_status_t put_deletes(gql_t *g, out_t *o, const clause_t *cl)
{
    size_t i, j, index;
    int pass, checks;
    out_t check;
    db_status_t status;
    memset(&check, 0, sizeof(check));
    check.db = g->db;
    for (pass = 0; pass < 2; pass++)
        for (i = cl->from; i < cl->to; i++) {
            const char *table, *key;
            int edge;
            status = var_member(g, g->changes[i].var, &table, &key, &edge, &index);
            if (status != DB_OK) {
                db_free(g->db, check.text);
                return status;
            }
            if (edge != !pass) continue;
            check.size = 0;
            for (j = checks = 0; !edge && j < g->spec->edges; j++) {
                const db_graph_edge_def_t *d;
                d = &g->spec->edge[j];
                if (strcmp(d->src_table, table) && strcmp(d->dst_table, table)) continue;
                if (cl->detach) {
                    begin_change(g, o, 1);
                    put(o, "DELETE FROM ");
                    put_quoted(o, d->table);
                    put(o, " WHERE ");
                    put_edges_of(o, d, index, table, key);
                    end_change(g, o, d->id);
                } else if (g->bound_mode == 2) {
                    put(&check, checks++ ? " OR EXISTS (SELECT 1 FROM " : "EXISTS (SELECT 1 FROM ");
                    put_quoted(&check, d->table);
                    put(&check, " WHERE ");
                    put_edges_of(&check, d, index, table, key);
                    put(&check, ")");
                } else {
                    put(o, "IF EXISTS (SELECT 1 FROM ");
                    put_quoted(o, d->table);
                    put(o, " WHERE ");
                    put_edges_of(o, d, index, table, key);
                    put(o, ") THEN SIGNAL SQLSTATE 'G1001' SET MESSAGE_TEXT = "
                           "'a vertex to delete has edges: DETACH DELETE deletes them'; END IF; ");
                }
            }
            begin_change(g, o, 1);
            put(o, "DELETE FROM ");
            put_quoted(o, table);
            put(o, " WHERE ");
            put_quoted(o, key);
            put_bound_keys(o, index, table, key, key);
            if (checks) {
                put(o, " AND CASE WHEN ");
                put_n(o, check.text, check.size);
                put(o, " THEN RAISE_ERROR('G1001', 'a vertex to delete has edges: DETACH DELETE deletes them') "
                       "ELSE TRUE END");
            }
            end_change(g, o, key);
        }
    db_free(g->db, check.text);
    return check.failed ? db_alloc_error(g->db) : DB_OK;
}

/* INSERT: each new vertex, then each new edge. */
static db_status_t put_inserts(gql_t *g, out_t *o, int match, const clause_t *cl)
{
    size_t i, k;
    int pass;
    db_status_t status;
    for (pass = 0; pass < 2; pass++)
        for (i = cl->from; i < cl->to; i++) {
            fresh_t *f;
            const char *table, *key;
            char column[64], prop[64];
            size_t n;
            f = &g->fresh[i];
            if (f->edge != pass || (!f->edge && (f->bound || f->again))) continue;
            if (f->edge) {
                const db_graph_edge_def_t *d;
                d = edge_def(g, f->label);
                table = d->table;
                key = d->id;
            } else {
                const db_graph_vertex_def_t *d;
                d = vertex_def(g, f->label);
                table = d->table;
                key = d->id;
            }
            begin_change(g, o, 0);
            put(o, "INSERT INTO ");
            put_quoted(o, table);
            if (!f->pairs && !f->edge && !match && !f->drawn) {
                put(o, " DEFAULT VALUES");
                end_change(g, o, key);
                continue;
            }
            if (!f->pairs && !f->edge && !f->drawn)
                return db_fail_state(g->db, "42601", DB_SYNTAX, 0, "give the new vertex a property");
            put(o, " (");
            n = 0;
            if (f->drawn) {
                put_quoted(o, key);
                n++;
            }
            for (k = 0; k < f->pairs; k++) {
                if (!name_of(g, f->name_at[k], prop, NULL)) return fail(g, f->name_at[k], "name too long");
                status = db_graph_property_column(g->db, g->graph_name, f->edge, f->label, prop, key, column);
                if (status != DB_OK) return status;
                if (n++) put(o, ", ");
                put_quoted(o, column);
            }
            if (f->edge) {
                const db_graph_edge_def_t *d;
                d = edge_def(g, f->label);
                if (n++) put(o, ", ");
                put_quoted(o, d->src);
                put(o, ", ");
                put_quoted(o, d->dst);
            }
            put(o, match ? ") SELECT " : ") VALUES (");
            n = 0;
            if (f->drawn) {
                put_drawn(g, o, f, match ? "\"gql m\"" : NULL);
                n++;
            }
            for (k = 0; k < f->pairs; k++) {
                if (n++) put(o, ", ");
                status = put_value(g, o, f->value_at[k], f->value_end[k], f->column[k], match ? "\"gql m\"" : NULL);
                if (status != DB_OK) return status;
            }
            if (f->edge) {
                const db_graph_edge_def_t *d;
                fresh_t *source, *target;
                d = edge_def(g, f->label);
                source = end_vertex(g, i, f->direction == '<');
                target = end_vertex(g, i, f->direction == '>');
                if (n++) put(o, ", ");
                status = fresh_column_value(g, o, source, d->src_id, match);
                if (status != DB_OK) return status;
                put(o, ", ");
                status = fresh_column_value(g, o, target, d->dst_id, match);
                if (status != DB_OK) return status;
            }
            put(o, match ? " FROM \"gql binding\" AS \"gql m\"" : ")");
            end_change(g, o, key);
        }
    return DB_OK;
}

static db_status_t put_return(gql_t *g, out_t *o, size_t t, size_t stop, size_t *next_at);
static db_status_t return_after_changes(gql_t *g, out_t *o, size_t t, size_t stop);
static db_status_t return_after_inserts(gql_t *g, out_t *o, size_t t, size_t stop);

static int change_word(gql_t *g, size_t t)
{
    return is_kw(g, t, "insert") || is_kw(g, t, "set") || is_kw(g, t, "remove") || is_kw(g, t, "delete") ||
           is_kw(g, t, "detach") || is_kw(g, t, "nodetach");
}

/* SET var:label, SET var IS label, and REMOVE of them, at *at (the
 * variable): a table is one label, so a SET of the element's own and a
 * REMOVE of another change nothing, and the others fail each binding of
 * the element with G2000 (relabels). */
static db_status_t label_item(gql_t *g, int verb, const char *var, size_t *at)
{
    elem_t *e;
    char label[64];
    int quoted, own;
    size_t t;
    t = *at + 2;
    e = find_var(g, var);
    if (!e) return fail(g, *at, "a variable the MATCH does not bind");
    if (!name_of(g, t, label, &quoted)) return fail(g, t, "expected a label");
    if (is_punct(g, t + 1, "&") || is_punct(g, t + 1, "|") || is_punct(g, t + 1, "!") || is_punct(g, t + 1, ":") ||
        is_kw(g, t + 1, "is"))
        return fail(g, t + 1, "SET and REMOVE take one label at a time: SET v:a, v:b");
    own = stored_label(g, e->edge, label, quoted) && !strcmp(label, e->label);
    if ((verb == 'S') != own) {
        relabel_t *r;
        if (g->nrelabel == GQL_CHANGES) return fail(g, t, "too many changes in one statement");
        r = &g->relabels[g->nrelabel++];
        r->elem = (size_t)(e - g->elems);
        r->verb = verb;
        strcpy(r->label, label);
    }
    *at = t + 1;
    return DB_OK;
}

/* SET var = {name: value, ...} at *at (the variable): the element's
 * properties become the map's, each one its label declares that the map
 * leaves out a NULL; a key cannot change (put_sets). */
static db_status_t map_item(gql_t *g, const char *var, size_t *at)
{
    db_graph_properties_t props;
    const char *table, *key;
    change_t *c;
    size_t t, first, end, i, j, index;
    int edge;
    char column[64];
    db_status_t status;
    if (!find_var(g, var)) return fail(g, *at, "a variable the MATCH does not bind");
    status = var_member(g, var, &table, &key, &edge, &index);
    if (status != DB_OK) return status;
    t = *at + 2;
    if (!is_punct(g, t, "{")) return fail(g, t, "expected a map: SET var = {name: value, ...}");
    t++;
    first = g->nchange;
    while (!is_punct(g, t, "}")) {
        if (g->nchange == GQL_CHANGES) return fail(g, t, "too many changes in one statement");
        c = &g->changes[g->nchange];
        memset(c, 0, sizeof(*c));
        c->column = -1;
        strcpy(c->var, var);
        if (!name_of(g, t, c->prop, NULL)) return fail(g, t, "expected a property");
        for (j = first; j < g->nchange; j++)
            if (!strcmp(g->changes[j].prop, c->prop)) return fail(g, t, "a property appears twice in the map");
        if (!is_punct(g, t + 1, ":")) return fail(g, t + 1, "expected : in a property map");
        c->value_at = t + 2;
        t = c->value_end = value_end(g, t + 2);
        if (c->value_end == c->value_at) return fail(g, t, "expected a value");
        g->nchange++;
        if (is_punct(g, t, ",")) t++;
        else if (!is_punct(g, t, "}")) return fail(g, t, "expected , or } in a property map");
    }
    *at = t + 1;
    status = db_graph_label_properties(g->db, g->graph_name, edge, g->elems[index].label, &props);
    for (i = 0, end = g->nchange; status == DB_OK && i < props.count; i++) {
        if (!strcmp(props.items[i].column, key)) continue;
        for (j = first; status == DB_OK && j < end; j++) {
            status = db_graph_property_column(g->db, g->graph_name, edge, g->elems[index].label, g->changes[j].prop,
                                              key, column);
            if (status == DB_OK && !strcmp(column, props.items[i].column)) break;
        }
        if (status != DB_OK || j < end) continue;
        if (g->nchange == GQL_CHANGES) return fail(g, t, "too many changes in one statement");
        c = &g->changes[g->nchange++];
        memset(c, 0, sizeof(*c));
        c->column = -1;
        strcpy(c->var, var);
        strcpy(c->prop, props.items[i].name);
        c->value_at = c->value_end = t;
    }
    return status;
}

/* One data-changing clause at *at: INSERT and its patterns, or SET,
 * REMOVE or [DETACH | NODETACH] DELETE and its list. */
static db_status_t change_clause(gql_t *g, size_t *at)
{
    clause_t *cl;
    size_t t;
    db_status_t status;
    t = *at;
    if (g->nclause == GQL_CLAUSES) return fail(g, t, "too many data-changing clauses in one statement");
    cl = &g->clauses[g->nclause];
    memset(cl, 0, sizeof(*cl));
    if (is_kw(g, t, "detach") || is_kw(g, t, "nodetach")) {
        cl->detach = is_kw(g, t, "detach");
        t++;
        if (!is_kw(g, t, "delete")) return fail(g, t, "expected DELETE");
    }
    if (is_kw(g, t, "insert")) {
        cl->verb = 'I';
        cl->from = g->nfresh;
        t++;
        for (;;) {
            status = fresh_pattern(g, &t);
            if (status != DB_OK) return status;
            if (!is_punct(g, t, ",")) break;
            t++;
        }
        cl->to = g->nfresh;
    } else {
        cl->verb = is_kw(g, t, "set") ? 'S' : is_kw(g, t, "remove") ? 'R' : 'D';
        cl->from = g->nchange;
        t++;
        for (;;) {
            change_t *c;
            char var[64];
            if (!name_of(g, t, var, NULL)) return fail(g, t, "expected a variable");
            if (cl->verb != 'D' && (is_punct(g, t + 1, ":") || is_kw(g, t + 1, "is"))) {
                status = label_item(g, cl->verb, var, &t);
                if (status != DB_OK) return status;
            } else if (cl->verb == 'S' && is_punct(g, t + 1, "=")) {
                status = map_item(g, var, &t);
                if (status != DB_OK) return status;
            } else {
                if (g->nchange == GQL_CHANGES) return fail(g, t, "too many changes in one statement");
                c = &g->changes[g->nchange];
                memset(c, 0, sizeof(*c));
                c->column = -1;
                strcpy(c->var, var);
                t++;
                if (cl->verb != 'D') {
                    if (!is_punct(g, t, ".") || !name_of(g, t + 1, c->prop, NULL))
                        return fail(g, t, cl->verb == 'S' ? "expected var.property = value, var = {...} or var:label"
                                                         : "expected var.property or var:label");
                    t += 2;
                    if (cl->verb == 'S') {
                        if (!is_punct(g, t, "=")) return fail(g, t, "expected = in SET");
                        c->value_at = ++t;
                        t = c->value_end = value_end(g, t);
                        if (c->value_end == c->value_at) return fail(g, t, "expected a value");
                    }
                }
                if (!find_var(g, c->var)) return fail(g, t - 1, "a variable the MATCH does not bind");
                g->nchange++;
            }
            if (!is_punct(g, t, ",")) break;
            t++;
        }
        cl->to = g->nchange;
    }
    if (!g->nclause) g->verb = cl->verb;
    g->nclause++;
    *at = t;
    return DB_OK;
}

/* Whether a clause before clause k deletes var, or (verb 'S') sets or
 * removes its property prop (any of them when prop is NULL). */
static int done_before(const gql_t *g, size_t k, int verb, const char *var, const char *prop)
{
    size_t c, i;
    for (c = 0; c < k; c++) {
        const clause_t *cl;
        cl = &g->clauses[c];
        if (cl->verb == 'I' || (verb == 'D') != (cl->verb == 'D')) continue;
        for (i = cl->from; i < cl->to; i++)
            if (!strcmp(g->changes[i].var, var) && (!prop || verb == 'D' || !strcmp(g->changes[i].prop, prop)))
                return 1;
    }
    return 0;
}

/* The binding holds every value as the MATCH found it, so a value of a
 * later clause must not read what an earlier one changed, and no clause
 * changes what an earlier one deleted. */
static db_status_t values_in_order(gql_t *g, size_t k, size_t at, size_t end)
{
    size_t t;
    for (t = at; t < end; t++) {
        char var[64], prop[64];
        if (!is_var_at(g, t, at, end) || !name_of(g, t, var, NULL)) continue;
        if (done_before(g, k, 'D', var, NULL))
            return db_fail_state(g->db, "0A000", DB_SYNTAX, g->toks[t].at,
                                 "a value reads a variable an earlier DELETE of the statement deleted");
        if (t + 2 < end && is_punct(g, t + 1, ".") && name_of(g, t + 2, prop, NULL)
                ? done_before(g, k, 'S', var, prop) : done_before(g, k, 'S', var, NULL))
            return db_fail_state(g->db, "0A000", DB_SYNTAX, g->toks[t].at,
                                 "a value reads a property an earlier clause of the statement changes: "
                                 "write it in a statement of its own");
    }
    return DB_OK;
}

static db_status_t clauses_in_order(gql_t *g)
{
    size_t k, i, p;
    db_status_t status;
    for (k = 1; k < g->nclause; k++) {
        const clause_t *cl;
        cl = &g->clauses[k];
        for (i = cl->from; i < cl->to; i++) {
            const char *var;
            if (cl->verb == 'I') {
                const fresh_t *f;
                f = &g->fresh[i];
                for (p = 0; p < f->pairs; p++) {
                    status = values_in_order(g, k, f->value_at[p], f->value_end[p]);
                    if (status != DB_OK) return status;
                }
                if (!f->bound) continue;
                var = f->var;
            } else {
                status = values_in_order(g, k, g->changes[i].value_at, g->changes[i].value_end);
                if (status != DB_OK) return status;
                var = g->changes[i].var;
            }
            if (done_before(g, k, 'D', var, NULL))
                return db_fail_state(g->db, "0A000", DB_SYNTAX, 0,
                                     "a clause uses a variable an earlier DELETE of the statement deleted");
        }
    }
    return DB_OK;
}

static db_status_t compile_change(gql_t *g, out_t *o, size_t t, size_t stop, int match)
{
    db_status_t status;
    size_t i;
    while (t != stop && change_word(g, t)) {
        status = change_clause(g, &t);
        if (status != DB_OK) return status;
    }
    if (is_kw(g, t, "return")) {
        status = fresh_labels(g, match);
        if (status == DB_OK) status = clauses_in_order(g);
        if (status != DB_OK) return status;
        /* After a MATCH, keys its maps leave out are drawn into the
         * binding; INSERTs alone read their delta tables. */
        for (i = 0; match && i < g->nfresh; i++) draw_key(g, &g->fresh[i]);
        return match ? return_after_changes(g, o, t, stop) : return_after_inserts(g, o, t, stop);
    }
    if (is_punct(g, t, ";")) t++;
    if (t != stop) {
        if (is_kw(g, t, "next")) return fail(g, t, "no NEXT after a data-changing clause here");
        if (is_kw(g, t, "match") || is_kw(g, t, "optional") || is_kw(g, t, "filter") || is_kw(g, t, "let"))
            return fail(g, t, "MATCH, FILTER and LET come before the data-changing clauses here");
        if (g->toks[t].kind != T_END) return fail(g, t, "a composite query's parts are queries, not changes");
        return fail(g, t, "unexpected text after the GQL statement");
    }
    status = fresh_labels(g, match);
    if (status == DB_OK) status = clauses_in_order(g);
    if (status != DB_OK) return status;
    for (i = 0; i < g->nfresh; i++) draw_key(g, &g->fresh[i]);
    if (!match) {
        for (i = 0; i < g->nfresh; i++) {
            size_t k;
            for (k = 0; k < g->fresh[i].pairs; k++)
                if (reads_vars(g, g->fresh[i].value_at[k], g->fresh[i].value_end[k]))
                    return fail(g, g->fresh[i].value_at[k], "a value reads a variable no MATCH binds");
        }
        put(o, "BEGIN ATOMIC ");
        /* Keys drawn once, for the element and the edges that name it. */
        for (i = 0; i < g->nfresh; i++)
            if (g->fresh[i].drawn) {
                put(o, "DECLARE ");
                put_drawn(g, o, &g->fresh[i], NULL);
                put(o, " INTEGER; ");
            }
        for (i = 0; i < g->nfresh; i++)
            if (g->fresh[i].drawn) {
                put(o, "SET ");
                put_drawn(g, o, &g->fresh[i], NULL);
                put(o, " = ");
                put(o, g->fresh[i].draw);
                put(o, "; ");
            }
        for (i = 0; i < g->nclause; i++) {
            status = put_inserts(g, o, 0, &g->clauses[i]);
            if (status != DB_OK) return status;
        }
        put(o, "END");
        return o->failed ? db_alloc_error(g->db) : DB_OK;
    }
    put(o, "BEGIN ATOMIC CREATE TEMPORARY TABLE \"gql binding\" AS SELECT ");
    status = put_binding_list(g, o);
    if (status == DB_OK) status = put_source(g, o, NULL, 0);
    if (status != DB_OK) return status;
    put(o, "; ");
    for (i = 0; i < g->nclause; i++) {
        const clause_t *cl;
        cl = &g->clauses[i];
        if (cl->verb == 'S' || cl->verb == 'R') status = put_sets(g, o, cl);
        else if (cl->verb == 'D') status = put_deletes(g, o, cl);
        else status = put_inserts(g, o, 1, cl);
        if (status != DB_OK) return status;
    }
    put(o, "DROP TABLE \"gql binding\"; END");
    if (o->failed) return db_alloc_error(g->db);
    for (i = 1; i < o->nparam && !o->params_lost; i++)
        if (o->params[i - 1] > o->params[i]) break;
    if (o->params_lost || i < o->nparam)
        return db_fail_state(g->db, "0A000", DB_SYNTAX, 0,
                             "these ? parameters would change order: write literals in values that read variables");
    return DB_OK;
}

/* LET name = value [, name = value]: values read the pattern's variables
 * and earlier LETs, and are written where their names are read. */
static db_status_t let_clause(gql_t *g, size_t *t)
{
    let_t *l;
    size_t at;
    for (;;) {
        if (g->nlet == GQL_LETS) return fail(g, *t, "too many LET variables");
        l = &g->lets[g->nlet];
        if (!name_of(g, *t, l->name, NULL) || !is_punct(g, *t + 1, "="))
            return fail(g, *t, "expected LET name = value");
        if (find_var(g, l->name) || find_let(g, l->name)) return fail(g, *t, "LET names a variable already bound");
        l->at = *t + 2;
        for (at = l->at; g->toks[at].kind != T_END; at++) {
            if (is_punct(g, at, "(") || is_punct(g, at, "[") || is_punct(g, at, "{")) {
                at = skip_group(g, at) - 1;
                continue;
            }
            if (is_punct(g, at, ",") || at == clause_end(g, at)) break;
        }
        l->end = at;
        if (l->end == l->at) return fail(g, *t, "expected a LET value");
        for (at = l->at; at < l->end; at++)
            if (g->toks[at].kind == T_PARAM) return fail(g, at, "write a literal in LET, not ?");
        g->nlet++;
        *t = l->end;
        if (!is_punct(g, *t, ",")) return DB_OK;
        (*t)++;
    }
}

static db_status_t add_where(gql_t *g, size_t at, size_t end)
{
    if (g->nwhere == GQL_WHERES) return fail(g, at, "too many WHERE and FILTER conditions");
    if (end == at) return fail(g, at, "expected a condition");
    g->wheres[g->nwhere].at = at;
    g->wheres[g->nwhere].end = end;
    g->nwhere++;
    return DB_OK;
}

/* One linear query from start to stop: [USE graph] then MATCH, OPTIONAL
 * MATCH, FILTER and LET statements, then RETURN or a change. */
/* The part after NEXT starts afresh but for the graph. */
static void reset_part(gql_t *g)
{
    g->nelem = g->npath = g->ncolumn = 0;
    g->verb = 0;
    g->nclause = 0;
    g->bound_mode = 0;
    g->nchange = g->nfresh = g->computed = g->nrelabel = 0;
    g->nwhere = g->nlet = 0;
    g->naming = 0;
}

/* The label of a vertex table. */
static const char *table_label(const gql_t *g, const char *table)
{
    size_t i;
    for (i = 0; i < g->spec->vertices; i++)
        if (!strcmp(g->spec->vertex[i].table, table)) return g->spec->vertex[i].label;
    return NULL;
}

/* A path of its own for an element the part before NEXT returned: the
 * vertex, or the edge between vertices of its ends' labels. It is left
 * joined on the element's key, so a null returned before stays a row. */
static db_status_t match_import(gql_t *g, const import_t *im, const char *var, size_t t)
{
    const db_graph_edge_def_t *d;
    path_t *p;
    elem_t *e;
    size_t i, n;
    n = im->edge ? 3 : 1;
    if (g->npath == GQL_PATHS || g->nelem + n > GQL_ELEMENTS) return fail(g, t, "too many GQL paths");
    d = NULL;
    if (im->edge) {
        d = edge_def(g, im->label);
        if (!d || !table_label(g, d->src_table) || !table_label(g, d->dst_table))
            return db_fail_state(g->db, "42704", DB_NOT_FOUND, 0, "unknown graph label");
    }
    p = &g->paths[g->npath];
    memset(p, 0, sizeof(*p));
    p->first = g->nelem;
    p->group = g->npath;
    p->count = n;
    p->optional = p->imported = 1;
    for (i = 0; i < n; i++) {
        e = &g->elems[g->nelem + i];
        memset(e, 0, sizeof(*e));
        e->inline_pair = -1;
        e->path = g->npath;
        e->label_quoted = 1;
        e->edge = n == 3 && i == 1;
        if (n == 1 || i == 1) {
            strcpy(e->var, var);
            strcpy(e->label, im->label);
            if (e->edge) e->direction = '>';
        } else {
            sprintf(e->var, "gql_v%lu", (unsigned long)(g->nelem + i));
            e->generated = 1;
            strcpy(e->label, table_label(g, i ? d->dst_table : d->src_table));
        }
    }
    g->nelem += n;
    g->npath++;
    return DB_OK;
}

/* After NEXT: an element the part before returned takes its label, and
 * one this part reads a property of without matching it again is matched
 * alone, joined on its key; in a part that changes the graph, so is one
 * it names in any other way (a change's element, an INSERT's end), but
 * not a map's key or a label. */
static db_status_t bind_imports(gql_t *g, size_t from, size_t to, int changes)
{
    const import_t *im;
    char var[64];
    elem_t *e;
    size_t i, t;
    int depth, named;
    db_status_t status;
    for (i = 0; i < g->nelem; i++) {
        e = &g->elems[i];
        im = find_import(g, e->var);
        if (!im) continue;
        if (!im->element) return fail(g, from, "a value returned before NEXT is matched as an element");
        if (im->edge != e->edge) return fail(g, from, "an element returned before NEXT is matched as another kind");
        if (!e->label[0] && e->label_end == e->label_at) {
            strcpy(e->label, im->label);
            e->label_quoted = 1;
        }
    }
    for (t = from, depth = 0; t < to; t++) {
        if (is_punct(g, t, "{")) depth++;
        else if (is_punct(g, t, "}") && depth) depth--;
        if ((g->toks[t].kind != T_IDENT && g->toks[t].kind != T_QIDENT) || (t > from && is_punct(g, t - 1, ".")) ||
            !name_of(g, t, var, NULL)) continue;
        im = find_import(g, var);
        if (!im || !im->element) continue;
        /* Read through a path of its own unless a MATCH (not an OPTIONAL
         * one) has it: the input binds it in every row. */
        for (i = 0; i < g->nelem; i++)
            if (!strcmp(g->elems[i].var, var) &&
                (!g->paths[g->elems[i].path].optional || g->paths[g->elems[i].path].imported)) break;
        if (i < g->nelem) continue;
        named = changes && !is_punct(g, t + 1, "(") && !(depth && is_punct(g, t + 1, ":")) &&
                !(t > from && !depth && (is_punct(g, t - 1, ":") || is_kw(g, t - 1, "is") ||
                                         is_punct(g, t - 1, "|") || is_punct(g, t - 1, "&") ||
                                         is_punct(g, t - 1, "!")));
        if (!is_punct(g, t + 1, ".") && !find_var(g, var) && !named) continue;
        status = match_import(g, im, var, t);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* A RETURN item kept for the part after NEXT: a value, or an element's
 * key with its label. */
static void export_name(gql_t *g, const char *name, const elem_t *e, const import_t *im)
{
    import_t *x;
    if (g->nexport == GQL_IMPORTS || strlen(name) >= sizeof(x->name)) return;
    x = &g->exports[g->nexport++];
    memset(x, 0, sizeof(*x));
    strcpy(x->name, name);
    if (e) {
        x->element = 1;
        x->edge = e->edge;
        strcpy(x->label, e->label);
    } else if (im && im->element) {
        *x = *im;
        strcpy(x->name, name);
    }
}

/* After a MATCH's changes, the RETURN's FROM: the binding, then each
 * change as a delta table, run in the statement's order before a row is
 * read, then each element whose new values the RETURN reads, by key. */
static db_status_t put_bound_from(gql_t *g, out_t *o, const range_t *extra, size_t nextra)
{
    size_t i, k;
    db_status_t status;
    out_t scratch;
    char text[64];
    /* What GROUP BY, ORDER BY, OFFSET and LIMIT read joins here too. */
    memset(&scratch, 0, sizeof(scratch));
    scratch.db = g->db;
    for (i = 0, status = DB_OK; status == DB_OK && i < nextra; i++)
        if (extra[i].end > extra[i].at) status = put_expr(g, &scratch, extra[i].at, extra[i].end);
    db_free(g->db, scratch.text);
    if (status != DB_OK) return status;
    put(o, " FROM \"gql binding\"");
    for (k = 0; status == DB_OK && k < g->nclause; k++) {
        const clause_t *cl;
        cl = &g->clauses[k];
        if (cl->verb == 'S' || cl->verb == 'R') status = put_sets(g, o, cl);
        else if (cl->verb == 'D') status = put_deletes(g, o, cl);
        else status = put_inserts(g, o, 1, cl);
    }
    for (i = 0; status == DB_OK && i < g->nelem; i++) {
        const char *table, *key;
        int edge;
        size_t index;
        if (!g->bound_read[i]) continue;
        status = var_member(g, g->elems[i].var, &table, &key, &edge, &index);
        if (status != DB_OK) break;
        put(o, " LEFT JOIN ");
        put_quoted(o, table);
        sprintf(text, " AS \"gql r%lu\" ON \"gql r%lu\".", (unsigned long)i, (unsigned long)i);
        put(o, text);
        put_quoted(o, key);
        put(o, " = \"gql binding\".");
        put_key_name(o, i);
    }
    /* New elements the RETURN reads, as the INSERTs made them. */
    for (i = 0; status == DB_OK && i < g->nfresh; i++) {
        const char *table, *key;
        int k;
        if (!g->fresh_read[i]) continue;
        k = fresh_key_pair(g, &g->fresh[i], &table, &key);
        if (k < 0 && !g->fresh[i].drawn) break;
        put(o, " LEFT JOIN ");
        put_quoted(o, table);
        sprintf(text, " AS \"gql f%lu\" ON \"gql f%lu\".", (unsigned long)i, (unsigned long)i);
        put(o, text);
        put_quoted(o, key);
        put(o, " = ");
        if (k < 0) put_drawn(g, o, &g->fresh[i], "\"gql binding\"");
        else status = put_value(g, o, g->fresh[i].value_at[k], g->fresh[i].value_end[k], g->fresh[i].column[k],
                                "\"gql binding\"");
    }
    return status != DB_OK ? status : o->failed ? db_alloc_error(g->db) : DB_OK;
}

/* INSERTs alone, then a RETURN: each new element an INSERT of one row,
 * whose delta table "gql dN" the RETURN reads, cross joined in the
 * statement's order (each clause's vertices, then its edges). */
static db_status_t put_inserted_from(gql_t *g, out_t *o)
{
    size_t k;
    db_status_t status;
    put(o, " FROM");
    g->ndelta = 0;
    for (k = 0, status = DB_OK; status == DB_OK && k < g->nclause; k++)
        status = put_inserts(g, o, 0, &g->clauses[k]);
    return status != DB_OK ? status : o->failed ? db_alloc_error(g->db) : DB_OK;
}

static db_status_t return_after_inserts(gql_t *g, out_t *o, size_t t, size_t stop)
{
    size_t k, i, n, next_at;
    int pass;
    db_status_t status;
    /* Each new element's delta table, numbered as put_inserts writes them. */
    for (i = 0; i < g->nfresh; i++) g->delta_of[i] = -1;
    for (k = n = 0; k < g->nclause; k++)
        for (pass = 0; pass < 2; pass++)
            for (i = g->clauses[k].from; i < g->clauses[k].to; i++) {
                const fresh_t *f;
                f = &g->fresh[i];
                if (f->edge != pass || (!f->edge && (f->bound || f->again))) continue;
                g->delta_of[i] = (int)n++;
            }
    g->bound_mode = 3;
    next_at = 0;
    status = put_return(g, o, t + 1, stop, &next_at);
    g->bound_mode = 0;
    if (status == DB_OK && next_at) status = fail(g, next_at, "NEXT after a change is not supported");
    return status;
}

/* Whether a value has a ? (which keeps its place). */
static int has_question(const gql_t *g, size_t at, size_t end)
{
    for (; at < end; at++)
        if (g->toks[at].kind == T_PARAM && g->sql[g->toks[at].at] == '?') return 1;
    return 0;
}

/* Whether a value has a parameter, ? or $name (a binding's column then
 * takes its property's type). */
static int has_param(const gql_t *g, size_t at, size_t end)
{
    for (; at < end; at++)
        if (g->toks[at].kind == T_PARAM) return 1;
    return 0;
}

/* NULL of a new element's property's column type: a value with a ? that
 * the binding holds takes its type from it, as a derived column must. */
static db_status_t put_typed_null(gql_t *g, out_t *o, const fresh_t *f, size_t pair)
{
    const char *table, *key;
    char prop[64], column[64];
    db_table_t **found;
    db_sql_text_t type;
    size_t i;
    db_status_t status;
    if (f->edge) {
        table = edge_def(g, f->label)->table;
        key = edge_def(g, f->label)->id;
    } else {
        table = vertex_def(g, f->label)->table;
        key = vertex_def(g, f->label)->id;
    }
    if (!name_of(g, f->name_at[pair], prop, NULL)) return fail(g, f->name_at[pair], "name too long");
    status = db_graph_property_column(g->db, g->graph_name, f->edge, f->label, prop, key, column);
    if (status != DB_OK) return status;
    found = (db_table_t **)ds_rh_map_get(&g->db->catalog, &table);
    for (i = 0; found && i < ds_vec_size(&(*found)->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at(&(*found)->columns, i))->name, column)) break;
    if (!found || i == ds_vec_size(&(*found)->columns))
        return db_fail_state(g->db, "42703", DB_NOT_FOUND, 0, "unknown column");
    memset(&type, 0, sizeof(type));
    type.db = g->db;
    db_sql_column_type(&type, (db_column_t *)ds_vec_at(&(*found)->columns, i));
    if (type.failed) {
        db_free(g->db, type.data);
        return db_alloc_error(g->db);
    }
    put(o, "CAST(NULL AS ");
    put_n(o, type.data, type.size);
    put(o, ")");
    db_free(g->db, type.data);
    return DB_OK;
}

/* A RETURN after the changes of a statement with a MATCH: one query.
 *   WITH "gql src" AS (the MATCH's rows: every column read),
 *        "gql binding" AS (them with the keys and values the changes read)
 *   SELECT the RETURN's items FROM "gql binding"
 *     LEFT JOIN FINAL TABLE (a change) ... -- each in the statement's order
 *     LEFT JOIN table AS "gql rN" ...      -- an element as they left it
 * A WITH query is read once, before the first change, so every change
 * acts on the bindings as the MATCH found them, as in the block a
 * statement without RETURN is; the delta tables run, in their order,
 * before the RETURN reads a row; a change's failure fails the query. */
static db_status_t return_after_changes(gql_t *g, out_t *o, size_t t, size_t stop)
{
    out_t ret, bind;
    size_t i, k, n, c, next_at;
    char text[64];
    db_status_t status;
    memset(&ret, 0, sizeof(ret));
    ret.db = g->db;
    memset(&bind, 0, sizeof(bind));
    bind.db = g->db;
    /* Values computed into the binding: those reading a variable, and
     * those with a ? to keep the ? in the GQL's order. */
    for (k = 0; k < g->nclause; k++) {
        const clause_t *cl;
        cl = &g->clauses[k];
        for (i = cl->from; i < cl->to; i++) {
            if (cl->verb == 'I') {
                fresh_t *f;
                f = &g->fresh[i];
                for (n = 0; n < f->pairs; n++)
                    if (reads_vars(g, f->value_at[n], f->value_end[n]) ||
                        has_question(g, f->value_at[n], f->value_end[n])) f->column[n] = (int)g->computed++;
            } else {
                change_t *ch;
                ch = &g->changes[i];
                if (ch->value_end != ch->value_at && (reads_vars(g, ch->value_at, ch->value_end) ||
                                                      has_question(g, ch->value_at, ch->value_end)))
                    ch->column = (int)g->computed++;
            }
        }
    }
    for (i = 0; i < g->nfresh; i++)
        if (g->fresh[i].drawn) g->fresh[i].drawn_column = (int)g->computed++;
    memset(g->bound_read, 0, sizeof(g->bound_read));
    memset(g->bound_key, 0, sizeof(g->bound_key));
    memset(g->fresh_read, 0, sizeof(g->fresh_read));
    g->ndelta = 0;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < g->nchange + g->nfresh; i++) {
        const char *table, *key;
        int edge;
        size_t index;
        if (i >= g->nchange && !g->fresh[i - g->nchange].bound) continue;
        status = var_member(g, i < g->nchange ? g->changes[i].var : g->fresh[i - g->nchange].var, &table, &key,
                            &edge, &index);
        if (status == DB_OK) g->bound_key[index] = 1;
    }
    /* The RETURN, its FROM and the changes in it. */
    next_at = 0;
    if (status == DB_OK) {
        g->bound_mode = 2;
        status = put_return(g, &ret, t + 1, stop, &next_at);
        g->bound_mode = 0;
    }
    if (status == DB_OK && next_at) status = fail(g, next_at, "NEXT after a change is not supported");
    /* The binding's own columns. */
    g->bound_mode = 1;
    for (i = 0; status == DB_OK && i < g->nelem; i++) {
        char key[64];
        if (!g->bound_key[i]) continue;
        status = key_column(g, &g->elems[i], key);
        if (status == DB_OK) status = column_for(g, g->elems[i].var, key, 1, &c);
        if (status != DB_OK) break;
        put(&bind, ", ");
        column_name(g, &bind, c);
        put(&bind, " AS ");
        put_key_name(&bind, i);
    }
    for (k = 0; status == DB_OK && k < g->nclause; k++) {
        const clause_t *cl;
        cl = &g->clauses[k];
        for (i = cl->from; status == DB_OK && i < cl->to; i++) {
            size_t pairs, p;
            pairs = cl->verb == 'I' ? g->fresh[i].pairs : 1;
            for (p = 0; status == DB_OK && p < pairs; p++) {
                int column;
                size_t at, end;
                if (cl->verb == 'I') {
                    column = g->fresh[i].column[p];
                    at = g->fresh[i].value_at[p];
                    end = g->fresh[i].value_end[p];
                } else {
                    column = g->changes[i].column;
                    at = g->changes[i].value_at;
                    end = g->changes[i].value_end;
                }
                if (column < 0) continue;
                put(&bind, ", ");
                if (has_param(g, at, end)) {
                    /* Typed as its property is: its own column as the
                     * MATCH found it, or a NULL of a new element's type. */
                    put(&bind, "CASE WHEN FALSE THEN ");
                    if (cl->verb == 'I') status = put_typed_null(g, &bind, &g->fresh[i], p);
                    else {
                        status = column_for(g, g->changes[i].var, g->changes[i].prop, 0, &c);
                        if (status == DB_OK) column_name(g, &bind, c);
                    }
                    if (status != DB_OK) break;
                    put(&bind, " ELSE ");
                }
                put(&bind, "(");
                status = put_expr(g, &bind, at, end);
                put(&bind, ")");
                if (has_param(g, at, end)) put(&bind, " END");
                put(&bind, " AS ");
                put_computed(&bind, column);
            }
        }
    }
    for (i = 0; status == DB_OK && i < g->nfresh; i++)
        if (g->fresh[i].drawn) {
            put(&bind, ", ");
            put(&bind, g->fresh[i].draw);
            put(&bind, " AS ");
            put_computed(&bind, g->fresh[i].drawn_column);
        }
    if (status == DB_OK) {
        size_t one;
        one = 1;
        status = put_relabels(g, &bind, &one);
    }
    g->bound_mode = 0;
    put(&bind, ", NULL AS \"gql z\"");
    /* The MATCH's rows, every column read named for the binding. */
    if (status == DB_OK) {
        n = g->ncolumn;
        put(o, "WITH \"gql src\" AS (SELECT ");
        for (c = 0; c < n; c++) {
            if (c) put(o, ", ");
            column_name(g, o, c);
            sprintf(text, " AS gql_c%lu", (unsigned long)c);
            put(o, text);
        }
        if (!n) put(o, "1 AS gql_one");
        /* After NEXT, what the part before returned, for the values and
         * the RETURN to read. */
        for (c = 0; g->input && c < g->nimport; c++) {
            put(o, ", gql_n.");
            put_quoted(o, g->imports[c].name);
            sprintf(text, " AS \"gql i%lu\"", (unsigned long)c);
            put(o, text);
        }
        status = put_source(g, o, NULL, 0);
    }
    if (status == DB_OK) {
        put(o, "), \"gql binding\" AS (SELECT \"gql src\".*");
        put_out(o, &bind, 0, bind.size);
        put(o, " FROM \"gql src\") ");
        put_out(o, &ret, 0, ret.size);
    }
    if (status == DB_OK && (ret.failed || bind.failed || o->failed)) status = db_alloc_error(g->db);
    db_free(g->db, ret.text);
    db_free(g->db, bind.text);
    if (status != DB_OK) return status;
    for (i = 1; i < o->nparam && !o->params_lost; i++)
        if (o->params[i - 1] > o->params[i]) break;
    if (o->params_lost || i < o->nparam)
        return db_fail_state(g->db, "0A000", DB_SYNTAX, 0,
                             "these ? parameters would change order: write literals, or name them ($name)");
    return DB_OK;
}

/* A RETURN and what follows it (GROUP BY, ORDER BY, OFFSET, LIMIT), from
 * t after the word; *next_at a NEXT after it, or left. Its rows come from
 * the paths, or after a change from the change's delta table. */
static db_status_t put_return(gql_t *g, out_t *o, size_t t, size_t stop, size_t *next_at)
{
    size_t ret_at, ret_end, group_at, group_end, order_at, order_end;
    size_t offset_at, offset_end, limit_at, limit_end, i, j, items;
    int distinct, star;
    db_status_t status;
    distinct = 0;
    if (is_kw(g, t, "distinct")) { distinct = 1; t++; }
    else if (is_kw(g, t, "all")) t++;
    star = is_punct(g, t, "*");
    if (star && g->bound_mode == 3) return fail(g, t, "RETURN * after INSERTs alone is not supported: name what to "
                                                "return");
    if (star) t++;
    ret_at = t;
    t = ret_end = star ? t : clause_end(g, t);
    group_at = group_end = order_at = order_end = offset_at = offset_end = limit_at = limit_end = 0;
    if (is_kw(g, t, "group")) {
        if (!is_kw(g, t + 1, "by")) return fail(g, t, "expected GROUP BY");
        group_at = t + 2;
        t = group_end = clause_end(g, t + 2);
    }
    if (is_kw(g, t, "order")) {
        if (!is_kw(g, t + 1, "by")) return fail(g, t, "expected ORDER BY");
        order_at = t + 2;
        t = order_end = clause_end(g, t + 2);
    }
    for (i = 0; i < 2; i++) {
        if ((is_kw(g, t, "offset") || is_kw(g, t, "skip")) && !offset_at) { offset_at = ++t; t = offset_end = clause_end(g, t); }
        if (is_kw(g, t, "limit") && !limit_at) { limit_at = ++t; t = limit_end = clause_end(g, t); }
    }
    if (is_kw(g, t, "next")) *next_at = t;
    else {
        if (is_punct(g, t, ";")) t++;
        if (t != stop) return fail(g, t, "unexpected text after the GQL query");
    }
    /* RETURN items, each named. */
    put(o, distinct ? "SELECT DISTINCT " : "SELECT ");
    items = 0;
    if (star) {
        /* RETURN *: every variable written, then every LET. */
        for (i = 0; i < g->nelem; i++) {
            char key[64];
            size_t c, k;
            if (g->elems[i].generated) continue;
            for (k = 0; k < i && strcmp(g->elems[k].var, g->elems[i].var); k++) {}
            if (k < i) continue;
            status = key_column(g, &g->elems[i], key);
            if (status == DB_OK) status = column_for(g, g->elems[i].var, key, 1, &c);
            if (status != DB_OK) return status;
            if (items++) put(o, ", ");
            column_name(g, o, c);
            put(o, " AS ");
            put_quoted(o, g->elems[i].var);
            export_name(g, g->elems[i].var, &g->elems[i], NULL);
        }
        for (i = 0; i < g->nlet; i++) {
            if (items++) put(o, ", ");
            put(o, "(");
            status = put_expr(g, o, g->lets[i].at, g->lets[i].end);
            if (status != DB_OK) return status;
            put(o, ") AS ");
            put_quoted(o, g->lets[i].name);
            export_name(g, g->lets[i].name, NULL, NULL);
        }
        if (!items) return fail(g, ret_at, "RETURN * with no variable to return");
    }
    for (i = ret_at; i < ret_end; i = j + 1) {
        size_t as;
        int depth;
        char var[64];
        for (j = i, depth = 0, as = 0; j < ret_end; j++) {
            if (is_punct(g, j, "(") || is_punct(g, j, "[")) depth++;
            else if (is_punct(g, j, ")") || is_punct(g, j, "]")) depth--;
            else if (!depth && is_punct(g, j, ",")) break;
            else if (!depth && is_kw(g, j, "as")) as = j;
        }
        if (j == i) return fail(g, i, "expected a RETURN item");
        if (items++) put(o, ", ");
        status = put_expr(g, o, i, as ? as : j);
        if (status != DB_OK) return status;
        if (as) {
            char alias[64];
            if (as + 2 == j && name_of(g, as + 1, alias, NULL)) {
                /* Kept for NEXT: an element's key keeps its label. */
                export_name(g, alias, as == i + 1 && name_of(g, i, var, NULL) ? find_var(g, var) : NULL,
                            as == i + 1 && name_of(g, i, var, NULL) ? find_import(g, var) : NULL);
            }
            put(o, " ");
            for (as++; as < j; as++) put_tok(g, o, as);
        } else if (j == i + 1 && name_of(g, i, var, NULL) && !find_var(g, var) && find_path_var(g, var)) {
            put(o, " AS ");
            put_quoted(o, var);
            export_name(g, var, NULL, NULL);
        } else if (j == i + 4 && g->toks[i].kind == T_IDENT && is_punct(g, i + 1, "(") && is_punct(g, i + 3, ")") &&
                   name_of(g, i + 2, var, NULL) && find_path_var(g, var) &&
                   quantified_path(g, find_path_var(g, var))) {
            /* A column of the path's GRAPH_TABLE: named as an expression,
             * as the same function of a path without quantifiers is. */
            put(o, " AS expr");
        } else if (j == i + 1 && name_of(g, i, var, NULL) && !find_var(g, var) && !find_let(g, var) &&
                   find_import(g, var)) {
            put(o, " AS ");
            put_quoted(o, var);
            export_name(g, var, NULL, find_import(g, var));
        } else if (j == i + 3 && is_punct(g, i + 1, ".") && name_of(g, i, var, NULL) &&
                   (find_var(g, var) || (g->bound_mode == 3 && first_fresh(g, var) >= 0) ||
                    (g->bound_mode == 2 && fresh_named(g, var)))) {
            out_t n;
            memset(&n, 0, sizeof(n));
            n.db = g->db;
            put_n(&n, g->sql + g->toks[i].at, g->toks[i + 2].at + g->toks[i + 2].len - g->toks[i].at);
            if (n.failed) return db_alloc_error(g->db);
            put(o, " AS ");
            put_quoted(o, n.text);
            export_name(g, n.text, NULL, NULL);
            db_free(g->db, n.text);
        } else if (j == i + 1 && name_of(g, i, var, NULL) &&
                   (find_var(g, var) || find_let(g, var) || (g->bound_mode == 3 && first_fresh(g, var) >= 0) ||
                    (g->bound_mode == 2 && fresh_named(g, var)))) {
            put(o, " AS ");
            put_quoted(o, var);
            export_name(g, var, find_var(g, var), NULL);
        }
    }
    {
        range_t extra[4];
        extra[0].at = group_at; extra[0].end = group_end;
        extra[1].at = order_at; extra[1].end = order_end;
        extra[2].at = offset_at; extra[2].end = offset_end;
        extra[3].at = limit_at; extra[3].end = limit_end;
        status = g->bound_mode == 2 ? put_bound_from(g, o, extra, 4) :
                 g->bound_mode == 3 ? put_inserted_from(g, o) : put_source(g, o, extra, 4);
        if (status != DB_OK) return status;
    }
    if (group_at) {
        put(o, " GROUP BY ");
        status = put_expr(g, o, group_at, group_end);
        if (status != DB_OK) return status;
    }
    if (order_at) {
        put(o, " ORDER BY ");
        status = put_expr(g, o, order_at, order_end);
        if (status != DB_OK) return status;
    }
    if (offset_at) {
        put(o, " OFFSET ");
        status = put_expr(g, o, offset_at, offset_end);
        if (status != DB_OK) return status;
        put(o, " ROWS");
    }
    if (limit_at) {
        put(o, " FETCH FIRST ");
        status = put_expr(g, o, limit_at, limit_end);
        if (status != DB_OK) return status;
        put(o, " ROWS ONLY");
    }
    if (o->failed) return db_alloc_error(g->db);
    for (i = 1; i < o->nparam && !o->params_lost; i++)
        if (o->params[i - 1] > o->params[i]) break;
    if (o->params_lost || i < o->nparam)
        return db_fail_state(g->db, "0A000", DB_SYNTAX, 0,
                             "these ? parameters would change order in GRAPH_TABLE: write literals there, or name "
                             "them ($name)");
    return DB_OK;
}

static db_status_t compile(gql_t *g, out_t *o, size_t start, size_t stop)
{
    size_t t, i, mark, pmark, next_at;
    char name[130];
    db_status_t status;
    t = start;
    mark = o->size;
    pmark = o->nparam;
    next_at = 0;
    g->nexport = 0;
    if (!g->input) g->graph[0] = '\0';
    if (!g->input && is_kw(g, t, "use")) {
        int quoted;
        t++;
        if (!name_of(g, t, name, &quoted)) return fail(g, t, "expected a graph name after USE");
        strcpy(g->graph, "");
        memcpy(g->graph, g->sql + g->toks[t].at, g->toks[t].len < 129 ? g->toks[t].len : 129);
        g->graph[g->toks[t].len < 129 ? g->toks[t].len : 129] = '\0';
        status = db_graph_spec_get(g->db, name, &g->spec);
        if (status != DB_OK) return status;
        strcpy(g->graph_name, name);
        t++;
    }
    if (!g->input && is_kw(g, t, "insert")) {
        /* INSERT alone: no MATCH. */
        if (!g->spec) {
            status = only_graph(g, name);
            if (status != DB_OK) return status;
        }
        return compile_change(g, o, t, stop, 0);
    }
    if (!g->input && is_kw(g, t, "optional")) return fail(g, t, "OPTIONAL MATCH follows a MATCH");
    if (!g->input && !is_kw(g, t, "match")) return fail(g, t, "expected MATCH");
    if (!g->spec) {
        status = only_graph(g, name);
        if (status != DB_OK) return status;
    }
    for (;;) {
        if (is_kw(g, t, "match")) {
            t++;
            for (;;) {
                status = path(g, &t);
                if (status != DB_OK) return status;
                if (!is_punct(g, t, ",")) break;
                t++;
            }
            if (is_kw(g, t, "where")) {
                size_t at;
                at = ++t;
                t = clause_end(g, t);
                status = add_where(g, at, t);
                if (status != DB_OK) return status;
            }
        } else if (is_kw(g, t, "optional") && is_kw(g, t + 1, "match")) {
            path_t *p;
            size_t first;
            t += 2;
            first = g->npath;
            for (;;) {
                status = path(g, &t);
                if (status != DB_OK) return status;
                p = &g->paths[g->npath - 1];
                p->optional = 1;
                p->group = first;
                if (!is_punct(g, t, ",")) break;
                t++;
            }
            if (is_kw(g, t, "where")) {
                p = &g->paths[first];
                p->where_at = ++t;
                t = p->where_end = clause_end(g, t);
                if (p->where_end == p->where_at) return fail(g, t, "expected a condition");
            }
        } else if (is_kw(g, t, "filter")) {
            size_t at;
            t++;
            if (is_kw(g, t, "where")) t++;
            at = t;
            t = clause_end(g, t);
            status = add_where(g, at, t);
            if (status != DB_OK) return status;
        } else if (is_kw(g, t, "let")) {
            t++;
            status = let_clause(g, &t);
            if (status != DB_OK) return status;
        } else break;
    }
    if (g->input) {
        status = bind_imports(g, start, stop, change_word(g, t));
        if (status != DB_OK) return status;
    }
    status = resolve_labels(g);
    if (status != DB_OK) return status;
    if (is_kw(g, t, "insert") || is_kw(g, t, "set") || is_kw(g, t, "remove") || is_kw(g, t, "delete") ||
        is_kw(g, t, "detach") || is_kw(g, t, "nodetach")) {
        for (i = 0; i < g->npath; i++)
            if (!one_arm(g, i))
                return fail(g, t, "a data-changing statement's MATCH names one label for each element");
        return compile_change(g, o, t, stop, 1);
    }
    if (!is_kw(g, t, "return")) {
        if (is_kw(g, t, "next")) return fail(g, t, "NEXT follows a RETURN");
        if (is_kw(g, t, "optional")) return fail(g, t, "expected OPTIONAL MATCH");
        return fail(g, t, "expected RETURN");
    }
    status = put_return(g, o, t + 1, stop, &next_at);
    if (status != DB_OK) return status;
    if (next_at) {
        /* NEXT: this part's query is the next part's input, its RETURN
         * names what the next part reads. */
        char *text;
        text = (char *)db_alloc(g->db, o->size - mark + 1);
        if (!text) return db_alloc_error(g->db);
        memcpy(text, o->text + mark, o->size - mark);
        text[o->size - mark] = '\0';
        o->size = mark;
        db_free(g->db, g->input);
        g->input = text;
        g->ninput_param = 0;
        for (i = pmark; i < o->nparam && g->ninput_param < sizeof(g->input_params) / sizeof(g->input_params[0]); i++)
            g->input_params[g->ninput_param++] = o->params[i];
        if (o->nparam - pmark > g->ninput_param) o->params_lost = 1;
        o->nparam = pmark;
        memcpy(g->imports, g->exports, g->nexport * sizeof(g->exports[0]));
        g->nimport = g->nexport;
        reset_part(g);
        return compile(g, o, next_at + 1, stop);
    }
    return DB_OK;
}

#define GQL_PARTS 16

/* A part of a composite query starts afresh. */
static void reset(gql_t *g)
{
    db_free(g->db, g->spec);
    g->spec = NULL;
    g->nelem = g->npath = g->ncolumn = 0;
    g->graph[0] = g->graph_name[0] = '\0';
    g->verb = 0;
    g->nclause = 0;
    g->bound_mode = 0;
    g->nchange = g->nfresh = g->computed = g->nrelabel = 0;
    g->nwhere = g->nlet = 0;
    g->naming = 0;
    db_free(g->db, g->input);
    g->input = NULL;
    g->ninput_param = g->nimport = g->nexport = 0;
}


/* query [UNION | EXCEPT | INTERSECT [ALL | DISTINCT] | OTHERWISE] query
 * ...: each query compiled alone, combined from the left. OTHERWISE
 * gives the left side's rows, or the right side's when there are none. */
static db_status_t composite(gql_t *g, out_t *o, size_t start)
{
    size_t at[GQL_PARTS], end[GQL_PARTS], n, t, i;
    int op[GQL_PARTS], all[GQL_PARTS], depth;
    out_t acc, part, next;
    db_status_t status;
    n = 0;
    at[0] = start;
    for (t = start, depth = 0; g->toks[t].kind != T_END; t++) {
        if (is_punct(g, t, "(") || is_punct(g, t, "[") || is_punct(g, t, "{")) depth++;
        else if (is_punct(g, t, ")") || is_punct(g, t, "]") || is_punct(g, t, "}")) depth--;
        if (depth || !(is_kw(g, t, "union") || is_kw(g, t, "except") || is_kw(g, t, "intersect") ||
                       is_kw(g, t, "otherwise")))
            continue;
        if (n + 1 == GQL_PARTS) return fail(g, t, "too many parts in a composite query");
        end[n] = t;
        op[n] = is_kw(g, t, "union") ? 'U' : is_kw(g, t, "except") ? 'E' : is_kw(g, t, "intersect") ? 'I' : 'O';
        all[n] = 0;
        if (op[n] != 'O' && (is_kw(g, t + 1, "all") || is_kw(g, t + 1, "distinct"))) {
            all[n] = is_kw(g, t + 1, "all");
            t++;
        }
        at[++n] = t + 1;
    }
    end[n++] = t;
    if (n == 1) return compile(g, o, start, t);
    memset(&acc, 0, sizeof(acc));
    acc.db = g->db;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < n; i++) {
        memset(&part, 0, sizeof(part));
        part.db = g->db;
        reset(g);
        if (at[i] == end[i]) status = fail(g, at[i], "expected a query");
        if (status == DB_OK) status = compile(g, &part, at[i], end[i]);
        if (status == DB_OK && g->verb) status = fail(g, at[i], "a composite query's parts are queries, not changes");
        if (status != DB_OK) { db_free(g->db, part.text); break; }
        memset(&next, 0, sizeof(next));
        next.db = g->db;
        if (!i) {
            put(&next, "(");
            put_out(&next, &part, 0, part.size);
            put(&next, ")");
        } else if (op[i - 1] == 'O') {
            put(&next, "SELECT * EXCLUDE (\"gql side\") FROM (SELECT *, 0 AS \"gql side\" FROM (");
            put_out(&next, &acc, 0, acc.size);
            put(&next, ") AS \"gql a\" UNION ALL SELECT *, 1 AS \"gql side\" FROM (");
            put_out(&next, &part, 0, part.size);
            put(&next, ") AS \"gql b\") AS \"gql u\" ORDER BY \"gql side\" FETCH FIRST 1 ROWS WITH TIES");
        } else {
            put(&next, "(");
            put_out(&next, &acc, 0, acc.size);
            put(&next, op[i - 1] == 'U' ? ") UNION " : op[i - 1] == 'E' ? ") EXCEPT " : ") INTERSECT ");
            put(&next, all[i - 1] ? "ALL (" : "(");
            put_out(&next, &part, 0, part.size);
            put(&next, ")");
        }
        db_free(g->db, part.text);
        db_free(g->db, acc.text);
        acc = next;
        if (acc.failed) status = db_alloc_error(g->db);
    }
    if (status == DB_OK) put_out(o, &acc, 0, acc.size);
    db_free(g->db, acc.text);
    if (status == DB_OK && o->failed) status = db_alloc_error(g->db);
    return status;
}

static int starts_with_word(const char *s, size_t size, size_t *at, const char *word)
{
    size_t n;
    while (*at < size && isspace((unsigned char)s[*at])) (*at)++;
    n = strlen(word);
    if (*at + n > size || ci_ncmp(s + *at, word, n)) return 0;
    if (*at + n < size && (isalnum((unsigned char)s[*at + n]) || s[*at + n] == '_')) return 0;
    *at += n;
    return 1;
}

/* GQL's INSERT: INSERT and a (, which SQL never writes there. */
static int gql_insert(const char *sql, size_t size, size_t at)
{
    if (!starts_with_word(sql, size, &at, "insert")) return 0;
    while (at < size && isspace((unsigned char)sql[at])) at++;
    return at < size && sql[at] == '(';
}

db_status_t db_gql_rewrite(db_t *db, const char *sql, size_t size, char **out)
{
    gql_t *g;
    out_t o;
    size_t at, start, prefix;
    db_status_t status;
    int explain;
    *out = NULL;
    /* CREATE GRAPH and DROP GRAPH (graph_types.c). */
    status = db_graph_ddl_rewrite(db, sql, size, out);
    if (status != DB_OK || *out) return status;
    at = 0;
    explain = starts_with_word(sql, size, &at, "explain");
    if (explain) starts_with_word(sql, size, &at, "analyze");
    else at = 0;
    prefix = at;
    {
        size_t probe;
        probe = at;
        if (!starts_with_word(sql, size, &probe, "match") && !gql_insert(sql, size, at) &&
            !(starts_with_word(sql, size, &probe, "optional") && starts_with_word(sql, size, &probe, "match"))) {
            /* USE graph MATCH, not MySQL's USE database. */
            probe = at;
            if (!starts_with_word(sql, size, &probe, "use")) return DB_OK;
            while (probe < size && isspace((unsigned char)sql[probe])) probe++;
            if (probe < size && sql[probe] == '"') {
                for (probe++; probe < size && sql[probe] != '"'; probe++) {}
                probe++;
            } else while (probe < size && (isalnum((unsigned char)sql[probe]) || sql[probe] == '_')) probe++;
            if (!gql_insert(sql, size, probe) && !starts_with_word(sql, size, &probe, "match")) return DB_OK;
        }
    }
    g = (gql_t *)db_calloc(db, 1, sizeof(*g));
    if (!g) return db_alloc_error(db);
    g->db = db;
    g->sql = sql;
    g->size = size;
    memset(&o, 0, sizeof(o));
    o.db = db;
    status = lex(g);
    start = 0;
    while (status == DB_OK && g->toks[start].at < prefix) start++;
    if (status == DB_OK) {
        if (explain) {
            put_n(&o, sql, prefix);
            put(&o, " ");
        }
        status = composite(g, &o, start);
    }
    db_free(db, g->spec);
    db_free(db, g->toks);
    db_free(db, g);
    if (status != DB_OK) {
        db_free(db, o.text);
        return status;
    }
    *out = o.text;
    return DB_OK;
}
#endif /* DSADB_OMIT_GQL */
