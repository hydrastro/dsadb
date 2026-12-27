/* GQL graph types (ISO/IEC 39075:2024, 12.3 to 12.7 and 18.1), and the
 * graphs made of them:
 *
 *   CREATE [OR REPLACE] [PROPERTY] GRAPH TYPE [IF NOT EXISTS] name
 *     [AS] { element type, ... } | [AS] LIKE graph | AS COPY OF type
 *   DROP [PROPERTY] GRAPH TYPE [IF EXISTS] name
 *   CREATE [OR REPLACE] [PROPERTY] GRAPH [IF NOT EXISTS] name
 *     { :: | TYPED } type | [:: | TYPED] { element type, ... } | LIKE graph
 *   DROP GRAPH [IF EXISTS] name
 *
 * An element type is a node type, (alias :label {property type, ...}) or
 * NODE [TYPE] [name] [:label] [{...}] [AS alias], or an edge type between
 * two of them, (a)-[:label {...}]->(b), (b)<-[:label]-(a) or [DIRECTED]
 * EDGE [TYPE] [name] [:label] [{...}] CONNECTING (a TO b); a property type
 * is name [::] type [NOT NULL], a GQL type (STRING, INT64, FLOAT, ZONED
 * DATETIME, ...) or an SQL one. Each type has one label, as a table here
 * is one label.
 *
 * A graph type is kept as the canonical text of its CREATE GRAPH TYPE in
 * the hidden table ".graph_types" (journaled like any row, so the log,
 * snapshots and dumps carry it). CREATE GRAPH makes a graph of a type in
 * one atomic block of SQL: a table for each node and edge type, named
 * graph_label, with an INTEGER key "id" generated when none is given, its
 * properties, and for an edge "source" and "destination" referring to its
 * ends' tables (both indexed); then the property graph over them. Each
 * table carries a CHECK constraint named "gql graph <name>" (not
 * enforced): what DROP GRAPH drops with the graph. DROP PROPERTY GRAPH,
 * SQL's, drops the definition alone. */
#include "internal.h"
#include "graph_catalog.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define TYPE_CATALOG "\"public\".\".graph_types\""

static int present(db_t *db)
{
    const char *key;
    key = ".graph_types";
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

/* ---- tokens ------------------------------------------------------------ */

enum { K_END, K_NAME, K_QNAME, K_NUMBER, K_STRING, K_PUNCT };

typedef struct lex {
    db_t *db;
    const char *text;
    size_t size, base, at;
    int kind;
    size_t start, len;             /* The current token. */
    db_status_t status;
} lex_t;

static void fail_at(lex_t *l, const char *state, db_status_t code, const char *message)
{
    if (l->status != DB_OK) return;
    l->status = db_fail_state(l->db, state, code, l->base + l->start, message);
    l->kind = K_END;
}

static void syntax(lex_t *l, const char *message)
{
    fail_at(l, "42601", DB_SYNTAX, message);
}

static void next(lex_t *l)
{
    const char *s;
    size_t i, j;
    if (l->status != DB_OK) return;
    s = l->text;
    i = l->at;
    for (;;) {
        while (i < l->size && isspace((unsigned char)s[i])) i++;
        if (i + 1 < l->size && s[i] == '-' && s[i + 1] == '-') {
            while (i < l->size && s[i] != '\n') i++;
        } else if (i + 1 < l->size && s[i] == '/' && s[i + 1] == '*') {
            for (i += 2; i + 1 < l->size && !(s[i] == '*' && s[i + 1] == '/'); i++) {}
            i = i + 2 < l->size ? i + 2 : l->size;
        } else break;
    }
    l->start = i;
    if (i >= l->size || s[i] == ';') {
        l->kind = K_END;
        l->len = 0;
        l->at = i;
        return;
    }
    j = i;
    if (isalpha((unsigned char)s[i]) || s[i] == '_' || (unsigned char)s[i] >= 128) {
        while (j < l->size && (isalnum((unsigned char)s[j]) || s[j] == '_' || (unsigned char)s[j] >= 128)) j++;
        l->kind = K_NAME;
    } else if (s[i] == '"' || s[i] == '`' || s[i] == '\'') {
        for (j = i + 1; j < l->size; j++)
            if (s[j] == s[i]) {
                if (j + 1 < l->size && s[j + 1] == s[i]) j++;
                else break;
            }
        if (j >= l->size) {
            l->at = l->size;
            syntax(l, s[i] == '\'' ? "unterminated string" : "unterminated quoted name");
            return;
        }
        j++;
        l->kind = s[i] == '\'' ? K_STRING : K_QNAME;
    } else if (isdigit((unsigned char)s[i])) {
        while (j < l->size && isdigit((unsigned char)s[j])) j++;
        l->kind = K_NUMBER;
    } else {
        j = i + 1;
        if (i + 1 < l->size && ((s[i] == '-' && s[i + 1] == '>') || (s[i] == '<' && s[i + 1] == '-') ||
                                (s[i] == ':' && s[i + 1] == ':')))
            j = i + 2;
        l->kind = K_PUNCT;
    }
    l->len = j - i;
    l->at = j;
}

static void lex_init(lex_t *l, db_t *db, const char *text, size_t size, size_t base)
{
    memset(l, 0, sizeof(*l));
    l->db = db;
    l->text = text;
    l->size = size;
    l->base = base;
    l->status = DB_OK;
    next(l);
}

static int is_word(const lex_t *l, const char *word)
{
    size_t i, n;
    if (l->kind != K_NAME) return 0;
    n = strlen(word);
    if (n != l->len) return 0;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)l->text[l->start + i]) != word[i]) return 0;
    return 1;
}

static int take(lex_t *l, const char *word)
{
    if (!is_word(l, word)) return 0;
    next(l);
    return 1;
}

static int is_punct(const lex_t *l, const char *p)
{
    return l->kind == K_PUNCT && l->len == strlen(p) && !memcmp(l->text + l->start, p, l->len);
}

static int take_punct(lex_t *l, const char *p)
{
    if (!is_punct(l, p)) return 0;
    next(l);
    return 1;
}

static void expect_punct(lex_t *l, const char *p, const char *message)
{
    if (!take_punct(l, p)) syntax(l, message);
}

static int is_name(const lex_t *l)
{
    return l->kind == K_NAME || (l->kind == K_QNAME && l->text[l->start] != '\'');
}

/* A name, folded as SQL folds it (unquoted lower case, quoted exact). */
static int name(lex_t *l, char *out)
{
    size_t i, n;
    if (l->status != DB_OK) return 0;
    if (!is_name(l)) {
        syntax(l, "expected a name");
        return 0;
    }
    if (l->kind == K_NAME) {
        if (l->len >= 64) { fail_at(l, "42622", DB_LIMIT, "names have at most 63 bytes"); return 0; }
        for (i = 0; i < l->len; i++) out[i] = (char)tolower((unsigned char)l->text[l->start + i]);
        out[l->len] = '\0';
    } else {
        for (i = l->start + 1, n = 0; i + 1 < l->start + l->len; i++) {
            if (l->text[i] == l->text[l->start]) i++;
            if (n == 63) { fail_at(l, "42622", DB_LIMIT, "names have at most 63 bytes"); return 0; }
            out[n++] = l->text[i];
        }
        out[n] = '\0';
        if (!n) { syntax(l, "a name is not empty"); return 0; }
    }
    next(l);
    return 1;
}

/* ---- reading a type ---------------------------------------------------- */

/* GQL's value types, as SQL's (others are SQL's own, kept as written). */
static const char *const value_types[][2] = {
    {"string", "TEXT"}, {"bool", "BOOLEAN"}, {"boolean", "BOOLEAN"},
    {"int", "INTEGER"}, {"integer", "INTEGER"}, {"int32", "INTEGER"}, {"integer32", "INTEGER"},
    {"signed integer", "INTEGER"}, {"int64", "BIGINT"}, {"integer64", "BIGINT"}, {"signed bigint", "BIGINT"},
    {"int16", "SMALLINT"}, {"integer16", "SMALLINT"}, {"int8", "SMALLINT"}, {"integer8", "SMALLINT"},
    {"uint8", "SMALLINT"}, {"uint16", "INTEGER"}, {"uint32", "BIGINT"}, {"uint64", "NUMERIC(20)"},
    {"uint", "BIGINT"}, {"unsigned integer", "BIGINT"},
    {"float", "DOUBLE PRECISION"}, {"float64", "DOUBLE PRECISION"}, {"double", "DOUBLE PRECISION"},
    {"real64", "DOUBLE PRECISION"}, {"float32", "REAL"}, {"real32", "REAL"}, {"float16", "REAL"},
    {"local datetime", "TIMESTAMP"}, {"local timestamp", "TIMESTAMP"},
    {"zoned datetime", "TIMESTAMP WITH TIME ZONE"}, {"zoned timestamp", "TIMESTAMP WITH TIME ZONE"},
    {"local time", "TIME"}, {"zoned time", "TIME WITH TIME ZONE"}, {"duration", "INTERVAL"},
    {"bytes", "BYTEA"}, {"varbinary", "BYTEA"}
};

/* A property's type, up to the , or } that ends it (NOT NULL not
 * included): GQL's named as SQL's, any other as written. */
static void value_type(lex_t *l, db_graph_type_property_t *p)
{
    char words[96];
    size_t from, to, n, i, depth;
    int simple;
    from = l->start;
    to = from;
    n = 0;
    simple = 1;
    words[0] = '\0';
    for (depth = 0; l->status == DB_OK && l->kind != K_END; next(l)) {
        if (!depth && (is_punct(l, ",") || is_punct(l, "}"))) break;
        if (!depth && is_word(l, "not")) break;
        if (is_punct(l, "(")) depth++;
        else if (is_punct(l, ")") && depth) depth--;
        if (l->kind != K_NAME) simple = 0;
        if (simple) {
            if (n + l->len + 2 > sizeof(words)) simple = 0;
            else {
                if (n) words[n++] = ' ';
                for (i = 0; i < l->len; i++) words[n++] = (char)tolower((unsigned char)l->text[l->start + i]);
                words[n] = '\0';
            }
        }
        to = l->start + l->len;
    }
    if (l->status != DB_OK) return;
    if (to == from) { syntax(l, "expected a property's type"); return; }
    for (i = 0; simple && i < sizeof(value_types) / sizeof(value_types[0]); i++)
        if (!strcmp(words, value_types[i][0])) {
            strcpy(p->type, value_types[i][1]);
            return;
        }
    /* An SQL type, its spaces as one. */
    for (i = from, n = 0; i < to; i++) {
        if (isspace((unsigned char)l->text[i])) {
            if (n && p->type[n - 1] != ' ') p->type[n++] = ' ';
            continue;
        }
        if (n + 1 >= sizeof(p->type)) { fail_at(l, "42622", DB_LIMIT, "a property's type is too long"); return; }
        p->type[n++] = l->text[i];
    }
    p->type[n] = '\0';
}

/* {name [::] type [NOT NULL], ...} */
static void property_types(lex_t *l, db_graph_element_type_t *e)
{
    size_t i;
    next(l);
    while (l->status == DB_OK && !is_punct(l, "}")) {
        db_graph_type_property_t *p;
        if (e->properties == DB_GRAPH_PROPERTY_LIMIT) {
            fail_at(l, "54011", DB_LIMIT, "a node or edge type has at most 8 properties here");
            return;
        }
        p = &e->property[e->properties];
        memset(p, 0, sizeof(*p));
        if (!name(l, p->name)) return;
        for (i = 0; i < e->properties; i++)
            if (!strcmp(e->property[i].name, p->name)) {
                fail_at(l, "42701", DB_CONSTRAINT, "a property is named twice in one type");
                return;
            }
        take_punct(l, "::");
        value_type(l, p);
        if (take(l, "not")) {
            if (!take(l, "null")) { syntax(l, "expected NULL after NOT"); return; }
            p->not_null = 1;
        }
        e->properties++;
        if (!take_punct(l, ",")) break;
    }
    expect_punct(l, "}", "expected } to end the property types");
}

/* A label set: : label, IS label, LABEL label or LABELS label (one). */
static int label_set(lex_t *l, char *label)
{
    if (!take_punct(l, ":") && !take(l, "is") && !take(l, "label") && !take(l, "labels")) return 0;
    if (!name(l, label)) return 0;
    if (is_punct(l, "&")) {
        fail_at(l, "0A000", DB_UNSUPPORTED, "a node or edge type has one label here");
        return 0;
    }
    return 1;
}

/* What a pair of parentheses or a phrase says of a node type: an alias,
 * a label and property types, each maybe. */
typedef struct filler {
    char alias[64], label[64];
    int has_props;
    db_graph_element_type_t element;
} filler_t;

static void node_filler(lex_t *l, filler_t *f, const char *close)
{
    if (is_name(l) && !is_word(l, "is") && !is_word(l, "label") && !is_word(l, "labels")) name(l, f->alias);
    label_set(l, f->label);
    if (is_punct(l, "{")) {
        f->has_props = 1;
        property_types(l, &f->element);
    }
    if (close) expect_punct(l, close, "expected ) to end the node type");
}

/* The node type an edge type's end names: by alias, label or name. */
static int node_ref(lex_t *l, db_graph_type_t *t, const filler_t *f, const char *const *aliases, char *label)
{
    size_t i;
    const char *want;
    if (f->has_props) {
        syntax(l, "an edge type's end names a node type: describe the node type apart");
        return 0;
    }
    want = f->label[0] ? f->label : f->alias;
    if (!want[0]) {
        syntax(l, "an edge type's end names a node type by its alias or label");
        return 0;
    }
    for (i = 0; i < t->count; i++) {
        if (t->element[i].edge) continue;
        if (!strcmp(t->element[i].label, want) || (aliases[i] && aliases[i][0] && !f->label[0] &&
                                                    !strcmp(aliases[i], want))) {
            strcpy(label, t->element[i].label);
            return 1;
        }
    }
    fail_at(l, "42704", DB_NOT_FOUND, "an edge type's end is no node type of the graph type");
    return 0;
}

typedef struct reading {
    lex_t *l;
    db_graph_type_t *t;
    char aliases[2 * DB_GRAPH_MAPPINGS][64];
} reading_t;

static db_graph_element_type_t *add_element(reading_t *r, int edge)
{
    size_t i, kind;
    db_graph_type_t *t;
    t = r->t;
    for (i = kind = 0; i < t->count; i++)
        if (t->element[i].edge == edge) kind++;
    if (kind == DB_GRAPH_MAPPINGS || t->count == 2 * DB_GRAPH_MAPPINGS) {
        fail_at(r->l, "54011", DB_LIMIT, edge ? "a graph type has at most 8 edge types here" :
                                                "a graph type has at most 8 node types here");
        return NULL;
    }
    r->aliases[t->count][0] = '\0';
    return &t->element[t->count];
}

static void add_node(reading_t *r, filler_t *f, const char *type_name)
{
    db_graph_element_type_t *e;
    size_t i;
    e = add_element(r, 0);
    if (!e) return;
    *e = f->element;
    e->edge = 0;
    strcpy(e->label, f->label[0] ? f->label : type_name);
    if (!e->label[0]) {
        syntax(r->l, "a node type needs a label");
        return;
    }
    for (i = 0; i < r->t->count; i++)
        if (!r->t->element[i].edge && !strcmp(r->t->element[i].label, e->label)) {
            fail_at(r->l, "42710", DB_CONSTRAINT, "two node types have one label");
            return;
        }
    strcpy(r->aliases[r->t->count], f->alias[0] ? f->alias : type_name);
    r->t->count++;
}

static void add_edge(reading_t *r, filler_t *f, const char *type_name, const char *source, const char *destination)
{
    db_graph_element_type_t *e;
    size_t i;
    e = add_element(r, 1);
    if (!e) return;
    *e = f->element;
    e->edge = 1;
    strcpy(e->label, f->label[0] ? f->label : f->alias[0] ? f->alias : type_name);
    if (!e->label[0]) {
        syntax(r->l, "an edge type needs a label");
        return;
    }
    for (i = 0; i < r->t->count; i++)
        if (r->t->element[i].edge && !strcmp(r->t->element[i].label, e->label)) {
            fail_at(r->l, "42710", DB_CONSTRAINT, "two edge types have one label");
            return;
        }
    strcpy(e->source, source);
    strcpy(e->destination, destination);
    r->t->count++;
}

static const char *const *alias_list(reading_t *r, const char **list)
{
    size_t i;
    for (i = 0; i < r->t->count; i++) list[i] = r->aliases[i];
    return list;
}

/* (src)-[...]->(dst) or (dst)<-[...]-(src), after its first end. */
static void edge_pattern(reading_t *r, filler_t *first, const char *type_name)
{
    lex_t *l;
    filler_t arc, second;
    char a[64], b[64];
    const char *list[2 * DB_GRAPH_MAPPINGS];
    int left;
    l = r->l;
    left = is_punct(l, "<-");
    if (is_punct(l, "~") || (is_punct(l, "<") && !left)) {
        fail_at(l, "0A000", DB_UNSUPPORTED, "edge types here are directed");
        return;
    }
    next(l);
    memset(&arc, 0, sizeof(arc));
    if (!take_punct(l, "[")) {
        syntax(l, "an edge type is written -[:label {...}]-> here");
        return;
    }
    node_filler(l, &arc, "]");
    if (l->status != DB_OK) return;
    if (left) expect_punct(l, "-", "expected - after <-[...]");
    else if (is_punct(l, "-") || is_punct(l, "~")) {
        fail_at(l, "0A000", DB_UNSUPPORTED, "edge types here are directed");
        return;
    } else expect_punct(l, "->", "expected -> after -[...]");
    expect_punct(l, "(", "expected ( to start the edge type's other end");
    memset(&second, 0, sizeof(second));
    node_filler(l, &second, ")");
    if (l->status != DB_OK) return;
    alias_list(r, list);
    if (!node_ref(l, r->t, first, list, a) || !node_ref(l, r->t, &second, list, b)) return;
    add_edge(r, &arc, type_name, left ? b : a, left ? a : b);
}

static void element_type(reading_t *r)
{
    lex_t *l;
    filler_t f;
    char type_name[64];
    int node, edge;
    l = r->l;
    memset(&f, 0, sizeof(f));
    type_name[0] = '\0';
    node = take(l, "node") || take(l, "vertex");
    edge = 0;
    if (!node) {
        if (take(l, "undirected")) {
            fail_at(l, "0A000", DB_UNSUPPORTED, "edge types here are directed");
            return;
        }
        edge = take(l, "directed");
        if (take(l, "edge") || take(l, "relationship")) edge = 1;
        else if (edge) { syntax(l, "expected EDGE after DIRECTED"); return; }
    }
    if (node || edge) {
        take(l, "type");
        if (is_name(l) && !is_word(l, "is") && !is_word(l, "label") && !is_word(l, "labels") &&
            !is_word(l, "connecting") && !is_word(l, "as")) name(l, type_name);
    }
    if (l->status != DB_OK) return;
    if (take_punct(l, "(")) {
        node_filler(l, &f, ")");
        if (l->status != DB_OK) return;
        if (is_punct(l, "-") || is_punct(l, "<-") || is_punct(l, "~") || is_punct(l, "<")) {
            if (node) { syntax(l, "a node type has no edge"); return; }
            edge_pattern(r, &f, type_name);
            return;
        }
        if (edge) { syntax(l, "expected -[...]-> after the edge type's first end"); return; }
        add_node(r, &f, type_name);
        return;
    }
    if (!node && !edge) {
        syntax(l, "expected a node type (...) or an edge type (...)-[...]->(...)");
        return;
    }
    /* A phrase: [label set] [{...}], then AS alias, or CONNECTING (a TO b). */
    label_set(l, f.label);
    if (is_punct(l, "{")) {
        f.has_props = 1;
        property_types(l, &f.element);
    }
    if (l->status != DB_OK) return;
    if (node) {
        if (take(l, "as")) name(l, f.alias);
        if (l->status == DB_OK) add_node(r, &f, type_name);
        return;
    }
    {
        filler_t a, b;
        char x[64], y[64];
        const char *list[2 * DB_GRAPH_MAPPINGS];
        if (!take(l, "connecting")) { syntax(l, "expected CONNECTING (source TO destination)"); return; }
        expect_punct(l, "(", "expected ( after CONNECTING");
        memset(&a, 0, sizeof(a));
        memset(&b, 0, sizeof(b));
        if (l->status == DB_OK) name(l, a.alias);
        if (l->status == DB_OK && !take(l, "to") && !take_punct(l, "->")) {
            syntax(l, "expected TO between an edge type's ends");
            return;
        }
        if (l->status == DB_OK) name(l, b.alias);
        expect_punct(l, ")", "expected ) to end CONNECTING");
        if (l->status != DB_OK) return;
        alias_list(r, list);
        if (!node_ref(l, r->t, &a, list, x) || !node_ref(l, r->t, &b, list, y)) return;
        f.alias[0] = '\0';
        add_edge(r, &f, type_name, x, y);
    }
}

/* { element type, ... } at l. */
static void read_spec(lex_t *l, db_graph_type_t *t)
{
    reading_t *r;
    size_t i, nodes;
    r = (reading_t *)db_calloc(l->db, 1, sizeof(*r));
    if (!r) { l->status = db_alloc_error(l->db); return; }
    r->l = l;
    r->t = t;
    memset(t, 0, sizeof(*t));
    expect_punct(l, "{", "expected { to start the graph type");
    while (l->status == DB_OK && !is_punct(l, "}")) {
        element_type(r);
        if (!take_punct(l, ",")) break;
    }
    expect_punct(l, "}", "expected } to end the graph type");
    db_free(l->db, r);
    for (i = nodes = 0; i < t->count; i++)
        if (!t->element[i].edge) nodes++;
    if (l->status == DB_OK && !nodes) fail_at(l, "42601", DB_SYNTAX, "a graph type needs a node type");
}

db_status_t db_graph_type_parse(db_t *db, const char *text, size_t size, size_t base, db_graph_type_t *out)
{
    lex_t l;
    lex_init(&l, db, text, size, base);
    read_spec(&l, out);
    if (l.status == DB_OK && l.kind != K_END) syntax(&l, "unexpected text after the graph type");
    return l.status;
}

/* ---- the catalog ------------------------------------------------------- */

static db_status_t ensure(db_t *db)
{
    if (present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " TYPE_CATALOG " (name VARCHAR(63) PRIMARY KEY, owner VARCHAR(127), "
                      "definition TEXT NOT NULL)", 1, NULL, NULL);
}

typedef struct found {
    char *definition, *owner;
} found_t;

static db_status_t found_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    found_t *f;
    f = (found_t *)u;
    if (b->column_count != 2 || b->columns[0].type != DB_TEXT || !b->columns[0].valid[i])
        return db_fail(db, DB_CORRUPT, 0, "invalid graph type catalog row");
    f->definition = (char *)db_alloc(db, b->columns[0].texts[i].size + 1);
    if (!f->definition) return db_alloc_error(db);
    memcpy(f->definition, b->columns[0].texts[i].data, b->columns[0].texts[i].size);
    f->definition[b->columns[0].texts[i].size] = '\0';
    if (b->columns[1].valid[i] && b->columns[1].texts[i].size < 127) {
        f->owner = (char *)db_alloc(db, b->columns[1].texts[i].size + 1);
        if (!f->owner) return db_alloc_error(db);
        memcpy(f->owner, b->columns[1].texts[i].data, b->columns[1].texts[i].size);
        f->owner[b->columns[1].texts[i].size] = '\0';
    }
    return DB_OK;
}

static db_status_t lookup(db_t *db, const char *type_name, found_t *f)
{
    f->definition = f->owner = NULL;
    if (!present(db)) return DB_OK;
    return catalog_sql(db, "SELECT definition, owner FROM " TYPE_CATALOG " WHERE name = ?", &type_name, 1,
                       found_row, f);
}

static void found_free(db_t *db, found_t *f)
{
    db_free(db, f->definition);
    db_free(db, f->owner);
}

/* The element types a definition (CREATE GRAPH TYPE "name" {...}) gives. */
static db_status_t definition_type(db_t *db, const char *definition, db_graph_type_t *t)
{
    const char *brace;
    brace = strchr(definition, '{');
    if (!brace) return db_fail(db, DB_CORRUPT, 0, "invalid graph type definition");
    return db_graph_type_parse(db, brace, strlen(brace), 0, t);
}

db_status_t db_graph_type_get(db_t *db, const char *type_name, db_graph_type_t *out)
{
    found_t f;
    db_status_t status;
    status = lookup(db, type_name, &f);
    if (status == DB_OK && !f.definition) status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown graph type");
    if (status == DB_OK) status = definition_type(db, f.definition, out);
    found_free(db, &f);
    return status;
}

/* The type of a property graph: its labels and their properties, typed
 * as their columns are. */
db_status_t db_graph_type_of(db_t *db, const char *graph, db_graph_type_t *out)
{
    db_graph_spec_t *spec;
    db_graph_properties_t props;
    db_status_t status;
    size_t i, j, k, n;
    spec = NULL;
    status = db_graph_spec_get(db, graph, &spec);
    if (status != DB_OK) return status;
    memset(out, 0, sizeof(*out));
    n = spec->vertices + spec->edges;
    for (i = 0; status == DB_OK && i < n; i++) {
        db_graph_element_type_t *e;
        const char *table, *label;
        db_table_t **found;
        int edge;
        edge = i >= spec->vertices;
        table = edge ? spec->edge[i - spec->vertices].table : spec->vertex[i].table;
        label = edge ? spec->edge[i - spec->vertices].label : spec->vertex[i].label;
        e = &out->element[out->count++];
        e->edge = edge;
        strcpy(e->label, label);
        if (edge) {
            const db_graph_edge_def_t *d;
            d = &spec->edge[i - spec->vertices];
            for (j = 0; j < spec->vertices; j++) {
                if (!strcmp(spec->vertex[j].table, d->src_table)) strcpy(e->source, spec->vertex[j].label);
                if (!strcmp(spec->vertex[j].table, d->dst_table)) strcpy(e->destination, spec->vertex[j].label);
            }
        }
        status = db_graph_label_properties(db, graph, edge, label, &props);
        if (status != DB_OK) break;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &table);
        for (j = 0; found && j < props.count; j++) {
            db_graph_type_property_t *p;
            db_sql_text_t type;
            for (k = 0; k < ds_vec_size(&(*found)->columns); k++)
                if (!strcmp(((db_column_t *)ds_vec_at(&(*found)->columns, k))->name, props.items[j].column)) break;
            if (k == ds_vec_size(&(*found)->columns)) continue;
            p = &e->property[e->properties++];
            strcpy(p->name, props.items[j].name);
            memset(&type, 0, sizeof(type));
            type.db = db;
            db_sql_column_type(&type, (db_column_t *)ds_vec_at(&(*found)->columns, k));
            if (type.failed || type.size >= sizeof(p->type)) {
                db_free(db, type.data);
                status = type.failed ? db_alloc_error(db) : db_fail_state(db, "42622", DB_LIMIT, 0,
                                                                          "a property's type is too long");
                break;
            }
            memcpy(p->type, type.data, type.size);
            p->type[type.size] = '\0';
            db_free(db, type.data);
            p->not_null = ((db_column_t *)ds_vec_at(&(*found)->columns, k))->not_null;
        }
    }
    db_free(db, spec);
    return status;
}

/* The canonical text of a type: {(:"a" {"p" TYPE}), (:"a")-[:"e"]->(:"a")}. */
void db_graph_type_text(const db_graph_type_t *t, db_sql_text_t *b)
{
    size_t i, j, n;
    int pass;
    db_sql_put(b, "{");
    for (pass = n = 0; pass < 2; pass++)
        for (i = 0; i < t->count; i++) {
            const db_graph_element_type_t *e;
            e = &t->element[i];
            if (e->edge != pass) continue;
            if (n++) db_sql_put(b, ", ");
            if (e->edge) {
                db_sql_put(b, "(:");
                db_sql_quoted(b, e->source, '"');
                db_sql_put(b, ")-[:");
            } else db_sql_put(b, "(:");
            db_sql_quoted(b, e->label, '"');
            if (e->properties) {
                db_sql_put(b, " {");
                for (j = 0; j < e->properties; j++) {
                    if (j) db_sql_put(b, ", ");
                    db_sql_quoted(b, e->property[j].name, '"');
                    db_sql_put(b, " ");
                    db_sql_put(b, e->property[j].type);
                    if (e->property[j].not_null) db_sql_put(b, " NOT NULL");
                }
                db_sql_put(b, "}");
            }
            if (e->edge) {
                db_sql_put(b, "]->(:");
                db_sql_quoted(b, e->destination, '"');
            }
            db_sql_put(b, ")");
        }
    db_sql_put(b, "}");
}

/* ---- CREATE GRAPH TYPE and DROP GRAPH TYPE ------------------------------ */

typedef struct type_ddl {
    int if_exists;                 /* IF NOT EXISTS, or DROP's IF EXISTS. */
    char name[64];
    char like[64];                 /* LIKE graph */
    char copy[64];                 /* AS COPY OF type */
    db_graph_type_t *type;         /* A specification, read. */
} type_ddl_t;

/* The text after GRAPH TYPE: [IF [NOT] EXISTS] name, then for CREATE
 * [AS] {...} | [AS] LIKE graph | AS COPY OF type. */
static db_status_t read_type_ddl(db_t *db, const char *text, size_t base, int creating, type_ddl_t *d)
{
    lex_t l;
    lex_init(&l, db, text, strlen(text), base);
    memset(d, 0, sizeof(*d));
    if (take(&l, "if")) {
        if (creating && !take(&l, "not")) syntax(&l, "expected IF NOT EXISTS");
        if (!take(&l, "exists")) syntax(&l, creating ? "expected IF NOT EXISTS" : "expected IF EXISTS");
        d->if_exists = 1;
    }
    name(&l, d->name);
    if (creating && l.status == DB_OK) {
        int as;
        as = take(&l, "as");
        if (take(&l, "like")) name(&l, d->like);
        else if (as && take(&l, "copy")) {
            if (!take(&l, "of")) syntax(&l, "expected COPY OF");
            name(&l, d->copy);
        } else if (is_punct(&l, "{")) {
            d->type = (db_graph_type_t *)db_calloc(db, 1, sizeof(*d->type));
            if (!d->type) return db_alloc_error(db);
            read_spec(&l, d->type);
        } else syntax(&l, "expected the graph type: {...}, LIKE graph or AS COPY OF type");
    }
    if (l.status == DB_OK && l.kind != K_END) syntax(&l, "unexpected text after the statement");
    if (l.status != DB_OK) {
        db_free(db, d->type);
        d->type = NULL;
    }
    return l.status;
}

db_status_t db_graph_type_check(db_stmt_t *s, size_t base)
{
    type_ddl_t d;
    db_status_t status;
    status = read_type_ddl(s->db, s->cube_text, base, s->cube_flags & 1, &d);
    db_free(s->db, d.type);
    return status;
}

static db_status_t create_type(db_stmt_t *s)
{
    db_t *db;
    type_ddl_t d;
    found_t old;
    db_sql_text_t def;
    db_status_t status;
    const char *values[3];
    db = s->db;
    memset(&def, 0, sizeof(def));
    def.db = db;
    old.definition = old.owner = NULL;
    status = read_type_ddl(db, s->cube_text, 0, 1, &d);
    if (status == DB_OK && !d.type) {
        d.type = (db_graph_type_t *)db_calloc(db, 1, sizeof(*d.type));
        if (!d.type) status = db_alloc_error(db);
        else if (d.like[0]) status = db_graph_type_of(db, d.like, d.type);
        else status = db_graph_type_get(db, d.copy, d.type);
    }
    if (status == DB_OK) status = lookup(db, d.name, &old);
    if (status == DB_OK && old.definition) {
        if (d.if_exists) goto done;
        if (!(s->cube_flags & 2)) status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, "graph type already exists");
        else if (old.owner && strcmp(old.owner, db_current_user(db)) && !db_is_owner_user(db_current_user(db)))
            status = db_fail_state(db, "42501", DB_DENIED, 0, "must be the graph type's owner to replace it");
    }
    if (status == DB_OK) status = ensure(db);
    if (status == DB_OK) {
        db_sql_put(&def, "CREATE GRAPH TYPE ");
        db_sql_quoted(&def, d.name, '"');
        db_sql_put(&def, " ");
        db_graph_type_text(d.type, &def);
        if (def.failed) status = db_alloc_error(db);
    }
    values[0] = d.name;
    if (status == DB_OK && old.definition)
        status = catalog_sql(db, "DELETE FROM " TYPE_CATALOG " WHERE name = ?", values, 1, NULL, NULL);
    if (status == DB_OK) {
        values[1] = db_current_user(db);
        values[2] = def.data;
        status = catalog_sql(db, "INSERT INTO " TYPE_CATALOG " VALUES (?, ?, ?)", values, 3, NULL, NULL);
    }
done:
    found_free(db, &old);
    db_free(db, def.data);
    db_free(db, d.type);
    return status;
}

static db_status_t drop_type(db_stmt_t *s)
{
    db_t *db;
    type_ddl_t d;
    found_t old;
    db_status_t status;
    const char *values[1];
    db = s->db;
    old.definition = old.owner = NULL;
    status = read_type_ddl(db, s->cube_text, 0, 0, &d);
    if (status == DB_OK) status = lookup(db, d.name, &old);
    if (status == DB_OK && !old.definition && !d.if_exists)
        status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown graph type");
    if (status == DB_OK && old.definition && old.owner && strcmp(old.owner, db_current_user(db)) &&
        !db_is_owner_user(db_current_user(db)))
        status = db_fail_state(db, "42501", DB_DENIED, 0, "must be the graph type's owner to drop it");
    values[0] = d.name;
    if (status == DB_OK && old.definition)
        status = catalog_sql(db, "DELETE FROM " TYPE_CATALOG " WHERE name = ?", values, 1, NULL, NULL);
    found_free(db, &old);
    db_free(db, d.type);
    return status;
}

db_status_t db_graph_type_ddl(db_stmt_t *s)
{
    db_status_t status;
    if (s->db->writer || s->db->read_store)
        return db_fail_state(s->db, "0A000", DB_STATE, 0, "graph type DDL needs a resident writer");
    status = (s->cube_flags & 1) ? create_type(s) : drop_type(s);
    if (status == DB_OK) s->db->resolution_serial++;
    return status;
}

typedef struct dump {
    db_dump_writer_t write;
    void *user;
} dump_t;

static db_status_t dump_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    dump_t *d;
    db_sql_text_t t;
    db_status_t status;
    int saved;
    d = (dump_t *)u;
    if (b->columns[0].type != DB_TEXT || !b->columns[0].valid[i])
        return db_fail(db, DB_CORRUPT, 0, "invalid graph type catalog row");
    memset(&t, 0, sizeof(t));
    t.db = db;
    db_sql_add(&t, b->columns[0].texts[i].data, b->columns[0].texts[i].size);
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

db_status_t db_graph_type_dump(db_t *db, db_dump_writer_t write, void *user)
{
    dump_t d;
    if (!present(db)) return DB_OK;
    d.write = write;
    d.user = user;
    return catalog_sql(db, "SELECT definition FROM " TYPE_CATALOG " ORDER BY name", NULL, 0, dump_row, &d);
}

/* ---- CREATE GRAPH and DROP GRAPH ---------------------------------------- */

/* graph_label, as a table's name. */
static db_status_t member_table(db_t *db, const char *graph, const char *label, char *out)
{
    if (strlen(graph) + 1 + strlen(label) > 63)
        return db_fail_state(db, "42622", DB_LIMIT, 0,
                             "a graph's name and a label make a table name of at most 63 bytes");
    sprintf(out, "%s_%s", graph, label);
    return DB_OK;
}

static void put_mark(db_sql_text_t *b, const char *graph)
{
    char mark[96];
    sprintf(mark, "gql graph %s", graph);
    db_sql_put(b, ", CONSTRAINT ");
    db_sql_quoted(b, mark, '"');
    db_sql_put(b, " CHECK (TRUE) NOT ENFORCED");
}

/* The statements that make graph `graph` of type t, each ending in "; ". */
db_status_t db_graph_type_make(db_t *db, const char *graph, const db_graph_type_t *t, db_sql_text_t *b)
{
    char table[64], other[64], index[64];
    size_t i, j, n;
    int pass;
    for (i = 0; i < t->count; i++)
        for (j = 0; j < t->count; j++)
            if (t->element[i].edge != t->element[j].edge && !strcmp(t->element[i].label, t->element[j].label))
                return db_fail_state(db, "42710", DB_CONSTRAINT, 0,
                                     "a node type and an edge type share a label: their tables would share a name");
    for (pass = 0; pass < 2; pass++)
        for (i = 0; i < t->count; i++) {
            const db_graph_element_type_t *e;
            db_status_t status;
            e = &t->element[i];
            if (e->edge != pass) continue;
            status = member_table(db, graph, e->label, table);
            if (status != DB_OK) return status;
            for (j = 0; j < e->properties; j++) {
                if (e->edge && (!strcmp(e->property[j].name, "source") || !strcmp(e->property[j].name, "destination")))
                    return db_fail_state(db, "42710", DB_CONSTRAINT, 0,
                                         "an edge type's ends are its source and destination: name the property "
                                         "otherwise");
                if (!strcmp(e->property[j].name, "id") && strcmp(e->property[j].type, "INTEGER"))
                    return db_fail_state(db, "42804", DB_TYPE, 0, "a type's id property is its key: an INTEGER");
            }
            db_sql_put(b, "CREATE TABLE ");
            db_sql_quoted(b, table, '"');
            db_sql_put(b, " (\"id\" INTEGER GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY");
            if (e->edge) {
                status = member_table(db, graph, e->source, other);
                if (status != DB_OK) return status;
                db_sql_put(b, ", \"source\" INTEGER NOT NULL REFERENCES ");
                db_sql_quoted(b, other, '"');
                db_sql_put(b, " (\"id\"), \"destination\" INTEGER NOT NULL REFERENCES ");
                status = member_table(db, graph, e->destination, other);
                if (status != DB_OK) return status;
                db_sql_quoted(b, other, '"');
                db_sql_put(b, " (\"id\")");
            }
            for (j = 0; j < e->properties; j++) {
                if (!strcmp(e->property[j].name, "id")) continue;
                db_sql_put(b, ", ");
                db_sql_quoted(b, e->property[j].name, '"');
                db_sql_put(b, " ");
                db_sql_put(b, e->property[j].type);
                if (e->property[j].not_null) db_sql_put(b, " NOT NULL");
            }
            put_mark(b, graph);
            db_sql_put(b, "); ");
            for (j = 0; e->edge && j < 2; j++) {
                if (strlen(table) + 12 > 63) break;
                sprintf(index, "%s_%s", table, j ? "destination" : "source");
                db_sql_put(b, "CREATE INDEX ");
                db_sql_quoted(b, index, '"');
                db_sql_put(b, " ON ");
                db_sql_quoted(b, table, '"');
                db_sql_put(b, j ? " (\"destination\"); " : " (\"source\"); ");
            }
        }
    db_sql_put(b, "CREATE PROPERTY GRAPH ");
    db_sql_quoted(b, graph, '"');
    for (pass = 0; pass < 2; pass++) {
        for (i = n = 0; i < t->count; i++) {
            const db_graph_element_type_t *e;
            size_t shown;
            e = &t->element[i];
            if (e->edge != pass) continue;
            db_sql_put(b, n++ ? ", " : pass ? " EDGE TABLES (" : " VERTEX TABLES (");
            member_table(db, graph, e->label, table);
            db_sql_quoted(b, table, '"');
            db_sql_put(b, " KEY (\"id\")");
            if (e->edge) {
                db_sql_put(b, " SOURCE KEY (\"source\") REFERENCES ");
                member_table(db, graph, e->source, other);
                db_sql_quoted(b, other, '"');
                db_sql_put(b, " (\"id\") DESTINATION KEY (\"destination\") REFERENCES ");
                member_table(db, graph, e->destination, other);
                db_sql_quoted(b, other, '"');
                db_sql_put(b, " (\"id\")");
            }
            db_sql_put(b, " LABEL ");
            db_sql_quoted(b, e->label, '"');
            for (j = shown = 0; j < e->properties; j++) {
                if (!strcmp(e->property[j].name, "id")) continue;
                db_sql_put(b, shown++ ? ", " : " PROPERTIES (");
                db_sql_quoted(b, e->property[j].name, '"');
            }
            if (shown) db_sql_put(b, ")");
        }
        if (n) db_sql_put(b, ")");
    }
    db_sql_put(b, "; ");
    return b->failed ? db_alloc_error(db) : DB_OK;
}

/* Whether table carries the mark of graph's CREATE GRAPH. */
static int made_by(db_t *db, const char *table, const char *graph)
{
    db_table_t **found;
    char mark[96];
    size_t i;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &table);
    if (!found) return 0;
    sprintf(mark, "gql graph %s", graph);
    for (i = 0; i < ds_vec_size(&(*found)->checks); i++) {
        const db_check_t *c;
        c = (const db_check_t *)ds_vec_at(&(*found)->checks, i);
        if (c->name && !strcmp(c->name, mark)) return 1;
    }
    return 0;
}

/* The statements that drop graph `graph` and the tables its CREATE GRAPH
 * made, each ending in "; "; *missing when there is no such graph. */
static db_status_t drop_graph_sql(db_t *db, const char *graph, db_sql_text_t *b, int *missing)
{
    db_graph_spec_t *spec;
    db_status_t status;
    size_t i, j;
    spec = NULL;
    *missing = 0;
    status = db_graph_spec_get(db, graph, &spec);
    if (status == DB_NOT_FOUND || (status != DB_OK && !strcmp(db->error.sqlstate, "42704"))) {
        db_clear_error(db);
        *missing = 1;
        return DB_OK;
    }
    if (status != DB_OK) return status;
    db_sql_put(b, "DROP PROPERTY GRAPH ");
    db_sql_quoted(b, graph, '"');
    db_sql_put(b, "; ");
    /* Edge tables first: they refer to the vertex tables. */
    for (i = 0; i < spec->edges + spec->vertices; i++) {
        const char *table;
        table = i < spec->edges ? spec->edge[i].table : spec->vertex[i - spec->edges].table;
        for (j = 0; j < i; j++)
            if (!strcmp(table, j < spec->edges ? spec->edge[j].table : spec->vertex[j - spec->edges].table)) break;
        if (j < i || !made_by(db, table, graph)) continue;
        db_sql_put(b, "DROP TABLE ");
        db_sql_quoted(b, table, '"');
        db_sql_put(b, "; ");
    }
    db_free(db, spec);
    return b->failed ? db_alloc_error(db) : DB_OK;
}

/* GQL's CREATE GRAPH and DROP GRAPH, as one atomic block of SQL (*out,
 * or NULL when sql is neither). */
db_status_t db_graph_ddl_rewrite(db_t *db, const char *sql, size_t size, char **out)
{
    lex_t l;
    db_sql_text_t b;
    db_graph_type_t *t;
    char graph[64], other[64];
    int creating, replace, if_exists, missing;
    db_status_t status;
    *out = NULL;
    lex_init(&l, db, sql, size, 0);
    creating = is_word(&l, "create");
    if (!creating && !is_word(&l, "drop")) return DB_OK;
    next(&l);
    replace = 0;
    if (creating && take(&l, "or")) {
        if (!take(&l, "replace")) return DB_OK;
        replace = 1;
    }
    if (take(&l, "property")) {
        /* DROP PROPERTY GRAPH is SQL's: the definition alone. */
        if (!creating) return DB_OK;
    }
    if (!take(&l, "graph") || is_word(&l, "type")) return DB_OK;
    if_exists = 0;
    if (is_word(&l, "if")) {
        next(&l);
        if (creating && !take(&l, "not")) return DB_OK;
        if (!take(&l, "exists")) return DB_OK;
        if_exists = 1;
    }
    if (!is_name(&l)) return DB_OK;
    if (!name(&l, graph)) return l.status;
    if (creating && !is_punct(&l, "::") && !is_punct(&l, "{") && !is_word(&l, "typed") && !is_word(&l, "like") &&
        !is_word(&l, "any") && !is_word(&l, "as"))
        return DB_OK;  /* CREATE PROPERTY GRAPH g VERTEX TABLES ...: SQL's. */
    if (replace && if_exists) {
        syntax(&l, "OR REPLACE and IF NOT EXISTS do not go together");
        return l.status;
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    t = NULL;
    status = DB_OK;
    db_sql_put(&b, "BEGIN ATOMIC ");
    if (creating) {
        t = (db_graph_type_t *)db_calloc(db, 1, sizeof(*t));
        if (!t) return db_alloc_error(db);
        if (take(&l, "any")) {
            fail_at(&l, "0A000", DB_UNSUPPORTED, "a graph here has a closed type: give its node and edge types");
        } else if (take(&l, "as")) {
            fail_at(&l, "0A000", DB_UNSUPPORTED, "AS COPY OF a graph is not supported: make the graph, then INSERT");
        } else if (take(&l, "like")) {
            if (name(&l, other)) status = db_graph_type_of(db, other, t);
        } else {
            if (!take_punct(&l, "::")) take(&l, "typed");
            if (is_punct(&l, "{")) read_spec(&l, t);
            else if (name(&l, other)) status = db_graph_type_get(db, other, t);
        }
        if (status == DB_OK) status = l.status;
        if (status == DB_OK && l.kind != K_END) {
            syntax(&l, "unexpected text after CREATE GRAPH");
            status = l.status;
        }
        if (status == DB_OK) {
            db_graph_spec_t *spec;
            spec = NULL;
            status = db_graph_spec_get(db, graph, &spec);
            if (status == DB_OK) {
                db_free(db, spec);
                if (if_exists) goto done;
                if (!replace) status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, "property graph already exists");
                else status = drop_graph_sql(db, graph, &b, &missing);
            } else if (!strcmp(db->error.sqlstate, "42704")) {
                db_clear_error(db);
                status = DB_OK;
            }
        }
        if (status == DB_OK) status = db_graph_type_make(db, graph, t, &b);
    } else {
        if (l.kind != K_END) {
            syntax(&l, "unexpected text after DROP GRAPH");
            status = l.status;
        }
        if (status == DB_OK) status = drop_graph_sql(db, graph, &b, &missing);
        if (status == DB_OK && missing && !if_exists)
            status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown property graph");
    }
done:
    db_sql_put(&b, "END");
    db_free(db, t);
    if (status == DB_OK && b.failed) status = db_alloc_error(db);
    if (status != DB_OK) {
        db_free(db, b.data);
        return status;
    }
    *out = b.data;
    return DB_OK;
}
