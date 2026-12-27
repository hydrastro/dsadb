/* CQL, Cassandra's query language, compiled into SQL when a statement is
 * prepared under SET language = cql. Keyspaces are schemas and tables are
 * tables, so CQL and SQL read and write the same rows, in the same
 * transactions, with the same indexes, log and snapshots.
 *
 *   CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};
 *   USE ks;
 *   CREATE TABLE readings (sensor int, day date, at timeuuid, value double, tags set<text>,
 *                          PRIMARY KEY ((sensor, day), at)) WITH CLUSTERING ORDER BY (at DESC);
 *   INSERT INTO readings (sensor, day, at, value) VALUES (1, '2026-12-19', now(), 20.5);
 *   UPDATE readings SET tags = tags + {'hot'} WHERE sensor = 1 AND day = '2026-12-19' AND at = ?;
 *   SELECT * FROM readings WHERE sensor = 1 AND day = '2026-12-19' LIMIT 10;
 *
 * As in Cassandra: INSERT and UPDATE write whether or not the row is
 * there; IF NOT EXISTS, IF EXISTS and IF conditions answer [applied];
 * rows come back in token order, then in each partition's clustering
 * order; a query that would filter needs ALLOW FILTERING; counters count
 * from 0; empty collections are null; BATCH is atomic.
 *
 * The layout: a table's primary key is its partition key, then its
 * clustering columns, kept in the table's key layout (key_layout.c). CQL
 * types SQL has under another name are domains named by the CQL type, in
 * the keyspace: counter, ascii, uuid and timeuuid, list<int> (an INTEGER
 * ARRAY), set<text> (a TEXT MULTISET, kept sorted and without duplicates),
 * map<text, int> (a JSON object with its keys sorted). The functions
 * behind tokens, timeuuids and collection updates are cql_functions.c's.
 *
 * Write times and TTLs: CQL makes its tables WITH (write_times = on)
 * (write_times.c), stamps each cell it writes with the write's time and
 * TTL, keeps a cell's later write (USING TIMESTAMP, the BATCH's, the
 * client's or the clock's), and reads a cell whose TTL has run out as
 * NULL and a row with nothing live as gone (cql_cell, cql_alive). Each
 * element of a non-frozen collection is a cell too: element writes
 * compile to cql_element_value and cql_element_cells, which keep the
 * elements' times and TTLs after the row's cells (tracked).
 *
 * Tuples and user types (CREATE TYPE) are kept as JSON text, a domain's
 * values; a user type is a domain of the keyspace named after it whose
 * check, cql_udt(VALUE, 'field type, ...'), keeps its fields
 * (cql_functions.c has the forms and the functions).
 *
 * Static columns live in a second table, "name static", keyed by the
 * partition key with a row for each partition: reads join it with the
 * partition's rows (put_select_from), writes to both are one block.
 *
 * A materialized view is an incremental materialized view (incremental.c)
 * of its base table's rows, keyed as its PRIMARY KEY says, with their
 * write times (create_view): every write to the base keeps it.
 *
 * Not here: durations and user functions. */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- tokens --------------------------------------------------------------- */

enum { K_END, K_NAME, K_QNAME, K_STRING, K_DOLLAR, K_NUMBER, K_HEX, K_UUID, K_MARK, K_NAMED, K_PUNCT, K_DURATION };

typedef struct token {
    int kind;
    size_t at, len;
} token_t;

/* Room for a type's text as Cassandra prints it. */
#define CQL_TYPE DB_CQL_TYPE_SIZE

/* A column as CQL sees it. */
typedef struct col {
    size_t index;                  /* In the table; DB_NONE for an element's type. */
    const char *name;
    char type[CQL_TYPE];                 /* The CQL type: int, list<text>, map<int, text>, ... */
    char sql[96];                  /* The SQL type a value is cast to. */
    int kind;                      /* 0 a scalar, 'l' list, 's' set, 'm' map, 't' a tuple, 'u' a user type,
                                    * 'v' a vector (of a scalar, dims of them). */
    int dims;
    char element[CQL_TYPE], key[CQL_TYPE];     /* A list's or set's element type; a map's key and value types. */
    char value[CQL_TYPE];
    /* The type as the functions and the native protocol read it
     * (db_cql_type_parse), user types spelled out: NULL when it is type,
     * as for every type without a tuple or a user type in it. */
    const char *full;
    int counter, timeuuid, numeric_keys;
    int hidden;                    /* A system column (write_times.c): no name CQL knows. */
    int is_static;                 /* A static column: kept in the table's static table. */
    unsigned long id;              /* Its cell's id in the write times (db_cell_id). */
} col_t;

#define MAX_SQL 8

typedef struct cql {
    db_t *db;
    const char *src;
    size_t size;
    token_t *tok;
    size_t count, at;
    db_status_t status;
    db_sql_text_t out;
    char **kept;                   /* Text the compilation allocated, freed at its end. */
    size_t kept_count, kept_room;
    /* The statement's table. */
    char schema[64], name[64], key[130];
    db_table_t *table;
    db_key_layout_t layout;
    col_t *cols;
    size_t ncols;
    int in_batch;
    /* Write times (write_times.c): whether the table keeps them, and its
     * default TTL. */
    int keeps;
    long default_ttl;
    /* USING TTL and TIMESTAMP: their SQL, NULL when absent; ttl_first when
     * TTL came first, as markers bind in the text's order; ttl_zero for a
     * literal 0. A BATCH's timestamp, which its statements take. */
    char *using_ttl, *using_ts;
    int ttl_first, ttl_zero;
    const char *batch_ts;
    int selecting;                 /* In SELECT's selectors: a name is a column. */
    char last_type[CQL_TYPE];            /* The CQL type of the term just compiled, "" unknown. */
    const char *last_full;         /* Its full form (col_t.full), NULL when it is last_type. */
    char last_alias[160];          /* The name Cassandra gives it as a selector, "" for the usual. */
    int last_aggregate;            /* A user-defined aggregate's call: the selector aggregates. */
    char *routine;                 /* A function's or aggregate's change: DB_CQL_TABLE's lines (routine_changed) */
    size_t udf_names[16];          /* The tokens of the keyspace's functions called by bare name (selector_name) */
    size_t udf_named;
    db_sql_text_t columns;         /* A SELECT's result columns' CQL types, a line each. */
    /* Bind markers' names, by the number in each one's tag (put_marker):
     * the column it binds, as Cassandra names it. */
    const char **marker_names;
    size_t marker_count, marker_room;
    int described;                 /* The statement's table is c->schema and c->name (DB_CQL_TABLE). */
    /* Static columns: the table "name static", keyed by the partition key,
     * with a row for each partition (put_static_key), holding the static
     * columns and their write times; its columns, which statements written
     * to it use (enter_static); how many of cols are the table's own (the
     * static ones follow). static_read: a SELECT of such a table, whose
     * rows' times read as "cql row times" and "cql row expiry". */
    db_table_t *statics;
    col_t *static_cols;
    size_t static_ncols, main_ncols;
    db_key_layout_t static_layout;
    int static_read;
    const col_t *ann;              /* ORDER BY v ANN OF: rows with a live v only. */
} cql_t;

static int letter(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int digit(int c) { return c >= '0' && c <= '9'; }
static int hexdigit(int c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

static db_status_t fail_at(cql_t *c, const char *sqlstate, db_status_t code, size_t offset, const char *message)
{
    if (c->status == DB_OK) c->status = db_fail_state(c->db, sqlstate, code, offset, message);
    return c->status;
}

static size_t offset_of(const cql_t *c)
{
    return c->at < c->count ? c->tok[c->at].at : c->size;
}

static db_status_t fail(cql_t *c, const char *message)
{
    return fail_at(c, "42601", DB_SYNTAX, offset_of(c), message);
}

/* Cassandra's InvalidRequest: a well-formed statement it will not run. */
static db_status_t invalid(cql_t *c, const char *message)
{
    return fail_at(c, "42000", DB_SYNTAX, offset_of(c), message);
}

static db_status_t unsupported(cql_t *c, const char *message)
{
    return fail_at(c, "0A000", DB_UNSUPPORTED, offset_of(c), message);
}

static int uuid_at(const char *s, size_t n)
{
    size_t i;
    if (n < 36) return 0;
    for (i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return 0;
        } else if (!hexdigit((unsigned char)s[i])) return 0;
    }
    return n == 36 || !(letter((unsigned char)s[36]) || digit((unsigned char)s[36]));
}

/* µ in UTF-8, as in 3µs. */
static int micro_at(const char *s, size_t n)
{
    return n >= 2 && (unsigned char)s[0] == 0xC2 && (unsigned char)s[1] == 0xB5;
}

/* P0001-02-03T04:05:06 */
static int alternative_at(const char *s, size_t n)
{
    static const char shape[] = "P9999-99-99T99:99:99";
    size_t i;
    if (n < 20) return 0;
    for (i = 1; i < 20; i++)
        if (shape[i] == '9' ? !digit((unsigned char)s[i]) :
            shape[i] == 'T' ? s[i] != 'T' && s[i] != 't' : s[i] != shape[i]) return 0;
    return n == 20 || !(letter((unsigned char)s[20]) || digit((unsigned char)s[20]));
}

static db_status_t lex(cql_t *c)
{
    const char *s;
    size_t n, i, room;
    s = c->src;
    n = c->size;
    room = 16;
    c->tok = (token_t *)db_alloc(c->db, room * sizeof(token_t));
    if (!c->tok) return db_alloc_error(c->db);
    i = 0;
    for (;;) {
        token_t t;
        int ch;
        while (i < n) {
            ch = (unsigned char)s[i];
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f') i++;
            else if ((ch == '-' && i + 1 < n && s[i + 1] == '-') || (ch == '/' && i + 1 < n && s[i + 1] == '/'))
                while (i < n && s[i] != '\n') i++;
            else if (ch == '/' && i + 1 < n && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
                if (i + 1 >= n) return fail_at(c, "42601", DB_SYNTAX, n, "unterminated comment");
                i += 2;
            } else break;
        }
        if (c->count + 1 >= room) {
            token_t *grown;
            room *= 2;
            grown = (token_t *)db_alloc(c->db, room * sizeof(token_t));
            if (!grown) return db_alloc_error(c->db);
            memcpy(grown, c->tok, c->count * sizeof(token_t));
            db_free(c->db, c->tok);
            c->tok = grown;
        }
        t.at = i;
        if (i >= n) {
            t.kind = K_END;
            t.len = 0;
            c->tok[c->count++] = t;
            return DB_OK;
        }
        ch = (unsigned char)s[i];
        if (hexdigit(ch) && uuid_at(s + i, n - i)) {
            t.kind = K_UUID;
            i += 36;
        } else if (ch == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
            t.kind = K_HEX;
            i += 2;
            while (i < n && hexdigit((unsigned char)s[i])) i++;
        } else if (digit(ch)) {
            t.kind = K_NUMBER;
            while (i < n && digit((unsigned char)s[i])) i++;
            if (i + 1 < n && s[i] == '.' && digit((unsigned char)s[i + 1])) {
                i++;
                while (i < n && digit((unsigned char)s[i])) i++;
            }
            if (i < n && (s[i] == 'e' || s[i] == 'E')) {
                size_t k;
                k = i + 1;
                if (k < n && (s[k] == '+' || s[k] == '-')) k++;
                if (k < n && digit((unsigned char)s[k])) {
                    i = k;
                    while (i < n && digit((unsigned char)s[i])) i++;
                }
            }
            if (i < n && (letter((unsigned char)s[i]) || micro_at(s + i, n - i))) {
                /* 1h30m (or 3µs): a duration. */
                t.kind = K_DURATION;
                while (i < n && (letter((unsigned char)s[i]) || digit((unsigned char)s[i]) || micro_at(s + i, n - i)))
                    i += micro_at(s + i, n - i) ? 2 : 1;
            }
        } else if ((ch == 'P' || ch == 'p') && alternative_at(s + i, n - i)) {
            /* P0001-02-03T04:05:06: a duration in ISO 8601's alternative form. */
            t.kind = K_DURATION;
            i += 20;
        } else if (letter(ch)) {
            t.kind = K_NAME;
            while (i < n && (letter((unsigned char)s[i]) || digit((unsigned char)s[i]))) i++;
        } else if (ch == '"') {
            t.kind = K_QNAME;
            for (i++; i < n; i++)
                if (s[i] == '"') {
                    if (i + 1 < n && s[i + 1] == '"') i++;
                    else break;
                }
            if (i >= n) return fail_at(c, "42601", DB_SYNTAX, t.at, "unterminated quoted name");
            i++;
        } else if (ch == '\'') {
            t.kind = K_STRING;
            for (i++; i < n; i++)
                if (s[i] == '\'') {
                    if (i + 1 < n && s[i + 1] == '\'') i++;
                    else break;
                }
            if (i >= n) return fail_at(c, "42601", DB_SYNTAX, t.at, "unterminated string");
            i++;
        } else if (ch == '$' && i + 1 < n && s[i + 1] == '$') {
            t.kind = K_DOLLAR;
            for (i += 2; i + 1 < n && !(s[i] == '$' && s[i + 1] == '$'); i++) {}
            if (i + 1 >= n) return fail_at(c, "42601", DB_SYNTAX, t.at, "unterminated $$ string");
            i += 2;
        } else if (ch == '?') {
            t.kind = K_MARK;
            i++;
        } else if (ch == ':' && i + 1 < n && letter((unsigned char)s[i + 1])) {
            t.kind = K_NAMED;
            for (i++; i < n && (letter((unsigned char)s[i]) || digit((unsigned char)s[i])); i++) {}
        } else {
            t.kind = K_PUNCT;
            if (i + 1 < n && ((ch == '<' && s[i + 1] == '=') || (ch == '>' && s[i + 1] == '=') ||
                              (ch == '!' && s[i + 1] == '=') || (ch == '+' && s[i + 1] == '=') ||
                              (ch == '-' && s[i + 1] == '=')))
                i += 2;
            else if (strchr("()[]{},;.:=<>+-*/%", ch)) i++;
            else return fail_at(c, "42601", DB_SYNTAX, i, "unexpected character");
        }
        t.len = i - t.at;
        c->tok[c->count++] = t;
    }
}

/* ---- reading tokens -------------------------------------------------------- */

static const token_t *cur(const cql_t *c)
{
    return &c->tok[c->at < c->count ? c->at : c->count - 1];
}

static int is_word_at(const cql_t *c, size_t i, const char *w)
{
    const token_t *t;
    size_t k;
    if (i >= c->count) return 0;
    t = &c->tok[i];
    if (t->kind != K_NAME || t->len != strlen(w)) return 0;
    for (k = 0; k < t->len; k++) {
        int ch;
        ch = (unsigned char)c->src[t->at + k];
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        if (ch != w[k]) return 0;
    }
    return 1;
}

static int word(const cql_t *c, const char *w) { return is_word_at(c, c->at, w); }

static int take(cql_t *c, const char *w)
{
    if (!word(c, w)) return 0;
    c->at++;
    return 1;
}

static void expect(cql_t *c, const char *w)
{
    char message[64];
    if (take(c, w) || c->status != DB_OK) return;
    sprintf(message, "expected %.40s", w);
    fail(c, message);
}

static int is_punct_at(const cql_t *c, size_t i, const char *p)
{
    const token_t *t;
    if (i >= c->count) return 0;
    t = &c->tok[i];
    return t->kind == K_PUNCT && t->len == strlen(p) && !memcmp(c->src + t->at, p, t->len);
}

static int punct(const cql_t *c, const char *p) { return is_punct_at(c, c->at, p); }

static int take_punct(cql_t *c, const char *p)
{
    if (!punct(c, p)) return 0;
    c->at++;
    return 1;
}

static void expect_punct(cql_t *c, const char *p)
{
    char message[32];
    if (take_punct(c, p) || c->status != DB_OK) return;
    sprintf(message, "expected %s", p);
    fail(c, message);
}

static int at_end(const cql_t *c)
{
    return cur(c)->kind == K_END || (punct(c, ";") && c->tok[c->at + 1].kind == K_END);
}

/* A name: unquoted ones folded to lower case, quoted ones as written. */
static int ident(cql_t *c, char *out)
{
    const token_t *t;
    size_t i, n;
    t = cur(c);
    n = 0;
    if (t->kind == K_NAME) {
        if (t->len > 63) { fail(c, "a name has at most 63 bytes"); return 0; }
        for (i = 0; i < t->len; i++) {
            int ch;
            ch = (unsigned char)c->src[t->at + i];
            out[n++] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        }
    } else if (t->kind == K_QNAME) {
        for (i = t->at + 1; i + 1 < t->at + t->len; i++) {
            if (n == 63) { fail(c, "a name has at most 63 bytes"); return 0; }
            out[n++] = c->src[i];
            if (c->src[i] == '"') i++;
        }
        if (!n) { fail(c, "a name cannot be empty"); return 0; }
    } else {
        fail(c, "expected a name");
        return 0;
    }
    out[n] = '\0';
    if (strchr(out, '.')) { invalid(c, "a CQL name cannot contain a period"); return 0; }
    c->at++;
    return 1;
}

/* ---- output ------------------------------------------------------------------ */

static void put(cql_t *c, const char *s) { db_sql_put(&c->out, s); }

static void put_n(cql_t *c, const char *s, size_t n) { db_sql_add(&c->out, s, n); }

static void put_ident_to(db_sql_text_t *b, const char *name)
{
    const char *p;
    db_sql_add(b, "\"", 1);
    for (p = name; *p; p++) db_sql_add(b, *p == '"' ? "\"\"" : p, *p == '"' ? 2 : 1);
    db_sql_add(b, "\"", 1);
}

static void put_ident(cql_t *c, const char *name) { put_ident_to(&c->out, name); }

static void put_table(cql_t *c)
{
    if (c->schema[0]) {
        put_ident(c, c->schema);
        put(c, ".");
    }
    put_ident(c, c->name);
}

/* Text kept until the compilation ends. */
static char *keep(cql_t *c, const char *s, size_t n)
{
    char *copy;
    if (c->kept_count == c->kept_room) {
        char **grown;
        size_t room;
        room = c->kept_room ? c->kept_room * 2 : 16;
        grown = (char **)db_alloc(c->db, room * sizeof(char *));
        if (!grown) { c->status = db_alloc_error(c->db); return NULL; }
        if (c->kept_count) memcpy(grown, c->kept, c->kept_count * sizeof(char *));
        db_free(c->db, c->kept);
        c->kept = grown;
        c->kept_room = room;
    }
    copy = db_copy(c->db, s, n);
    if (!copy) { c->status = db_alloc_error(c->db); return NULL; }
    c->kept[c->kept_count++] = copy;
    return copy;
}

/* Runs fn with the output redirected; what it wrote, kept. */
static char *capture_begin(cql_t *c, db_sql_text_t *saved)
{
    *saved = c->out;
    memset(&c->out, 0, sizeof(c->out));
    c->out.db = c->db;
    return NULL;
}

static char *capture_end(cql_t *c, db_sql_text_t *saved)
{
    char *text;
    if (c->out.failed && c->status == DB_OK) c->status = db_alloc_error(c->db);
    text = c->status == DB_OK ? keep(c, c->out.data ? c->out.data : "", c->out.size) : NULL;
    db_free(c->db, c->out.data);
    c->out = *saved;
    return text;
}

/* ---- types --------------------------------------------------------------- */

static const struct {
    const char *cql, *sql, *check;
    int domain;
} scalars[] = {
    { "ascii", "TEXT", "CHECK (OCTET_LENGTH(VALUE) = CHAR_LENGTH(VALUE))", 1 },
    { "bigint", "BIGINT", NULL, 0 }, { "blob", "BLOB", NULL, 0 }, { "boolean", "BOOLEAN", NULL, 0 },
    { "counter", "BIGINT", NULL, 1 }, { "date", "DATE", NULL, 0 }, { "decimal", "DECIMAL(38, 18)", NULL, 0 },
    { "double", "DOUBLE PRECISION", NULL, 0 }, { "float", "REAL", NULL, 1 },
    { "inet", "VARCHAR(45)", NULL, 1 }, { "int", "INTEGER", NULL, 0 }, { "smallint", "SMALLINT", NULL, 0 },
    { "text", "TEXT", NULL, 0 }, { "time", "TIME(6)", NULL, 0 },
    { "timestamp", "TIMESTAMP(3) WITH TIME ZONE", NULL, 0 },
    { "timeuuid", "VARCHAR(36)", "CHECK (CHAR_LENGTH(VALUE) = 36 AND SUBSTRING(VALUE FROM 15 FOR 1) = '1')", 1 },
    { "tinyint", "SMALLINT", "CHECK (VALUE BETWEEN -128 AND 127)", 1 },
    { "uuid", "VARCHAR(36)", "CHECK (CHAR_LENGTH(VALUE) = 36)", 1 },
    { "varint", "DECIMAL(38, 0)", NULL, 1 },
    /* Cassandra's text of the duration (cql_functions.c), one per value. */
    { "duration", "TEXT", "CHECK (cql_duration(VALUE) = VALUE)", 1 }
};

static int scalar_index(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++)
        if (!strcmp(scalars[i].cql, name)) return (int)i;
    return -1;
}

/* A vector of floats or doubles: a VECTOR, which a vector index and the
 * similarity functions read. */
static int numeric_vector(const col_t *col)
{
    return col->kind == 'v' && (!strcmp(col->element, "float") || !strcmp(col->element, "double"));
}

static int numeric_type(const char *t)
{
    return !strcmp(t, "int") || !strcmp(t, "bigint") || !strcmp(t, "smallint") || !strcmp(t, "tinyint") ||
           !strcmp(t, "varint") || !strcmp(t, "decimal") || !strcmp(t, "float") || !strcmp(t, "double") ||
           !strcmp(t, "counter");
}

/* Splits a CQL type's text into the col's fields. 0 when it is no type
 * this front end stores. */
static int describe_type(col_t *col, const char *type)
{
    const char *open, *inner;
    char body[96];
    size_t n;
    int k;
    memset(col->element, 0, sizeof(col->element));
    memset(col->key, 0, sizeof(col->key));
    memset(col->value, 0, sizeof(col->value));
    col->kind = 0;
    col->dims = 0;
    col->counter = col->timeuuid = col->numeric_keys = 0;
    if (strlen(type) >= sizeof(col->type)) return 0;
    strcpy(col->type, type);
    if (!strncmp(type, "frozen<", 7)) {
        n = strlen(type);
        if (n < 9 || type[n - 1] != '>' || n - 8 >= sizeof(body)) return 0;
        memcpy(body, type + 7, n - 8);
        body[n - 8] = '\0';
        if (!describe_type(col, body)) return 0;
        strcpy(col->type, type);
        return 1;
    }
    open = strchr(type, '<');
    if (!open) {
        k = scalar_index(type);
        if (k < 0) return 0;
        strcpy(col->sql, scalars[k].sql);
        col->counter = !strcmp(type, "counter");
        col->timeuuid = !strcmp(type, "timeuuid");
        return 1;
    }
    inner = open + 1;
    n = strlen(inner);
    if (!n || inner[n - 1] != '>' || n >= sizeof(body)) return 0;
    memcpy(body, inner, n - 1);
    body[n - 1] = '\0';
    if (!strncmp(type, "vector<", 7)) {
        /* vector<float, 3>: a VECTOR of the dimension, which a vector
         * index reads; of another scalar, an ARRAY of it. Its own domain
         * either way. */
        char *comma;
        long dims;
        comma = strchr(body, ',');
        if (!comma || comma[1] != ' ') return 0;
        *comma = '\0';
        k = scalar_index(body);
        if (k < 0 || !strcmp(body, "counter")) return 0;
        dims = strtol(comma + 2, NULL, 10);
        if (dims < 1 || dims > 16000) return 0;
        col->kind = 'v';
        col->dims = (int)dims;
        strcpy(col->element, body);
        if (!strcmp(body, "float") || !strcmp(body, "double")) sprintf(col->sql, "VECTOR(%ld)", dims);
        else sprintf(col->sql, "%s ARRAY", scalars[k].sql);
        return 1;
    }
    if (!strncmp(type, "list<", 5) || !strncmp(type, "set<", 4)) {
        k = scalar_index(body);
        if (k < 0 || !strcmp(body, "counter") || (type[0] == 's' && !strcmp(body, "duration"))) return 0;
        col->kind = type[0] == 'l' ? 'l' : 's';
        strcpy(col->element, body);
        sprintf(col->sql, "%s %s", scalars[k].sql, col->kind == 'l' ? "ARRAY" : "MULTISET");
        return 1;
    }
    if (!strncmp(type, "map<", 4)) {
        char *comma;
        comma = strchr(body, ',');
        if (!comma || comma[1] != ' ') return 0;
        *comma = '\0';
        if (scalar_index(body) < 0 || scalar_index(comma + 2) < 0 || strlen(body) >= sizeof(col->key) ||
            strlen(comma + 2) >= sizeof(col->value) || !strcmp(body, "counter") || !strcmp(comma + 2, "counter") ||
            !strcmp(body, "duration"))
            return 0;
        col->kind = 'm';
        strcpy(col->key, body);
        strcpy(col->value, comma + 2);
        col->numeric_keys = numeric_type(body);
        strcpy(col->sql, "TEXT");
        return 1;
    }
    return 0;
}

static void put_type_name(db_sql_text_t *b, const char *name);

/* Reads a type: name, or name<type, ...>, into out as Cassandra prints it:
 * a tuple frozen, a user type by its name. in_frozen: directly inside
 * frozen<>. */
static int read_type_in(cql_t *c, char *out, size_t room, int depth, int in_frozen)
{
    char name[64];
    size_t n;
    int quoted, tuple;
    quoted = cur(c)->kind == K_QNAME;
    if (!ident(c, name)) return 0;
    if (!quoted && !strcmp(name, "varchar")) strcpy(name, "text");
    if (depth > 4) { unsupported(c, "this type nests too deeply"); return 0; }
    if (strlen(name) + 2 >= room) { unsupported(c, "this type is too long"); return 0; }
    if (!take_punct(c, "<")) {
        db_sql_text_t b;
        if (!quoted && scalar_index(name) >= 0) {
            strcpy(out, name);
            return 1;
        }
        if (!quoted && (!strcmp(name, "vector") || !strcmp(name, "tuple"))) {
            char message[96];
            sprintf(message, "the type %s is not supported", name);
            unsupported(c, message);
            return 0;
        }
        /* A user type's name: describe() finds it. */
        memset(&b, 0, sizeof(b));
        b.db = c->db;
        put_type_name(&b, name);
        if (b.failed || b.size >= room) {
            db_free(c->db, b.data);
            unsupported(c, "this type is too long");
            return 0;
        }
        memcpy(out, b.data, b.size);
        out[b.size] = '\0';
        db_free(c->db, b.data);
        return 1;
    }
    if (!quoted && !strcmp(name, "vector")) {
        /* vector<float, n>, or of another scalar */
        char element[64];
        long dims;
        if (!ident(c, element)) return 0;
        if (scalar_index(element) < 0 || !strcmp(element, "counter") || punct(c, "<")) {
            unsupported(c, scalar_index(element) < 0 && !punct(c, "<") && strcmp(element, "frozen") &&
                        strcmp(element, "list") && strcmp(element, "set") && strcmp(element, "map") &&
                        strcmp(element, "tuple") && strcmp(element, "vector") ?
                        "vectors of user types are not supported" : !strcmp(element, "counter") ?
                        "counters are not supported within vectors" :
                        "vectors of collections, tuples and vectors are not supported");
            return 0;
        }
        expect_punct(c, ",");
        if (c->status != DB_OK) return 0;
        if (cur(c)->kind != K_NUMBER || cur(c)->len > 5 || memchr(c->src + cur(c)->at, '.', cur(c)->len)) {
            invalid(c, "a vector's dimension is a whole number");
            return 0;
        }
        dims = strtol(c->src + cur(c)->at, NULL, 10);
        c->at++;
        if (dims < 1 || dims > 16000) {
            invalid(c, "a vector's dimension is 1 to 16000");
            return 0;
        }
        expect_punct(c, ">");
        if (c->status != DB_OK) return 0;
        if (room < 40) { unsupported(c, "this type is too long"); return 0; }
        sprintf(out, "vector<%s, %ld>", element, dims);
        return 1;
    }
    if (quoted || (strcmp(name, "list") && strcmp(name, "set") && strcmp(name, "map") && strcmp(name, "frozen") &&
                   strcmp(name, "tuple"))) {
        unsupported(c, "unknown type");
        return 0;
    }
    tuple = !strcmp(name, "tuple") && !in_frozen;
    n = 0;
    if (tuple && strlen(name) + 10 >= room) { unsupported(c, "this type is too long"); return 0; }
    if (tuple) {
        strcpy(out, "frozen<");
        n = 7;
    }
    strcpy(out + n, name);
    n += strlen(name);
    out[n++] = '<';
    out[n] = '\0';
    for (;;) {
        if (!read_type_in(c, out + n, room - n, depth + 1, !strcmp(name, "frozen"))) return 0;
        n += strlen(out + n);
        if (!take_punct(c, ",")) break;
        if (n + 3 >= room) { unsupported(c, "this type is too long"); return 0; }
        out[n++] = ',';
        out[n++] = ' ';
        out[n] = '\0';
    }
    /* A >> closes two levels in some spellings: list<frozen<list<int>>>. */
    expect_punct(c, ">");
    if (c->status == DB_OK && !strcmp(name, "set") && !strcmp(out + strlen(name) + 1 + (tuple ? 7 : 0), "duration")) {
        invalid(c, "Durations are not allowed inside sets: set<duration>");
        return 0;
    }
    if (c->status == DB_OK && !strcmp(name, "map") && !strncmp(out + 4, "duration, ", 10)) {
        invalid(c, "Durations are not allowed as map keys");
        return 0;
    }
    if (n + 3 >= room) { unsupported(c, "this type is too long"); return 0; }
    out[n++] = '>';
    if (tuple) out[n++] = '>';
    out[n] = '\0';
    return c->status == DB_OK;
}

static int read_type(cql_t *c, char *out, size_t room, int depth)
{
    return read_type_in(c, out, room, depth, 0);
}

/* ---- tuples and user types ------------------------------------------------- */

#define UDT_CHECK "cql_udt(VALUE, '"
/* A user type's domain: "cql udt name", apart from the keyspace's tables. */
#define UDT_DOMAIN "cql udt "

static const char *col_full(const col_t *col)
{
    return col->full ? col->full : col->type;
}

/* A name as a type's text spells it: in double quotes when it is no
 * lower-case name. */
static void put_type_name(db_sql_text_t *b, const char *name)
{
    const char *p;
    int plain;
    plain = name[0] && !(name[0] >= '0' && name[0] <= '9');
    for (p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) plain = 0;
    if (plain) db_sql_put(b, name);
    else put_ident_to(b, name);
}

/* A name in a type's text, its quotes undone, into out[64]. */
static int unquote_name(const char *t, size_t n, char *out)
{
    size_t i, k;
    if (n >= 2 && t[0] == '"' && t[n - 1] == '"') {
        for (i = 1, k = 0; i + 1 < n && k < 63; i++) {
            out[k++] = t[i];
            if (t[i] == '"') i++;
        }
        out[k] = '\0';
        return k > 0;
    }
    if (!n || n >= 64) return 0;
    memcpy(out, t, n);
    out[n] = '\0';
    return 1;
}

#define TYPED_CHECK "cql_typed(VALUE, '"

/* The text a domain's check gives after marker (UDT_CHECK or
 * TYPED_CHECK), its quotes undone, kept; NULL when there is none. */
static const char *domain_text(cql_t *c, const char *domain, const char *marker)
{
    char *out;
    const char *k, *at;
    db_table_t **found;
    size_t n;
    k = domain;
    found = (db_table_t **)ds_rh_map_get(&c->db->catalog, &k);
    if (!found || !db_is_domain(*found)) return NULL;
    at = strstr((*found)->view_text, marker);
    if (!at) return NULL;
    at += strlen(marker);
    out = keep(c, at, strlen(at));
    if (!out) return NULL;
    /* The string literal's text, its doubled quotes undone. */
    for (n = 0, k = at; *k; k++) {
        if (*k == '\'') {
            if (k[1] != '\'') break;
            k++;
        }
        out[n++] = *k;
    }
    out[n] = '\0';
    return out;
}

/* The user type keyspace.name's fields as CREATE TYPE gave them, each a
 * name and a type ("street text, zip int"), kept; NULL when there is none. */
static const char *udt_fields(cql_t *c, const char *keyspace, const char *name)
{
    char key[160];
    if (strlen(keyspace) > 63 || strlen(name) > 63) return NULL;
    if (keyspace[0]) sprintf(key, "%s.%s%s", keyspace, UDT_DOMAIN, name);
    else sprintf(key, "%s%s", UDT_DOMAIN, name);
    return domain_text(c, key, UDT_CHECK);
}

/* Past a part of a type's text up to its next comma outside <> and "". */
static const char *part_end(const char *at)
{
    int depth;
    for (depth = 0; *at && !(*at == ',' && !depth); at++) {
        if (*at == '<') depth++;
        else if (*at == '>') depth--;
        else if (*at == '"')
            for (at++; *at && !(*at == '"' && at[1] != '"'); at++)
                if (*at == '"') at++;
        if (!*at) break;
    }
    return at;
}

/* Field i (from 0) of a user type's fields text: its name (quotes undone)
 * and its type, kept. 0 past the last. */
static int udt_field(cql_t *c, const char *fields, size_t i, const char **name, const char **type)
{
    const char *at, *end, *space;
    char raw[64];
    size_t k;
    at = fields;
    for (k = 0; k < i; k++) {
        at = part_end(at);
        if (!*at) return 0;
        at++;
    }
    while (*at == ' ') at++;
    if (!*at) return 0;
    end = part_end(at);
    if (*at == '"') {
        for (space = at + 1; space < end && !(*space == '"' && space[1] != '"'); space++)
            if (*space == '"') space++;
        if (space < end) space++;
    } else
        for (space = at; space < end && *space != ' '; space++) {}
    if (!unquote_name(at, (size_t)(space - at), raw)) return 0;
    while (space < end && *space == ' ') space++;
    while (end > space && end[-1] == ' ') end--;
    if (space == end) return 0;
    *name = keep(c, raw, strlen(raw));
    *type = keep(c, space, (size_t)(end - space));
    return *name && *type;
}

/* The type's full form (col_t.full) onto b, each user type of the
 * statement's keyspace spelled out: 1; 0 for no type this front end
 * stores; -1 for an unknown name, into unknown[64]. */
static int expand_type(cql_t *c, db_sql_text_t *b, const char *type, size_t n, int depth, char *unknown)
{
    db_cql_type_t p;
    size_t i;
    int got;
    if (depth > 8 || !db_cql_type_parse(type, n, &p) || p.kind == 'u') return 0;
    if (p.frozen) db_sql_put(b, "frozen<");
    if (!p.kind) {
        char name[64];
        const char *fields, *fname, *ftype;
        if (!unquote_name(p.bare, p.bare_size, name)) return 0;
        if (p.bare[0] != '"' && scalar_index(name) >= 0) db_sql_add(b, p.bare, p.bare_size);
        else {
            fields = udt_fields(c, c->schema, name);
            if (!fields) {
                strcpy(unknown, name);
                return -1;
            }
            /* The statement spells the type's fields out: ALTER TYPE, as
             * any change of the schema, prepares it again. */
            c->db->cql_catalog = 1;
            db_sql_put(b, "udt<");
            db_sql_put(b, c->schema[0] ? c->schema : "public");
            db_sql_put(b, ".");
            db_sql_put(b, name);
            for (i = 0; udt_field(c, fields, i, &fname, &ftype); i++) {
                db_sql_put(b, ", ");
                db_sql_put(b, fname);
                db_sql_put(b, " ");
                got = expand_type(c, b, ftype, strlen(ftype), depth + 1, unknown);
                if (got <= 0) return got;
            }
            if (!i) return 0;
            db_sql_put(b, ">");
        }
    } else {
        db_sql_put(b, p.kind == 'l' ? "list<" : p.kind == 's' ? "set<" : p.kind == 'm' ? "map<" : "tuple<");
        for (i = 0; i < p.count; i++) {
            if (i) db_sql_put(b, ", ");
            got = expand_type(c, b, p.part[i], p.size[i], depth + 1, unknown);
            if (got <= 0) return got;
        }
        db_sql_put(b, ">");
    }
    if (p.frozen) db_sql_put(b, ">");
    return 1;
}

/* As describe_type, for every type: tuples, the user types of the
 * statement's keyspace (c->schema), and lists and maps of them. 0 with the
 * error set when it is no type this front end stores. */
static int describe(cql_t *c, col_t *col, const char *type)
{
    db_sql_text_t b;
    db_cql_type_t p, e, d;
    char unknown[64], message[160];
    int got;
    col->full = NULL;
    if (describe_type(col, type)) return 1;
    if (c->status != DB_OK) return 0;
    if (strlen(type) >= sizeof(col->type)) { unsupported(c, "this type is too long"); return 0; }
    memset(&b, 0, sizeof(b));
    b.db = c->db;
    unknown[0] = '\0';
    got = expand_type(c, &b, type, strlen(type), 0, unknown);
    if (got > 0 && b.failed) {
        c->status = db_alloc_error(c->db);
        got = 0;
    }
    if (got > 0) col->full = keep(c, b.data, b.size);
    db_free(c->db, b.data);
    if (got < 0) {
        sprintf(message, "Unknown type %.60s", unknown);
        invalid(c, message);
        return 0;
    }
    if (!got || !col->full) {
        if (c->status == DB_OK) unsupported(c, "collections of collections are not supported");
        return 0;
    }
    (void)db_cql_type_parse(col->full, strlen(col->full), &p);
    if (p.kind != 't' && p.kind != 'u' && !db_cql_type_composite(col->full, strlen(col->full))) {
        unsupported(c, "collections of collections are not supported");
        return 0;
    }
    strcpy(col->type, type);
    col->counter = col->timeuuid = col->numeric_keys = 0;
    col->element[0] = col->key[0] = col->value[0] = '\0';
    if (p.kind == 't' || p.kind == 'u') {
        col->kind = p.kind;
        strcpy(col->sql, "TEXT");
        return 1;
    }
    /* A list or map of tuples or user types: its parts as written. */
    if (p.kind == 's') { unsupported(c, "sets of tuples or user types are not supported"); return 0; }
    (void)db_cql_type_parse(type, strlen(type), &d);
    if (p.kind == 'm') {
        (void)db_cql_type_parse(p.part[0], p.size[0], &e);
        if (e.kind) { unsupported(c, "map keys of tuples, user types or collections are not supported"); return 0; }
        if (d.size[0] >= sizeof(col->key) || d.size[1] >= sizeof(col->value)) {
            unsupported(c, "this type is too long");
            return 0;
        }
        memcpy(col->key, d.part[0], d.size[0]);
        col->key[d.size[0]] = '\0';
        memcpy(col->value, d.part[1], d.size[1]);
        col->value[d.size[1]] = '\0';
        col->kind = 'm';
        col->numeric_keys = numeric_type(col->key);
        strcpy(col->sql, "TEXT");
        return 1;
    }
    if (d.size[0] >= sizeof(col->element)) { unsupported(c, "this type is too long"); return 0; }
    memcpy(col->element, d.part[0], d.size[0]);
    col->element[d.size[0]] = '\0';
    col->kind = 'l';
    strcpy(col->sql, "TEXT ARRAY");
    return 1;
}

/* describe without an error: 0 leaves c as it was. */
static int describe_quiet(cql_t *c, col_t *col, const char *type)
{
    if (c->status != DB_OK) return 0;
    if (describe(c, col, type)) return 1;
    c->status = DB_OK;
    db_clear_error(c->db);
    return 0;
}

/* The display types of a tuple's elements, or the names and types of a
 * user type's fields, kept. */
typedef struct parts {
    size_t count;
    const char *name[DB_CQL_PARTS];
    const char *type[DB_CQL_PARTS];
} parts_t;

static int composite_parts(cql_t *c, const col_t *col, parts_t *out)
{
    db_cql_type_t p;
    out->count = 0;
    if (!db_cql_type_parse(col->type, strlen(col->type), &p)) return 0;
    if (col->kind == 't' && p.kind == 't') {
        size_t i;
        for (i = 0; i < p.count; i++) {
            out->name[i] = "";
            out->type[i] = keep(c, p.part[i], p.size[i]);
            if (!out->type[i]) return 0;
        }
        out->count = p.count;
        return 1;
    }
    if (col->kind == 'u' && !p.kind) {
        char name[64];
        const char *fields;
        if (!unquote_name(p.bare, p.bare_size, name)) return 0;
        fields = udt_fields(c, c->schema, name);
        if (!fields) return 0;
        while (out->count < DB_CQL_PARTS &&
               udt_field(c, fields, out->count, &out->name[out->count], &out->type[out->count]))
            out->count++;
        return out->count > 0;
    }
    return 0;
}

/* A column of an SQL table, as CQL types it. */
static void column_type(cql_t *c, const db_column_t *column, col_t *col)
{
    char type[CQL_TYPE];
    int base;
    col->full = NULL;
    if (column->domain) {
        const char *name;
        name = db_bare_name(column->domain);
        if (!strncmp(name, "cql_", 4) && describe_type(col, name + 4)) return;
        {
            /* A tuple, a frozen user type or a collection of them: the type
             * its domain's check keeps. */
            const char *typed;
            typed = domain_text(c, column->domain, TYPED_CHECK);
            if (typed && strlen(typed) < sizeof(type)) {
                strcpy(type, typed);
                if (describe_quiet(c, col, type)) return;
            }
        }
        if (strchr(name, '<') && describe_quiet(c, col, name)) return;
        if (!strncmp(name, UDT_DOMAIN, strlen(UDT_DOMAIN)) && strlen(name) < 64 + strlen(UDT_DOMAIN) &&
            udt_fields(c, c->schema, name + strlen(UDT_DOMAIN))) {
            /* A non-frozen user type: its own domain. */
            db_sql_text_t b;
            int ok;
            memset(&b, 0, sizeof(b));
            b.db = c->db;
            put_type_name(&b, name + strlen(UDT_DOMAIN));
            ok = !b.failed && b.size < sizeof(type);
            if (ok) {
                memcpy(type, b.data, b.size);
                type[b.size] = '\0';
            }
            db_free(c->db, b.data);
            if (ok && describe_quiet(c, col, type)) return;
        }
    }
    base = db_base_type(column->type);
    switch (base) {
    case DB_INTEGER: strcpy(type, column->smallint ? "smallint" : "int"); break;
    case DB_BIGINT: strcpy(type, "bigint"); break;
    case DB_DECIMAL: strcpy(type, "decimal"); break;
    case DB_DOUBLE: strcpy(type, "double"); break;
    case DB_BOOLEAN: strcpy(type, "boolean"); break;
    case DB_BINARY: strcpy(type, "blob"); break;
    case DB_DATE: strcpy(type, "date"); break;
    case DB_TIME: case DB_TIME_TZ: strcpy(type, "time"); break;
    case DB_TIMESTAMP: case DB_TIMESTAMP_TZ: strcpy(type, "timestamp"); break;
    default: strcpy(type, "text"); break;
    }
    if (db_is_array(column->type) || db_is_multiset(column->type)) {
        char element[48];
        strcpy(element, type);
        sprintf(type, "%s<%s>", db_is_array(column->type) ? "list" : "set", element);
    }
    if (!describe_type(col, type)) describe_type(col, "text");
}

/* ---- the statement's table ---------------------------------------------- */

static void free_table(cql_t *c)
{
    db_free(c->db, c->cols);
    db_free(c->db, c->static_cols);
    c->cols = c->static_cols = NULL;
    c->ncols = c->static_ncols = c->main_ncols = 0;
    c->table = c->statics = NULL;
    c->keeps = 0;
    c->default_ttl = 0;
    c->static_read = 0;
}

/* A table's columns as col_ts into *out (n of them, room for extra more). */
static int load_cols(cql_t *c, const db_table_t *t, size_t extra, col_t **out, size_t *n)
{
    size_t i;
    *n = ds_vec_size(&t->columns);
    *out = (col_t *)db_alloc(c->db, (*n + extra + 1) * sizeof(col_t));
    if (!*out) {
        c->status = db_alloc_error(c->db);
        return 0;
    }
    for (i = 0; i < *n; i++) {
        const db_column_t *column;
        column = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        memset(&(*out)[i], 0, sizeof(col_t));
        (*out)[i].index = i;
        (*out)[i].name = column->name;
        (*out)[i].hidden = db_hidden_column(column);
        (*out)[i].id = db_cell_id(column->name);
        column_type(c, column, &(*out)[i]);
    }
    return 1;
}

/* The static table of the table key, or NULL. */
static db_table_t *static_table(cql_t *c, const char *key)
{
    char name[160];
    const char *k;
    db_table_t **found;
    if (strlen(key) > 140) return NULL;
    sprintf(name, "%s static", key);
    k = name;
    found = (db_table_t **)ds_rh_map_get(&c->db->catalog, &k);
    return found && !(*found)->view_text && !(*found)->info && !(*found)->sequence ? *found : NULL;
}

/* [keyspace.]name, into c->schema, c->name and c->key; the table, if it
 * exists, into c->table and its columns. */
static int table_ref(cql_t *c, int must_exist)
{
    char first[64], second[64];
    const char *key;
    db_table_t **found;
    size_t i;
    free_table(c);
    if (!ident(c, first)) return 0;
    if (take_punct(c, ".")) {
        if (!ident(c, second)) return 0;
        strcpy(c->schema, strcmp(first, "public") ? first : "");
        strcpy(c->name, second);
    } else {
        const char *schema;
        schema = db_name_schema(c->db);
        strcpy(c->schema, schema ? schema : "");
        strcpy(c->name, first);
    }
    if (c->schema[0]) sprintf(c->key, "%s.%s", c->schema, c->name);
    else strcpy(c->key, c->name);
    key = c->key;
    found = (db_table_t **)ds_rh_map_get(&c->db->catalog, &key);
    if (!found || (*found)->view_text || (*found)->info || (*found)->sequence) {
        if (must_exist) {
            char message[160];
            sprintf(message, "table %.60s does not exist", c->key);
            invalid(c, message);
            return 0;
        }
        return 1;
    }
    c->table = *found;
    db_key_layout(c->db, c->table, &c->layout);
    c->statics = static_table(c, c->key);
    if (c->statics) {
        if (!load_cols(c, c->statics, 0, &c->static_cols, &c->static_ncols)) return 0;
        db_key_layout(c->db, c->statics, &c->static_layout);
    }
    if (!load_cols(c, c->table, c->static_ncols, &c->cols, &c->ncols)) return 0;
    c->main_ncols = c->ncols;
    for (i = 0; c->statics && i < c->static_ncols; i++) {
        /* The static columns, after the table's own: the static table's
         * columns that are not its key. */
        size_t k;
        if (c->static_cols[i].hidden) continue;
        for (k = 0; k < c->static_layout.count && c->static_layout.columns[k] != i; k++) {}
        if (k < c->static_layout.count) continue;
        c->cols[c->ncols] = c->static_cols[i];
        c->cols[c->ncols].index = c->ncols;
        c->cols[c->ncols].is_static = 1;
        c->static_cols[i].is_static = 1;
        c->ncols++;
    }
    {
        size_t times, ttl;
        c->keeps = db_write_times_columns(c->table, &times, &ttl);
        c->default_ttl = c->keeps ? db_default_ttl(c->db, c->table) : 0;
    }
    return 1;
}

/* Statements written to the static table: c's table is it, until
 * leave_static puts the table back. */
typedef struct side {
    db_table_t *table;
    char name[64], key[130];
    db_key_layout_t layout;
    col_t *cols;
    size_t ncols;
    int keeps;
} side_t;

static void enter_static(cql_t *c, side_t *saved)
{
    saved->table = c->table;
    strcpy(saved->name, c->name);
    strcpy(saved->key, c->key);
    saved->layout = c->layout;
    saved->cols = c->cols;
    saved->ncols = c->ncols;
    saved->keeps = c->keeps;
    c->table = c->statics;
    if (strlen(c->name) < 56) strcat(c->name, " static");
    if (strlen(c->key) < 122) strcat(c->key, " static");
    c->layout = c->static_layout;
    c->cols = c->static_cols;
    c->ncols = c->static_ncols;
    {
        size_t times, ttl;
        c->keeps = db_write_times_columns(c->table, &times, &ttl);
    }
}

static void leave_static(cql_t *c, const side_t *saved)
{
    c->table = saved->table;
    strcpy(c->name, saved->name);
    strcpy(c->key, saved->key);
    c->layout = saved->layout;
    c->cols = saved->cols;
    c->ncols = saved->ncols;
    c->keeps = saved->keeps;
}

/* The static table's column of a column's name (in enter_static), or NULL. */
static col_t *static_col(cql_t *c, const col_t *col)
{
    size_t i;
    for (i = 0; i < c->static_ncols; i++)
        if (!c->static_cols[i].hidden && !strcmp(c->static_cols[i].name, col->name)) return &c->static_cols[i];
    return NULL;
}

static col_t *find_col(cql_t *c, const char *name)
{
    size_t i;
    for (i = 0; i < c->ncols; i++)
        if (!c->cols[i].hidden && !strcmp(c->cols[i].name, name)) return &c->cols[i];
    return NULL;
}

static col_t *column_ref(cql_t *c)
{
    char name[64];
    col_t *col;
    if (!ident(c, name)) return NULL;
    col = find_col(c, name);
    if (!col) {
        char message[128];
        sprintf(message, "undefined column name %.60s", name);
        c->at--;
        invalid(c, message);
        return NULL;
    }
    return col;
}

/* The column's place in the primary key: 0..partition-1 partition key,
 * then clustering columns; -1 for a regular column. */
static int key_position(const cql_t *c, const col_t *col)
{
    size_t i;
    for (i = 0; i < c->layout.count; i++)
        if (c->layout.columns[i] == col->index) return (int)i;
    return -1;
}

static int is_partition(const cql_t *c, const col_t *col)
{
    int k;
    k = key_position(c, col);
    return k >= 0 && (size_t)k < c->layout.partition;
}

static col_t *key_col(cql_t *c, size_t i)
{
    return &c->cols[c->layout.columns[i]];
}

/* ---- write times --------------------------------------------------------- */

/* In a table that keeps write times (write_times.c), a column as CQL reads
 * it: NULL once its TTL has run out. qualifier: "" or "name.". */
/* The system column holding a column's expiries: the static table's for
 * a static column; a SELECT of a table with static columns reads its rows'
 * as "cql row expiry" (put_select_from), its times as "cql row times". */
static const char *ttl_of(const cql_t *c, const col_t *col)
{
    return c->static_read && !col->is_static ? "\"cql row expiry\"" : "\".ttl\"";
}

static const char *times_of(const cql_t *c, const col_t *col)
{
    return c->static_read && !col->is_static ? "\"cql row times\"" : "\".cql\"";
}

/* A non-frozen collection of a table that keeps write times: each of its
 * elements is a cell of its own, with its write time and TTL, kept in
 * ".cql" after the row's cells (cql_functions.c's elements). */
static int tracked(const cql_t *c, const col_t *col)
{
    return c->keeps && !col->counter && (col->kind == 'l' || col->kind == 's' || col->kind == 'm') &&
           strncmp(col->type, "frozen<", 7) != 0;
}

static void put_col_as(cql_t *c, const col_t *col, const char *qualifier)
{
    char id[32];
    if (!c->keeps || key_position(c, col) >= 0) {
        put(c, qualifier);
        put_ident(c, col->name);
        return;
    }
    sprintf(id, ", %lu, ", col->id);
    put(c, "cql_cell(");
    put(c, qualifier);
    put(c, ttl_of(c, col));
    put(c, id);
    put(c, qualifier);
    put_ident(c, col->name);
    if (tracked(c, col)) {
        /* Without its expired elements. */
        put(c, ", ");
        put(c, qualifier);
        put(c, times_of(c, col));
    }
    put(c, ")");
}

static void put_col(cql_t *c, const col_t *col)
{
    put_col_as(c, col, "");
}

/* Whether a column's cell is live. */
static void put_live(cql_t *c, const col_t *col)
{
    char id[32];
    sprintf(id, ", %lu)", col->id);
    put(c, "cql_live(\".ttl\"");
    put(c, id);
}

/* Whether the row is there as CQL sees it: its marker or a cell live. */
static void put_alive(cql_t *c, const char *qualifier)
{
    size_t i;
    put(c, "(cql_alive(");
    put(c, qualifier);
    put(c, "\".ttl\", ");
    put(c, qualifier);
    put(c, "\".cql\"");
    for (i = 0; i < c->ncols; i++) {
        char id[32];
        if (c->cols[i].hidden || c->cols[i].is_static || key_position(c, &c->cols[i]) >= 0) continue;
        sprintf(id, ", %lu, ", c->cols[i].id);
        put(c, id);
        put(c, qualifier);
        put_ident(c, c->cols[i].name);
    }
    put(c, "))");
}

/* Whether a partition's static row is there: a static cell not null and
 * live (cql_alive alone counts a row without TTLs live, as a row is). */
static void put_static_alive(cql_t *c)
{
    size_t i, k;
    for (i = k = 0; i < c->ncols; i++) if (c->cols[i].is_static) k++;
    if (!k) {
        /* Its static columns all dropped. */
        put(c, "FALSE");
        return;
    }
    put(c, "(cql_alive(\".ttl\", \".cql\"");
    for (i = 0; i < c->ncols; i++) {
        char id[32];
        if (!c->cols[i].is_static) continue;
        sprintf(id, ", %lu, ", c->cols[i].id);
        put(c, id);
        put_ident(c, c->cols[i].name);
    }
    put(c, ") AND (");
    for (i = k = 0; i < c->ncols; i++) {
        if (!c->cols[i].is_static) continue;
        if (k++) put(c, " OR ");
        put_ident(c, c->cols[i].name);
        put(c, " IS NOT NULL");
    }
    put(c, "))");
}

static char *alive_text(cql_t *c, const char *qualifier)
{
    db_sql_text_t saved;
    capture_begin(c, &saved);
    put_alive(c, qualifier);
    return capture_end(c, &saved);
}

/* "\"name\".", the table's rows in ON CONFLICT's DO UPDATE; kept. */
static char *row_qualifier(cql_t *c)
{
    db_sql_text_t saved;
    capture_begin(c, &saved);
    put_ident(c, c->name);
    put(c, ".");
    return capture_end(c, &saved);
}

/* The ids of the regular columns written, the row marker's first when
 * marker: a string literal, kept. */
static char *ids_text(cql_t *c, col_t *const *cols, size_t n, int marker)
{
    db_sql_text_t list, saved;
    size_t i, k;
    char id[32];
    memset(&list, 0, sizeof(list));
    list.db = c->db;
    if (marker) db_sql_put(&list, "0");
    for (i = 0; i < n; i++) {
        if (cols[i]->hidden || key_position(c, cols[i]) >= 0) continue;
        for (k = 0; k < i && cols[k] != cols[i]; k++) {}
        if (k < i) continue;
        sprintf(id, "%s%lu", list.size ? "," : "", cols[i]->id);
        db_sql_put(&list, id);
    }
    if (list.failed) {
        db_free(c->db, list.data);
        c->status = db_alloc_error(c->db);
        return NULL;
    }
    capture_begin(c, &saved);
    db_sql_text_literal(&c->out, list.data ? list.data : "", list.size);
    db_free(c->db, list.data);
    return capture_end(c, &saved);
}

/* The write's time: USING TIMESTAMP's, the BATCH's, or the client's or
 * the clock's (cql_write_time). */
static void put_time(cql_t *c)
{
    put(c, c->using_ts ? c->using_ts : c->batch_ts ? c->batch_ts : "cql_write_time()");
}

/* The write's TTL: USING TTL's, else the table's default. */
static void put_ttl(cql_t *c)
{
    char number[32];
    if (c->using_ttl) {
        put(c, c->using_ttl);
        return;
    }
    sprintf(number, "%ld", c->default_ttl);
    put(c, number);
}

/* cql_stamp(ids, time) and cql_expire(ids, ttl) in USING's order, each
 * AS "w" and AS "x" when aliased. */
static void put_meta(cql_t *c, const char *ids, int aliased)
{
    int k, ttl;
    for (k = 0; k < 2; k++) {
        ttl = k ? !c->ttl_first : c->ttl_first;
        if (k) put(c, ", ");
        put(c, ttl ? "cql_expire(" : "cql_stamp(");
        put(c, ids);
        put(c, ", ");
        if (ttl) put_ttl(c);
        else put_time(c);
        put(c, ")");
        if (aliased) put(c, ttl ? " AS \"x\"" : " AS \"w\"");
    }
}

/* The system columns in put_meta's order. */
static void put_meta_names(cql_t *c, const char *prefix)
{
    put(c, prefix);
    put(c, c->ttl_first ? "\".ttl\", \".cql\"" : "\".cql\", \".ttl\"");
}

/* SET's merges of a write's times and expiries into the row's; added:
 * NULL, or the ids of the collections added to; cells: NULL, or the
 * ".cql" to set (the merge with the elements' cells, put_element_cells). */
static void put_merges_added(cql_t *c, const char *qualifier, const char *times, const char *ttl, const char *added,
                             const char *cells)
{
    put(c, "\".ttl\" = cql_merge_ttl(");
    put(c, qualifier);
    put(c, "\".ttl\", ");
    put(c, qualifier);
    put(c, "\".cql\", ");
    put(c, ttl);
    put(c, ", ");
    put(c, times);
    if (added) {
        put(c, ", ");
        put(c, added);
    }
    if (cells) {
        put(c, "), \".cql\" = ");
        put(c, cells);
        return;
    }
    put(c, "), \".cql\" = cql_merge(");
    put(c, qualifier);
    put(c, "\".cql\", ");
    put(c, times);
    put(c, ")");
}

static void put_merges(cql_t *c, const char *qualifier, const char *times, const char *ttl)
{
    put_merges_added(c, qualifier, times, ttl, NULL, NULL);
}

/* ---- elements' cells ----------------------------------------------------- */

/* An element write of a statement: the collection, elements_apply's code
 * (cql_functions.c), and the SQL of its index and operand. */
typedef struct elem {
    const col_t *col;
    int code;
    const char *index, *operand;
} elem_t;

/* Where element writes read a row's cells: the qualifier of its columns
 * ("" or "\"cql target\"."), NULL for a row not there yet; the SQL of the
 * write's stamps (cql_stamp) and expiries (cql_expire, or NULL). */
typedef struct cells_at {
    const char *qualifier;
    const char *stamps, *expiries;
} cells_at_t;

/* cql_element_value's form of a collection: a list's or a set's type, the
 * column's; for a map 1 for numeric keys, plus 2 when its values are kept
 * JSON (tuples and user types). */
static long element_form(const cql_t *c, const col_t *col)
{
    if (col->kind == 'm') return (col->numeric_keys ? 1 : 0) + (col->full ? 2 : 0);
    if (c->table && col->index < ds_vec_size(&c->table->columns))
        return ((const db_column_t *)ds_vec_at((ds_vec_t *)&c->table->columns, col->index))->type;
    return DB_ARRAY + DB_TEXT;
}

static char *missing_value(cql_t *c, const col_t *col);

/* cql_element_value's arguments, and cql_element_cells' after the cells,
 * for elems[first]'s collection: the row's times and expiries, the
 * write's, the collection's id, form and value as kept, then its element
 * writes (elems[first] and the later ones of the same collection). */
static void put_element_args(cql_t *c, const elem_t *elems, size_t n, size_t first, const cells_at_t *at)
{
    const col_t *col;
    char text[64];
    size_t i;
    col = elems[first].col;
    if (at->qualifier) {
        put(c, at->qualifier);
        put(c, "\".cql\", ");
        put(c, at->qualifier);
        put(c, "\".ttl\", ");
    } else put(c, "NULL, NULL, ");
    put(c, at->stamps);
    put(c, ", ");
    put(c, at->expiries ? at->expiries : "NULL");
    sprintf(text, ", %lu, %ld, ", col->id, element_form(c, col));
    put(c, text);
    if (at->qualifier) {
        put(c, at->qualifier);
        put_ident(c, col->name);
    } else {
        char *start;
        start = missing_value(c, col);
        if (start) put(c, start);
    }
    for (i = first; i < n; i++) {
        char op[16];
        if (elems[i].col != col) continue;
        sprintf(op, ", '%c', ", elems[i].code);
        put(c, op);
        put(c, elems[i].index ? elems[i].index : "NULL");
        put(c, ", ");
        put(c, elems[i].operand ? elems[i].operand : "NULL");
    }
}

static int elem_first(const elem_t *elems, size_t i)
{
    size_t k;
    for (k = 0; k < i && elems[k].col != elems[i].col; k++) {}
    return k == i;
}

/* inner, a ".cql" value, with the elements' cells of each collection elems
 * write: cql_element_cells around it, a collection's at a time. */
static void put_element_cells(cql_t *c, const char *inner, const elem_t *elems, size_t n, const cells_at_t *at)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (elem_first(elems, i)) put(c, "cql_element_cells(");
    put(c, inner);
    for (i = 0; i < n; i++) {
        if (!elem_first(elems, i)) continue;
        put(c, ", ");
        put_element_args(c, elems, n, i, at);
        put(c, ")");
    }
}

/* put_element_cells' text, kept; NULL when it fails. */
static char *element_cells_text(cql_t *c, const char *inner, const elem_t *elems, size_t n, const cells_at_t *at)
{
    db_sql_text_t saved;
    capture_begin(c, &saved);
    put_element_cells(c, inner, elems, n, at);
    return capture_end(c, &saved);
}

/* A plain assignment of a later write: CASE WHEN cql_newer(...) THEN; its
 * end is put_newer_end. */
static void put_newer(cql_t *c, const col_t *col, const char *qualifier, const char *times)
{
    char id[32];
    put(c, "CASE WHEN cql_newer(");
    put(c, qualifier);
    put(c, "\".cql\", ");
    put(c, times);
    sprintf(id, ", %lu) THEN ", col->id);
    put(c, id);
}

static void put_newer_end(cql_t *c, const col_t *col, const char *qualifier)
{
    put(c, " ELSE ");
    put(c, qualifier);
    put_ident(c, col->name);
    put(c, " END");
}

/* USING TTL and TIMESTAMP where they cannot be: 0 with the error. */
static int using_allowed(cql_t *c, int conditional)
{
    size_t i;
    int counter;
    counter = 0;
    for (i = 0; i < c->ncols; i++)
        if (c->cols[i].counter) counter = 1;
    if (counter && (c->using_ts || c->batch_ts)) {
        invalid(c, "Cannot provide custom timestamp for counter updates");
        return 0;
    }
    if (counter && c->using_ttl && !c->ttl_zero) {
        invalid(c, "Cannot provide custom TTL for counter updates");
        return 0;
    }
    if (conditional && (c->using_ts || c->batch_ts)) {
        invalid(c, "Cannot provide custom timestamp for conditional updates");
        return 0;
    }
    if (!c->keeps && (c->using_ts || c->batch_ts || (c->using_ttl && !c->ttl_zero)) && !counter) {
        char message[220];
        sprintf(message, "table %.60s keeps no write times: USING TTL and TIMESTAMP need a table CQL created, "
                "or one created WITH (write_times = on)", c->key);
        invalid(c, message);
        return 0;
    }
    return 1;
}

/* ---- terms -------------------------------------------------------------- */

static void term(cql_t *c, const col_t *target);
static void set_type(cql_t *c, const char *type);
static void set_col_type(cql_t *c, const col_t *col);

static int describe(cql_t *c, col_t *col, const char *type);

static void element_col(cql_t *c, const col_t *of, int part, col_t *out)
{
    memset(out, 0, sizeof(*out));
    out->index = DB_NONE;
    out->name = of->name;
    (void)describe(c, out, part == 'k' ? of->key : part == 'v' ? of->value : of->element);
}

/* A CQL string token's text, its quotes undone, into kept text. */
static char *string_text(cql_t *c, const token_t *t, size_t *size)
{
    char *s;
    size_t i, n;
    if (t->kind == K_DOLLAR) {
        *size = t->len - 4;
        return keep(c, c->src + t->at + 2, t->len - 4);
    }
    s = keep(c, c->src + t->at + 1, t->len - 2);
    if (!s) return NULL;
    for (i = 0, n = 0; i < t->len - 2; i++) {
        s[n++] = s[i];
        if (s[i] == '\'') i++;
    }
    s[n] = '\0';
    *size = n;
    return s;
}

/* A timestamp given as milliseconds since 1970, as an SQL literal. */
static void put_millis(cql_t *c, const char *digits, int negative)
{
    double ms;
    time_t whole;
    struct tm *utc;
    char text[160];
    long rest;
    ms = 0;
    while (*digits) ms = ms * 10 + (*digits++ - '0');
    if (negative) ms = -ms;
    whole = (time_t)(ms >= 0 ? ms / 1000 : (ms - 999) / 1000);
    rest = (long)(ms - (double)whole * 1000.0);
    utc = gmtime(&whole);
    if (!utc) { invalid(c, "timestamp out of range"); return; }
    sprintf(text, "CAST('%04d-%02d-%02d %02d:%02d:%02d.%03ld+00:00' AS TIMESTAMP(3) WITH TIME ZONE)",
            utc->tm_year + 1900, utc->tm_mon + 1, utc->tm_mday, utc->tm_hour, utc->tm_min, utc->tm_sec, rest);
    put(c, text);
}

/* A term in a token's place: token(a, b) inside a WHERE's comparison. */
static void token_call(cql_t *c, const char *types)
{
    size_t n;
    put(c, "cql_token(");
    db_sql_text_literal(&c->out, types, strlen(types));
    expect_punct(c, "(");
    n = 0;
    while (c->status == DB_OK && !punct(c, ")")) {
        col_t partition;
        put(c, ", ");
        if (n < c->layout.partition && c->table) term(c, key_col(c, n));
        else {
            memset(&partition, 0, sizeof(partition));
            term(c, NULL);
        }
        n++;
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, ")");
    put(c, ")");
    if (c->table && n != c->layout.partition && c->status == DB_OK)
        invalid(c, "token() takes the partition key's columns");
}

static const char *partition_types(cql_t *c);

/* Functions in terms: now(), uuid(), toTimestamp(...), and the rest. */
/* Cassandra 5's snake_case names of native functions: the older names. */
static void native_name(char *name)
{
    static const char *const names[][2] = {
        {"current_timeuuid", "currenttimeuuid"}, {"current_timestamp", "currenttimestamp"},
        {"current_date", "currentdate"}, {"current_time", "currenttime"}, {"to_timestamp", "totimestamp"},
        {"to_date", "todate"}, {"to_unix_timestamp", "tounixtimestamp"}, {"min_timeuuid", "mintimeuuid"},
        {"max_timeuuid", "maxtimeuuid"}, {"to_json", "tojson"}, {"from_json", "fromjson"}
    };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(name, names[i][0])) {
            strcpy(name, names[i][1]);
            return;
        }
}

static void selector_name(cql_t *c, size_t from, size_t to, char *out);
static int number_size(const char *t, int *floating);
static int string_type(const char *t);
static int udf_call(cql_t *c);

/* One argument of a function: its SQL (kept), its CQL type into type, and
 * the name Cassandra gives it into text (room for 160). */
static char *function_arg(cql_t *c, char *type, char *text)
{
    db_sql_text_t saved;
    size_t from;
    char *sql;
    from = c->at;
    capture_begin(c, &saved);
    term(c, NULL);
    strcpy(type, c->last_type);
    sql = capture_end(c, &saved);
    if (sql) selector_name(c, from, c->at, text);
    return sql;
}

/* Cassandra's refusal of an argument of another type. */
static void wrong_arg(cql_t *c, const char *name, const char *wanted, const char *arg, const char *type)
{
    char message[320];
    sprintf(message, "Function system.%.30s requires %.40s argument, but found argument %.100s of type %.60s", name,
            wanted, arg, type[0] ? type : "unknown");
    invalid(c, message);
}

/* intasblob, int_as_blob, blobasint, blob_as_int: the conversion's
 * type (text for varchar) and its direction. */
static int blob_function(const char *name, char *type, int *to_blob)
{
    size_t n;
    char bare[24];
    const char *from;
    n = strlen(name);
    if (n > 8 && !strcmp(name + n - 8, "_as_blob")) {
        n -= 8;
        from = name;
    } else if (n > 6 && !strcmp(name + n - 6, "asblob")) {
        n -= 6;
        from = name;
    } else if (!strncmp(name, "blob_as_", 8)) {
        from = name + 8;
        n -= 8;
    } else if (!strncmp(name, "blobas", 6)) {
        from = name + 6;
        n -= 6;
    } else return 0;
    if (!n || n >= sizeof(bare)) return 0;
    memcpy(bare, from, n);
    bare[n] = '\0';
    if (!strcmp(bare, "varchar")) strcpy(bare, "text");
    if (scalar_index(bare) < 0 || !strcmp(bare, "blob")) return 0;
    if (type) strcpy(type, bare);
    if (to_blob) *to_blob = from == name;
    return 1;
}

/* Cassandra 5's masking functions: mask_null, mask_default (a fixed value
 * of the type), mask_replace, mask_inner and mask_outer (of text) and
 * mask_hash (the digest of the value's bytes). A null stays null. */
static void mask_function(cql_t *c, const char *name)
{
    char type[CQL_TYPE], text[160], *arg;
    col_t of;
    expect_punct(c, "(");
    arg = function_arg(c, type, text);
    if (!arg) return;
    memset(&of, 0, sizeof(of));
    of.index = DB_NONE;
    if (!type[0] || !describe_type(&of, type)) {
        char message[256];
        sprintf(message, "Function system.%.20s requires an argument of a known type, but found %.100s", name, text);
        invalid(c, message);
        return;
    }
    of.name = "value";
    if (!strcmp(name, "mask_null")) {
        expect_punct(c, ")");
        put(c, "CAST(NULL AS ");
        put(c, of.sql);
        put(c, ")");
    } else if (!strcmp(name, "mask_default")) {
        /* Cassandra's masked values: '****', zero, false, the empty blob,
         * the zero UUID, the epoch's time, a vector's of each element. */
        const char *element;
        char value[160];
        expect_punct(c, ")");
        element = of.kind == 'v' ? of.element : of.type;
        if (of.full || (of.kind && of.kind != 'v')) {
            if (of.full) {
                unsupported(c, "mask_default of tuples and user types is not supported");
                return;
            }
            put(c, "CAST(NULL AS ");
            put(c, of.sql);
            put(c, ")");
            set_type(c, type);
            return;
        }
        if (string_type(element)) strcpy(value, "'****'");
        else if (number_size(element, &of.counter) || !strcmp(element, "counter")) strcpy(value, "0");
        else if (!strcmp(element, "boolean")) strcpy(value, "FALSE");
        else if (!strcmp(element, "blob")) strcpy(value, "X''");
        else if (!strcmp(element, "uuid")) strcpy(value, "'00000000-0000-0000-0000-000000000000'");
        else if (!strcmp(element, "timeuuid"))
            strcpy(value, "cql_min_timeuuid(CAST('1970-01-01 00:00:00+00:00' AS TIMESTAMP(3) WITH TIME ZONE))");
        else if (!strcmp(element, "timestamp"))
            strcpy(value, "CAST('1970-01-01 00:00:00+00:00' AS TIMESTAMP(3) WITH TIME ZONE)");
        else if (!strcmp(element, "date")) strcpy(value, "DATE '1970-01-01'");
        else if (!strcmp(element, "time")) strcpy(value, "TIME '00:00:00'");
        else if (!strcmp(element, "duration")) strcpy(value, "''");
        else if (!strcmp(element, "inet")) strcpy(value, "'0.0.0.0'");
        else strcpy(value, "NULL");
        put(c, "CASE WHEN (");
        put(c, arg);
        put(c, ") IS NULL THEN NULL ELSE ");
        if (of.kind == 'v') {
            int k;
            put(c, numeric_vector(&of) ? "CAST('[" : "ARRAY[");
            for (k = 0; k < of.dims; k++) {
                if (k) put(c, ", ");
                put(c, numeric_vector(&of) ? "0" : value);
            }
            put(c, numeric_vector(&of) ? "]' AS " : "]");
            if (numeric_vector(&of)) {
                put(c, of.sql);
                put(c, ")");
            }
        } else {
            put(c, "CAST(");
            put(c, value);
            put(c, " AS ");
            put(c, of.sql);
            put(c, ")");
        }
        put(c, " END");
    } else if (!strcmp(name, "mask_replace")) {
        db_sql_text_t saved;
        char *with;
        expect_punct(c, ",");
        capture_begin(c, &saved);
        term(c, &of);
        with = capture_end(c, &saved);
        expect_punct(c, ")");
        if (!with) return;
        put(c, "CASE WHEN (");
        put(c, arg);
        put(c, ") IS NULL THEN NULL ELSE ");
        put(c, with);
        put(c, " END");
    } else if (!strcmp(name, "mask_inner") || !strcmp(name, "mask_outer")) {
        col_t number, padding;
        if (!string_type(type)) {
            wrong_arg(c, name, "a text", text, type);
            return;
        }
        memset(&number, 0, sizeof(number));
        number.index = DB_NONE;
        describe_type(&number, "int");
        number.name = "length";
        memset(&padding, 0, sizeof(padding));
        padding.index = DB_NONE;
        describe_type(&padding, "text");
        padding.name = "padding";
        put(c, "cql_mask_part(");
        put(c, arg);
        put(c, ", ");
        expect_punct(c, ",");
        term(c, &number);
        put(c, ", ");
        expect_punct(c, ",");
        term(c, &number);
        put(c, ", ");
        if (take_punct(c, ",")) term(c, &padding);
        else put(c, "NULL");
        expect_punct(c, ")");
        put(c, name[5] == 'i' ? ", TRUE)" : ", FALSE)");
    } else {
        col_t algorithm;
        if (of.kind || of.full) {
            unsupported(c, "mask_hash of collections, vectors, tuples and user types is not supported");
            return;
        }
        memset(&algorithm, 0, sizeof(algorithm));
        algorithm.index = DB_NONE;
        describe_type(&algorithm, "text");
        algorithm.name = "algorithm";
        put(c, "cql_mask_hash(cql_as_blob(");
        put(c, arg);
        put(c, ", '");
        put(c, !strcmp(type, "varchar") ? "text" : type);
        put(c, "'), ");
        if (take_punct(c, ",")) term(c, &algorithm);
        else put(c, "NULL");
        expect_punct(c, ")");
        put(c, ")");
        set_type(c, "blob");
        return;
    }
    set_type(c, type);
}

static void function_term(cql_t *c, const col_t *target)
{
    char name[64];
    if (!ident(c, name)) return;
    native_name(name);
    if (!strcmp(name, "abs") || !strcmp(name, "exp") || !strcmp(name, "log") || !strcmp(name, "log10") ||
        !strcmp(name, "round")) {
        /* Cassandra 5's math, of the argument's type: an integer's
         * exponential and logarithms toward zero, as Java's casts leave
         * them; a float's or double's round half up (Math.round), a
         * decimal's HALF_UP. */
        char type[CQL_TYPE], text[160], *arg;
        int floating;
        col_t typed;
        expect_punct(c, "(");
        arg = function_arg(c, type, text);
        expect_punct(c, ")");
        if (!arg) return;
        if (!number_size(type, &floating)) {
            wrong_arg(c, name, "a numeric", text, type);
            return;
        }
        if (!strcmp(type, "counter")) strcpy(type, "bigint");
        memset(&typed, 0, sizeof(typed));
        describe_type(&typed, type);
        put(c, "CAST(");
        if (!strcmp(name, "abs")) {
            put(c, "ABS(");
            put(c, arg);
            put(c, ")");
        } else if (!strcmp(name, "round")) {
            if (!floating) put(c, arg);
            else if (!strcmp(type, "decimal")) {
                put(c, "ROUND(");
                put(c, arg);
                put(c, ")");
            } else {
                put(c, "FLOOR(CAST(");
                put(c, arg);
                put(c, " AS DOUBLE PRECISION) + 0.5)");
            }
        } else {
            put(c, floating ? "" : "TRUNC(");
            put(c, !strcmp(name, "exp") ? "EXP(CAST(" : !strcmp(name, "log") ? "LN(CAST(" : "LOG10(CAST(");
            put(c, arg);
            put(c, " AS DOUBLE PRECISION))");
            if (!floating) put(c, ")");
        }
        put(c, " AS ");
        put(c, typed.sql);
        put(c, ")");
        set_type(c, type);
        return;
    }
    if (!strcmp(name, "map_keys") || !strcmp(name, "map_values") || !strcmp(name, "collection_count") ||
        !strcmp(name, "collection_min") || !strcmp(name, "collection_max") || !strcmp(name, "collection_sum") ||
        !strcmp(name, "collection_avg")) {
        /* Cassandra 5's functions of a collection. */
        char type[CQL_TYPE], text[160], result[CQL_TYPE + 8], *arg;
        int floating;
        col_t of, made;
        expect_punct(c, "(");
        arg = function_arg(c, type, text);
        expect_punct(c, ")");
        if (!arg) return;
        memset(&of, 0, sizeof(of));
        if (!describe_type(&of, type)) of.kind = 0;
        if (name[0] == 'm') {
            if (of.kind != 'm') {
                wrong_arg(c, name, "a map", text, type);
                return;
            }
            if (of.full && name[4] == 'v') {
                unsupported(c, "map_values of tuples and user types is not supported");
                return;
            }
            sprintf(result, name[4] == 'k' ? "set<%.80s>" : "list<%.80s>", name[4] == 'k' ? of.key : of.value);
            memset(&made, 0, sizeof(made));
            if (!describe_type(&made, result)) {
                unsupported(c, "this map's keys or values");
                return;
            }
            put(c, "cql_map_part(");
            put(c, arg);
            put(c, name[4] == 'k' ? ", 1, '" : ", 2, '");
            put(c, "map<");
            put(c, of.key);
            put(c, ", ");
            put(c, of.value);
            put(c, ">', CAST(NULL AS ");
            put(c, made.sql);
            put(c, "))");
            set_type(c, result);
            return;
        }
        if (!strcmp(name, "collection_count")) {
            if (of.kind != 'l' && of.kind != 's' && of.kind != 'm') {
                wrong_arg(c, name, "a collection", text, type);
                return;
            }
            put(c, "cql_collection_count(");
            put(c, arg);
            put(c, ")");
            set_type(c, "int");
            return;
        }
        if ((of.kind != 'l' && of.kind != 's') || of.full ||
            ((!strcmp(name, "collection_sum") || !strcmp(name, "collection_avg")) &&
             !number_size(of.element, &floating))) {
            wrong_arg(c, name, of.kind && (name[11] == 's' || name[11] == 'a') ? "a numeric set/list" :
                      "a set or list", text, type);
            return;
        }
        put(c, "cql_collection_agg(");
        put(c, arg);
        put(c, !strcmp(name, "collection_min") ? ", 1, '" : !strcmp(name, "collection_max") ? ", 2, '" :
               !strcmp(name, "collection_sum") ? ", 3, '" : ", 4, '");
        put(c, of.element);
        put(c, "')");
        set_type(c, !strcmp(of.element, "counter") ? "bigint" : of.element);
        return;
    }
    if (!strcmp(name, "now") || !strcmp(name, "currenttimeuuid")) {
        expect_punct(c, "(");
        expect_punct(c, ")");
        put(c, "cql_timeuuid()");
    } else if (!strcmp(name, "uuid")) {
        expect_punct(c, "(");
        expect_punct(c, ")");
        put(c, "GEN_RANDOM_UUID()");
    } else if (!strcmp(name, "currenttimestamp")) {
        expect_punct(c, "(");
        expect_punct(c, ")");
        put(c, "CAST(CURRENT_TIMESTAMP AS TIMESTAMP(3) WITH TIME ZONE)");
    } else if (!strcmp(name, "currentdate")) {
        expect_punct(c, "(");
        expect_punct(c, ")");
        put(c, "CURRENT_DATE");
    } else if (!strcmp(name, "currenttime")) {
        expect_punct(c, "(");
        expect_punct(c, ")");
        put(c, "LOCALTIME");
    } else if (!strcmp(name, "totimestamp") || !strcmp(name, "dateof") || !strcmp(name, "todate") ||
               !strcmp(name, "tounixtimestamp") || !strcmp(name, "unixtimestampof")) {
        /* Of a timeuuid, a date or a timestamp. */
        col_t any;
        db_sql_text_t saved;
        char *inner;
        int is_uuid;
        expect_punct(c, "(");
        is_uuid = 0;
        if (cur(c)->kind == K_NAME || cur(c)->kind == K_QNAME) {
            size_t mark;
            char arg[64];
            mark = c->at;
            if (ident(c, arg)) {
                col_t *col;
                col = c->table && !punct(c, "(") ? find_col(c, arg) : NULL;
                native_name(arg);
                is_uuid = (col && (col->timeuuid || !strcmp(col->type, "uuid"))) || !strcmp(arg, "now") ||
                          !strcmp(arg, "currenttimeuuid");
            }
            c->at = mark;
        } else is_uuid = cur(c)->kind == K_UUID;
        capture_begin(c, &saved);
        memset(&any, 0, sizeof(any));
        term(c, NULL);
        inner = capture_end(c, &saved);
        expect_punct(c, ")");
        if (!inner) return;
        if (!strcmp(name, "tounixtimestamp") || !strcmp(name, "unixtimestampof")) {
            put(c, "CAST(EXTRACT(EPOCH FROM ");
            if (is_uuid) put(c, "cql_uuid_timestamp(");
            else put(c, "CAST(");
            put(c, inner);
            put(c, is_uuid ? ")" : " AS TIMESTAMP(3) WITH TIME ZONE)");
            put(c, ") * 1000 AS BIGINT)");
        } else {
            put(c, "CAST(");
            if (is_uuid) put(c, "cql_uuid_timestamp(");
            put(c, inner);
            if (is_uuid) put(c, ")");
            put(c, !strcmp(name, "todate") ? " AS DATE)" : " AS TIMESTAMP(3) WITH TIME ZONE)");
        }
    } else if (!strcmp(name, "mintimeuuid") || !strcmp(name, "maxtimeuuid")) {
        col_t ts;
        memset(&ts, 0, sizeof(ts));
        describe_type(&ts, "timestamp");
        put(c, name[1] == 'i' ? "cql_min_timeuuid(" : "cql_max_timeuuid(");
        expect_punct(c, "(");
        term(c, &ts);
        expect_punct(c, ")");
        put(c, ")");
    } else if (!strcmp(name, "token")) {
        token_call(c, partition_types(c));
    } else if (!strcmp(name, "cast")) {
        char type[96];
        col_t to;
        expect_punct(c, "(");
        put(c, "CAST(");
        term(c, NULL);
        expect(c, "as");
        if (!read_type(c, type, sizeof(type), 0)) return;
        if (!describe_type(&to, type) || to.kind) { unsupported(c, "CAST to this type"); return; }
        expect_punct(c, ")");
        put(c, " AS ");
        put(c, !strcmp(type, "text") || !strcmp(type, "ascii") ? "VARCHAR" : to.sql);
        put(c, ")");
        set_type(c, type);
        return;
    } else if (!strcmp(name, "tojson")) {
        db_sql_text_t saved;
        char *inner;
        const char *type;
        expect_punct(c, "(");
        capture_begin(c, &saved);
        term(c, NULL);
        type = c->last_full ? c->last_full : keep(c, c->last_type, strlen(c->last_type));
        inner = capture_end(c, &saved);
        expect_punct(c, ")");
        if (!inner || !type) return;
        if (!type[0]) { invalid(c, "toJson() needs an argument of a known type"); return; }
        put(c, "cql_to_json(");
        put(c, inner);
        put(c, ", ");
        db_sql_text_literal(&c->out, type, strlen(type));
        put(c, ")");
        set_type(c, "text");
        return;
    } else if (!strcmp(name, "fromjson")) {
        col_t text;
        if (!target || !target->sql[0]) {
            c->at--;
            invalid(c, "fromJson() cannot be used in the selection clause of a SELECT statement");
            return;
        }
        memset(&text, 0, sizeof(text));
        describe_type(&text, "text");
        text.name = target->name;
        expect_punct(c, "(");
        put(c, "cql_from_json(CAST(NULL AS ");
        put(c, target->sql);
        put(c, "), ");
        term(c, &text);
        put(c, ", ");
        db_sql_text_literal(&c->out, col_full(target), strlen(col_full(target)));
        put(c, ")");
        expect_punct(c, ")");
        set_col_type(c, target);
        return;
    } else if (!strcmp(name, "similarity_cosine") || !strcmp(name, "similarity_euclidean") ||
               !strcmp(name, "similarity_dot_product")) {
        /* Cassandra 5's similarities of two vectors, from 0 to 1: (1 +
         * cosine) / 2, 1 / (1 + the squared distance), (1 + the dot
         * product) / 2. A literal takes the other argument's type. */
        const col_t *vector;
        char *a, *b;
        db_sql_text_t saved;
        size_t k, depth;
        expect_punct(c, "(");
        vector = NULL;
        for (k = c->at, depth = 0; k < c->count && c->tok[k].kind != K_END && !vector; k++) {
            char arg[64];
            size_t keep_at;
            if (is_punct_at(c, k, "(") || is_punct_at(c, k, "[")) depth++;
            else if (is_punct_at(c, k, ")") || is_punct_at(c, k, "]")) {
                if (!depth) break;
                depth--;
            } else if (!depth && (c->tok[k].kind == K_NAME || c->tok[k].kind == K_QNAME) &&
                       !is_punct_at(c, k + 1, "(")) {
                keep_at = c->at;
                c->at = k;
                if (ident(c, arg) && c->table) {
                    col_t *col;
                    col = find_col(c, arg);
                    if (col && col->kind == 'v') vector = col;
                }
                c->at = keep_at;
                if (c->status != DB_OK) return;
            }
        }
        if (!vector) {
            invalid(c, "a similarity function takes a vector column");
            return;
        }
        if (!numeric_vector(vector)) {
            char message[256];
            sprintf(message, "Function system.%.30s requires a float vector argument, but found argument %.40s of "
                    "type %.60s", name, vector->name, vector->type);
            invalid(c, message);
            return;
        }
        capture_begin(c, &saved);
        term(c, vector);
        a = capture_end(c, &saved);
        expect_punct(c, ",");
        capture_begin(c, &saved);
        term(c, vector);
        b = capture_end(c, &saved);
        expect_punct(c, ")");
        if (!a || !b) return;
        put(c, name[11] == 'c' ? "CAST((2 - (" : name[11] == 'e' ? "CAST(1 / (1 + POWER(" : "CAST((1 - (");
        put(c, a);
        put(c, name[11] == 'c' ? " <=> " : name[11] == 'e' ? " <-> " : " <#> ");
        put(c, b);
        put(c, name[11] == 'e' ? ", 2)) AS REAL)" : ")) / 2 AS REAL)");
        set_type(c, "float");
        return;
    } else if (blob_function(name, NULL, NULL)) {
        /* typeAsBlob and blobAsType (and type_as_blob, blob_as_type):
         * Cassandra's bytes of a value, and the value of bytes. */
        char type[24], arg_type[CQL_TYPE], text[160], message[320], *arg;
        int to_blob;
        col_t typed;
        blob_function(name, type, &to_blob);
        expect_punct(c, "(");
        memset(&typed, 0, sizeof(typed));
        typed.index = DB_NONE;
        describe_type(&typed, to_blob ? type : "blob");
        typed.name = "value";
        {
            db_sql_text_t saved;
            size_t from;
            from = c->at;
            capture_begin(c, &saved);
            term(c, &typed);
            strcpy(arg_type, c->last_type);
            arg = capture_end(c, &saved);
            if (arg) selector_name(c, from, c->at, text);
        }
        expect_punct(c, ")");
        if (!arg) return;
        if (arg_type[0] && strcmp(arg_type, typed.type) &&
            !(!strcmp(typed.type, "text") && (!strcmp(arg_type, "varchar") || !strcmp(arg_type, "ascii")))) {
            sprintf(message, "Type error: %.100s cannot be passed as argument 0 of function system.%.30s of type %.30s",
                    text, name, typed.type);
            invalid(c, message);
            return;
        }
        if (to_blob) {
            put(c, "cql_as_blob(");
            put(c, arg);
            put(c, ", '");
            put(c, type);
            put(c, "')");
            set_type(c, "blob");
        } else {
            col_t result;
            memset(&result, 0, sizeof(result));
            describe_type(&result, type);
            put(c, "cql_from_blob(");
            put(c, arg);
            put(c, ", '");
            put(c, type);
            put(c, "', CAST(NULL AS ");
            put(c, result.sql);
            put(c, "))");
            set_type(c, type);
        }
        return;
    } else if (!strcmp(name, "mask_null") || !strcmp(name, "mask_default") || !strcmp(name, "mask_replace") ||
               !strcmp(name, "mask_inner") || !strcmp(name, "mask_outer") || !strcmp(name, "mask_hash")) {
        mask_function(c, name);
        return;
    } else {
        char message[128];
        c->at--;
        if (udf_call(c)) return;
        sprintf(message, "unknown function %.60s", name);
        invalid(c, message);
    }
    (void)target;
    {
        /* The function's result type. */
        static const char *const types[][2] = {
            {"now", "timeuuid"}, {"currenttimeuuid", "timeuuid"}, {"uuid", "uuid"},
            {"currenttimestamp", "timestamp"}, {"currentdate", "date"}, {"currenttime", "time"},
            {"totimestamp", "timestamp"}, {"dateof", "timestamp"}, {"todate", "date"},
            {"tounixtimestamp", "bigint"}, {"unixtimestampof", "bigint"}, {"mintimeuuid", "timeuuid"},
            {"maxtimeuuid", "timeuuid"}, {"token", "bigint"}
        };
        size_t i;
        for (i = 0; i < sizeof(types) / sizeof(types[0]); i++)
            if (!strcmp(types[i][0], name)) set_type(c, types[i][1]);
    }
}

/* A collection literal: [..], {..} or {k: v, ..}. */
/* A null literal where an element goes: Cassandra's refusal. */
static int null_element(cql_t *c, size_t at, const char *within)
{
    char message[64];
    if (!is_word_at(c, at, "null")) return 0;
    sprintf(message, "null is not supported inside %s", within);
    invalid(c, message);
    return 1;
}

static void collection_term(cql_t *c, const col_t *target)
{
    col_t element, key, value;
    int open_square, is_map, empty;
    size_t mark, n;
    open_square = punct(c, "[");
    c->at++;
    empty = punct(c, open_square ? "]" : "}");
    /* A map when the first element is followed by a colon. */
    is_map = 0;
    if (!open_square && !empty) {
        size_t depth;
        mark = c->at;
        depth = 0;
        while (c->at < c->count && cur(c)->kind != K_END) {
            if (punct(c, "(") || punct(c, "[") || punct(c, "{")) depth++;
            else if (punct(c, ")") || punct(c, "]") || punct(c, "}")) {
                if (!depth) break;
                depth--;
            } else if (!depth && punct(c, ",")) break;
            else if (!depth && punct(c, ":")) { is_map = 1; break; }
            c->at++;
        }
        c->at = mark;
    }
    if (target && target->kind && c->status == DB_OK) {
        if ((target->kind == 'l' && !open_square) || (target->kind != 'l' && open_square) ||
            (target->kind == 'm' && !is_map && !empty) || (target->kind == 's' && is_map)) {
            char message[160];
            sprintf(message, "invalid collection literal for %.40s of type %.60s", target->name, target->type);
            invalid(c, message);
            return;
        }
    } else if (target && !target->kind && c->status == DB_OK) {
        char message[160];
        sprintf(message, "invalid collection literal for %.40s of type %.60s", target->name, target->type);
        invalid(c, message);
        return;
    }
    if (empty) {
        c->at++;
        if (target && (target->kind == 'l' || target->kind == 's') && !strncmp(target->type, "frozen<", 7) &&
            target->sql[0]) {
            /* A frozen collection's empty value is a value. */
            put(c, target->kind == 's' ? "CAST(MULTISET[] AS " : "CAST(ARRAY[] AS ");
            put(c, target->sql);
            put(c, ")");
            set_col_type(c, target);
            return;
        }
        put(c, "NULL");
        return;
    }
    if (is_map) {
        /* cql_map_put(cql_map_put(NULL, k1, v1, n), k2, v2, n): the keys
         * sorted, the last of equal ones kept. */
        size_t opened, i;
        char numeric[8];
        db_sql_text_t saved;
        char **pieces;
        size_t room;
        if (target) {
            element_col(c, target, 'k', &key);
            element_col(c, target, 'v', &value);
        }
        strcpy(numeric, target && target->full ? (target->numeric_keys ? "3" : "2") :
               target && target->numeric_keys ? "TRUE" : "FALSE");
        room = 16;
        pieces = (char **)db_alloc(c->db, room * sizeof(char *));
        if (!pieces) { c->status = db_alloc_error(c->db); return; }
        opened = 0;
        while (c->status == DB_OK) {
            char *k, *v;
            if (!target && opened == 0) strcpy(numeric, cur(c)->kind == K_NUMBER ? "TRUE" : "FALSE");
            if (null_element(c, c->at, "collections")) break;
            capture_begin(c, &saved);
            term(c, target ? &key : NULL);
            k = capture_end(c, &saved);
            expect_punct(c, ":");
            if (null_element(c, c->at, "collections")) break;
            capture_begin(c, &saved);
            term(c, target ? &value : NULL);
            v = capture_end(c, &saved);
            if (!k || !v) break;
            if (opened * 2 + 2 > room) {
                char **grown;
                grown = (char **)db_alloc(c->db, room * 2 * sizeof(char *));
                if (!grown) { c->status = db_alloc_error(c->db); break; }
                memcpy(grown, pieces, room * sizeof(char *));
                db_free(c->db, pieces);
                pieces = grown;
                room *= 2;
            }
            pieces[opened * 2] = k;
            pieces[opened * 2 + 1] = v;
            opened++;
            if (!take_punct(c, ",")) break;
        }
        expect_punct(c, "}");
        if (c->status == DB_OK) {
            for (i = 0; i < opened; i++) put(c, "cql_map_put(");
            put(c, "NULL");
            for (i = 0; i < opened; i++) {
                put(c, ", ");
                put(c, pieces[i * 2]);
                put(c, ", ");
                put(c, pieces[i * 2 + 1]);
                put(c, ", ");
                put(c, numeric);
                put(c, ")");
            }
        }
        db_free(c->db, pieces);
        return;
    }
    if (target) element_col(c, target, 'e', &element);
    if (!open_square) put(c, "SET(");
    put(c, open_square ? "ARRAY[" : "MULTISET[");
    n = 0;
    while (c->status == DB_OK) {
        if (n++) put(c, ", ");
        if (null_element(c, c->at, target && target->dims ? "vectors" : "collections")) break;
        term(c, target ? &element : NULL);
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, open_square ? "]" : "}");
    put(c, "]");
    if (!open_square) put(c, ")");
}

/* A tuple literal, (v, ...), for a tuple: cql_compose of its elements. */
static void tuple_term(cql_t *c, const col_t *target)
{
    parts_t parts;
    size_t n;
    if (!composite_parts(c, target, &parts)) {
        if (c->status == DB_OK) invalid(c, "a tuple type this front end cannot read");
        return;
    }
    expect_punct(c, "(");
    put(c, "cql_compose(");
    db_sql_text_literal(&c->out, col_full(target), strlen(col_full(target)));
    n = 0;
    while (c->status == DB_OK && !punct(c, ")")) {
        col_t element;
        if (n == parts.count) {
            char message[200];
            sprintf(message, "Invalid tuple literal for %.40s: too many elements. Type %.60s expects %lu", target->name,
                    target->type, (unsigned long)parts.count);
            invalid(c, message);
            return;
        }
        memset(&element, 0, sizeof(element));
        element.index = DB_NONE;
        element.name = target->name;
        if (!describe(c, &element, parts.type[n])) return;
        put(c, ", ");
        term(c, &element);
        n++;
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, ")");
    put(c, ")");
}

/* A user type literal, {field: v, ...}: cql_compose of its fields in
 * their order, NULL for those it leaves out. */
static void udt_term(cql_t *c, const col_t *target)
{
    parts_t parts;
    char *values[DB_CQL_PARTS];
    size_t i;
    if (!composite_parts(c, target, &parts)) {
        if (c->status == DB_OK) invalid(c, "a user type this front end cannot read");
        return;
    }
    for (i = 0; i < parts.count; i++) values[i] = NULL;
    expect_punct(c, "{");
    while (c->status == DB_OK && !punct(c, "}")) {
        char name[64];
        col_t field;
        db_sql_text_t saved;
        if (!ident(c, name)) return;
        for (i = 0; i < parts.count && strcmp(parts.name[i], name); i++) {}
        if (i == parts.count) {
            char message[200];
            sprintf(message, "Unknown field '%.60s' in value of user defined type %.60s", name, target->type);
            c->at--;
            invalid(c, message);
            return;
        }
        if (values[i]) {
            char message[160];
            sprintf(message, "Duplicate field '%.60s' in user type literal", name);
            invalid(c, message);
            return;
        }
        expect_punct(c, ":");
        memset(&field, 0, sizeof(field));
        field.index = DB_NONE;
        field.name = parts.name[i];
        if (!describe(c, &field, parts.type[i])) return;
        capture_begin(c, &saved);
        term(c, &field);
        values[i] = capture_end(c, &saved);
        if (!values[i]) return;
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, "}");
    put(c, "cql_compose(");
    db_sql_text_literal(&c->out, col_full(target), strlen(col_full(target)));
    for (i = 0; i < parts.count; i++) {
        put(c, ", ");
        put(c, values[i] ? values[i] : "NULL");
    }
    put(c, ")");
}

/* A user type column's field, col.field, as a selector: cql_part. */
static void field_term(cql_t *c, const col_t *col)
{
    parts_t parts;
    col_t field;
    char name[64], index[32];
    size_t i;
    if (!ident(c, name)) return;
    if (!composite_parts(c, col, &parts)) {
        if (c->status == DB_OK) invalid(c, "a user type this front end cannot read");
        return;
    }
    for (i = 0; i < parts.count && strcmp(parts.name[i], name); i++) {}
    if (i == parts.count) {
        char message[200];
        sprintf(message, "Undefined field %.60s in column %.60s", name, col->name);
        c->at--;
        invalid(c, message);
        return;
    }
    memset(&field, 0, sizeof(field));
    field.index = DB_NONE;
    field.name = parts.name[i];
    if (!describe(c, &field, parts.type[i])) return;
    put(c, "cql_part(CAST(NULL AS ");
    put(c, field.sql);
    put(c, "), ");
    put_col(c, col);
    put(c, ", ");
    db_sql_text_literal(&c->out, col_full(col), strlen(col_full(col)));
    sprintf(index, ", %lu)", (unsigned long)i);
    put(c, index);
    set_col_type(c, &field);
    if (strlen(col->name) + strlen(name) + 2 <= sizeof(c->last_alias)) {
        strcpy(c->last_alias, col->name);
        strcat(c->last_alias, ".");
        strcat(c->last_alias, name);
    }
}

/* A bind marker, tagged with its CQL type and the number of its name for
 * db_cql_rewrite to collect (CQL's protocol describes markers by them)
 * and take out: ?, then the comment cql:TYPE#N. The tag, kept. */
static char *marker_tag(cql_t *c, const char *type, const char *name)
{
    char *tag;
    size_t n;
    if (c->marker_count == c->marker_room) {
        const char **grown;
        size_t room;
        room = c->marker_room ? c->marker_room * 2 : 16;
        grown = (const char **)db_alloc(c->db, room * sizeof(*grown));
        if (!grown) { c->status = db_alloc_error(c->db); return NULL; }
        if (c->marker_count) memcpy(grown, c->marker_names, c->marker_count * sizeof(*grown));
        db_free(c->db, c->marker_names);
        c->marker_names = grown;
        c->marker_room = room;
    }
    c->marker_names[c->marker_count] = name ? keep(c, name, strlen(name)) : "";
    if (!c->marker_names[c->marker_count]) return NULL;
    n = strlen(type ? type : "");
    tag = (char *)db_alloc(c->db, n + 40);
    if (!tag) { c->status = db_alloc_error(c->db); return NULL; }
    sprintf(tag, "?/*cql:%s#%lu*/", type ? type : "", (unsigned long)c->marker_count++);
    {
        char *kept;
        kept = keep(c, tag, strlen(tag));
        db_free(c->db, tag);
        return kept;
    }
}

static void put_marker(cql_t *c, const char *type, const char *name)
{
    char *tag;
    tag = marker_tag(c, type, name);
    if (tag) put(c, tag);
}

/* A named marker's name (:name, :"Name"), as an identifier reads. */
static void marker_name(cql_t *c, const token_t *t, char *out)
{
    size_t i, n;
    n = 0;
    if (t->len > 2 && c->src[t->at + 1] == '"') {
        for (i = t->at + 2; i + 1 < t->at + t->len && n < 63; i++) {
            out[n++] = c->src[i];
            if (c->src[i] == '"') i++;
        }
    } else
        for (i = t->at + 1; i < t->at + t->len && n < 63; i++) {
            int ch;
            ch = (unsigned char)c->src[i];
            out[n++] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        }
    out[n] = '\0';
}

static void set_type(cql_t *c, const char *type)
{
    strncpy(c->last_type, type, sizeof(c->last_type) - 1);
    c->last_type[sizeof(c->last_type) - 1] = '\0';
    c->last_full = NULL;
}

/* The term's type is the column's, with its full form. */
static void set_col_type(cql_t *c, const col_t *col)
{
    set_type(c, col->type);
    c->last_full = col->full;
}

/* A duration literal at the token (1h30m, an ISO form, with a - before
 * when negative), into out as Cassandra writes it (room for 96); 0 for
 * none, the error set when the token was one but is out of range. */
static int duration_at(cql_t *c, size_t at, int negative, char *out)
{
    const token_t *t;
    char text[128], why[160];
    if (at >= c->count) return 0;
    t = &c->tok[at];
    if (t->kind != K_DURATION && !(t->kind == K_NAME && t->len > 1 && (c->src[t->at] == 'P' || c->src[t->at] == 'p')))
        return 0;
    if (t->len + 2 > sizeof(text)) return 0;
    text[0] = '-';
    memcpy(text + 1, c->src + t->at, t->len);
    if (db_cql_duration_canonical(text + !negative, t->len + (negative ? 1 : 0), out, why)) return 1;
    if (t->kind == K_DURATION || digit((unsigned char)c->src[t->at + 1])) invalid(c, why);
    return 0;
}

/* [1.5, 2, -3]: a vector's literal, as text a VECTOR reads, its elements
 * floats for vector<float, n>; Cassandra's error for another count. */
static void vector_term(cql_t *c, const col_t *target)
{
    db_sql_text_t b;
    size_t count;
    int is_float;
    is_float = !strcmp(target->element, "float");
    memset(&b, 0, sizeof(b));
    b.db = c->db;
    db_sql_put(&b, "[");
    count = 0;
    expect_punct(c, "[");
    while (c->status == DB_OK && !punct(c, "]")) {
        char digits[64], number[64];
        int negative;
        double x;
        negative = take_punct(c, "-");
        if (cur(c)->kind != K_NUMBER || cur(c)->len + 2 > sizeof(digits)) {
            char message[200];
            sprintf(message, "Invalid vector literal for %.40s of type %.60s: elements are numbers", target->name,
                    target->type);
            invalid(c, message);
            break;
        }
        digits[0] = '-';
        memcpy(digits + 1, c->src + cur(c)->at, cur(c)->len);
        digits[cur(c)->len + 1] = '\0';
        c->at++;
        x = strtod(digits + !negative, NULL);
        if (is_float) x = (double)(float)x;
        sprintf(number, "%.17g", x);
        if (count++) db_sql_put(&b, ", ");
        db_sql_put(&b, number);
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, "]");
    db_sql_put(&b, "]");
    if (c->status == DB_OK && (long)count != target->dims) {
        char message[200];
        sprintf(message, "Invalid vector literal for %.40s of type %.60s; expected %d elements, but given %lu",
                target->name, target->type, target->dims, (unsigned long)count);
        invalid(c, message);
    }
    if (c->status == DB_OK && !b.failed) db_sql_text_literal(&c->out, b.data, b.size);
    if (b.failed && c->status == DB_OK) c->status = db_alloc_error(c->db);
    db_free(c->db, b.data);
}

static void term_primary(cql_t *c, const col_t *target);

/* [a, b, c] for a vector of a scalar other than float and double: a list
 * literal of exactly its dimension, its elements typed. */
static void vector_list_term(cql_t *c, const col_t *target)
{
    col_t as_list;
    size_t k, depth;
    long count;
    count = 0;
    depth = 0;
    for (k = c->at + 1; k < c->count && c->tok[k].kind != K_END; k++) {
        if (is_punct_at(c, k, "(") || is_punct_at(c, k, "[") || is_punct_at(c, k, "{")) depth++;
        else if (is_punct_at(c, k, ")") || is_punct_at(c, k, "]") || is_punct_at(c, k, "}")) {
            if (!depth) break;
            depth--;
        } else if (!depth && is_punct_at(c, k, ",")) count++;
    }
    if (k > c->at + 1) count++;
    if (count != target->dims) {
        char message[200];
        sprintf(message, "Invalid vector literal for %.40s of type %.60s; expected %d elements, but given %ld",
                target->name, target->type, target->dims, count);
        invalid(c, message);
        return;
    }
    as_list = *target;
    as_list.kind = 'l';
    collection_term(c, &as_list);
}

/* ---- arithmetic -------------------------------------------------------------- */

/* Cassandra 4's operators: - before a term, * / % before + -, each left
 * to right. A number and a number give the type of Cassandra's table (the
 * wider one, a float, double or decimal when either is one); a timestamp
 * or date and a duration, the time moved (cql_duration_add); text and
 * text, their concatenation. A value's terms have no columns, a
 * selector's may. */
static void term_multiplicative(cql_t *c, const col_t *target);
static void term_unary(cql_t *c, const col_t *target);

/* The operator at the cursor, one of ops, when a right operand follows. */
static int arith_op(cql_t *c, const char *ops)
{
    const token_t *t, *next;
    t = cur(c);
    if (t->kind != K_PUNCT || t->len != 1 || !strchr(ops, c->src[t->at])) return 0;
    next = &c->tok[c->at + 1];
    if (next->kind == K_END) return 0;
    if ((next->kind == K_NAME || next->kind == K_QNAME) && !c->selecting && !is_punct_at(c, c->at + 2, "(") &&
        !is_word_at(c, c->at + 1, "true") && !is_word_at(c, c->at + 1, "false") && !is_word_at(c, c->at + 1, "null"))
        return 0;      /* X = <value> + X, a prepend */
    if (next->kind == K_PUNCT && c->tok[c->at + 1].len == 1 && !strchr("(-[{", c->src[next->at])) return 0;
    return c->src[t->at];
}

/* A number type's place in Cassandra's table: its size in bytes (a
 * varint or decimal the widest), 0 when it is no number. */
static int number_size(const char *t, int *floating)
{
    *floating = !strcmp(t, "float") || !strcmp(t, "double") || !strcmp(t, "decimal");
    if (!strcmp(t, "tinyint")) return 1;
    if (!strcmp(t, "smallint")) return 2;
    if (!strcmp(t, "int") || !strcmp(t, "float")) return 4;
    if (!strcmp(t, "bigint") || !strcmp(t, "counter") || !strcmp(t, "double")) return 8;
    if (!strcmp(t, "varint") || !strcmp(t, "decimal")) return 16;
    return 0;
}

static const char *number_result(const char *a, const char *b)
{
    int fa, fb, sa, sb, size;
    sa = number_size(a, &fa);
    sb = number_size(b, &fb);
    size = sa > sb ? sa : sb;
    if (fa || fb) return size == 4 ? "float" : size == 8 ? "double" : "decimal";
    return size == 1 ? "tinyint" : size == 2 ? "smallint" : size == 4 ? "int" : size == 8 ? "bigint" : "varint";
}

static int string_type(const char *t)
{
    return !strcmp(t, "text") || !strcmp(t, "ascii") || !strcmp(t, "varchar");
}

/* left op right, left the output since start: the operation's SQL in its
 * place, its type the result's. */
static void arith_combine(cql_t *c, size_t start, int op, const col_t *target)
{
    char left_type[CQL_TYPE], right_type[CQL_TYPE], message[200];
    char *left, *right;
    db_sql_text_t saved;
    col_t operand;
    int timed;
    strcpy(left_type, c->last_type);
    left = keep(c, c->out.data ? c->out.data + start : "", c->out.size - start);
    if (!left) return;
    c->out.size = start;
    if (c->out.data) c->out.data[start] = '\0';
    c->at++;
    /* The right operand typed by the left: a duration for a time, the
     * left's type for a marker. */
    timed = !strcmp(left_type, "timestamp") || !strcmp(left_type, "date");
    memset(&operand, 0, sizeof(operand));
    operand.index = DB_NONE;
    if (!describe_type(&operand, timed && (op == '+' || op == '-') ? "duration" :
                       number_size(left_type, &timed) || string_type(left_type) ? left_type : "int"))
        describe_type(&operand, "int");
    timed = !strcmp(left_type, "timestamp") || !strcmp(left_type, "date");
    operand.name = target ? target->name : "value";
    capture_begin(c, &saved);
    if (op == '+' || op == '-') term_multiplicative(c, &operand);
    else term_unary(c, &operand);
    strcpy(right_type, c->last_type);
    right = capture_end(c, &saved);
    if (!right) return;
    if (timed && (op == '+' || op == '-') && !strcmp(right_type, "duration")) {
        put(c, "cql_duration_add(");
        put(c, left);
        put(c, ", ");
        put(c, right);
        put(c, op == '-' ? ", -1)" : ", 1)");
        set_type(c, left_type);
        return;
    }
    if (number_size(left_type, &timed) && number_size(right_type, &timed)) {
        const char *result;
        col_t typed;
        result = number_result(left_type, right_type);
        memset(&typed, 0, sizeof(typed));
        describe_type(&typed, result);
        put(c, op == '/' && !strcmp(result, "varint") ? "TRUNC(" : "(");
        put(c, "CAST(");
        put(c, left);
        put(c, " AS ");
        put(c, typed.sql);
        put(c, op == '+' ? ") + CAST(" : op == '-' ? ") - CAST(" : op == '*' ? ") * CAST(" :
               op == '/' ? ") / CAST(" : ") % CAST(");
        put(c, right);
        put(c, " AS ");
        put(c, typed.sql);
        put(c, "))");
        if (op == '/' && !strcmp(result, "varint")) {
            /* BigInteger's division: toward zero. */
            const char *whole;
            whole = keep(c, c->out.data ? c->out.data + start : "", c->out.size - start);
            if (!whole) return;
            c->out.size = start;
            put(c, "CAST(");
            put(c, whole);
            put(c, " AS DECIMAL(38, 0))");
        }
        set_type(c, result);
        return;
    }
    if (op == '+' && string_type(left_type) && string_type(right_type)) {
        put(c, "(");
        put(c, left);
        put(c, " || ");
        put(c, right);
        put(c, ")");
        set_type(c, !strcmp(left_type, "ascii") && !strcmp(right_type, "ascii") ? "ascii" : "text");
        return;
    }
    sprintf(message, "the operation '%.40s %c %.40s' is not supported", left_type[0] ? left_type : "?", op,
            right_type[0] ? right_type : "?");
    invalid(c, message);
}

/* (int) 3, (list<text>) [...]: a type in parentheses before a term. */
static int type_hint_at(cql_t *c, size_t at)
{
    char name[64];
    const token_t *t;
    size_t n;
    t = &c->tok[at];
    if (t->kind != K_NAME || t->len >= sizeof(name)) return 0;
    for (n = 0; n < t->len; n++) {
        int ch;
        ch = (unsigned char)c->src[t->at + n];
        name[n] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    }
    name[n] = '\0';
    if (scalar_index(name) >= 0 || !strcmp(name, "varchar")) return is_punct_at(c, at + 1, ")");
    return (!strcmp(name, "list") || !strcmp(name, "set") || !strcmp(name, "map") || !strcmp(name, "frozen") ||
            !strcmp(name, "tuple") || !strcmp(name, "vector")) && is_punct_at(c, at + 1, "<");
}

/* A term: products and sums of them. */
static void term(cql_t *c, const col_t *target)
{
    size_t start;
    int op;
    start = c->out.size;
    term_multiplicative(c, target);
    while (c->status == DB_OK && (op = arith_op(c, "+-")) != 0) arith_combine(c, start, op, target);
}

static void term_multiplicative(cql_t *c, const col_t *target)
{
    size_t start;
    int op;
    start = c->out.size;
    term_unary(c, target);
    while (c->status == DB_OK && (op = arith_op(c, "*/%")) != 0) arith_combine(c, start, op, target);
}

/* - term, ( term ) and the rest. */
static void term_unary(cql_t *c, const col_t *target)
{
    if (c->status != DB_OK) return;
    if (punct(c, "-") && c->tok[c->at + 1].kind != K_NUMBER && c->tok[c->at + 1].kind != K_DURATION &&
        !(target && !target->kind && !strcmp(target->type, "duration"))) {
        char type[CQL_TYPE];
        int floating;
        c->at++;
        put(c, "(- ");
        term_unary(c, target);
        put(c, ")");
        strcpy(type, c->last_type);
        if (c->status == DB_OK && !number_size(type, &floating)) {
            char message[160];
            sprintf(message, "the operation '-%.60s' is not supported", type[0] ? type : "?");
            invalid(c, message);
            return;
        }
        set_type(c, type);
        c->last_alias[0] = '\0';
        return;
    }
    if (punct(c, "(") && !(target && (target->kind == 't' || target->full)) && !type_hint_at(c, c->at + 1)) {
        /* ( term ): a group. */
        c->at++;
        put(c, "(");
        term(c, target);
        put(c, ")");
        expect_punct(c, ")");
        return;
    }
    term_primary(c, target);
}

static void term_primary(cql_t *c, const col_t *target)
{
    const token_t *t;
    if (c->status != DB_OK) return;
    c->last_type[0] = '\0';
    c->last_full = NULL;
    c->last_alias[0] = '\0';
    t = cur(c);
    if (target && target->kind == 'v' && punct(c, "[")) {
        if (numeric_vector(target)) vector_term(c, target);
        else vector_list_term(c, target);
        set_type(c, target->type);
        return;
    }
    if (target && !target->kind && !strcmp(target->type, "duration") && t->kind != K_MARK && t->kind != K_NAMED) {
        char text[96], why[160];
        int negative;
        negative = punct(c, "-");
        if (duration_at(c, c->at + (negative ? 1 : 0), negative, text)) {
            c->at += negative ? 2 : 1;
            db_sql_text_literal(&c->out, text, strlen(text));
            set_type(c, "duration");
            return;
        }
        if (c->status != DB_OK) return;
        if (t->kind == K_STRING) {
            size_t size;
            char *given;
            given = string_text(c, t, &size);
            if (!given) return;
            if (!db_cql_duration_canonical(given, size, text, why)) {
                invalid(c, why);
                return;
            }
            c->at++;
            db_sql_text_literal(&c->out, text, strlen(text));
            set_type(c, "duration");
            return;
        }
    }
    if (target && (target->kind == 't' || target->kind == 'u') && t->kind != K_MARK && t->kind != K_NAMED &&
        !word(c, "null") && !(t->kind == K_NAME && is_punct_at(c, c->at + 1, "(")) &&
        !(c->selecting && (t->kind == K_NAME || t->kind == K_QNAME))) {
        /* A tuple's or a user type's literal. */
        if (target->kind == 't' && punct(c, "(")) tuple_term(c, target);
        else if (target->kind == 'u' && punct(c, "{")) udt_term(c, target);
        else {
            char message[200];
            sprintf(message, "Invalid %s literal for %.40s of type %.60s", target->kind == 't' ? "tuple" :
                    "user type", target->name, target->type);
            invalid(c, message);
            return;
        }
        set_col_type(c, target);
        return;
    }
    switch (t->kind) {
    case K_STRING: case K_DOLLAR: {
        size_t size;
        char *text;
        text = string_text(c, t, &size);
        if (!text) return;
        c->at++;
        if (memchr(text, '\0', size)) { invalid(c, "a string cannot contain NUL"); return; }
        if (target && !target->kind && strcmp(target->sql, "TEXT") && strncmp(target->sql, "VARCHAR", 7)) {
            if (!strcmp(target->type, "blob") || numeric_type(target->type) || !strcmp(target->type, "boolean")) {
                char message[160];
                sprintf(message, "invalid string constant for %.40s of type %.40s", target->name, target->type);
                c->at--;
                invalid(c, message);
                return;
            }
            put(c, "CAST(");
            db_sql_text_literal(&c->out, text, size);
            put(c, " AS ");
            put(c, target->sql);
            put(c, ")");
            set_type(c, target->type);
        } else {
            db_sql_text_literal(&c->out, text, size);
            set_type(c, target && !target->kind ? target->type : "text");
        }
        return;
    }
    case K_NUMBER:
        c->at++;
        if (target && !target->kind && !strcmp(target->type, "timestamp")) {
            char digits[32];
            if (t->len >= sizeof(digits) || memchr(c->src + t->at, '.', t->len) || memchr(c->src + t->at, 'e', t->len))
            { invalid(c, "a timestamp is whole milliseconds"); return; }
            memcpy(digits, c->src + t->at, t->len);
            digits[t->len] = '\0';
            put_millis(c, digits, 0);
            set_type(c, "timestamp");
            return;
        }
        put_n(c, c->src + t->at, t->len);
        set_type(c, target && !target->kind ? target->type : memchr(c->src + t->at, '.', t->len) ||
                 memchr(c->src + t->at, 'e', t->len) || memchr(c->src + t->at, 'E', t->len) ? "double" :
                 t->len > 9 ? "bigint" : "int");
        return;
    case K_HEX:
        c->at++;
        put(c, "X'");
        put_n(c, c->src + t->at + 2, t->len - 2);
        put(c, "'");
        set_type(c, "blob");
        return;
    case K_UUID: {
        char text[40];
        size_t i;
        c->at++;
        for (i = 0; i < 36; i++) {
            int ch;
            ch = (unsigned char)c->src[t->at + i];
            text[i] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        }
        text[36] = '\0';
        put(c, "'");
        put(c, text);
        put(c, "'");
        set_type(c, target && (target->timeuuid || !strcmp(target->type, "uuid")) ? target->type : "uuid");
        return;
    }
    case K_MARK:
    case K_NAMED: {
        char named[64];
        int emptied;
        if (t->kind == K_NAMED) marker_name(c, t, named);
        c->at++;
        /* A list's or set's empty value is null, as Cassandra keeps it
         * (a frozen one's stays empty). */
        emptied = target && (target->kind == 'l' || target->kind == 's') && strncmp(target->type, "frozen<", 7) &&
                  target->sql[0];
        if (emptied) put(c, "cql_empty_null(");
        if (target && target->full) {
            /* A tuple, a user type, or a collection of them: its one form. */
            put(c, "cql_canonical(CAST(");
            put_marker(c, target->full, t->kind == K_NAMED ? named : target->name);
            put(c, " AS ");
            put(c, target->sql);
            put(c, "), ");
            db_sql_text_literal(&c->out, target->full, strlen(target->full));
            put(c, ")");
            set_col_type(c, target);
        } else if (target && !target->kind && !strcmp(target->type, "duration")) {
            /* Its one text, whatever form the value came in. */
            put(c, "cql_duration(CAST(");
            put_marker(c, target->type, t->kind == K_NAMED ? named : target->name);
            put(c, " AS TEXT))");
            set_type(c, target->type);
        } else if (target && target->kind == 'v') {
            char tail[64];
            int durations;
            durations = !strcmp(target->element, "duration");
            put(c, durations ? "cql_vector(cql_duration(CAST(" : "cql_vector(CAST(");
            put_marker(c, target->type, t->kind == K_NAMED ? named : target->name);
            if (numeric_vector(target))
                sprintf(tail, " AS DOUBLE PRECISION ARRAY), %d, %s)", target->dims,
                        !strcmp(target->element, "float") ? "TRUE" : "FALSE");
            else {
                put(c, " AS ");
                put(c, target->sql);
                sprintf(tail, ")%s, %d, NULL)", durations ? ")" : "", target->dims);
            }
            put(c, tail);
            set_type(c, target->type);
        } else if (target && target->kind == 'l' && !strcmp(target->element, "duration") && target->sql[0]) {
            /* A list's durations, each in its one text. */
            put(c, "cql_duration(CAST(");
            put_marker(c, target->type, t->kind == K_NAMED ? named : target->name);
            put(c, " AS ");
            put(c, target->sql);
            put(c, "))");
            set_type(c, target->type);
        } else if (target && target->sql[0]) {
            put(c, target->kind == 's' ? "SET(CAST(" : target->kind == 'm' ? "cql_map(CAST(" : "CAST(");
            put_marker(c, target->type, t->kind == K_NAMED ? named : target->name);
            put(c, " AS ");
            put(c, target->sql);
            put(c, ")");
            if (target->kind == 's') put(c, ")");
            else if (target->kind == 'm') put(c, target->numeric_keys ? ", TRUE)" : ", FALSE)");
            set_type(c, target->type);
        } else put_marker(c, NULL, t->kind == K_NAMED ? named : NULL);
        if (emptied) put(c, ")");
        return;
    }
    case K_DURATION: {
        char text[96];
        if (!duration_at(c, c->at, 0, text)) return;
        c->at++;
        db_sql_text_literal(&c->out, text, strlen(text));
        set_type(c, "duration");
        return;
    }
    case K_PUNCT:
        if (punct(c, "-") && c->tok[c->at + 1].kind == K_DURATION) {
            char text[96];
            if (!duration_at(c, c->at + 1, 1, text)) return;
            c->at += 2;
            db_sql_text_literal(&c->out, text, strlen(text));
            set_type(c, "duration");
            return;
        }
        if (punct(c, "-") && c->tok[c->at + 1].kind == K_NUMBER) {
            const token_t *number;
            c->at++;
            number = cur(c);
            c->at++;
            if (target && !target->kind && !strcmp(target->type, "timestamp")) {
                char digits[32];
                if (number->len >= sizeof(digits)) { invalid(c, "timestamp out of range"); return; }
                memcpy(digits, c->src + number->at, number->len);
                digits[number->len] = '\0';
                put_millis(c, digits, 1);
                set_type(c, "timestamp");
                return;
            }
            put(c, "-");
            put_n(c, c->src + number->at, number->len);
            set_type(c, target && !target->kind ? target->type :
                     memchr(c->src + number->at, '.', number->len) ? "double" : number->len > 9 ? "bigint" : "int");
            return;
        }
        if (punct(c, "[") || punct(c, "{")) {
            collection_term(c, target);
            if (target && target->kind) set_col_type(c, target);
            else set_type(c, "");
            return;
        }
        if (punct(c, "(")) {
            /* (type) term: a type hint. */
            char type[CQL_TYPE];
            col_t hinted;
            c->at++;
            if (!read_type(c, type, sizeof(type), 0)) return;
            expect_punct(c, ")");
            if (!describe_type(&hinted, type)) { unsupported(c, "this type hint"); return; }
            hinted.name = target ? target->name : "value";
            term(c, &hinted);
            set_type(c, hinted.type);
            return;
        }
        fail(c, "expected a value");
        return;
    case K_NAME:
        if (word(c, "true") || word(c, "false") || word(c, "null")) {
            set_type(c, word(c, "null") ? (target ? target->type : "") : "boolean");
            put_n(c, c->src + t->at, t->len);
            c->at++;
            return;
        }
        if (word(c, "nan") || word(c, "infinity")) {
            unsupported(c, "NaN and Infinity are not stored here");
            return;
        }
        if (is_punct_at(c, c->at + 1, "(")) {
            function_term(c, target);
            return;
        }
        if (is_punct_at(c, c->at + 1, ".") && c->tok[c->at + 2].kind == K_NAME && is_punct_at(c, c->at + 3, "(")) {
            /* ks.name(...): a keyspace's function, or system's. */
            if (is_word_at(c, c->at, "system")) {
                c->at += 2;
                function_term(c, target);
                return;
            }
            if (udf_call(c)) return;
            {
                char message[160];
                sprintf(message, "unknown function %.*s.%.*s", (int)(t->len < 60 ? t->len : 60), c->src + t->at,
                        (int)(c->tok[c->at + 2].len < 60 ? c->tok[c->at + 2].len : 60), c->src + c->tok[c->at + 2].at);
                invalid(c, message);
            }
            return;
        }
        if (c->selecting) {
            col_t *col;
            col = column_ref(c);
            if (col && col->kind == 'u' && take_punct(c, ".")) field_term(c, col);
            else if (col) {
                put_col(c, col);
                set_col_type(c, col);
            }
            return;
        }
        fail(c, "expected a value");
        return;
    case K_QNAME:
        if (c->selecting) {
            col_t *col;
            col = column_ref(c);
            if (col && col->kind == 'u' && take_punct(c, ".")) field_term(c, col);
            else if (col) {
                put_col(c, col);
                set_col_type(c, col);
            }
            return;
        }
        fail(c, "expected a value");
        return;
    default:
        fail(c, "expected a value");
    }
}

/* The partition key's CQL types, comma-separated, kept. */
static const char *partition_types(cql_t *c)
{
    char types[512];
    size_t i, n;
    if (!c->table) return "";
    n = 0;
    types[0] = '\0';
    for (i = 0; i < c->layout.partition; i++) {
        const char *t;
        t = key_col(c, i)->type;
        if (!strncmp(t, "frozen<", 7) || n + strlen(t) + 2 >= sizeof(types)) return "unsupported";
        if (i) types[n++] = ',';
        strcpy(types + n, t);
        n += strlen(t);
    }
    return keep(c, types, n);
}

static void put_token(cql_t *c, const char *qualifier)
{
    size_t i;
    put(c, "cql_token(");
    {
        const char *types;
        types = partition_types(c);
        if (types) db_sql_text_literal(&c->out, types, strlen(types));
    }
    for (i = 0; i < c->layout.partition; i++) {
        put(c, ", ");
        if (qualifier) {
            put(c, qualifier);
            put(c, ".");
        }
        put_ident(c, key_col(c, i)->name);
    }
    put(c, ")");
}

/* A column in an ORDER BY: a timeuuid by its time. */
static void put_order_column(cql_t *c, const col_t *col, int descending)
{
    if (col->timeuuid) put(c, "cql_uuid_order(");
    put_col(c, col);
    if (col->timeuuid) put(c, ")");
    if (descending) put(c, " DESC");
}

/* ---- keyspaces ------------------------------------------------------------ */

/* WITH replication = {...} AND durable_writes = ...: read, and kept by
 * nobody: one node. */
static void keyspace_options(cql_t *c)
{
    if (!take(c, "with")) return;
    do {
        char name[64];
        if (!ident(c, name)) return;
        expect_punct(c, "=");
        if (punct(c, "{")) {
            size_t depth;
            depth = 0;
            do {
                if (punct(c, "{")) depth++;
                else if (punct(c, "}")) depth--;
                if (cur(c)->kind == K_END) { fail(c, "expected }"); return; }
                c->at++;
            } while (depth && c->status == DB_OK);
        } else if (cur(c)->kind != K_END) c->at++;
    } while (c->status == DB_OK && take(c, "and"));
}

static void create_keyspace(cql_t *c)
{
    char name[64];
    int if_not;
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    if (!ident(c, name)) return;
    keyspace_options(c);
    put(c, if_not ? "CREATE SCHEMA IF NOT EXISTS " : "CREATE SCHEMA ");
    put_ident(c, name);
}

/* ---- CREATE TABLE ---------------------------------------------------------- */

typedef struct new_col {
    char name[64];
    char type[CQL_TYPE];
    col_t col;
} new_col_t;

/* A CQL type's domain: cql_uuid for a scalar (some are SQL's names too),
 * list<int> as it is. */
static void put_domain_name(cql_t *c, const char *schema, const col_t *col)
{
    char name[128];
    if (schema[0]) {
        put_ident(c, schema);
        put(c, ".");
    }
    if (col->kind == 'u' && strncmp(col->type, "frozen<", 7) &&
        unquote_name(col->type, strlen(col->type), name + strlen(UDT_DOMAIN))) {
        /* A non-frozen user type: the type's own domain. */
        memcpy(name, UDT_DOMAIN, strlen(UDT_DOMAIN));
        put_ident(c, name);
        return;
    }
    if (col->full && strlen(col->type) > 63) {
        /* A long type's domain, by a hash of it; its check keeps the type. */
        sprintf(name, "cql type %08lx", db_cell_id(col->type));
        put_ident(c, name);
        return;
    }
    sprintf(name, "%s%.120s", col->kind || !strncmp(col->type, "frozen<", 7) ? "" : "cql_", col->type);
    put_ident(c, name);
}

/* CREATE DOMAIN for the CQL types SQL names otherwise, in a block that
 * lets one that is there already be. */
static void put_domains(cql_t *c, const char *schema, new_col_t *cols, size_t n)
{
    size_t i, k, written;
    written = 0;
    for (i = 0; i < n; i++) {
        const col_t *col;
        int s;
        col = &cols[i].col;
        s = col->kind ? -1 : scalar_index(col->type);
        if (s >= 0 && !scalars[s].domain) continue;
        /* A non-frozen user type's values are of its own domain. */
        if (col->kind == 'u' && strncmp(col->type, "frozen<", 7)) continue;
        for (k = 0; k < i && strcmp(cols[k].col.type, col->type); k++) {}
        if (k < i) continue;
        if (!written++) put(c, "BEGIN NOT ATOMIC DECLARE CONTINUE HANDLER FOR SQLSTATE '42710' BEGIN END; ");
        put(c, "CREATE DOMAIN ");
        put_domain_name(c, schema, col);
        put(c, " AS ");
        put(c, col->sql);
        if (col->full) {
            put(c, " CONSTRAINT \"cql type\" CHECK (cql_typed(VALUE, ");
            db_sql_text_literal(&c->out, col->type, strlen(col->type));
            put(c, "))");
        } else if (col->kind == 'm') put(c, " CHECK (VALUE IS JSON OBJECT)");
        else if (col->kind == 'v') {
            char check[64];
            sprintf(check, " CHECK (CARDINALITY(VALUE) = %d)", col->dims);
            put(c, check);
        }
        else if (s >= 0 && scalars[s].check) {
            put(c, " ");
            put(c, scalars[s].check);
        }
        put(c, "; ");
    }
    if (written) put(c, "END; ");
}

static void put_column_type(cql_t *c, const char *schema, const col_t *col)
{
    int s;
    s = col->kind ? -1 : scalar_index(col->type);
    if (s >= 0 && !scalars[s].domain) {
        put(c, col->sql);
        return;
    }
    put_domain_name(c, schema, col);
}

/* WITH option = value AND ...: CLUSTERING ORDER BY, comment,
 * default_time_to_live (*ttl; -1 when not given); the rest is Cassandra's
 * storage tuning, read and left. */
static void table_options(cql_t *c, new_col_t *cols, size_t n, const size_t *key, size_t nkey, size_t partition,
                          unsigned char *descending, char **comment, long *ttl)
{
    *comment = NULL;
    *ttl = -1;
    if (!take(c, "with")) return;
    do {
        if (take(c, "clustering")) {
            size_t i;
            expect(c, "order");
            expect(c, "by");
            expect_punct(c, "(");
            i = partition;
            while (c->status == DB_OK) {
                char name[64];
                if (!ident(c, name)) return;
                if (i >= nkey || strcmp(cols[key[i]].name, name)) {
                    invalid(c, "CLUSTERING ORDER BY names the clustering columns in their order");
                    return;
                }
                if (take(c, "desc")) descending[i] = 1;
                else take(c, "asc");
                i++;
                if (!take_punct(c, ",")) break;
            }
            expect_punct(c, ")");
        } else if (take(c, "compact")) {
            expect(c, "storage");
        } else {
            char name[64];
            if (!ident(c, name)) return;
            expect_punct(c, "=");
            if (!strcmp(name, "comment") && (cur(c)->kind == K_STRING || cur(c)->kind == K_DOLLAR)) {
                size_t size;
                *comment = string_text(c, cur(c), &size);
                c->at++;
            } else if (!strcmp(name, "default_time_to_live")) {
                size_t i;
                if (cur(c)->kind != K_NUMBER || cur(c)->len > 9 || memchr(c->src + cur(c)->at, '.', cur(c)->len)) {
                    invalid(c, "default_time_to_live takes a number of seconds");
                    return;
                }
                *ttl = 0;
                for (i = 0; i < cur(c)->len; i++) *ttl = *ttl * 10 + (c->src[cur(c)->at + i] - '0');
                if (*ttl > 630720000L) {
                    invalid(c, "default_time_to_live must be at most 630720000 seconds (20 years)");
                    return;
                }
                c->at++;
            } else if (punct(c, "{")) {
                size_t depth;
                depth = 0;
                do {
                    if (punct(c, "{")) depth++;
                    else if (punct(c, "}")) depth--;
                    if (cur(c)->kind == K_END) { fail(c, "expected }"); return; }
                    c->at++;
                } while (depth && c->status == DB_OK);
            } else if (cur(c)->kind != K_END) c->at++;
        }
    } while (c->status == DB_OK && take(c, "and"));
    (void)n;
}

/* The statement's table's static table, [keyspace.]"name static". */
static void put_static_name(cql_t *c)
{
    char name[80];
    if (c->schema[0]) {
        put_ident(c, c->schema);
        put(c, ".");
    }
    sprintf(name, "%.63s static", c->name);
    put_ident(c, name);
}

/* The trigger that gives each partition its row of the static table, made
 * by the first row written to the partition, by CQL or SQL; keys: the
 * partition key's columns. */
static void put_static_trigger(cql_t *c, col_t *const *keys, size_t partition)
{
    char name[80];
    size_t i;
    put(c, "CREATE TRIGGER ");
    if (c->schema[0]) {
        put_ident(c, c->schema);
        put(c, ".");
    }
    sprintf(name, "%.63s static key", c->name);
    put_ident(c, name);
    put(c, " AFTER INSERT ON ");
    put_table(c);
    put(c, " REFERENCING NEW ROW AS \"cql new\" FOR EACH ROW INSERT INTO ");
    put_static_name(c);
    put(c, " (");
    for (i = 0; i < partition; i++) {
        if (i) put(c, ", ");
        put_ident(c, keys[i]->name);
    }
    put(c, ") VALUES (");
    for (i = 0; i < partition; i++) {
        if (i) put(c, ", ");
        put(c, "\"cql new\".");
        put_ident(c, keys[i]->name);
    }
    put(c, ") ON CONFLICT (");
    for (i = 0; i < partition; i++) {
        if (i) put(c, ", ");
        put_ident(c, keys[i]->name);
    }
    put(c, ") DO NOTHING; ");
}

/* CREATE TABLE "name static" (partition key, static columns): cols[0..partition)
 * the partition key's columns, then the static ones. */
static void put_static_table(cql_t *c, col_t *const *cols, size_t n, size_t partition, long ttl, int if_not)
{
    size_t i;
    char name[80];
    put(c, if_not ? "CREATE TABLE IF NOT EXISTS " : "CREATE TABLE ");
    if (c->schema[0]) {
        put_ident(c, c->schema);
        put(c, ".");
    }
    sprintf(name, "%.63s static", c->name);
    put_ident(c, name);
    put(c, " (");
    for (i = 0; i < n; i++) {
        if (i) put(c, ", ");
        put_ident(c, cols[i]->name);
        put(c, " ");
        put_column_type(c, c->schema, cols[i]);
        if (i < partition) put(c, " NOT NULL");
    }
    put(c, ", PRIMARY KEY (");
    for (i = 0; i < partition; i++) {
        if (i) put(c, ", ");
        put_ident(c, cols[i]->name);
    }
    put(c, ")) WITH (write_times = on");
    if (ttl > 0) {
        char number[48];
        sprintf(number, ", default_time_to_live = %ld", ttl);
        put(c, number);
    }
    if (partition > 1) {
        db_sql_text_t list;
        memset(&list, 0, sizeof(list));
        list.db = c->db;
        db_sql_add(&list, "(", 1);
        for (i = 0; i < partition; i++) {
            if (i) db_sql_add(&list, ", ", 2);
            put_ident_to(&list, cols[i]->name);
        }
        db_sql_add(&list, ")", 1);
        put(c, ", partition_key = ");
        db_sql_quoted(&c->out, list.failed ? "" : list.data, '\'');
        if (list.failed) c->status = db_alloc_error(c->db);
        db_free(c->db, list.data);
    }
    put(c, "); ");
    put_static_trigger(c, cols, partition);
}

static void create_table(cql_t *c)
{
    new_col_t *cols;
    size_t n, i, key[DB_MAX_COLUMNS], nkey, partition;
    unsigned char descending[DB_MAX_COLUMNS];
    char *comment;
    int if_not, counters, others, statics;
    long ttl;
    size_t k0;
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    if (!table_ref(c, 0)) return;
    if (c->table && !if_not) {
        char message[160];
        sprintf(message, "table %.60s already exists", c->key);
        fail_at(c, "42P07", DB_CONSTRAINT, offset_of(c), message);
        return;
    }
    if (c->schema[0] && !db_schema_exists(c->db, c->schema, strlen(c->schema))) {
        char message[128];
        sprintf(message, "keyspace %.60s does not exist", c->schema);
        invalid(c, message);
        return;
    }
    cols = (new_col_t *)db_alloc(c->db, DB_MAX_COLUMNS * sizeof(new_col_t));
    if (!cols) { c->status = db_alloc_error(c->db); return; }
    n = nkey = 0;
    partition = 0;
    memset(descending, 0, sizeof(descending));
    expect_punct(c, "(");
    while (c->status == DB_OK) {
        if (take(c, "primary")) {
            /* PRIMARY KEY ((a, b), c, d) or (a, c, d). */
            expect(c, "key");
            expect_punct(c, "(");
            if (nkey) { invalid(c, "multiple PRIMARY KEYs specified"); break; }
            if (take_punct(c, "(")) {
                while (c->status == DB_OK) {
                    char name[64];
                    if (!ident(c, name)) break;
                    for (i = 0; i < n && strcmp(cols[i].name, name); i++) {}
                    if (i == n) { invalid(c, "a PRIMARY KEY names an undefined column"); break; }
                    key[nkey++] = i;
                    if (!take_punct(c, ",")) break;
                }
                expect_punct(c, ")");
                partition = nkey;
            }
            while (c->status == DB_OK && !punct(c, ")")) {
                char name[64];
                if (nkey && !take_punct(c, ",") && partition) { expect_punct(c, ","); break; }
                if (!ident(c, name)) break;
                for (i = 0; i < n && strcmp(cols[i].name, name); i++) {}
                if (i == n) { invalid(c, "a PRIMARY KEY names an undefined column"); break; }
                key[nkey++] = i;
                if (!partition) partition = 1;
            }
            expect_punct(c, ")");
        } else {
            if (n == DB_MAX_COLUMNS) { unsupported(c, "too many columns"); break; }
            if (!ident(c, cols[n].name)) break;
            for (i = 0; i < n && strcmp(cols[i].name, cols[n].name); i++) {}
            if (i < n) { invalid(c, "a column is defined twice"); break; }
            if (!read_type(c, cols[n].type, sizeof(cols[n].type), 0)) break;
            memset(&cols[n].col, 0, sizeof(col_t));
            cols[n].col.name = cols[n].name;
            if (!describe(c, &cols[n].col, cols[n].type)) break;
            if (take(c, "static")) {
                if (cols[n].col.counter) { unsupported(c, "static counters are not supported"); break; }
                cols[n].col.is_static = 1;
            }
            if (take(c, "primary")) {
                if (cols[n].col.is_static) {
                    char message[128];
                    sprintf(message, "Static column %.60s cannot be part of the PRIMARY KEY", cols[n].name);
                    invalid(c, message);
                    break;
                }
                expect(c, "key");
                if (nkey) { invalid(c, "multiple PRIMARY KEYs specified"); break; }
                key[nkey++] = n;
                partition = 1;
            }
            n++;
        }
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, ")");
    if (c->status == DB_OK && !nkey) invalid(c, "a table needs a PRIMARY KEY");
    for (i = 0; c->status == DB_OK && i < nkey; i++) {
        size_t k;
        for (k = 0; k < i; k++)
            if (key[k] == key[i]) invalid(c, "a column is in the PRIMARY KEY twice");
        if (cols[key[i]].col.kind && strncmp(cols[key[i]].col.type, "frozen<", 7))
            invalid(c, "a PRIMARY KEY column cannot be a non-frozen collection");
        if (cols[key[i]].col.counter) invalid(c, "a counter cannot be part of the PRIMARY KEY");
        if (c->status == DB_OK && !strcmp(cols[key[i]].col.type, "duration")) {
            char message[128];
            sprintf(message, "duration type is not supported for PRIMARY KEY column '%.60s'", cols[key[i]].name);
            invalid(c, message);
        }
        if (c->status == DB_OK && cols[key[i]].col.kind == 'v')
            unsupported(c, "vectors cannot be part of the PRIMARY KEY here");
        if (cols[key[i]].col.is_static) {
            char message[128];
            sprintf(message, "Static column %.60s cannot be part of the PRIMARY KEY", cols[key[i]].name);
            invalid(c, message);
        }
        if (cols[key[i]].col.full) unsupported(c, "tuples and user types cannot be part of the PRIMARY KEY here");
    }
    counters = others = statics = 0;
    for (i = 0; i < n; i++) {
        size_t k;
        for (k = 0; k < nkey && key[k] != i; k++) {}
        if (k < nkey) continue;
        if (cols[i].col.counter) counters++;
        else others++;
        if (cols[i].col.is_static) statics++;
    }
    if (c->status == DB_OK && statics && partition == nkey)
        invalid(c, "Static columns are only useful (and thus allowed) if the table has at least one clustering "
                "column");
    if (c->status == DB_OK && counters && others) invalid(c, "cannot mix counter and non counter columns in the same table");
    table_options(c, cols, n, key, nkey, partition, descending, &comment, &ttl);
    if (c->status == DB_OK && counters && ttl > 0)
        invalid(c, "Cannot set default_time_to_live on a table with counters");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after CREATE TABLE");
    if (c->status != DB_OK) {
        db_free(c->db, cols);
        return;
    }
    put(c, "BEGIN ATOMIC ");
    put_domains(c, c->schema, cols, n);
    put(c, if_not ? "CREATE TABLE IF NOT EXISTS " : "CREATE TABLE ");
    put_table(c);
    put(c, " (");
    for (i = 0, k0 = 0; i < n; i++) {
        size_t k;
        if (cols[i].col.is_static) continue;
        if (k0++) put(c, ", ");
        put_ident(c, cols[i].name);
        put(c, " ");
        put_column_type(c, c->schema, &cols[i].col);
        for (k = 0; k < nkey && key[k] != i; k++) {}
        if (k < nkey) put(c, " NOT NULL");
    }
    put(c, ", PRIMARY KEY (");
    for (i = 0; i < nkey; i++) {
        if (i) put(c, ", ");
        put_ident(c, cols[key[i]].name);
    }
    put(c, "))");
    {
        db_sql_text_t list;
        int any;
        any = partition > 1;
        for (i = partition; i < nkey; i++) if (descending[i]) any = 1;
        if (!counters) {
            /* Write times and TTLs (write_times.c). */
            char number[48];
            put(c, " WITH (write_times = on");
            if (ttl > 0) {
                sprintf(number, ", default_time_to_live = %ld", ttl);
                put(c, number);
            }
            put(c, any ? ", " : ")");
        }
        if (any) {
            memset(&list, 0, sizeof(list));
            list.db = c->db;
            db_sql_add(&list, "(", 1);
            for (i = 0; i < partition; i++) {
                if (i) db_sql_add(&list, ", ", 2);
                put_ident_to(&list, cols[key[i]].name);
            }
            db_sql_add(&list, ")", 1);
            put(c, counters ? " WITH (partition_key = " : "partition_key = ");
            db_sql_quoted(&c->out, list.failed ? "" : list.data, '\'');
            if (partition < nkey) {
                list.size = 0;
                db_sql_add(&list, "(", 1);
                for (i = partition; i < nkey; i++) {
                    if (i > partition) db_sql_add(&list, ", ", 2);
                    put_ident_to(&list, cols[key[i]].name);
                    db_sql_put(&list, descending[i] ? " DESC" : " ASC");
                }
                db_sql_add(&list, ")", 1);
                put(c, ", clustering_order = ");
                db_sql_quoted(&c->out, list.failed ? "" : list.data, '\'');
            }
            put(c, ")");
            if (list.failed) c->status = db_alloc_error(c->db);
            db_free(c->db, list.data);
        }
    }
    put(c, "; ");
    if (partition < nkey) {
        /* Rows are read by partition: an index on the partition key, as the
         * primary key's own map answers whole keys only. */
        char index[100];
        sprintf(index, "%.48s_partition_key", c->name);
        put(c, if_not ? "CREATE INDEX IF NOT EXISTS " : "CREATE INDEX ");
        put_ident(c, index);
        put(c, " ON ");
        put_table(c);
        put(c, " (");
        for (i = 0; i < partition; i++) {
            if (i) put(c, ", ");
            put_ident(c, cols[key[i]].name);
        }
        put(c, "); ");
    }
    if (comment) {
        put(c, "COMMENT ON TABLE ");
        put_table(c);
        put(c, " IS ");
        db_sql_text_literal(&c->out, comment, strlen(comment));
        put(c, "; ");
    }
    if (statics) {
        /* The static columns: a table of their own, keyed by the partition
         * key, with write times as the table's. */
        col_t *sc[DB_MAX_COLUMNS];
        size_t m;
        for (i = 0, m = 0; i < partition; i++) sc[m++] = &cols[key[i]].col;
        for (i = 0; i < n; i++) if (cols[i].col.is_static) sc[m++] = &cols[i].col;
        put_static_table(c, sc, m, partition, ttl, if_not);
    }
    put(c, "END");
    db_free(c->db, cols);
}

/* ---- ALTER TABLE ------------------------------------------------------------ */

static int is_view(const cql_t *c);
static int refuse_view(cql_t *c, const char *message);
static int views_of(cql_t *c, char *out, size_t room);
static void drop_view(cql_t *c);

static void alter_table(cql_t *c)
{
    size_t i0;
    char views[200];
    if (!table_ref(c, 1)) return;
    if (refuse_view(c, "Cannot use ALTER TABLE on Materialized View")) return;
    if ((word(c, "add") || word(c, "drop") || word(c, "rename") || word(c, "alter")) &&
        views_of(c, views, sizeof(views))) {
        char message[300];
        sprintf(message, "a table with materialized views keeps its columns: drop the views first (%.200s)", views);
        unsupported(c, message);
        return;
    }
    if (take(c, "add")) {
        new_col_t cols[16];
        size_t n, i;
        int paren;
        paren = take_punct(c, "(");
        n = 0;
        while (c->status == DB_OK) {
            if (n == 16) { unsupported(c, "at most 16 columns at a time"); return; }
            if (!ident(c, cols[n].name)) return;
            if (find_col(c, cols[n].name)) { invalid(c, "a column of that name exists"); return; }
            if (!read_type(c, cols[n].type, sizeof(cols[n].type), 0)) return;
            memset(&cols[n].col, 0, sizeof(col_t));
            cols[n].col.name = cols[n].name;
            if (!describe(c, &cols[n].col, cols[n].type)) return;
            if (take(c, "static")) {
                if (c->layout.partition == c->layout.count) {
                    invalid(c, "Static columns are only useful (and thus allowed) if the table has at least one "
                            "clustering column");
                    return;
                }
                if (cols[n].col.counter) { unsupported(c, "static counters are not supported"); return; }
                cols[n].col.is_static = 1;
            }
            n++;
            if (!paren || !take_punct(c, ",")) break;
        }
        if (paren) expect_punct(c, ")");
        if (c->status != DB_OK) return;
        put(c, "BEGIN ATOMIC ");
        put_domains(c, c->schema, cols, n);
        for (i = 0; i < n; i++) {
            char name[80];
            if (cols[i].col.is_static && !c->statics) {
                /* The first static column: the static table, with a row for
                 * each partition there is. */
                col_t *sc[DB_MAX_COLUMNS];
                size_t m, k;
                for (k = m = 0; k < c->layout.partition; k++) sc[m++] = key_col(c, k);
                for (k = i; k < n; k++) if (cols[k].col.is_static) sc[m++] = &cols[k].col;
                put_static_table(c, sc, m, c->layout.partition, c->default_ttl, 0);
                put(c, "INSERT INTO ");
                if (c->schema[0]) {
                    put_ident(c, c->schema);
                    put(c, ".");
                }
                sprintf(name, "%.63s static", c->name);
                put_ident(c, name);
                put(c, " (");
                for (k = 0; k < c->layout.partition; k++) {
                    if (k) put(c, ", ");
                    put_ident(c, key_col(c, k)->name);
                }
                put(c, ") SELECT DISTINCT ");
                for (k = 0; k < c->layout.partition; k++) {
                    if (k) put(c, ", ");
                    put_ident(c, key_col(c, k)->name);
                }
                put(c, " FROM ");
                put_table(c);
                put(c, "; ");
                for (k = i; k < n; k++) cols[k].col.is_static = cols[k].col.is_static ? 2 : 0;
                continue;
            }
            if (cols[i].col.is_static == 2) continue;
            put(c, "ALTER TABLE ");
            if (cols[i].col.is_static) {
                if (c->schema[0]) {
                    put_ident(c, c->schema);
                    put(c, ".");
                }
                sprintf(name, "%.63s static", c->name);
                put_ident(c, name);
            } else put_table(c);
            put(c, " ADD COLUMN ");
            put_ident(c, cols[i].name);
            put(c, " ");
            put_column_type(c, c->schema, &cols[i].col);
            put(c, "; ");
        }
        put(c, "END");
    } else if (take(c, "drop")) {
        int paren, n;
        paren = take_punct(c, "(");
        n = 0;
        put(c, "BEGIN ATOMIC ");
        while (c->status == DB_OK) {
            col_t *col;
            col = column_ref(c);
            if (!col) return;
            if (key_position(c, col) >= 0) {
                char message[128];
                sprintf(message, "cannot drop PRIMARY KEY column %.60s", col->name);
                invalid(c, message);
                return;
            }
            put(c, "ALTER TABLE ");
            if (col->is_static) {
                char name[80];
                if (c->schema[0]) {
                    put_ident(c, c->schema);
                    put(c, ".");
                }
                sprintf(name, "%.63s static", c->name);
                put_ident(c, name);
            } else put_table(c);
            put(c, " DROP COLUMN ");
            put_ident(c, col->name);
            put(c, "; ");
            n++;
            if (!paren || !take_punct(c, ",")) break;
        }
        if (paren) expect_punct(c, ")");
        put(c, "END");
    } else if (take(c, "rename")) {
        char renamed[DB_MAX_COLUMNS][64];
        int moved;
        moved = 0;
        for (i0 = 0; i0 < c->layout.partition; i0++) strcpy(renamed[i0], key_col(c, i0)->name);
        put(c, "BEGIN ATOMIC ");
        do {
            col_t *col;
            char to[64];
            col = column_ref(c);
            if (!col) return;
            expect(c, "to");
            if (!ident(c, to)) return;
            if (key_position(c, col) < 0) {
                char message[128];
                sprintf(message, "cannot rename non PRIMARY KEY column %.60s", col->name);
                invalid(c, message);
                return;
            }
            put(c, "ALTER TABLE ");
            put_table(c);
            put(c, " RENAME COLUMN ");
            put_ident(c, col->name);
            put(c, " TO ");
            put_ident(c, to);
            put(c, "; ");
            if (c->statics && is_partition(c, col)) {
                put(c, "ALTER TABLE ");
                put_static_name(c);
                put(c, " RENAME COLUMN ");
                put_ident(c, col->name);
                put(c, " TO ");
                put_ident(c, to);
                put(c, "; ");
                strcpy(renamed[key_position(c, col)], to);
                moved = 1;
            }
        } while (c->status == DB_OK && take(c, "and"));
        if (moved && c->status == DB_OK) {
            /* The trigger that keeps the partitions' static rows, by the
             * key's new names. */
            col_t keys[DB_MAX_COLUMNS];
            col_t *pointers[DB_MAX_COLUMNS];
            char name[80];
            put(c, "DROP TRIGGER ");
            if (c->schema[0]) {
                put_ident(c, c->schema);
                put(c, ".");
            }
            sprintf(name, "%.63s static key", c->name);
            put_ident(c, name);
            put(c, "; ");
            for (i0 = 0; i0 < c->layout.partition; i0++) {
                keys[i0] = *key_col(c, i0);
                keys[i0].name = renamed[i0];
                pointers[i0] = &keys[i0];
            }
            put_static_trigger(c, pointers, c->layout.partition);
        }
        put(c, "END");
    } else if (word(c, "with")) {
        size_t key[1];
        unsigned char descending[1];
        char *comment;
        new_col_t none[1];
        long ttl;
        key[0] = 0;
        descending[0] = 0;
        if (is_word_at(c, c->at + 1, "clustering")) { invalid(c, "the clustering order cannot change"); return; }
        table_options(c, none, 0, key, 0, 0, descending, &comment, &ttl);
        if (c->status != DB_OK) return;
        if (ttl >= 0 && !c->keeps) {
            size_t i;
            for (i = 0; i < c->ncols && !c->cols[i].counter; i++) {}
            if (i < c->ncols) invalid(c, "Cannot set default_time_to_live on a table with counters");
            else if (ttl > 0) {
                char message[200];
                sprintf(message, "table %.60s keeps no write times: a default TTL needs a table CQL created", c->key);
                invalid(c, message);
            }
            if (c->status != DB_OK) return;
            ttl = -1;
        }
        put(c, "BEGIN ATOMIC ");
        if (ttl >= 0) {
            char number[64];
            put(c, "ALTER TABLE ");
            put_table(c);
            sprintf(number, " SET (default_time_to_live = %ld); ", ttl);
            put(c, number);
            if (c->statics) {
                put(c, "ALTER TABLE ");
                put_static_name(c);
                put(c, number);
            }
        }
        if (comment) {
            put(c, "COMMENT ON TABLE ");
            put_table(c);
            put(c, " IS ");
            db_sql_text_literal(&c->out, comment, strlen(comment));
            put(c, "; ");
        }
        put(c, "END");
    } else if (take(c, "alter")) {
        invalid(c, "altering a column's type is not allowed");
    } else fail(c, "expected ADD, DROP, RENAME or WITH");
}

/* ---- WHERE ------------------------------------------------------------------ */

enum { R_EQ, R_IN, R_IN_MARK, R_SLICE, R_TOKEN, R_TUPLE, R_CONTAINS, R_CONTAINS_KEY, R_NEQ, R_LIKE, R_ENTRY };

typedef struct rel {
    int kind;
    col_t *col;                    /* NULL for token and tuple relations. */
    char op[3];
    char **terms;                  /* SQL of each term (IN lists); kept text. */
    size_t nterms;
    char *sql;                     /* The whole relation's SQL. */
    size_t first, last;            /* A tuple's columns: key positions. */
    int indexed;                   /* CONTAINS [KEY] or m[k] = v that an index of elements answers. */
} rel_t;

typedef struct where {
    rel_t rels[64];
    size_t count;
} where_t;

static void put_rel_list(cql_t *c, char **terms, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (i) put(c, ", ");
        put(c, terms[i]);
    }
}

static int comparison(cql_t *c, char *op)
{
    static const char *const ops[] = {"<=", ">=", "<", ">", "=", "!="};
    size_t i;
    for (i = 0; i < 6; i++)
        if (punct(c, ops[i])) {
            strcpy(op, ops[i]);
            c->at++;
            return 1;
        }
    return 0;
}

static char *term_text(cql_t *c, const col_t *target)
{
    db_sql_text_t saved;
    capture_begin(c, &saved);
    term(c, target);
    return capture_end(c, &saved);
}

/* One relation: col op term, col IN (...) | ?, col CONTAINS [KEY] term,
 * (c1, c2) op (t1, t2), token(a, b) op term. */
/* A relation's column: a collection whose elements are cells without its
 * expired ones, others as kept (an index may hold them). */
static void put_rel_col(cql_t *c, const col_t *col)
{
    if (tracked(c, col)) put_col(c, col);
    else put_ident(c, col->name);
}

/* The mode of a CQL index of col's elements of that kind (1 values, 2
 * keys, 3 entries; 4 added for composite values), 0 when none is. */
static int elements_index(const cql_t *c, const col_t *col, int kind)
{
    size_t i;
    char column[64];
    int mode;
    /* What the statement compiles to depends on the indexes: an index
     * made or dropped prepares it again. */
    c->db->cql_catalog = 1;
    for (i = 0; c->table && i < ds_vec_size(&c->table->indexes); i++) {
        const db_index_t *ix;
        ix = *(const db_index_t *const *)ds_vec_at((ds_vec_t *)&c->table->indexes, i);
        if (db_cql_index_target(c->table, ix, column, &mode) && (mode & 3) == kind && !strcmp(column, col->name))
            return mode;
    }
    return 0;
}

/* The elements' terms of col's live value, as an index of them keeps
 * them: jsonb_exists(CAST(cql_terms(col, mode) AS JSONB), cql_term(t, mode
 * [, v])) (cql_functions.c). indexed: of the column as stored, the
 * expression the index keeps, which the planner reads it from. */
static void put_term_test(cql_t *c, const col_t *col, int mode, const char *t, const char *v, int indexed)
{
    char number[16];
    sprintf(number, "%d", mode);
    put(c, "jsonb_exists(CAST(cql_terms(");
    if (indexed) put_ident(c, col->name);
    else put_rel_col(c, col);
    put(c, ", ");
    put(c, number);
    put(c, ") AS JSONB), cql_term(");
    put(c, t);
    put(c, ", ");
    put(c, number);
    if (v) {
        put(c, ", ");
        put(c, v);
    }
    put(c, "))");
}

/* After an index's test of col's elements: " AND (ttl IS NULL OR " for
 * the live elements' test, which only a row with TTLs needs; nothing for
 * a column whose elements have no times (the index's answer is exact). */
static void exact_after_index(cql_t *c, const col_t *col)
{
    if (!tracked(c, col)) return;
    put(c, " AND (");
    put(c, ttl_of(c, col));
    put(c, " IS NULL OR ");
}

static void relation(cql_t *c, rel_t *r)
{
    db_sql_text_t saved;
    memset(r, 0, sizeof(*r));
    capture_begin(c, &saved);
    if (punct(c, "(")) {
        /* A tuple of clustering columns. */
        col_t *tuple[DB_MAX_COLUMNS];
        size_t n, i;
        r->kind = R_TUPLE;
        c->at++;
        n = 0;
        put(c, "(");
        while (c->status == DB_OK) {
            tuple[n] = column_ref(c);
            if (!tuple[n]) break;
            if (n) put(c, ", ");
            put_ident(c, tuple[n]->name);
            n++;
            if (!take_punct(c, ",")) break;
        }
        expect_punct(c, ")");
        put(c, ")");
        if (c->status == DB_OK) {
            int k0;
            k0 = key_position(c, tuple[0]);
            if (k0 < (int)c->layout.partition) invalid(c, "a multi-column relation names clustering columns");
            for (i = 0; c->status == DB_OK && i < n; i++)
                if (key_position(c, tuple[i]) != k0 + (int)i)
                    invalid(c, "a multi-column relation names clustering columns in their order");
            r->first = (size_t)k0;
            r->last = (size_t)k0 + n - 1;
        }
        if (c->status == DB_OK && take(c, "in")) {
            unsupported(c, "IN on a tuple of columns is not supported");
        } else if (c->status == DB_OK && comparison(c, r->op)) {
            put(c, " ");
            put(c, r->op);
            put(c, " (");
            if (cur(c)->kind == K_MARK) unsupported(c, "a bind marker for a whole tuple is not supported");
            expect_punct(c, "(");
            for (i = 0; c->status == DB_OK && i < n; i++) {
                if (i) { expect_punct(c, ","); put(c, ", "); }
                term(c, tuple[i]);
            }
            expect_punct(c, ")");
            put(c, ")");
        } else if (c->status == DB_OK) fail(c, "expected a comparison");
        r->sql = capture_end(c, &saved);
        return;
    }
    if (word(c, "token") && is_punct_at(c, c->at + 1, "(")) {
        size_t i;
        r->kind = R_TOKEN;
        c->at++;
        expect_punct(c, "(");
        for (i = 0; c->status == DB_OK && i < c->layout.partition; i++) {
            col_t *col;
            if (i) expect_punct(c, ",");
            col = column_ref(c);
            if (col && col != key_col(c, i)) invalid(c, "token() takes the partition key's columns, in order");
        }
        expect_punct(c, ")");
        put_token(c, NULL);
        if (c->status == DB_OK && !comparison(c, r->op)) fail(c, "expected a comparison");
        if (!strcmp(r->op, "!=")) invalid(c, "unsupported \"!=\" relation");
        put(c, " ");
        put(c, r->op);
        put(c, " ");
        if (word(c, "token") && is_punct_at(c, c->at + 1, "(")) {
            c->at++;
            token_call(c, partition_types(c));
        } else {
            col_t big;
            memset(&big, 0, sizeof(big));
            describe_type(&big, "bigint");
            big.name = "partition key token";
            term(c, &big);
        }
        r->sql = capture_end(c, &saved);
        return;
    }
    r->col = column_ref(c);
    if (!r->col) {
        r->sql = capture_end(c, &saved);
        return;
    }
    if (take(c, "in")) {
        if (cur(c)->kind == K_MARK) {
            r->kind = R_IN_MARK;
            c->at++;
            put_ident(c, r->col->name);
            put(c, " = ANY (CAST(");
            {
                char list[110], name[80];
                sprintf(list, "list<%.90s>", r->col->type);
                sprintf(name, "in(%.63s)", r->col->name);
                put_marker(c, list, name);
            }
            put(c, " AS ");
            put(c, r->col->kind ? "TEXT" : r->col->sql);
            put(c, " ARRAY))");
        } else {
            size_t room;
            r->kind = R_IN;
            expect_punct(c, "(");
            room = 8;
            r->terms = (char **)db_alloc(c->db, room * sizeof(char *));
            if (!r->terms) { c->status = db_alloc_error(c->db); return; }
            while (c->status == DB_OK && !punct(c, ")")) {
                char *t;
                if (r->nterms == room) {
                    char **grown;
                    grown = (char **)db_alloc(c->db, room * 2 * sizeof(char *));
                    if (!grown) { c->status = db_alloc_error(c->db); break; }
                    memcpy(grown, r->terms, room * sizeof(char *));
                    db_free(c->db, r->terms);
                    r->terms = grown;
                    room *= 2;
                }
                t = term_text(c, r->col);
                if (!t) break;
                r->terms[r->nterms++] = t;
                if (!take_punct(c, ",")) break;
            }
            expect_punct(c, ")");
            if (c->status == DB_OK) {
                if (!r->nterms) put(c, "FALSE");
                else {
                    put_ident(c, r->col->name);
                    put(c, " IN (");
                    put_rel_list(c, r->terms, r->nterms);
                    put(c, ")");
                }
            }
        }
    } else if (punct(c, "[")) {
        /* m[k] = v: a map's entry. */
        col_t key, value;
        char *k, *v;
        int mode;
        c->at++;
        if (r->col->kind != 'm') {
            invalid(c, "only a map's entries can be restricted by key");
            r->sql = capture_end(c, &saved);
            return;
        }
        element_col(c, r->col, 'k', &key);
        k = term_text(c, &key);
        expect_punct(c, "]");
        expect_punct(c, "=");
        element_col(c, r->col, 'v', &value);
        v = c->status == DB_OK ? term_text(c, &value) : NULL;
        r->kind = R_ENTRY;
        mode = elements_index(c, r->col, 3);
        if (k && v) {
            if (mode) {
                put_term_test(c, r->col, mode, k, v, 1);
                r->indexed = 1;
                exact_after_index(c, r->col);
            }
            if (!mode || tracked(c, r->col)) put_term_test(c, r->col, 3 + (r->col->full ? 4 : 0), k, v, 0);
            if (mode && tracked(c, r->col)) put(c, ")");
        }
    } else if (take(c, "contains")) {
        int key, mode;
        col_t element;
        char *t;
        key = take(c, "key");
        if (!r->col->kind || r->col->kind == 't' || r->col->kind == 'u' || (key && r->col->kind != 'm')) {
            invalid(c, key ? "CONTAINS KEY applies to maps" : "CONTAINS applies to collections");
        }
        r->kind = key ? R_CONTAINS_KEY : R_CONTAINS;
        if (c->status == DB_OK) {
            element_col(c, r->col, key ? 'k' : r->col->kind == 'm' ? 'v' : 'e', &element);
            t = term_text(c, &element);
            mode = elements_index(c, r->col, key ? 2 : 1);
            if (t && mode) {
                /* The index's rows, exact, but for elements a TTL may
                 * have taken away. */
                put_term_test(c, r->col, mode, t, NULL, 1);
                r->indexed = 1;
                exact_after_index(c, r->col);
                if (!tracked(c, r->col)) t = NULL;
            }
            if (t && !key && r->col->kind == 'm') put_term_test(c, r->col, 1 + (r->col->full ? 4 : 0), t, NULL, 0);
            else if (t && key) {
                put(c, "cql_map_remove(");
                put_rel_col(c, r->col);
                put(c, ", MULTISET[");
                put(c, t);
                put(c, "], ");
                put(c, r->col->numeric_keys ? "TRUE" : "FALSE");
                put(c, ") IS DISTINCT FROM ");
                put_rel_col(c, r->col);
            } else if (t) {
                put(c, t);
                put(c, " = ANY (");
                if (r->col->kind == 's') {
                    /* A set's elements as an array. */
                    put(c, "ARRAY(SELECT \"cql element\" FROM UNNEST(");
                    put_rel_col(c, r->col);
                    put(c, ") AS \"cql elements\"(\"cql element\"))");
                } else put_rel_col(c, r->col);
                put(c, ")");
            }
            if (t && mode) put(c, ")");
        }
    } else if (take(c, "like")) {
        char *t;
        r->kind = R_LIKE;
        t = term_text(c, r->col);
        if (t) {
            put_ident(c, r->col->name);
            put(c, " LIKE ");
            put(c, t);
        }
    } else if (comparison(c, r->op)) {
        char *t;
        if (r->col->kind && strcmp(r->op, "=")) invalid(c, "collections compare only for equality");
        if (c->status == DB_OK && !strcmp(r->col->type, "duration") && strcmp(r->op, "=") && strcmp(r->op, "!="))
            invalid(c, "Slice restrictions are not supported on duration columns");
        r->kind = !strcmp(r->op, "=") ? R_EQ : !strcmp(r->op, "!=") ? R_NEQ : R_SLICE;
        if (r->col->timeuuid && r->kind == R_SLICE) {
            t = term_text(c, r->col);
            if (t) {
                put(c, "cql_uuid_order(");
                put_ident(c, r->col->name);
                put(c, ") ");
                put(c, r->op);
                put(c, " cql_uuid_order(");
                put(c, t);
                put(c, ")");
            }
        } else {
            t = term_text(c, r->col);
            r->terms = NULL;
            if (t) {
                put_rel_col(c, r->col);
                put(c, " ");
                put(c, !strcmp(r->op, "!=") ? "<>" : r->op);
                put(c, " ");
                put(c, t);
                r->terms = (char **)db_alloc(c->db, sizeof(char *));
                if (!r->terms) c->status = db_alloc_error(c->db);
                else {
                    r->terms[0] = t;
                    r->nterms = 1;
                }
            }
        }
    } else fail(c, "expected a relation");
    r->sql = capture_end(c, &saved);
}

static void where_free(cql_t *c, where_t *w)
{
    size_t i;
    for (i = 0; i < w->count; i++) db_free(c->db, w->rels[i].terms);
    w->count = 0;
}

static void where_clause(cql_t *c, where_t *w)
{
    w->count = 0;
    if (!take(c, "where")) return;
    do {
        if (w->count == 64) { unsupported(c, "too many relations"); return; }
        relation(c, &w->rels[w->count]);
        w->count++;
    } while (c->status == DB_OK && take(c, "and"));
}

static void put_where(cql_t *c, const where_t *w, const char *extra)
{
    size_t i, n;
    n = 0;
    for (i = 0; i < w->count; i++) {
        const rel_t *r;
        r = &w->rels[i];
        put(c, n++ ? " AND " : " WHERE ");
        if (c->keeps && r->col && key_position(c, r->col) < 0) {
            /* A regular column's relation holds of a live cell only. */
            put(c, "(");
            put(c, r->sql);
            put(c, " AND ");
            put_live(c, r->col);
            put(c, ")");
        } else put(c, r->sql);
    }
    if (extra && *extra) {
        put(c, n++ ? " AND " : " WHERE ");
        put(c, extra);
    }
    if (c->ann) {
        put(c, n++ ? " AND " : " WHERE ");
        put_ident(c, c->ann->name);
        put(c, " IS NOT NULL");
        if (c->keeps) {
            put(c, " AND ");
            put_live(c, c->ann);
        }
    }
}

/* The restriction on key column i: its relation, or NULL. */
static rel_t *key_rel(cql_t *c, where_t *w, size_t i)
{
    size_t k;
    for (k = 0; k < w->count; k++)
        if (w->rels[k].col && w->rels[k].col->index == c->layout.columns[i]) return &w->rels[k];
    return NULL;
}

/* UPDATE's and column DELETE's WHERE: every key column by = or IN, nothing else. */
static int full_key(cql_t *c, where_t *w, int allow_slice)
{
    size_t i;
    char missing[256];
    size_t k;
    for (k = 0; k < w->count; k++) {
        rel_t *r;
        r = &w->rels[k];
        if (r->kind == R_TOKEN) { invalid(c, "the token function cannot be used in this statement's WHERE"); return 0; }
        if (r->kind == R_TUPLE) {
            if (!allow_slice || !strcmp(r->op, "!=")) {
                invalid(c, "multi-column relations are not supported in this statement's WHERE");
                return 0;
            }
            continue;
        }
        if (r->col && key_position(c, r->col) < 0) {
            char message[160];
            sprintf(message, "non PRIMARY KEY columns found in where clause: %.60s", r->col->name);
            invalid(c, message);
            return 0;
        }
        if (r->kind != R_EQ && r->kind != R_IN && r->kind != R_IN_MARK &&
            !(allow_slice && r->kind == R_SLICE && !is_partition(c, r->col))) {
            invalid(c, allow_slice ? "invalid restriction on a PRIMARY KEY column" :
                    "slice restrictions are not supported on the clustering columns in UPDATE statements");
            return 0;
        }
    }
    missing[0] = '\0';
    for (i = 0; i < c->layout.partition; i++) {
        rel_t *r;
        r = key_rel(c, w, i);
        if (!r) {
            if (missing[0]) strcat(missing, ", ");
            if (strlen(missing) + strlen(key_col(c, i)->name) < 200) strcat(missing, key_col(c, i)->name);
        }
    }
    if (missing[0]) {
        char message[300];
        sprintf(message, "some partition key parts are missing: %s", missing);
        invalid(c, message);
        return 0;
    }
    if (allow_slice) {
        int gap;
        gap = 0;
        for (i = c->layout.partition; i < c->layout.count; i++) {
            rel_t *r;
            size_t k;
            r = key_rel(c, w, i);
            for (k = 0; !r && k < w->count; k++)
                if (w->rels[k].kind == R_TUPLE && w->rels[k].first == i) {
                    gap = 1;
                    break;
                }
            if (!r) { gap = 1; continue; }
            if (gap) {
                char message[160];
                sprintf(message, "PRIMARY KEY column \"%.50s\" cannot be restricted as preceding column is not",
                        key_col(c, i)->name);
                invalid(c, message);
                return 0;
            }
            if (r->kind == R_SLICE) gap = 1;
        }
        return 1;
    }
    for (i = c->layout.partition; i < c->layout.count; i++) {
        if (!key_rel(c, w, i)) {
            if (missing[0]) strcat(missing, ", ");
            if (strlen(missing) + strlen(key_col(c, i)->name) < 200) strcat(missing, key_col(c, i)->name);
        }
    }
    if (missing[0]) {
        char message[300];
        sprintf(message, "some clustering keys are missing: %s", missing);
        invalid(c, message);
        return 0;
    }
    return 1;
}

/* ---- INSERT ------------------------------------------------------------------ */

/* A USING value: a whole number, maybe negative, or a marker, as SQL of
 * the type; kept. */
static char *using_value(cql_t *c, const char *type, const char *name, const char *sql, int *zero)
{
    char text[160];
    *zero = 0;
    if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
        char named[64], *tag;
        if (cur(c)->kind == K_NAMED) marker_name(c, cur(c), named);
        tag = marker_tag(c, type, cur(c)->kind == K_NAMED ? named : name);
        c->at++;
        if (!tag) return NULL;
        sprintf(text, "CAST(%.100s AS %s)", tag, sql);
        return keep(c, text, strlen(text));
    }
    if (cur(c)->kind == K_NUMBER || (punct(c, "-") && c->tok[c->at + 1].kind == K_NUMBER)) {
        size_t n;
        int negative;
        negative = take_punct(c, "-");
        n = cur(c)->len;
        if (n > 20 || memchr(c->src + cur(c)->at, '.', n) || memchr(c->src + cur(c)->at, 'e', n) ||
            memchr(c->src + cur(c)->at, 'E', n)) {
            invalid(c, "USING takes a whole number");
            return NULL;
        }
        sprintf(text, "CAST(%s%.*s AS %s)", negative ? "-" : "", (int)n, c->src + cur(c)->at, sql);
        *zero = !negative && n == 1 && c->src[cur(c)->at] == '0';
        c->at++;
        return keep(c, text, strlen(text));
    }
    fail(c, "expected a number or a bind marker");
    return NULL;
}

/* USING TTL n AND TIMESTAMP t, in either order (write_times.c). */
static void using_clause(cql_t *c)
{
    if (!take(c, "using")) return;
    do {
        if (take(c, "ttl")) {
            if (c->using_ttl) { invalid(c, "a TTL is given twice"); return; }
            c->using_ttl = using_value(c, "int", "[ttl]", "INTEGER", &c->ttl_zero);
            if (!c->using_ts) c->ttl_first = 1;
        } else if (take(c, "timestamp")) {
            int zero;
            if (c->using_ts) { invalid(c, "a timestamp is given twice"); return; }
            if (c->batch_ts) {
                invalid(c, "Timestamp must be set either on BATCH or individual statements");
                return;
            }
            c->using_ts = using_value(c, "bigint", "[timestamp]", "BIGINT", &zero);
        } else {
            fail(c, "expected TTL or TIMESTAMP");
            return;
        }
    } while (c->status == DB_OK && take(c, "and"));
}

/* ON CONFLICT's DO of a write to a table that keeps write times: a row
 * there takes each cell this write is later for; IF NOT EXISTS, a row
 * whose TTL has run out is written over whole. */
static void put_conflict_times(cql_t *c, col_t *const *cols, size_t n, int if_not)
{
    char *row;
    size_t i, k;
    row = row_qualifier(c);
    if (!row) return;
    put(c, "UPDATE SET ");
    for (i = 0; i < c->ncols; i++) {
        col_t *col;
        col = &c->cols[i];
        if (col->hidden || key_position(c, col) >= 0) continue;
        for (k = 0; !if_not && k < n && cols[k] != col; k++) {}
        if (!if_not && k == n) continue;
        put_ident(c, col->name);
        put(c, " = ");
        if (!if_not) put_newer(c, col, row, "EXCLUDED.\".cql\"");
        put(c, "EXCLUDED.");
        put_ident(c, col->name);
        if (!if_not) put_newer_end(c, col, row);
        put(c, ", ");
    }
    if (if_not) {
        put(c, "\".cql\" = EXCLUDED.\".cql\", \".ttl\" = EXCLUDED.\".ttl\" WHERE NOT ");
        put_alive(c, row);
    } else put_merges(c, row, "EXCLUDED.\".cql\"", "EXCLUDED.\".ttl\"");
}

/* The write's time and TTL as values of a row, in USING's order (for a
 * JSON object's row: its markers bind after the object's), and their
 * names there. */
static void put_using_values(cql_t *c)
{
    put(c, ", ");
    if (c->ttl_first) put_ttl(c);
    else put_time(c);
    put(c, ", ");
    if (c->ttl_first) put_time(c);
    else put_ttl(c);
}

static void put_using_names(cql_t *c)
{
    put(c, c->ttl_first ? ", l, t" : ", t, l");
}

/* cql_stamp and cql_expire of ids at the time and TTL of a row's t and
 * l, in put_meta_names' order. */
static void put_meta_of(cql_t *c, const char *ids, const char *row)
{
    int k, ttl;
    for (k = 0; k < 2; k++) {
        ttl = k ? !c->ttl_first : c->ttl_first;
        put(c, ttl ? ", cql_expire(" : ", cql_stamp(");
        put(c, ids);
        put(c, ", ");
        put(c, row);
        put(c, ttl ? ".l)" : ".t)");
    }
}

/* The ids a JSON object writes, read as the statement runs: the row
 * marker's, and each regular column's that the object names. */
static char *json_ids(cql_t *c, const char *json)
{
    db_sql_text_t saved, names, ids;
    size_t i;
    memset(&names, 0, sizeof(names));
    names.db = c->db;
    ids = names;
    for (i = 0; i < c->ncols; i++) {
        char id[32];
        if (c->cols[i].hidden || key_position(c, &c->cols[i]) >= 0) continue;
        if (names.size) db_sql_put(&names, "\n");
        db_sql_put(&names, c->cols[i].name);
        sprintf(id, "%s%lu", ids.size ? "," : "", c->cols[i].id);
        db_sql_put(&ids, id);
    }
    capture_begin(c, &saved);
    put(c, "cql_json_ids(");
    put(c, json);
    put(c, ", ");
    db_sql_text_literal(&c->out, names.data ? names.data : "", names.size);
    put(c, ", ");
    db_sql_text_literal(&c->out, ids.data ? ids.data : "", ids.size);
    put(c, ")");
    if (names.failed || ids.failed) c->out.failed = 1;
    db_free(c->db, names.data);
    db_free(c->db, ids.data);
    return capture_end(c, &saved);
}

/* A cql_json_field call: column col's value from the JSON in source. */
static void put_json_field(cql_t *c, const col_t *col, const char *source)
{
    int position;
    char flag[4];
    position = key_position(c, col);
    put(c, "cql_json_field(CAST(NULL AS ");
    put(c, col->sql);
    put(c, "), ");
    put(c, source);
    put(c, ", ");
    db_sql_text_literal(&c->out, col->name, strlen(col->name));
    put(c, ", ");
    db_sql_text_literal(&c->out, col_full(col), strlen(col_full(col)));
    sprintf(flag, ", %d", position < 0 ? 0 : position < (int)c->layout.partition ? 1 : 2);
    put(c, flag);
    put(c, ")");
}

/* INSERT INTO t JSON 'object' or JSON ?, [DEFAULT NULL | DEFAULT UNSET],
 * [IF NOT EXISTS], [USING ...]: the object's members name columns; the
 * columns it leaves out become null (DEFAULT NULL) or keep their values
 * (DEFAULT UNSET). A literal object is read here: its members choose the
 * columns. A marker's is read as the statement runs: every column is
 * written, by INSERT ... SELECT from the one-row table of the marker; for
 * DEFAULT UNSET, by MERGE, keeping a column the object does not name. */
static void insert_json(cql_t *c)
{
    col_t text, *cols[DB_MAX_COLUMNS];
    char *source, *names;
    size_t n, i, k, size;
    int literal, unset, if_not, present[DB_MAX_COLUMNS];
    db_sql_text_t list;
    memset(&text, 0, sizeof(text));
    describe_type(&text, "text");
    text.name = "[json]";
    literal = cur(c)->kind == K_STRING || cur(c)->kind == K_DOLLAR;
    if (!literal && cur(c)->kind != K_MARK && cur(c)->kind != K_NAMED) {
        fail(c, "INSERT JSON takes a string or a bind marker");
        return;
    }
    memset(present, 0, sizeof(present));
    if (literal) {
        /* The members, read now: each must name a column. */
        const char *column_names[DB_MAX_COLUMNS];
        char *doc, unknown[160];
        int got;
        doc = string_text(c, cur(c), &size);
        if (!doc) return;
        for (i = 0; i < c->ncols; i++) column_names[i] = c->cols[i].hidden ? "" : c->cols[i].name;
        got = db_cql_json_members(c->db, doc, size, column_names, c->ncols, present, unknown, sizeof(unknown));
        if (got == -2) { c->status = db_alloc_error(c->db); return; }
        if (got < 0) { invalid(c, "could not decode the JSON string: expected a JSON object"); return; }
        if (got > 0) {
            char message[220];
            sprintf(message, "JSON values map contains unrecognized column: %.150s", unknown);
            invalid(c, message);
            return;
        }
    }
    source = term_text(c, &text);
    if (c->status != DB_OK || !source) return;
    unset = 0;
    if (take(c, "default")) {
        if (take(c, "unset")) unset = 1;
        else expect(c, "null");
    }
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    using_clause(c);
    if (c->status != DB_OK) return;
    if (!at_end(c)) { fail(c, "unexpected text after INSERT"); return; }
    for (i = 0; i < c->ncols; i++)
        if (c->cols[i].counter) {
            invalid(c, "INSERT statements are not allowed on counter tables, use UPDATE instead");
            return;
        }
    if (!using_allowed(c, if_not)) return;
    /* The columns written. */
    n = 0;
    for (i = 0; i < c->ncols; i++)
        if (!c->cols[i].hidden && (!literal || !unset || present[i] || key_position(c, &c->cols[i]) >= 0))
            cols[n++] = &c->cols[i];
    if (literal)
        for (i = 0; i < c->layout.count; i++) {
            for (k = 0; k < c->ncols && c->cols[k].index != c->layout.columns[i]; k++) {}
            if (k < c->ncols && !present[k]) {
                char message[160];
                sprintf(message, i < c->layout.partition ? "Invalid null value for partition key part %.60s" :
                        "Invalid null value for clustering key part %.60s", c->cols[k].name);
                invalid(c, message);
                return;
            }
        }
    /* The column names, a line each, for the check of the members. */
    memset(&list, 0, sizeof(list));
    list.db = c->db;
    for (i = 0; i < c->ncols; i++) {
        if (c->cols[i].hidden) continue;
        if (list.size) db_sql_put(&list, "\n");
        db_sql_put(&list, c->cols[i].name);
    }
    if (list.failed) { db_free(c->db, list.data); c->status = db_alloc_error(c->db); return; }
    names = keep(c, list.data ? list.data : "", list.size);
    db_free(c->db, list.data);
    if (!names) return;
    if (!literal && unset && !if_not) {
        size_t regular;
        char *ids;
        ids = NULL;
        if (c->keeps && !(ids = json_ids(c, "\"cql json\".j"))) return;
        put(c, "MERGE INTO ");
        put_table(c);
        put(c, " AS \"cql target\" USING (VALUES (");
        put(c, source);
        if (c->keeps) put_using_values(c);
        put(c, ")) AS \"cql json\" (j");
        if (c->keeps) put_using_names(c);
        put(c, ") ON cql_json_columns(\"cql json\".j, ");
        db_sql_text_literal(&c->out, names, strlen(names));
        put(c, ")");
        for (i = 0; i < c->layout.count; i++) {
            put(c, " AND \"cql target\".");
            put_ident(c, key_col(c, i)->name);
            put(c, " = ");
            put_json_field(c, key_col(c, i), "\"cql json\".j");
        }
        regular = 0;
        for (i = 0; i < c->ncols; i++) {
            if (c->cols[i].hidden || key_position(c, &c->cols[i]) >= 0) continue;
            put(c, regular++ ? ", " : " WHEN MATCHED THEN UPDATE SET ");
            put_ident(c, c->cols[i].name);
            put(c, " = CASE WHEN cql_json_has(\"cql json\".j, ");
            db_sql_text_literal(&c->out, c->cols[i].name, strlen(c->cols[i].name));
            if (c->keeps) {
                char id[160];
                sprintf(id, ") AND cql_newer(\"cql target\".\".cql\", cql_stamp('%lu', \"cql json\".t), %lu",
                        c->cols[i].id, c->cols[i].id);
                put(c, id);
            }
            put(c, ") THEN ");
            put_json_field(c, &c->cols[i], "\"cql json\".j");
            put(c, " ELSE \"cql target\".");
            put_ident(c, c->cols[i].name);
            put(c, " END");
        }
        if (c->keeps) {
            db_sql_text_t saved;
            char *times, *ttl;
            capture_begin(c, &saved);
            put(c, "cql_stamp(");
            put(c, ids);
            put(c, ", \"cql json\".t)");
            times = capture_end(c, &saved);
            capture_begin(c, &saved);
            put(c, "cql_expire(");
            put(c, ids);
            put(c, ", \"cql json\".l)");
            ttl = capture_end(c, &saved);
            if (!times || !ttl) return;
            put(c, regular ? ", " : " WHEN MATCHED THEN UPDATE SET ");
            put_merges(c, "\"cql target\".", times, ttl);
        }
        put(c, " WHEN NOT MATCHED THEN INSERT (");
        for (i = 0; i < n; i++) {
            if (i) put(c, ", ");
            put_ident(c, cols[i]->name);
        }
        if (c->keeps) put_meta_names(c, ", ");
        put(c, ") VALUES (");
        for (i = 0; i < n; i++) {
            if (i) put(c, ", ");
            put_json_field(c, cols[i], "\"cql json\".j");
        }
        if (c->keeps) put_meta_of(c, ids, "\"cql json\"");
        put(c, ")");
        return;
    }
    if (if_not) {
        if (c->in_batch) { unsupported(c, "conditional statements in a BATCH are not supported"); return; }
        put(c, "SELECT COUNT(*) > 0 AS \"[applied]\" FROM NEW TABLE (");
        db_sql_put(&c->columns, "boolean");
    }
    put(c, "INSERT INTO ");
    put_table(c);
    put(c, " (");
    for (i = 0; i < n; i++) {
        if (i) put(c, ", ");
        put_ident(c, cols[i]->name);
    }
    if (c->keeps) put_meta_names(c, ", ");
    put(c, ") SELECT ");
    for (i = 0; i < n; i++) {
        if (i) put(c, ", ");
        put_json_field(c, cols[i], "\"cql json\".j");
    }
    if (c->keeps) {
        char *ids;
        ids = literal || !unset ? ids_text(c, cols, n, 1) : json_ids(c, "\"cql json\".j");
        if (!ids) return;
        put_meta_of(c, ids, "\"cql json\"");
    }
    put(c, " FROM (VALUES (");
    put(c, source);
    if (c->keeps) put_using_values(c);
    put(c, ")) AS \"cql json\" (j");
    if (c->keeps) put_using_names(c);
    put(c, ")");
    if (!literal) {
        put(c, " WHERE cql_json_columns(\"cql json\".j, ");
        db_sql_text_literal(&c->out, names, strlen(names));
        put(c, ")");
    }
    put(c, " ON CONFLICT (");
    for (i = 0; i < c->layout.count; i++) {
        if (i) put(c, ", ");
        put_ident(c, key_col(c, i)->name);
    }
    put(c, ") DO ");
    k = 0;
    for (i = 0; i < n; i++) if (key_position(c, cols[i]) < 0) k++;
    if (c->keeps) put_conflict_times(c, cols, n, if_not);
    else if (if_not || !k) put(c, "NOTHING");
    else {
        put(c, "UPDATE SET ");
        for (i = 0, k = 0; i < n; i++) {
            if (key_position(c, cols[i]) >= 0) continue;
            if (k++) put(c, ", ");
            put_ident(c, cols[i]->name);
            put(c, " = EXCLUDED.");
            put_ident(c, cols[i]->name);
        }
    }
    if (if_not) put(c, ")");
}

static void put_insert(cql_t *c, col_t *const *cols, char *const *values, size_t n, int if_not, int marker);
static void insert_static(cql_t *c, col_t *const *cols, char *const *values, size_t n, int if_not);

static void insert_statement(cql_t *c)
{
    col_t *cols[DB_MAX_COLUMNS];
    char *values[DB_MAX_COLUMNS];
    size_t n, i, k;
    int if_not, counter;
    expect(c, "into");
    if (!table_ref(c, 1)) return;
    if (refuse_view(c, "Cannot directly modify a materialized view")) return;
    if (take(c, "json")) {
        if (c->statics) {
            unsupported(c, "INSERT JSON into a table with static columns is not supported");
            return;
        }
        insert_json(c);
        return;
    }
    expect_punct(c, "(");
    n = 0;
    while (c->status == DB_OK) {
        if (n == DB_MAX_COLUMNS) { invalid(c, "too many columns"); return; }
        cols[n] = column_ref(c);
        if (!cols[n]) return;
        for (k = 0; k < n; k++)
            if (cols[k] == cols[n]) { invalid(c, "multiple definitions found for a column"); return; }
        n++;
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, ")");
    expect(c, "values");
    expect_punct(c, "(");
    for (i = 0; c->status == DB_OK && i < n; i++) {
        if (i) expect_punct(c, ",");
        values[i] = term_text(c, cols[i]);
    }
    if (c->status == DB_OK && !punct(c, ")")) invalid(c, "unmatched column names and values");
    expect_punct(c, ")");
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    using_clause(c);
    if (c->status != DB_OK) return;
    if (!at_end(c)) { fail(c, "unexpected text after INSERT"); return; }
    counter = 0;
    for (i = 0; i < c->ncols; i++) if (c->cols[i].counter) counter = 1;
    if (counter) { invalid(c, "INSERT statements are not allowed on counter tables, use UPDATE instead"); return; }
    if (!using_allowed(c, if_not)) return;
    if (c->statics) {
        insert_static(c, cols, values, n, if_not);
        return;
    }
    for (i = 0; i < c->layout.count; i++) {
        for (k = 0; k < n && cols[k]->index != c->layout.columns[i]; k++) {}
        if (k == n) {
            char message[160];
            sprintf(message, i < c->layout.partition ? "some partition key parts are missing: %.60s" :
                    "some clustering keys are missing: %.60s", key_col(c, i)->name);
            invalid(c, message);
            return;
        }
    }
    if (if_not) {
        if (c->in_batch) { unsupported(c, "conditional statements in a BATCH are not supported"); return; }
        put(c, "SELECT COUNT(*) > 0 AS \"[applied]\" FROM NEW TABLE (");
        db_sql_put(&c->columns, "boolean");
    }
    put_insert(c, cols, values, n, if_not, 1);
    if (if_not) put(c, ")");
}

/* INSERT ... ON CONFLICT of the values, the row marker's time written
 * when marker. */
static void put_insert(cql_t *c, col_t *const *cols, char *const *values, size_t n, int if_not, int marker)
{
    size_t i, k;
    int keys;
    put(c, "INSERT INTO ");
    put_table(c);
    put(c, " (");
    for (i = 0; i < n; i++) {
        if (i) put(c, ", ");
        put_ident(c, cols[i]->name);
    }
    if (c->keeps) put_meta_names(c, ", ");
    put(c, ") VALUES (");
    for (i = 0; i < n; i++) {
        if (i) put(c, ", ");
        put(c, values[i]);
    }
    if (c->keeps) {
        /* Write times: the row marker and the cells written. */
        char *ids;
        ids = ids_text(c, cols, n, marker);
        if (!ids) return;
        put(c, ", ");
        put_meta(c, ids, 0);
    }
    put(c, ") ON CONFLICT (");
    for (i = 0; i < c->layout.count; i++) {
        if (i) put(c, ", ");
        put_ident(c, key_col(c, i)->name);
    }
    put(c, ") DO ");
    keys = 0;
    for (i = 0; i < n; i++) if (key_position(c, cols[i]) < 0) keys++;
    if (c->keeps) put_conflict_times(c, cols, n, if_not);
    else if (if_not || !keys) put(c, "NOTHING");
    else {
        put(c, "UPDATE SET ");
        for (i = 0, k = 0; i < n; i++) {
            if (key_position(c, cols[i]) >= 0) continue;
            if (k++) put(c, ", ");
            put_ident(c, cols[i]->name);
            put(c, " = EXCLUDED.");
            put_ident(c, cols[i]->name);
        }
    }
}

/* A statement written as several (to a table with static columns): its
 * terms holding markers named first, in the statement's order, by the
 * default of a variable nothing reads, so the markers, each one parameter
 * (take_markers), come in that order. USING's before the terms when
 * using_first (UPDATE's), else after them. */
static void put_prelude(cql_t *c, char *const *texts, size_t n, int using_first)
{
    size_t i, written;
    written = 0;
    for (i = 0; i < n + 2; i++) {
        const char *text;
        size_t at;
        at = using_first ? (i < 2 ? n + i : i - 2) : i;
        if (at < n) text = texts[at];
        else {
            int ttl;
            ttl = at == n ? c->ttl_first : !c->ttl_first;
            text = ttl ? c->using_ttl : c->using_ts;
        }
        if (!text || !strstr(text, "?/*cql:")) continue;
        put(c, written++ ? " AND (" : "DECLARE \"cql markers\" BOOLEAN DEFAULT (");
        put(c, text);
        put(c, ") IS NULL");
    }
    if (written) put(c, "; ");
}

/* INSERT into a table with static columns: the static columns into its
 * static table (with the partition key), the rest as a row, all or none of
 * the clustering columns given. */
static void insert_static(cql_t *c, col_t *const *cols, char *const *values, size_t n, int if_not)
{
    col_t *main_cols[DB_MAX_COLUMNS], *stat_cols[DB_MAX_COLUMNS];
    char *main_values[DB_MAX_COLUMNS], *stat_values[DB_MAX_COLUMNS];
    size_t nm, ns, i, k, clustering, statics, regular;
    if (if_not) {
        unsupported(c, "conditional statements on tables with static columns are not supported");
        return;
    }
    clustering = statics = regular = 0;
    for (i = 0; i < c->layout.count; i++) {
        for (k = 0; k < n && cols[k]->index != c->layout.columns[i]; k++) {}
        if (k == n && i < c->layout.partition) {
            char message[160];
            sprintf(message, "some partition key parts are missing: %.60s", key_col(c, i)->name);
            invalid(c, message);
            return;
        }
        if (k < n && i >= c->layout.partition) clustering++;
    }
    for (i = 0; i < n; i++) {
        if (cols[i]->is_static) statics++;
        else if (key_position(c, cols[i]) < 0) regular++;
    }
    if (clustering < c->layout.count - c->layout.partition && (clustering || regular || !statics)) {
        for (i = c->layout.partition; i < c->layout.count; i++) {
            for (k = 0; k < n && cols[k]->index != c->layout.columns[i]; k++) {}
            if (k == n) {
                char message[160];
                sprintf(message, "some clustering keys are missing: %.60s", key_col(c, i)->name);
                invalid(c, message);
                return;
            }
        }
    }
    nm = ns = 0;
    for (i = 0; i < n; i++) {
        if (cols[i]->is_static || is_partition(c, cols[i])) {
            stat_cols[ns] = static_col(c, cols[i]);
            stat_values[ns++] = values[i];
        }
        if (!cols[i]->is_static) {
            main_cols[nm] = cols[i];
            main_values[nm++] = values[i];
        }
    }
    for (i = 0; i < ns; i++)
        if (!stat_cols[i]) {
            invalid(c, "the table's static columns are not as its static table has them");
            return;
        }
    if (!statics || !clustering) {
        /* One table: one statement. A row's partition gets its row of the
         * static table from the table's trigger (put_static_trigger). */
        side_t saved;
        if (clustering) put_insert(c, main_cols, main_values, nm, 0, 1);
        else {
            enter_static(c, &saved);
            put_insert(c, stat_cols, stat_values, ns, 0, 0);
            leave_static(c, &saved);
        }
        return;
    }
    put(c, "BEGIN ATOMIC ");
    {
        /* The markers in the columns' order: the row's first, then the
         * static columns', unless a static one comes before another. */
        int later;
        later = 0;
        for (i = 0; i < n; i++) {
            if (!cols[i]->is_static && later) break;
            if (cols[i]->is_static && strstr(values[i], "?/*cql:")) later = 1;
        }
        if (i < n) put_prelude(c, values, n, 0);
    }
    put_insert(c, main_cols, main_values, nm, 0, 1);
    put(c, "; ");
    {
        side_t saved;
        enter_static(c, &saved);
        put_insert(c, stat_cols, stat_values, ns, 0, 0);
        leave_static(c, &saved);
    }
    put(c, "; END");
}

/* ---- UPDATE -------------------------------------------------------------- */

enum { A_SET, A_ADD, A_PREPEND, A_REMOVE, A_COUNTER, A_ELEMENT, A_FIELD };

typedef struct assign {
    col_t *col;
    int kind;
    char *value;                   /* The term's SQL: the value, the items, the delta, an element's value. */
    char *index;                   /* A list's index or a map's key. */
    int negative;                  /* A counter's minus. */
} assign_t;

/* The new value of an assignment, from current, the column's current
 * value (SQL), and value, the assignment's term (SQL). */
static void put_assigned(cql_t *c, const assign_t *a, const char *current, const char *value, const char *index)
{
    switch (a->kind) {
    case A_SET:
        put(c, value);
        return;
    case A_COUNTER:
        put(c, "COALESCE(");
        put(c, current);
        put(c, ", 0) ");
        put(c, a->negative ? "- " : "+ ");
        put(c, "(");
        put(c, value);
        put(c, ")");
        return;
    case A_ADD: case A_PREPEND: case A_REMOVE:
        if (a->col->kind == 'm') {
            put(c, a->kind == A_REMOVE ? "cql_map_remove(" : "cql_map_merge(");
            put(c, current);
            put(c, ", ");
            put(c, value);
            put(c, a->col->numeric_keys ? ", TRUE)" : ", FALSE)");
            return;
        }
        put(c, a->kind == A_REMOVE ? "cql_remove(" : "cql_add(");
        put(c, current);
        put(c, ", ");
        put(c, value);
        if (a->kind != A_REMOVE) put(c, a->kind == A_PREPEND ? ", 'p')" : a->col->kind == 's' ? ", 's')" : ", 'a')");
        else put(c, ")");
        return;
    case A_FIELD:
        /* u.f = v: a non-frozen user type's field (a->index its number). */
        put(c, "cql_part_set(");
        put(c, current);
        put(c, ", ");
        db_sql_text_literal(&c->out, col_full(a->col), strlen(col_full(a->col)));
        put(c, ", ");
        put(c, a->index);
        put(c, ", ");
        put(c, value);
        put(c, ")");
        return;
    default:
        /* A_ELEMENT: l[i] = v or m[k] = v. */
        put(c, a->col->kind == 'm' ? "cql_map_put(" : "cql_list_set(");
        put(c, current);
        put(c, ", ");
        put(c, index);
        put(c, ", ");
        put(c, value);
        put(c, a->col->kind != 'm' ? ")" : a->col->full ? (a->col->numeric_keys ? ", 3)" : ", 2)") :
               a->col->numeric_keys ? ", TRUE)" : ", FALSE)");
    }
}

/* elements_apply's code of an assignment that writes a collection by
 * element, else 0. */
static int element_code(const assign_t *a)
{
    switch (a->kind) {
    case A_ADD: return a->col->kind == 'm' ? 'm' : a->col->kind == 's' ? 's' : 'a';
    case A_PREPEND: return 'p';
    case A_REMOVE: return a->col->kind == 'm' ? 'r' : '-';
    case A_ELEMENT: return a->col->kind == 'm' ? 'k' : 'i';
    default: return 0;
    }
}

/* The assignments' element writes of tracked collections (a missing row's
 * list has no element to set); their count. */
static size_t assign_elems(const cql_t *c, const assign_t *sets, size_t n, char **values, char **indexes,
                           int missing, elem_t *out)
{
    size_t i, k;
    for (i = k = 0; i < n; i++) {
        if (!tracked(c, sets[i].col) || !element_code(&sets[i])) continue;
        if (missing && sets[i].kind == A_ELEMENT && sets[i].col->kind == 'l') continue;
        out[k].col = sets[i].col;
        out[k].code = element_code(&sets[i]);
        out[k].index = indexes[i];
        out[k].operand = values[i];
        k++;
    }
    return k;
}

/* The column's new value after every assignment to it in order (several
 * may change one map or list): start is its value before them. values[i]
 * and indexes[i] are assignment i's term and index SQL. at: where the
 * row's cells are, for a tracked collection's element writes. */
static void put_column_value(cql_t *c, const assign_t *sets, size_t n, size_t first, const char *start,
                             char **values, char **indexes, int missing, const cells_at_t *at)
{
    char *current;
    size_t i;
    if (at) {
        elem_t elems[DB_MAX_COLUMNS];
        size_t count, k;
        count = assign_elems(c, sets, n, values, indexes, missing, elems);
        for (k = 0; k < count && elems[k].col != sets[first].col; k++) {}
        if (k < count) {
            put(c, "cql_element_value(");
            put_element_args(c, elems, count, k, at);
            put(c, ")");
            return;
        }
    }
    current = keep(c, start, strlen(start));
    for (i = first; current && i < n; i++) {
        db_sql_text_t saved;
        if (sets[i].col != sets[first].col) continue;
        /* A missing row's list has no element to set: MERGE computes both
         * branches, and the matched one fails as Cassandra does. */
        if (missing && sets[i].kind == A_ELEMENT && sets[i].col->kind == 'l') continue;
        capture_begin(c, &saved);
        put_assigned(c, &sets[i], current, values[i], indexes[i]);
        current = capture_end(c, &saved);
    }
    if (current) put(c, current);
}

/* The SQL of a column's value in a row that is not there yet. */
static char *missing_value(cql_t *c, const col_t *col)
{
    char text[128];
    if (col->counter) return keep(c, "0", 1);
    if (col->kind == 'm' || !col->kind) return keep(c, "NULL", 4);
    sprintf(text, "CAST(NULL AS %.100s)", col->sql);
    return keep(c, text, strlen(text));
}

static int read_assignment(cql_t *c, assign_t *a)
{
    memset(a, 0, sizeof(*a));
    a->col = column_ref(c);
    if (!a->col) return 0;
    if (key_position(c, a->col) >= 0) {
        char message[128];
        sprintf(message, "PRIMARY KEY part %.60s found in SET part", a->col->name);
        c->at--;
        invalid(c, message);
        return 0;
    }
    if (a->col->kind == 'u' && take_punct(c, ".")) {
        /* A field of a non-frozen user type. */
        parts_t parts;
        col_t field;
        char name[64], number[24];
        size_t i;
        if (!strncmp(a->col->type, "frozen<", 7)) {
            char message[160];
            sprintf(message, "Invalid operation for frozen UDT column %.60s", a->col->name);
            invalid(c, message);
            return 0;
        }
        if (!ident(c, name) || !composite_parts(c, a->col, &parts)) {
            if (c->status == DB_OK) invalid(c, "a user type this front end cannot read");
            return 0;
        }
        for (i = 0; i < parts.count && strcmp(parts.name[i], name); i++) {}
        if (i == parts.count) {
            char message[200];
            sprintf(message, "UDT column %.60s does not have a field named %.60s", a->col->name, name);
            invalid(c, message);
            return 0;
        }
        memset(&field, 0, sizeof(field));
        field.index = DB_NONE;
        field.name = parts.name[i];
        if (!describe(c, &field, parts.type[i])) return 0;
        expect_punct(c, "=");
        if (c->status != DB_OK) return 0;
        sprintf(number, "%lu", (unsigned long)i);
        a->index = keep(c, number, strlen(number));
        a->kind = A_FIELD;
        a->value = term_text(c, &field);
        return a->value != NULL && a->index != NULL;
    }
    if (take_punct(c, "[")) {
        col_t index;
        char name[80];
        if (a->col->kind != 'l' && a->col->kind != 'm') {
            invalid(c, "element assignment applies to lists and maps");
            return 0;
        }
        /* The markers' names Cassandra gives them: key(m), idx(l), value(m). */
        if (a->col->kind == 'm') element_col(c, a->col, 'k', &index);
        else {
            memset(&index, 0, sizeof(index));
            describe_type(&index, "int");
        }
        sprintf(name, a->col->kind == 'm' ? "key(%.63s)" : "idx(%.63s)", a->col->name);
        index.name = name;
        a->index = term_text(c, &index);
        expect_punct(c, "]");
        expect_punct(c, "=");
        if (c->status != DB_OK) return 0;
        a->kind = A_ELEMENT;
        {
            col_t element;
            element_col(c, a->col, a->col->kind == 'm' ? 'v' : 'e', &element);
            sprintf(name, "value(%.63s)", a->col->name);
            element.name = name;
            a->value = term_text(c, &element);
        }
        return a->value != NULL;
    }
    if (take_punct(c, "+=") || take_punct(c, "-=")) {
        int minus;
        minus = c->src[c->tok[c->at - 1].at] == '-';
        if (a->col->counter) {
            col_t big;
            a->kind = A_COUNTER;
            a->negative = minus;
            memset(&big, 0, sizeof(big));
            describe_type(&big, "bigint");
            big.name = a->col->name;
            a->value = term_text(c, &big);
        } else if (a->col->kind) {
            a->kind = minus ? A_REMOVE : A_ADD;
            a->value = term_text(c, a->col);
        } else {
            invalid(c, "invalid operation for a non counter, non collection column");
            return 0;
        }
        return a->value != NULL;
    }
    expect_punct(c, "=");
    if (c->status != DB_OK) return 0;
    /* col = col + term, col = col - term, col = term + col, col = term. */
    if ((cur(c)->kind == K_NAME || cur(c)->kind == K_QNAME) && !is_punct_at(c, c->at + 1, "(")) {
        size_t mark;
        char name[64];
        mark = c->at;
        if (ident(c, name) && !strcmp(name, a->col->name) && (punct(c, "+") || punct(c, "-"))) {
            int minus;
            minus = punct(c, "-");
            c->at++;
            if (a->col->counter) {
                col_t big;
                a->kind = A_COUNTER;
                a->negative = minus;
                memset(&big, 0, sizeof(big));
                describe_type(&big, "bigint");
                big.name = a->col->name;
                a->value = term_text(c, &big);
            } else if (a->col->kind) {
                if (a->col->kind == 'm' && minus) {
                    /* m - {'k1', 'k2'}: the keys, a set. */
                    col_t keys;
                    char type[CQL_TYPE + 8];
                    memset(&keys, 0, sizeof(keys));
                    sprintf(type, "set<%.*s>", CQL_TYPE - 8, a->col->key);
                    describe_type(&keys, type);
                    keys.name = a->col->name;
                    a->value = term_text(c, &keys);
                } else a->value = term_text(c, a->col);
                a->kind = minus ? A_REMOVE : A_ADD;
            } else {
                char message[256];
                sprintf(message, "invalid operation (%.40s = %.40s %c ...) for non counter column %.40s", name, name,
                        minus ? '-' : '+', name);
                invalid(c, message);
                return 0;
            }
            return a->value != NULL;
        }
        c->status = DB_OK;
        c->at = mark;
    }
    a->value = term_text(c, a->col->counter ? NULL : a->col);
    if (!a->value) return 0;
    if (take_punct(c, "+")) {
        char name[64];
        if (!ident(c, name) || strcmp(name, a->col->name)) {
            invalid(c, "only expressions of the form X = <value> + X are supported");
            return 0;
        }
        if (a->col->counter) a->kind = A_COUNTER;
        else if (a->col->kind == 'l') a->kind = A_PREPEND;
        else if (a->col->kind) a->kind = A_ADD;
        else {
            invalid(c, "invalid operation for a non counter, non collection column");
            return 0;
        }
        return 1;
    }
    if (a->col->counter) {
        invalid(c, "cannot set the value of counter column (only increments and decrements are allowed)");
        return 0;
    }
    a->kind = A_SET;
    return 1;
}

/* IF EXISTS, or IF col op term AND ...: into conditions (kept SQL). */
static void if_clause(cql_t *c, int *exists, char **conditions)
{
    db_sql_text_t saved;
    *exists = 0;
    *conditions = NULL;
    if (!take(c, "if")) return;
    if (take(c, "exists")) {
        *exists = 1;
        return;
    }
    capture_begin(c, &saved);
    do {
        col_t *col;
        char op[3], *t;
        col = column_ref(c);
        if (!col) break;
        if (key_position(c, col) >= 0) {
            invalid(c, "PRIMARY KEY column found in IF conditions");
            break;
        }
        if (take(c, "in")) {
            size_t n;
            put_col(c, col);
            put(c, " IN (");
            expect_punct(c, "(");
            n = 0;
            while (c->status == DB_OK && !punct(c, ")")) {
                if (n++) put(c, ", ");
                term(c, col);
                if (!take_punct(c, ",")) break;
            }
            expect_punct(c, ")");
            put(c, ")");
        } else if (comparison(c, op)) {
            t = term_text(c, col);
            if (!t) break;
            if (!strcmp(t, "NULL") || !strcmp(t, "null")) {
                put_col(c, col);
                put(c, strcmp(op, "!=") ? " IS NULL" : " IS NOT NULL");
            } else {
                put_col(c, col);
                put(c, " ");
                put(c, !strcmp(op, "!=") ? "IS DISTINCT FROM" : op);
                put(c, " ");
                put(c, t);
            }
        } else fail(c, "expected a condition");
        if (word(c, "and")) put(c, " AND ");
    } while (c->status == DB_OK && take(c, "and"));
    *conditions = capture_end(c, &saved);
}

static void put_update_merge(cql_t *c, const assign_t *sets, size_t n, const where_t *w);
static void update_static(cql_t *c, const assign_t *sets, size_t n, where_t *w, int exists, const char *conditions);

static void update_statement(cql_t *c)
{
    assign_t sets[DB_MAX_COLUMNS];
    char *values[DB_MAX_COLUMNS], *indexes[DB_MAX_COLUMNS];
    size_t n, i, k;
    where_t *w;
    int exists;
    char *conditions;
    cells_at_t at;
    if (!table_ref(c, 1)) return;
    if (refuse_view(c, "Cannot directly modify a materialized view")) return;
    using_clause(c);
    expect(c, "set");
    n = 0;
    while (c->status == DB_OK) {
        if (n == DB_MAX_COLUMNS) { invalid(c, "too many assignments"); return; }
        if (!read_assignment(c, &sets[n])) return;
        for (k = 0; k < n; k++)
            if (sets[k].col == sets[n].col && (sets[k].kind == A_SET || sets[n].kind == A_SET)) {
                invalid(c, "multiple incompatible setting of a column");
                return;
            }
        n++;
        if (!take_punct(c, ",")) break;
    }
    w = (where_t *)db_alloc(c->db, sizeof(where_t));
    if (!w) { c->status = db_alloc_error(c->db); return; }
    w->count = 0;
    if (c->status == DB_OK && !word(c, "where")) fail(c, "expected WHERE");
    where_clause(c, w);
    if_clause(c, &exists, &conditions);
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after UPDATE");
    if (c->status == DB_OK && c->statics) {
        update_static(c, sets, n, w, exists, conditions);
        where_free(c, w);
        db_free(c->db, w);
        return;
    }
    if (c->status == DB_OK) full_key(c, w, 0);
    if (c->status == DB_OK) using_allowed(c, exists || conditions != NULL);
    if (c->status == DB_OK && (exists || conditions)) {
        /* A conditional update: the row there and the conditions met. */
        if (c->in_batch) unsupported(c, "conditional statements in a BATCH are not supported");
        for (k = 0; k < w->count; k++)
            if (w->rels[k].kind != R_EQ) invalid(c, "IN on the primary key is not supported with conditional updates");
        if (c->status == DB_OK) {
            char *extra;
            put(c, "SELECT COUNT(*) > 0 AS \"[applied]\" FROM FINAL TABLE (UPDATE ");
            db_sql_put(&c->columns, "boolean");
            put_table(c);
            put(c, " SET ");
            extra = conditions;
            at.qualifier = "";
            at.stamps = at.expiries = NULL;
            if (c->keeps) {
                /* Written now, the TTL's marker first; on a live row. The
                 * times after the values, which the elements' cells repeat. */
                col_t *assigned[DB_MAX_COLUMNS];
                db_sql_text_t saved;
                char *ids;
                for (i = 0; i < n; i++) assigned[i] = sets[i].col;
                ids = ids_text(c, assigned, n, 0);
                if (ids) {
                    capture_begin(c, &saved);
                    put(c, "cql_stamp(");
                    put(c, ids);
                    put(c, ", cql_write_time())");
                    at.stamps = capture_end(c, &saved);
                    capture_begin(c, &saved);
                    put(c, "cql_expire(");
                    put(c, ids);
                    put(c, ", ");
                    put_ttl(c);
                    put(c, ")");
                    at.expiries = capture_end(c, &saved);
                }
                if (!at.stamps || !at.expiries) {
                    where_free(c, w);
                    db_free(c->db, w);
                    return;
                }
                put(c, "\".ttl\" = cql_merge_ttl(\".ttl\", \".cql\", ");
                put(c, at.expiries);
                put(c, ", ");
                put(c, at.stamps);
                {
                    col_t *added[DB_MAX_COLUMNS];
                    size_t nadded;
                    char *list;
                    for (i = nadded = 0; i < n; i++)
                        if (sets[i].kind != A_SET) added[nadded++] = sets[i].col;
                    list = nadded ? ids_text(c, added, nadded, 0) : NULL;
                    if (list) {
                        put(c, ", ");
                        put(c, list);
                    }
                }
                put(c, "), ");
                capture_begin(c, &saved);
                if (conditions) {
                    put(c, conditions);
                    put(c, " AND ");
                }
                put_alive(c, "");
                extra = capture_end(c, &saved);
            }
            for (i = 0; i < n; i++) {
                values[i] = sets[i].value;
                indexes[i] = sets[i].index;
            }
            for (i = 0; i < n; i++) {
                db_sql_text_t saved;
                char *name;
                for (k = 0; k < i && sets[k].col != sets[i].col; k++) {}
                if (k < i) continue;
                if (i) put(c, ", ");
                put_ident(c, sets[i].col->name);
                put(c, " = ");
                capture_begin(c, &saved);
                put_col(c, sets[i].col);
                name = capture_end(c, &saved);
                if (name) put_column_value(c, sets, n, i, name, values, indexes, 0, c->keeps ? &at : NULL);
            }
            if (c->keeps) {
                elem_t elems[DB_MAX_COLUMNS];
                size_t count;
                db_sql_text_t saved;
                char *inner;
                count = assign_elems(c, sets, n, values, indexes, 0, elems);
                capture_begin(c, &saved);
                put(c, "cql_merge(\".cql\", ");
                put(c, at.stamps);
                put(c, ")");
                inner = capture_end(c, &saved);
                if (inner) {
                    put(c, ", \".cql\" = ");
                    put_element_cells(c, inner, elems, count, &at);
                }
            }
            put_where(c, w, extra);
            put(c, ")");
        }
        where_free(c, w);
        db_free(c->db, w);
        return;
    }
    if (c->status != DB_OK) {
        where_free(c, w);
        db_free(c->db, w);
        return;
    }
    put_update_merge(c, sets, n, w);
    where_free(c, w);
    db_free(c->db, w);
}

/* UPDATE's MERGE: each term computed once, in the source, in the
 * statement's order (an element's index before its value, SET before
 * WHERE); the row's current values when it is there; a missing row made
 * only when some value would make it, as in Cassandra. */
static void put_update_merge(cql_t *c, const assign_t *sets, size_t n, const where_t *w)
{
    char *values[DB_MAX_COLUMNS], *indexes[DB_MAX_COLUMNS];
    size_t i, k;
    int creating;
    cells_at_t target, fresh;
    target.qualifier = "\"cql target\".";
    target.stamps = fresh.stamps = "\"cql source\".\"w\"";
    target.expiries = fresh.expiries = "\"cql source\".\"x\"";
    fresh.qualifier = NULL;
    put(c, "MERGE INTO ");
    put_table(c);
    put(c, " AS \"cql target\" USING (SELECT ");
    if (c->keeps) {
        /* The write's times and expiries, as "w" and "x". */
        col_t *assigned[DB_MAX_COLUMNS];
        char *ids;
        for (i = 0; i < n; i++) assigned[i] = sets[i].col;
        ids = ids_text(c, assigned, n, 0);
        if (!ids) return;
        put_meta(c, ids, 1);
        put(c, ", ");
    }
    for (i = 0; i < n; i++) {
        char alias[48];
        if (sets[i].kind == A_ELEMENT) {
            put(c, sets[i].index);
            sprintf(alias, " AS \"i%lu\", ", (unsigned long)i);
            put(c, alias);
            sprintf(alias, "\"cql source\".\"i%lu\"", (unsigned long)i);
            indexes[i] = keep(c, alias, strlen(alias));
        } else indexes[i] = NULL;
        put(c, sets[i].value);
        sprintf(alias, " AS \"v%lu\", ", (unsigned long)i);
        put(c, alias);
        sprintf(alias, "\"cql source\".\"v%lu\"", (unsigned long)i);
        values[i] = keep(c, alias, strlen(alias));
    }
    for (i = 0; i < c->layout.count; i++) {
        char qualifier[32];
        if (i) put(c, ", ");
        sprintf(qualifier, "\"k%lu\".", (unsigned long)i);
        put(c, qualifier);
        put_ident(c, key_col(c, i)->name);
    }
    put(c, " FROM ");
    for (k = 0; k < w->count; k++) {
        const rel_t *r;
        char alias[32];
        r = &w->rels[k];
        sprintf(alias, "\"k%d\"", key_position(c, r->col));
        if (k) put(c, ", ");
        if (r->kind == R_IN_MARK) {
            char list[110], name[80];
            sprintf(list, "list<%.90s>", r->col->type);
            sprintf(name, "in(%.63s)", r->col->name);
            put(c, "UNNEST(CAST(");
            put_marker(c, list, name);
            put(c, " AS ");
            put(c, r->col->sql);
            put(c, " ARRAY)) AS ");
        } else {
            put(c, "(VALUES ");
            for (i = 0; i < r->nterms; i++) {
                if (i) put(c, ", ");
                put(c, "(CAST(");
                put(c, r->terms[i]);
                put(c, " AS ");
                put(c, r->col->sql);
                put(c, "))");
            }
            put(c, ") AS ");
        }
        put(c, alias);
        put(c, "(");
        put_ident(c, r->col->name);
        put(c, ")");
    }
    put(c, ") AS \"cql source\" ON (");
    for (i = 0; i < c->layout.count; i++) {
        if (i) put(c, " AND ");
        put(c, "\"cql target\".");
        put_ident(c, key_col(c, i)->name);
        put(c, " = \"cql source\".");
        put_ident(c, key_col(c, i)->name);
    }
    put(c, ") WHEN MATCHED THEN UPDATE SET ");
    for (i = 0; i < n; i++) {
        db_sql_text_t saved;
        char *current;
        int newer;
        for (k = 0; k < i && sets[k].col != sets[i].col; k++) {}
        if (k < i) continue;
        if (i) put(c, ", ");
        put_ident(c, sets[i].col->name);
        put(c, " = ");
        capture_begin(c, &saved);
        put_col_as(c, sets[i].col, "\"cql target\".");
        current = capture_end(c, &saved);
        /* A value set whole is the later write's; a collection's
         * elements and a counter's count are added to. */
        newer = c->keeps && sets[i].kind == A_SET;
        if (newer) put_newer(c, sets[i].col, "\"cql target\".", "\"cql source\".\"w\"");
        if (current) put_column_value(c, sets, n, i, current, values, indexes, 0, &target);
        if (newer) put_newer_end(c, sets[i].col, "\"cql target\".");
    }
    if (c->keeps) {
        col_t *added[DB_MAX_COLUMNS];
        elem_t elems[DB_MAX_COLUMNS];
        size_t nadded, count;
        char *ids, *cells;
        for (i = nadded = 0; i < n; i++)
            if (sets[i].kind != A_SET) added[nadded++] = sets[i].col;
        ids = nadded ? ids_text(c, added, nadded, 0) : NULL;
        count = assign_elems(c, sets, n, values, indexes, 0, elems);
        cells = count ? element_cells_text(c, "cql_merge(\"cql target\".\".cql\", \"cql source\".\"w\")", elems,
                                           count, &target) : NULL;
        put(c, ", ");
        put_merges_added(c, "\"cql target\".", "\"cql source\".\"w\"", "\"cql source\".\"x\"", ids, cells);
    }
    creating = 0;
    for (i = 0; i < n; i++)
        if (sets[i].kind != A_REMOVE && !(sets[i].kind == A_ELEMENT && sets[i].col->kind == 'l')) creating = 1;
    if (creating) {
        put(c, " WHEN NOT MATCHED AND (");
        for (i = 0, k = 0; i < n; i++) {
            if (sets[i].kind == A_REMOVE || (sets[i].kind == A_ELEMENT && sets[i].col->kind == 'l')) continue;
            if (k++) put(c, " OR ");
            put(c, values[i]);
            put(c, " IS NOT NULL");
        }
        put(c, ") THEN INSERT (");
        for (i = 0; i < c->layout.count; i++) {
            if (i) put(c, ", ");
            put_ident(c, key_col(c, i)->name);
        }
        for (i = 0; i < n; i++) {
            for (k = 0; k < i && sets[k].col != sets[i].col; k++) {}
            if (k < i) continue;
            put(c, ", ");
            put_ident(c, sets[i].col->name);
        }
        if (c->keeps) put(c, ", \".cql\", \".ttl\"");
        put(c, ") VALUES (");
        for (i = 0; i < c->layout.count; i++) {
            if (i) put(c, ", ");
            put(c, "\"cql source\".");
            put_ident(c, key_col(c, i)->name);
        }
        for (i = 0; i < n; i++) {
            char *start;
            for (k = 0; k < i && sets[k].col != sets[i].col; k++) {}
            if (k < i) continue;
            put(c, ", ");
            start = missing_value(c, sets[i].col);
            if (start) put_column_value(c, sets, n, i, start, values, indexes, 1, &fresh);
        }
        if (c->keeps) {
            elem_t elems[DB_MAX_COLUMNS];
            size_t count;
            count = assign_elems(c, sets, n, values, indexes, 1, elems);
            put(c, ", ");
            put_element_cells(c, "\"cql source\".\"w\"", elems, count, &fresh);
            put(c, ", \"cql source\".\"x\"");
        }
        put(c, ")");
    }
}

/* Whether w restricts a clustering column (or a column beyond the key). */
static int clustering_restricted(cql_t *c, const where_t *w)
{
    size_t k;
    for (k = 0; k < w->count; k++) {
        const rel_t *r;
        r = &w->rels[k];
        if (r->kind == R_TUPLE || (r->col && !is_partition(c, r->col))) return 1;
    }
    return 0;
}

/* The partition key's restrictions only (EQ and IN lists), their columns the
 * static table's: into out, 0 with the error set otherwise. */
static int static_where(cql_t *c, const where_t *w, where_t *out)
{
    size_t k;
    out->count = 0;
    for (k = 0; k < w->count; k++) {
        const rel_t *r;
        r = &w->rels[k];
        if (!r->col || !is_partition(c, r->col)) continue;
        if (r->kind != R_EQ && r->kind != R_IN) {
            unsupported(c, "tables with static columns take = and IN (v, ...) on the partition key here");
            return 0;
        }
        out->rels[out->count] = *r;
        out->rels[out->count].col = static_col(c, r->col);
        if (!out->rels[out->count].col) { invalid(c, "a partition key column its static table lacks"); return 0; }
        out->count++;
    }
    return 1;
}

/* UPDATE of a table with static columns: the static columns' assignments a
 * MERGE into the static table, by the partition key alone; the others the
 * rows', by the whole key; one block, its markers in the statement's order. */
static void update_static(cql_t *c, const assign_t *sets, size_t n, where_t *w, int exists, const char *conditions)
{
    assign_t main_sets[DB_MAX_COLUMNS], stat_sets[DB_MAX_COLUMNS];
    char *texts[2 * DB_MAX_COLUMNS + 64 * 8];
    size_t nm, ns, nt, i, k;
    where_t *partition;
    if (exists || conditions) {
        unsupported(c, "conditional statements on tables with static columns are not supported");
        return;
    }
    nm = ns = 0;
    for (i = 0; i < n; i++) {
        if (sets[i].col->is_static) {
            stat_sets[ns] = sets[i];
            stat_sets[ns].col = static_col(c, sets[i].col);
            if (!stat_sets[ns].col) { invalid(c, "a static column its static table lacks"); return; }
            ns++;
        } else main_sets[nm++] = sets[i];
    }
    if (!nm && clustering_restricted(c, w)) {
        invalid(c, "Invalid restrictions on clustering columns since the UPDATE statement modifies only static "
                "columns");
        return;
    }
    if (nm && !full_key(c, w, 0)) return;
    if (!nm) {
        for (i = 0; i < c->layout.partition; i++)
            if (!key_rel(c, w, i)) {
                char message[160];
                sprintf(message, "some partition key parts are missing: %.60s", key_col(c, i)->name);
                invalid(c, message);
                return;
            }
    }
    for (k = 0; k < w->count; k++)
        if (w->rels[k].kind == R_IN_MARK) {
            unsupported(c, "IN ? on the key of a table with static columns is not supported");
            return;
        }
    partition = (where_t *)db_alloc(c->db, sizeof(where_t));
    if (!partition) { c->status = db_alloc_error(c->db); return; }
    if (!static_where(c, w, partition)) {
        db_free(c->db, partition);
        return;
    }
    /* The terms in the statement's order: USING's, SET's, WHERE's. */
    nt = 0;
    for (i = 0; i < n; i++) {
        if (sets[i].kind == A_ELEMENT) texts[nt++] = sets[i].index;
        texts[nt++] = sets[i].value;
    }
    for (k = 0; k < w->count; k++)
        for (i = 0; i < w->rels[k].nterms && nt < sizeof(texts) / sizeof(texts[0]); i++)
            texts[nt++] = w->rels[k].terms[i];
    if (ns && nm) {
        put(c, "BEGIN ATOMIC ");
        put_prelude(c, texts, nt, 1);
    }
    if (ns) {
        side_t saved;
        enter_static(c, &saved);
        put_update_merge(c, stat_sets, ns, partition);
        leave_static(c, &saved);
        if (nm) put(c, "; ");
    }
    /* A row made has its partition's row of the static table from the
     * table's trigger. */
    if (nm) put_update_merge(c, main_sets, nm, w);
    if (ns && nm) put(c, "; END");
    db_free(c->db, partition);
}

/* ---- DELETE ----------------------------------------------------------------- */

typedef struct target {
    char name[64];
    size_t at;                     /* The token after the name. */
    size_t element;                /* The element's token, or 0. */
    size_t field;                  /* A user type's field's name's token, or 0. */
} target_t;

/* DELETE ... USING TIMESTAMP t from a table that keeps write times: the
 * cells written at or before t become NULL, and a row with none written
 * after it goes; the row marker's deletion is a cell already expired. */
static void delete_at(cql_t *c, const where_t *w, const target_t *targets, size_t n)
{
    col_t *cols[DB_MAX_COLUMNS];
    elem_t elems[DB_MAX_COLUMNS];
    cells_at_t at;
    db_sql_text_t saved;
    char *ids, *stamp, *cells;
    size_t i, count, nelems;
    count = 0;
    if (n) {
        for (i = 0; i < n; i++) {
            col_t *col;
            col = find_col(c, targets[i].name);
            if (!col) {
                char message[128];
                sprintf(message, "undefined column name %.60s", targets[i].name);
                invalid(c, message);
                return;
            }
            if (key_position(c, col) >= 0) {
                char message[128];
                sprintf(message, "invalid identifier %.60s for deletion (should not be a PRIMARY KEY part)",
                        col->name);
                invalid(c, message);
                return;
            }
            if (targets[i].element || targets[i].field) {
                unsupported(c, "deleting elements or fields USING TIMESTAMP is not supported");
                return;
            }
            cols[count++] = col;
        }
    } else
        for (i = 0; i < c->ncols; i++)
            if (!c->cols[i].hidden && key_position(c, &c->cols[i]) < 0) cols[count++] = &c->cols[i];
    ids = ids_text(c, cols, count, !n);
    if (!ids) return;
    capture_begin(c, &saved);
    put(c, "cql_stamp(");
    put(c, ids);
    put(c, ", \"cql source\".\"w\")");
    stamp = capture_end(c, &saved);
    if (!stamp) return;
    put(c, "MERGE INTO ");
    put_table(c);
    put(c, " AS \"cql target\" USING (SELECT ");
    put_time(c);
    put(c, " AS \"w\") AS \"cql source\" ON ");
    for (i = 0; i < w->count; i++) {
        if (i) put(c, " AND ");
        put(c, w->rels[i].sql);
    }
    if (!w->count) put(c, "TRUE");
    if (!n) put(c, " WHEN MATCHED AND cql_before(\"cql target\".\".cql\", \"cql source\".\"w\") THEN DELETE");
    put(c, " WHEN MATCHED THEN UPDATE SET ");
    at.qualifier = "\"cql target\".";
    at.stamps = stamp;
    at.expiries = NULL;
    for (i = nelems = 0; i < count; i++) {
        put_ident(c, cols[i]->name);
        put(c, " = ");
        if (tracked(c, cols[i])) {
            /* A collection's elements written at or before t go. */
            elems[nelems].col = cols[i];
            elems[nelems].code = 'o';
            elems[nelems].index = elems[nelems].operand = NULL;
            put(c, "cql_element_value(");
            put_element_args(c, elems, nelems + 1, nelems, &at);
            put(c, ")");
            nelems++;
        } else {
            put_newer(c, cols[i], "\"cql target\".", stamp);
            put(c, "NULL");
            put_newer_end(c, cols[i], "\"cql target\".");
        }
        put(c, ", ");
    }
    cells = NULL;
    if (nelems) {
        db_sql_text_t inner;
        char *merged;
        capture_begin(c, &inner);
        put(c, "cql_merge(\"cql target\".\".cql\", ");
        put(c, stamp);
        put(c, ")");
        merged = capture_end(c, &inner);
        if (merged) cells = element_cells_text(c, merged, elems, nelems, &at);
    }
    put_merges_added(c, "\"cql target\".", stamp, n ? "NULL" : "cql_dead('0')", NULL, cells);
}

static void put_delete_cells(cql_t *c, const target_t *targets, size_t n, const where_t *w, int exists,
                             const char *conditions);

/* DELETE from a table with static columns: a partition from both tables,
 * rows from the table, static columns from the static table by the
 * partition key alone, the others from the rows; one block, the rows'
 * statement first, holding every marker the static table's repeats. */
static void delete_static(cql_t *c, const target_t *targets, size_t n, where_t *w, int exists,
                          const char *conditions)
{
    target_t main_targets[DB_MAX_COLUMNS];
    col_t *stat[DB_MAX_COLUMNS];
    size_t nm, ns, i;
    int clustering;
    where_t *partition;
    side_t saved;
    if (exists || conditions) {
        unsupported(c, "conditional statements on tables with static columns are not supported");
        return;
    }
    if (c->using_ts || c->batch_ts) {
        unsupported(c, "DELETE ... USING TIMESTAMP of a table with static columns is not supported");
        return;
    }
    clustering = clustering_restricted(c, w);
    nm = ns = 0;
    for (i = 0; i < n; i++) {
        col_t *col;
        col = find_col(c, targets[i].name);
        if (!col) {
            char message[128];
            sprintf(message, "undefined column name %.60s", targets[i].name);
            invalid(c, message);
            return;
        }
        if (!col->is_static) {
            main_targets[nm++] = targets[i];
            continue;
        }
        if (targets[i].element || targets[i].field) {
            unsupported(c, "deleting a static column's elements or fields is not supported");
            return;
        }
        stat[ns] = static_col(c, col);
        if (!stat[ns]) { invalid(c, "a static column its static table lacks"); return; }
        ns++;
    }
    if (ns && !nm && clustering) {
        invalid(c, "Invalid restrictions on clustering columns since the DELETE statement modifies only static "
                "columns");
        return;
    }
    if (nm || !n) {
        if (!full_key(c, w, !n)) return;
    } else
        for (i = 0; i < c->layout.partition; i++)
            if (!key_rel(c, w, i)) {
                char message[160];
                sprintf(message, "some partition key parts are missing: %.60s", key_col(c, i)->name);
                invalid(c, message);
                return;
            }
    if (!using_allowed(c, 0)) return;
    for (i = 0; i < w->count; i++)
        if (w->rels[i].kind == R_IN_MARK) {
            unsupported(c, "IN ? on the key of a table with static columns is not supported");
            return;
        }
    partition = (where_t *)db_alloc(c->db, sizeof(where_t));
    if (!partition) { c->status = db_alloc_error(c->db); return; }
    if (!static_where(c, w, partition)) {
        db_free(c->db, partition);
        return;
    }
    put(c, "BEGIN ATOMIC ");
    if (!n) {
        put(c, "DELETE FROM ");
        put_table(c);
        put_where(c, w, NULL);
        put(c, "; ");
        if (!clustering) {
            /* The whole partition: its static columns too. */
            enter_static(c, &saved);
            put(c, "DELETE FROM ");
            put_table(c);
            put_where(c, partition, NULL);
            put(c, "; ");
            leave_static(c, &saved);
        }
    } else {
        if (nm) {
            put_delete_cells(c, main_targets, nm, w, 0, NULL);
            put(c, "; ");
        }
        if (ns) {
            /* The static cells deleted now: written NULL, with no TTL. */
            char *ids;
            enter_static(c, &saved);
            put(c, "UPDATE ");
            put_table(c);
            put(c, " SET ");
            for (i = 0; i < ns; i++) {
                put_ident(c, stat[i]->name);
                put(c, " = NULL, ");
            }
            ids = ids_text(c, stat, ns, 0);
            if (ids) {
                put(c, "\".ttl\" = cql_merge_ttl(\".ttl\", \".cql\", NULL, cql_stamp(");
                put(c, ids);
                put(c, ", cql_write_time())), \".cql\" = cql_merge(\".cql\", cql_stamp(");
                put(c, ids);
                put(c, ", cql_write_time()))");
            }
            put_where(c, partition, NULL);
            put(c, "; ");
            leave_static(c, &saved);
        }
    }
    put(c, "END");
    db_free(c->db, partition);
}

static void delete_statement(cql_t *c)
{
    target_t targets[DB_MAX_COLUMNS];
    size_t n;
    where_t *w;
    int exists;
    char *conditions;
    n = 0;
    /* The columns come before the table: remember them, read them after. */
    while (c->status == DB_OK && !word(c, "from")) {
        if (n == DB_MAX_COLUMNS) { invalid(c, "too many columns"); return; }
        if (!ident(c, targets[n].name)) return;
        targets[n].element = targets[n].field = 0;
        if (take_punct(c, ".")) {
            char field[64];
            targets[n].field = c->at;
            if (!ident(c, field)) return;
        } else if (take_punct(c, "[")) {
            size_t depth;
            targets[n].element = c->at;
            depth = 1;
            while (depth && cur(c)->kind != K_END) {
                if (punct(c, "[")) depth++;
                else if (punct(c, "]")) depth--;
                c->at++;
            }
        }
        n++;
        if (!take_punct(c, ",")) break;
    }
    expect(c, "from");
    if (!table_ref(c, 1)) return;
    if (refuse_view(c, "Cannot directly modify a materialized view")) return;
    using_clause(c);
    if (c->status == DB_OK && c->using_ttl) {
        invalid(c, "a DELETE takes no TTL");
        return;
    }
    w = (where_t *)db_alloc(c->db, sizeof(where_t));
    if (!w) { c->status = db_alloc_error(c->db); return; }
    w->count = 0;
    if (c->status == DB_OK && !word(c, "where")) fail(c, "expected WHERE");
    where_clause(c, w);
    if_clause(c, &exists, &conditions);
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after DELETE");
    if (c->status == DB_OK && c->statics) {
        delete_static(c, targets, n, w, exists, conditions);
        where_free(c, w);
        db_free(c->db, w);
        return;
    }
    if (c->status == DB_OK) full_key(c, w, !n);
    if (c->status == DB_OK) using_allowed(c, exists || conditions != NULL);
    if (c->status == DB_OK && c->keeps && (exists || conditions)) {
        /* Conditions read the row as CQL sees it, there only when live. */
        db_sql_text_t saved;
        capture_begin(c, &saved);
        if (conditions) {
            put(c, conditions);
            put(c, " AND ");
        }
        put_alive(c, "");
        conditions = capture_end(c, &saved);
    }
    if (c->status == DB_OK && c->keeps && (c->using_ts || c->batch_ts)) {
        delete_at(c, w, targets, n);
        where_free(c, w);
        db_free(c->db, w);
        return;
    }
    if (c->status == DB_OK && (exists || conditions)) {
        if (c->in_batch) unsupported(c, "conditional statements in a BATCH are not supported");
        else {
            put(c, "SELECT COUNT(*) > 0 AS \"[applied]\" FROM ");
            db_sql_put(&c->columns, "boolean");
        }
    }
    if (c->status == DB_OK && !n) {
        if (exists || conditions) put(c, "OLD TABLE (");
        put(c, "DELETE FROM ");
        put_table(c);
        put_where(c, w, conditions);
        if (exists || conditions) put(c, ")");
    } else if (c->status == DB_OK) put_delete_cells(c, targets, n, w, exists, conditions);
    where_free(c, w);
    db_free(c->db, w);
}

/* DELETE of columns or elements: an UPDATE of the rows that sets them
 * null, or takes the elements out. */
static void put_delete_cells(cql_t *c, const target_t *targets, size_t n, const where_t *w, int exists,
                             const char *conditions)
{
    size_t i, mark, nelems, emitted;
    col_t *whole[DB_MAX_COLUMNS], *all[DB_MAX_COLUMNS];
    elem_t elems[DB_MAX_COLUMNS];
    size_t nwhole;
    nwhole = nelems = emitted = 0;
    if (exists || conditions) put(c, "FINAL TABLE (");
    put(c, "UPDATE ");
    put_table(c);
    put(c, " SET ");
    mark = c->at;
    for (i = 0; c->status == DB_OK && i < n; i++) {
        col_t *col;
        col = find_col(c, targets[i].name);
        if (!col) {
            char message[128];
            sprintf(message, "undefined column name %.60s", targets[i].name);
            invalid(c, message);
            break;
        }
        if (key_position(c, col) >= 0) {
            char message[128];
            sprintf(message, "invalid identifier %.60s for deletion (should not be a PRIMARY KEY part)",
                    col->name);
            invalid(c, message);
            break;
        }
        if (targets[i].element && tracked(c, col) && (col->kind == 'm' || col->kind == 'l')) {
            /* An element of a collection whose elements are cells: an
             * element write, a collection's together below. */
            col_t index;
            db_sql_text_t saved;
            char *text, name[80];
            if (nelems == DB_MAX_COLUMNS) {
                invalid(c, "too many deletions");
                break;
            }
            c->at = targets[i].element;
            sprintf(name, col->kind == 'm' ? "key(%.63s)" : "idx(%.63s)", col->name);
            capture_begin(c, &saved);
            if (col->kind == 'm') {
                element_col(c, col, 'k', &index);
                index.name = name;
                put(c, "MULTISET[");
                term(c, &index);
                put(c, "]");
            } else {
                memset(&index, 0, sizeof(index));
                describe_type(&index, "int");
                index.name = name;
                term(c, &index);
            }
            text = capture_end(c, &saved);
            if (!text) break;
            elems[nelems].col = col;
            elems[nelems].code = col->kind == 'm' ? 'r' : 'd';
            elems[nelems].index = col->kind == 'm' ? NULL : text;
            elems[nelems].operand = col->kind == 'm' ? text : NULL;
            nelems++;
            continue;
        }
        if (emitted++) put(c, ", ");
        put_ident(c, col->name);
        put(c, " = ");
        if (targets[i].field) {
            /* u.f: the field set to null, a non-frozen user type's. */
            parts_t parts;
            char name[64], number[24];
            size_t k;
            c->at = targets[i].field;
            if (col->kind != 'u' || !strncmp(col->type, "frozen<", 7)) {
                sprintf(name, "%.60s", col->name);
                invalid(c, col->kind == 'u' ? "Frozen UDT column fields cannot be deleted" :
                        "Invalid deletion of a field: the column is no user type");
                break;
            }
            if (!ident(c, name) || !composite_parts(c, col, &parts)) {
                if (c->status == DB_OK) invalid(c, "a user type this front end cannot read");
                break;
            }
            for (k = 0; k < parts.count && strcmp(parts.name[k], name); k++) {}
            if (k == parts.count) {
                char message[200];
                sprintf(message, "UDT column %.60s does not have a field named %.60s", col->name, name);
                invalid(c, message);
                break;
            }
            put(c, "cql_part_set(");
            put_ident(c, col->name);
            put(c, ", ");
            db_sql_text_literal(&c->out, col_full(col), strlen(col_full(col)));
            sprintf(number, ", %lu, NULL)", (unsigned long)k);
            put(c, number);
        } else if (!targets[i].element) {
            put(c, "NULL");
            whole[nwhole++] = col;
        } else {
            col_t index;
            char name[80];
            c->at = targets[i].element;
            sprintf(name, col->kind == 'm' ? "key(%.63s)" : "idx(%.63s)", col->name);
            if (col->kind == 'm') {
                element_col(c, col, 'k', &index);
                index.name = name;
                put(c, "cql_map_remove(");
                put_ident(c, col->name);
                put(c, ", MULTISET[");
                term(c, &index);
                put(c, col->numeric_keys ? "], TRUE)" : "], FALSE)");
            } else if (col->kind == 'l') {
                memset(&index, 0, sizeof(index));
                describe_type(&index, "int");
                index.name = name;
                put(c, "cql_list_delete(");
                put_ident(c, col->name);
                put(c, ", ");
                term(c, &index);
                put(c, ")");
            } else invalid(c, "element deletion applies to lists and maps");
        }
    }
    c->at = mark;
    if (c->status == DB_OK && c->keeps && (nwhole || nelems)) {
        /* The cells deleted now: written NULL, with no TTL; the elements
         * as element writes now. */
        cells_at_t at;
        db_sql_text_t saved;
        char *ids, *inner;
        for (i = 0; i < nwhole; i++) all[i] = whole[i];
        for (i = 0; i < nelems; i++) all[nwhole + i] = (col_t *)elems[i].col;
        ids = ids_text(c, all, nwhole + nelems, 0);
        at.qualifier = "";
        at.expiries = NULL;
        at.stamps = NULL;
        if (ids) {
            capture_begin(c, &saved);
            put(c, "cql_stamp(");
            put(c, ids);
            put(c, ", cql_write_time())");
            at.stamps = capture_end(c, &saved);
        }
        for (i = 0; at.stamps && i < nelems; i++) {
            if (!elem_first(elems, i)) continue;
            if (emitted++) put(c, ", ");
            put_ident(c, elems[i].col->name);
            put(c, " = cql_element_value(");
            put_element_args(c, elems, nelems, i, &at);
            put(c, ")");
        }
        ids = nwhole ? ids_text(c, whole, nwhole, 0) : NULL;
        if (ids) {
            put(c, ", \".ttl\" = cql_merge_ttl(\".ttl\", \".cql\", NULL, cql_stamp(");
            put(c, ids);
            put(c, ", cql_write_time()))");
        }
        if (at.stamps) {
            capture_begin(c, &saved);
            put(c, "cql_merge(\".cql\", ");
            put(c, at.stamps);
            put(c, ")");
            inner = capture_end(c, &saved);
            if (inner) {
                put(c, ", \".cql\" = ");
                put_element_cells(c, inner, elems, nelems, &at);
            }
        }
    }
    put_where(c, w, conditions);
    if (exists || conditions) put(c, ")");
}

/* ---- SELECT ----------------------------------------------------------------- */

typedef struct selector {
    char *sql;
    char alias[160];
    int aggregate;
    col_t *col;                    /* A bare column. */
    char type[CQL_TYPE];                 /* Its CQL type, "" unknown. */
    const char *full;              /* Its full form (col_t.full), NULL when it is type. */
    size_t from, to;               /* Its tokens, for the name SELECT JSON gives it. */
} selector_t;

/* ---- system tables ---------------------------------------------------------- */

/* SELECT from system, system_schema or system_virtual_schema
 * (cql_system.c): * or columns, equalities, IN lists and comparisons on
 * any of them joined by AND, LIMIT, ALLOW FILTERING; in key order. */
static void system_select(cql_t *c, size_t select_at, int distinct)
{
    char keyspace[64], name[64], message[160];
    const db_cql_system_t *t;
    size_t from_at, i, nsel, sel[64];
    char aliases[64][64];
    int empty, where;
    if (!ident(c, keyspace)) return;
    expect_punct(c, ".");
    if (!ident(c, name)) return;
    t = db_cql_system_table(keyspace, name);
    if (!t) {
        sprintf(message, "table %.60s.%.60s does not exist", keyspace, name);
        invalid(c, message);
        return;
    }
    if (distinct) { unsupported(c, "SELECT DISTINCT on a system table is not supported"); return; }
    strcpy(c->schema, keyspace);
    strcpy(c->name, name);
    from_at = c->at;
    c->at = select_at;
    nsel = 0;
    if (take_punct(c, "*")) {
        for (i = 0; i < t->count; i++) {
            aliases[nsel][0] = '\0';
            sel[nsel++] = i;
        }
    } else
        while (c->status == DB_OK) {
            char column[64];
            if (!ident(c, column)) return;
            for (i = 0; i < t->count && strcmp(t->columns[i].name, column); i++) {}
            if (i == t->count) {
                c->at--;
                sprintf(message, "undefined column name %.60s", column);
                invalid(c, message);
                return;
            }
            if (nsel == 64) { unsupported(c, "too many selectors"); return; }
            aliases[nsel][0] = '\0';
            if (take(c, "as") && !ident(c, aliases[nsel])) return;
            sel[nsel++] = i;
            if (!take_punct(c, ",")) break;
        }
    if (c->status == DB_OK && !word(c, "from")) { fail(c, "expected FROM"); return; }
    c->at = from_at;
    put(c, "SELECT ");
    for (i = 0; i < nsel; i++) {
        if (i) {
            put(c, ", ");
            db_sql_put(&c->columns, "\n");
        }
        put_ident(c, t->columns[sel[i]].name);
        if (aliases[i][0]) {
            put(c, " AS ");
            put_ident(c, aliases[i]);
        }
        db_sql_put(&c->columns, t->columns[sel[i]].type);
    }
    put(c, " FROM ");
    empty = 0;
    c->db->cql_catalog = 1;
    {
        /* keyspace_name = '...' and table_name (or view_name) = '...',
         * literals of the WHERE: only those tables' rows are made (the
         * WHERE still reads them). */
        char *only[2];
        size_t k;
        only[0] = only[1] = NULL;
        for (k = c->at; c->status == DB_OK && k + 2 < c->count; k++) {
            size_t size;
            int which;
            which = is_word_at(c, k, "keyspace_name") ? 0 : is_word_at(c, k, "table_name") ||
                    is_word_at(c, k, "view_name") ? 1 : -1;
            if (which < 0 || !is_punct_at(c, k + 1, "=") || c->tok[k + 2].kind != K_STRING) continue;
            if (k > c->at && !is_word_at(c, k - 1, "where") && !is_word_at(c, k - 1, "and")) continue;
            only[which] = string_text(c, &c->tok[k + 2], &size);
        }
        if (c->status == DB_OK) c->status = db_cql_system_rows(c->db, t, only[0], only[1], &c->out, &empty);
    }
    where = 0;
    if (empty) {
        put(c, " WHERE FALSE");
        where = 1;
    }
    if (c->status == DB_OK && take(c, "where"))
        while (c->status == DB_OK) {
            char column[64], op[4];
            col_t col;
            if (!ident(c, column)) return;
            for (i = 0; i < t->count && strcmp(t->columns[i].name, column); i++) {}
            if (i == t->count) {
                c->at--;
                sprintf(message, "undefined column name %.60s", column);
                invalid(c, message);
                return;
            }
            memset(&col, 0, sizeof(col));
            describe_type(&col, t->columns[i].type);
            col.index = DB_NONE;
            col.name = t->columns[i].name;
            put(c, where++ ? " AND " : " WHERE ");
            put_ident(c, col.name);
            if (take(c, "in")) {
                if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
                    char list[110], marker[80];
                    sprintf(list, "list<%.90s>", col.type);
                    sprintf(marker, "in(%.63s)", col.name);
                    if (cur(c)->kind == K_NAMED) marker_name(c, cur(c), marker);
                    c->at++;
                    put(c, " = ANY (CAST(");
                    put_marker(c, list, marker);
                    put(c, " AS ");
                    put(c, col.kind ? "TEXT" : col.sql);
                    put(c, " ARRAY))");
                } else {
                    expect_punct(c, "(");
                    put(c, " IN (");
                    while (c->status == DB_OK) {
                        term(c, &col);
                        if (!take_punct(c, ",")) break;
                        put(c, ", ");
                    }
                    expect_punct(c, ")");
                    put(c, ")");
                }
            } else if (comparison(c, op)) {
                put(c, " ");
                put(c, op);
                put(c, " ");
                term(c, &col);
            } else {
                fail(c, "expected a comparison");
                return;
            }
            if (!take(c, "and")) break;
        }
    if (c->status != DB_OK) return;
    put(c, " ORDER BY ");
    for (i = 0; i < t->count && t->columns[i].key; i++) {
        if (i) put(c, ", ");
        put_ident(c, t->columns[i].name);
    }
    if (take(c, "limit")) {
        put(c, " LIMIT ");
        if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
            char named[64];
            if (cur(c)->kind == K_NAMED) marker_name(c, cur(c), named);
            put_marker(c, "int", cur(c)->kind == K_NAMED ? named : "[limit]");
            c->at++;
        } else if (cur(c)->kind == K_NUMBER) {
            put_n(c, c->src + cur(c)->at, cur(c)->len);
            c->at++;
        } else fail(c, "expected a row count");
    }
    if (c->status == DB_OK && take(c, "allow")) expect(c, "filtering");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after SELECT");
}

/* ---- DESCRIBE --------------------------------------------------------------- */

/* [keyspace.]name: the keyspace (the session's, or public) and the name. */
static int qualified_name(cql_t *c, char *keyspace, char *name)
{
    char first[64];
    const char *schema;
    if (!ident(c, first)) return 0;
    if (take_punct(c, ".")) {
        strcpy(keyspace, first);
        return ident(c, name);
    }
    schema = db_name_schema(c->db);
    strcpy(keyspace, schema ? schema : "public");
    strcpy(name, first);
    return 1;
}

static int table_named(cql_t *c, const char *keyspace, const char *name)
{
    char key[130];
    const char *k;
    db_table_t **found;
    if (strcmp(keyspace, "public")) sprintf(key, "%s.%s", keyspace, name);
    else strcpy(key, name);
    k = key;
    found = (db_table_t **)ds_rh_map_get(&c->db->catalog, &k);
    return found && !(*found)->view_text && !(*found)->info && !(*found)->sequence;
}

/* DESCRIBE, answered by the server as Cassandra 4's is (cqlsh sends it):
 * names, or the statements that make the objects again (cql_system.c). */
static void describe_statement(cql_t *c)
{
    char keyspace[64], name[64];
    const char *current;
    const db_cql_system_t *shape;
    int kind, empty;
    size_t i;
    keyspace[0] = name[0] = '\0';
    current = db_name_schema(c->db);
    take(c, "full");
    if (take(c, "keyspaces")) kind = DB_CQL_DESCRIBE_KEYSPACES;
    else if (take(c, "tables") || take(c, "columnfamilies")) kind = DB_CQL_DESCRIBE_TABLES;
    else if (take(c, "types")) kind = DB_CQL_DESCRIBE_TYPES;
    else if (take(c, "functions")) kind = DB_CQL_DESCRIBE_FUNCTIONS;
    else if (take(c, "aggregates")) kind = DB_CQL_DESCRIBE_AGGREGATES;
    else if (take(c, "cluster")) kind = DB_CQL_DESCRIBE_CLUSTER;
    else if (take(c, "schema")) kind = DB_CQL_DESCRIBE_SCHEMA;
    else if (take(c, "keyspace")) {
        kind = DB_CQL_DESCRIBE_KEYSPACE;
        if (at_end(c) || word(c, "with")) strcpy(keyspace, current ? current : "public");
        else if (!ident(c, keyspace)) return;
    } else if (take(c, "table") || take(c, "columnfamily")) {
        kind = DB_CQL_DESCRIBE_TABLE;
        if (!qualified_name(c, keyspace, name)) return;
    } else if (take(c, "index")) {
        kind = DB_CQL_DESCRIBE_INDEX;
        if (!qualified_name(c, keyspace, name)) return;
    } else if (take(c, "type")) {
        kind = DB_CQL_DESCRIBE_TYPE;
        if (!qualified_name(c, keyspace, name)) return;
    } else if (take(c, "materialized")) {
        expect(c, "view");
        kind = DB_CQL_DESCRIBE_VIEW;
        if (c->status != DB_OK || !qualified_name(c, keyspace, name)) return;
    } else if (word(c, "function") || word(c, "aggregate")) {
        kind = word(c, "function") ? DB_CQL_DESCRIBE_FUNCTION : DB_CQL_DESCRIBE_AGGREGATE;
        c->at++;
        if (!qualified_name(c, keyspace, name)) return;
        if (!keyspace[0]) strcpy(keyspace, "public");
    } else {
        /* A keyspace, or else a table, or else an index. */
        size_t at;
        at = c->at;
        if (!ident(c, name)) return;
        if (!punct(c, ".") && (!strcmp(name, "public") || db_schema_exists(c->db, name, strlen(name)))) {
            kind = DB_CQL_DESCRIBE_KEYSPACE;
            strcpy(keyspace, name);
        } else {
            c->at = at;
            if (!qualified_name(c, keyspace, name)) return;
            kind = table_named(c, keyspace, name) ? DB_CQL_DESCRIBE_TABLE : DB_CQL_DESCRIBE_INDEX;
        }
    }
    if (take(c, "with")) expect(c, "internals");
    if (c->status != DB_OK) return;
    if (!at_end(c)) {
        fail(c, "unexpected text after DESCRIBE");
        return;
    }
    put(c, "SELECT * FROM ");
    c->db->cql_catalog = 1;
    empty = 0;
    c->status = db_cql_describe(c->db, kind, kind == DB_CQL_DESCRIBE_TABLES || kind == DB_CQL_DESCRIBE_TYPES ||
                                kind == DB_CQL_DESCRIBE_FUNCTIONS || kind == DB_CQL_DESCRIBE_AGGREGATES ?
                                current : keyspace, name, &c->out, &shape, &empty);
    if (c->status != DB_OK) return;
    if (empty) put(c, " WHERE FALSE");
    for (i = 0; i < shape->count; i++) {
        if (i) db_sql_put(&c->columns, "\n");
        db_sql_put(&c->columns, shape->columns[i].type);
    }
}

/* The name Cassandra gives a selector of tokens [from, to): a native
 * function as system.name(arguments), its name in lower case, its
 * arguments' names joined by ", "; a function CQL made as ks.name(...);
 * cast(x as type); a b + c with its operator spaced; a literal as
 * written. Room for 160. */
static void selector_name(cql_t *c, size_t from, size_t to, char *out)
{
    size_t k, n, i;
    int depth;
    n = 0;
    depth = 0;
#define PUT_CH(ch) do { if (n < 158) out[n++] = (char)(ch); } while (0)
    for (k = from; k < to; k++) {
        const token_t *t;
        t = &c->tok[k];
        if (t->kind == K_PUNCT) {
            char p;
            p = c->src[t->at];
            if (t->len == 1 && p == ',') {
                PUT_CH(',');
                PUT_CH(' ');
                continue;
            }
            if (t->len == 1 && p == ':' && depth) {
                PUT_CH(':');
                PUT_CH(' ');
                continue;
            }
            if (t->len == 1 && (p == '+' || p == '*' || p == '/' || p == '%' ||
                                (p == '-' && k > from && (c->tok[k - 1].kind != K_PUNCT ||
                                                          strchr(")]}", c->src[c->tok[k - 1].at]))))) {
                PUT_CH(' ');
                PUT_CH(p);
                PUT_CH(' ');
                continue;
            }
            if (t->len == 1 && strchr("([{", p)) depth++;
            if (t->len == 1 && strchr(")]}", p)) depth--;
            for (i = 0; i < t->len; i++) PUT_CH(c->src[t->at + i]);
            continue;
        }
        if (t->kind == K_NAME && is_punct_at(c, k + 1, "(") && !is_word_at(c, k, "cast") &&
            !is_word_at(c, k, "writetime") && !is_word_at(c, k, "ttl") && !is_word_at(c, k, "maxwritetime") &&
            !is_word_at(c, k, "minwritetime") && !(k > from && is_punct_at(c, k - 1, "."))) {
            const char *system;
            size_t u;
            for (u = 0; u < c->udf_named && c->udf_names[u] != k; u++) {}
            if (u < c->udf_named) {
                system = db_name_schema(c->db);
                if (!system || !system[0]) system = "public";
                for (; *system; system++) PUT_CH(*system);
                PUT_CH('.');
            } else
                for (system = "system."; *system; system++) PUT_CH(*system);
        }
        if (t->kind == K_NAME && k > from && c->tok[k - 1].kind == K_NAME) PUT_CH(' ');
        if (t->kind == K_QNAME) {
            for (i = 1; i + 1 < t->len; i++) {
                PUT_CH(c->src[t->at + i]);
                if (c->src[t->at + i] == '"') i++;
            }
            continue;
        }
        for (i = 0; i < t->len; i++) {
            int ch;
            ch = (unsigned char)c->src[t->at + i];
            PUT_CH(t->kind == K_NAME && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        }
    }
#undef PUT_CH
    out[n] = '\0';
}

/* The name SELECT JSON gives a selector, as Cassandra names it: its
 * alias, column or function's name, quoted when it has a capital; a
 * function's text otherwise, with system. before a native function's
 * name. */
static void json_name(cql_t *c, const selector_t *sel, char *out)
{
    const char *name;
    size_t i, n, k;
    name = sel->alias[0] ? sel->alias : sel->col ? sel->col->name : NULL;
    if (name) {
        int plain;
        plain = 1;
        for (i = 0; name[i]; i++)
            if (name[i] >= 'A' && name[i] <= 'Z') plain = 0;
        if (plain) {
            strcpy(out, name);
            return;
        }
        n = 0;
        out[n++] = '"';
        for (i = 0; name[i] && n < 150; i++) {
            if (name[i] == '"') out[n++] = '"';
            out[n++] = name[i];
        }
        out[n++] = '"';
        out[n] = '\0';
        return;
    }
    n = 0;
    if (sel->to > sel->from && c->tok[sel->from].kind == K_NAME && is_punct_at(c, sel->from + 1, "(") &&
        !is_word_at(c, sel->from, "cast") && !is_word_at(c, sel->from, "count") &&
        !is_word_at(c, sel->from, "writetime") && !is_word_at(c, sel->from, "ttl") &&
        !is_word_at(c, sel->from, "maxwritetime") && !is_word_at(c, sel->from, "minwritetime")) {
        strcpy(out, "system.");
        n = 7;
    }
    for (k = sel->from; k < sel->to && n < 150; k++) {
        const token_t *t;
        t = &c->tok[k];
        if (k > sel->from && t->at > c->tok[k - 1].at + c->tok[k - 1].len && n < 150) out[n++] = ' ';
        for (i = 0; i < t->len && n < 150; i++) {
            int ch;
            ch = (unsigned char)c->src[t->at + i];
            out[n++] = (char)(t->kind == K_NAME && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        }
    }
    out[n] = '\0';
}

/* SELECT's FROM and WHERE. A table with static columns is read from its
 * static table, which has a row for each partition, each joined with the
 * partition's live rows; a partition with none is its static columns
 * alone, while one is live and no clustering or other column is
 * restricted, as in Cassandra. The rows' times are "cql row times" and
 * "cql row expiry" there (a derived table shows no name beginning with a
 * period), the static columns' ".cql" and ".ttl". */
static void put_select_from(cql_t *c, where_t *w)
{
    size_t i;
    db_sql_text_t saved;
    char *visible;
    if (!c->statics) {
        put_table(c);
        put_where(c, w, c->keeps ? alive_text(c, "") : NULL);
        return;
    }
    if (c->schema[0]) {
        put_ident(c, c->schema);
        put(c, ".");
    }
    {
        char name[80];
        sprintf(name, "%.63s static", c->name);
        put_ident(c, name);
    }
    put(c, " AS ");
    put_ident(c, c->name);
    put(c, " LEFT JOIN LATERAL (SELECT ");
    for (i = 0; i < c->main_ncols; i++) {
        if (c->cols[i].hidden || is_partition(c, &c->cols[i])) continue;
        put_ident(c, c->cols[i].name);
        put(c, ", ");
    }
    put(c, "\"cql row\".\".cql\" AS \"cql row times\", \"cql row\".\".ttl\" AS \"cql row expiry\" FROM ");
    put_table(c);
    put(c, " AS \"cql row\" WHERE ");
    for (i = 0; i < c->layout.partition; i++) {
        put(c, "\"cql row\".");
        put_ident(c, key_col(c, i)->name);
        put(c, " = ");
        put_ident(c, c->name);
        put(c, ".");
        put_ident(c, key_col(c, i)->name);
        put(c, " AND ");
    }
    put_alive(c, "\"cql row\".");
    put(c, ") AS \"cql rows\" ON TRUE");
    /* A row of the partition, or its static columns while one is live. */
    capture_begin(c, &saved);
    put(c, "(");
    put_ident(c, key_col(c, c->layout.partition)->name);
    put(c, " IS NOT NULL OR ");
    put_static_alive(c);
    put(c, ")");
    visible = capture_end(c, &saved);
    put_where(c, w, visible);
}

static void select_statement(cql_t *c)
{
    selector_t *sel;
    size_t nsel, i, k, room;
    int json, distinct, star, allow, filtering, aggregates, partition_eq, partition_restricted;
    int order_given, order_reversed, ann_metric;
    where_t *w;
    char *limit, *per_partition, *ann;
    col_t *order_cols[DB_MAX_COLUMNS], *ann_col;
    int order_desc[DB_MAX_COLUMNS];
    size_t norder, ngroup;
    col_t *group_cols[DB_MAX_COLUMNS];
    size_t select_at, from_at;
    json = take(c, "json");
    distinct = take(c, "distinct");
    /* The selectors need the table: find FROM first. */
    select_at = c->at;
    {
        size_t depth;
        depth = 0;
        while (cur(c)->kind != K_END && !(depth == 0 && word(c, "from"))) {
            if (punct(c, "(") || punct(c, "[") || punct(c, "{")) depth++;
            else if (punct(c, ")") || punct(c, "]") || punct(c, "}")) { if (depth) depth--; }
            c->at++;
        }
    }
    expect(c, "from");
    if (c->status == DB_OK && is_punct_at(c, c->at + 1, ".") &&
        (word(c, "system") || word(c, "system_schema") || word(c, "system_virtual_schema"))) {
        if (json) { unsupported(c, "SELECT JSON of the system tables is not supported"); return; }
        system_select(c, select_at, distinct);
        return;
    }
    if (!table_ref(c, 1)) return;
    c->static_read = c->statics != NULL;
    from_at = c->at;
    c->at = select_at;
    room = c->ncols + 8;
    sel = (selector_t *)db_alloc(c->db, room * sizeof(selector_t));
    w = (where_t *)db_alloc(c->db, sizeof(where_t));
    if (!sel || !w) {
        db_free(c->db, sel);
        db_free(c->db, w);
        c->status = db_alloc_error(c->db);
        return;
    }
    w->count = 0;
    nsel = 0;
    star = 0;
    aggregates = 0;
    if (take_punct(c, "*")) {
        /* Partition key, clustering columns, then the rest by name. */
        star = 1;
        for (i = 0; i < c->layout.count && nsel < room; i++) {
            memset(&sel[nsel], 0, sizeof(selector_t));
            sel[nsel].col = key_col(c, i);
            nsel++;
        }
        for (k = 0; k < 2; k++) {
            /* The static columns by name, then the others, as Cassandra. */
            const col_t *last;
            last = NULL;
            for (;;) {
                col_t *next;
                next = NULL;
                for (i = 0; i < c->ncols; i++) {
                    if (c->cols[i].hidden || key_position(c, &c->cols[i]) >= 0 || c->cols[i].is_static != !k)
                        continue;
                    if (last && strcmp(c->cols[i].name, last->name) <= 0) continue;
                    if (!next || strcmp(c->cols[i].name, next->name) < 0) next = &c->cols[i];
                }
                if (!next || nsel >= room) break;
                memset(&sel[nsel], 0, sizeof(selector_t));
                sel[nsel].col = next;
                last = next;
                nsel++;
            }
        }
    } else {
        while (c->status == DB_OK) {
            db_sql_text_t saved;
            if (nsel == room) {
                /* As many selectors as the statement has. */
                selector_t *grown;
                grown = (selector_t *)db_alloc(c->db, room * 2 * sizeof(selector_t));
                if (!grown) {
                    c->status = db_alloc_error(c->db);
                    break;
                }
                memcpy(grown, sel, room * sizeof(selector_t));
                db_free(c->db, sel);
                sel = grown;
                room *= 2;
            }
            memset(&sel[nsel], 0, sizeof(selector_t));
            sel[nsel].from = c->at;
            if ((cur(c)->kind == K_NAME || cur(c)->kind == K_QNAME) && !is_punct_at(c, c->at + 1, "(") &&
                !is_punct_at(c, c->at + 1, ".") && !is_punct_at(c, c->at + 1, "+") &&
                !is_punct_at(c, c->at + 1, "-") && !is_punct_at(c, c->at + 1, "*") &&
                !is_punct_at(c, c->at + 1, "/") && !is_punct_at(c, c->at + 1, "%") && !word(c, "true") &&
                !word(c, "false") && !word(c, "null")) {
                sel[nsel].col = column_ref(c);
                if (!sel[nsel].col) break;
            } else if (word(c, "count") && is_punct_at(c, c->at + 1, "(")) {
                c->at += 2;
                capture_begin(c, &saved);
                if (take_punct(c, "*") || (cur(c)->kind == K_NUMBER && cur(c)->len == 1 && c->src[cur(c)->at] == '1' &&
                                           (c->at++, 1)))
                    put(c, "COUNT(*)");
                else {
                    col_t *col;
                    col = column_ref(c);
                    if (col) {
                        put(c, "COUNT(");
                        put_col(c, col);
                        put(c, ")");
                    }
                }
                expect_punct(c, ")");
                sel[nsel].sql = capture_end(c, &saved);
                sel[nsel].aggregate = 1;
                strcpy(sel[nsel].alias, "count");
                strcpy(sel[nsel].type, "bigint");
                aggregates = 1;
            } else if ((word(c, "min") || word(c, "max") || word(c, "sum") || word(c, "avg")) &&
                       is_punct_at(c, c->at + 1, "(")) {
                char name[8];
                col_t *col;
                ident(c, name);
                c->at++;
                capture_begin(c, &saved);
                col = column_ref(c);
                if (col) {
                    char upper[8];
                    for (k = 0; name[k]; k++) upper[k] = (char)(name[k] - 32);
                    upper[k] = '\0';
                    if (col->kind) invalid(c, "aggregates apply to scalar columns");
                    put(c, upper);
                    put(c, "(");
                    put_order_column(c, col, 0);
                    put(c, ")");
                    if (col->timeuuid) invalid(c, "aggregates of timeuuids are not supported");
                    sprintf(sel[nsel].alias, "system.%s(%.40s)", name, col->name);
                    strcpy(sel[nsel].type, col->counter ? "bigint" : col->type);
                }
                expect_punct(c, ")");
                sel[nsel].sql = capture_end(c, &saved);
                sel[nsel].aggregate = 1;
                aggregates = 1;
            } else if ((word(c, "writetime") || word(c, "ttl") || word(c, "maxwritetime") ||
                        word(c, "minwritetime")) && is_punct_at(c, c->at + 1, "(")) {
                /* A cell's write time (bigint, microseconds) and the seconds
                 * its TTL has left (int): NULL for a NULL cell. Of a
                 * non-frozen collection, its elements' as lists, or the
                 * latest or earliest of them (Cassandra 5's). */
                char fn[16];
                col_t *col;
                int ttl, most;
                ident(c, fn);
                ttl = !strcmp(fn, "ttl");
                most = !strcmp(fn, "maxwritetime") ? 1 : !strcmp(fn, "minwritetime") ? -1 : 0;
                c->at++;
                capture_begin(c, &saved);
                col = column_ref(c);
                if (col) {
                    char message[160], id[32];
                    const char *name;
                    int elements;
                    name = ttl ? "ttl" : most > 0 ? "maxWriteTime" : most < 0 ? "minWriteTime" : "writeTime";
                    elements = tracked(c, col);
                    message[0] = '\0';
                    if (key_position(c, col) >= 0)
                        sprintf(message, "Cannot use selection function %s on PRIMARY KEY part %.60s", name, col->name);
                    else if (col->counter)
                        sprintf(message, "Cannot use selection function %s on counter column %.60s", name, col->name);
                    else if (col->kind && strncmp(col->type, "frozen<", 7) && !elements && !(most && col->kind == 'u'))
                        sprintf(message, "Cannot use selection function %s on non-frozen %s %.60s", name,
                                col->kind == 'u' ? "user type" : "collection", col->name);
                    if (message[0]) invalid(c, message);
                    else if (!c->keeps)
                        put(c, elements ? (ttl ? "CAST(NULL AS INTEGER ARRAY)" : "CAST(NULL AS BIGINT ARRAY)") :
                               ttl ? "CAST(NULL AS INTEGER)" : "CAST(NULL AS BIGINT)");
                    else if (elements) {
                        put(c, ttl ? "cql_ttls(" : most > 0 ? "cql_maxwritetime(" : most < 0 ? "cql_minwritetime(" :
                               "cql_writetimes(");
                        put(c, times_of(c, col));
                        put(c, ", ");
                        put(c, ttl_of(c, col));
                        sprintf(id, ", %lu, ", col->id);
                        put(c, id);
                        put_ident(c, col->name);
                        put(c, ")");
                    } else {
                        put(c, ttl ? "cql_ttl(" : "cql_writetime(");
                        if (!ttl) {
                            put(c, times_of(c, col));
                            put(c, ", ");
                        }
                        put(c, ttl_of(c, col));
                        put(c, ", ");
                        sprintf(id, "%lu, ", col->id);
                        put(c, id);
                        put_ident(c, col->name);
                        put(c, ")");
                    }
                    sprintf(sel[nsel].alias, "%.12s(%.48s)", fn, col->name);
                    strcpy(sel[nsel].type, ttl ? (elements ? "list<int>" : "int") :
                           elements && !most ? "list<bigint>" : "bigint");
                }
                expect_punct(c, ")");
                sel[nsel].sql = capture_end(c, &saved);
                if (!col) strcpy(sel[nsel].type, ttl ? "int" : "bigint");
            } else {
                capture_begin(c, &saved);
                c->selecting = 1;
                c->last_aggregate = 0;
                term(c, NULL);
                c->selecting = 0;
                if (c->last_aggregate) {
                    sel[nsel].aggregate = 1;
                    aggregates = 1;
                    c->last_aggregate = 0;
                }
                strcpy(sel[nsel].type, c->last_type);
                sel[nsel].full = c->last_full;
                if (c->last_alias[0]) strcpy(sel[nsel].alias, c->last_alias);
                else if (c->status == DB_OK) selector_name(c, sel[nsel].from, c->at, sel[nsel].alias);
                sel[nsel].sql = capture_end(c, &saved);
            }
            sel[nsel].to = c->at;
            if (take(c, "as")) {
                if (!ident(c, sel[nsel].alias)) break;
            }
            nsel++;
            if (!take_punct(c, ",")) break;
        }
    }
    if (c->status == DB_OK && !word(c, "from")) fail(c, "expected FROM");
    c->at = from_at;
    where_clause(c, w);
    limit = per_partition = NULL;
    ngroup = norder = 0;
    order_given = order_reversed = 0;
    if (c->status == DB_OK && take(c, "group")) {
        expect(c, "by");
        while (c->status == DB_OK) {
            col_t *col;
            col = column_ref(c);
            if (!col) break;
            if (key_position(c, col) != (int)ngroup) {
                invalid(c, "group by currently only supports groups of columns following their declared order in "
                        "the PRIMARY KEY");
                break;
            }
            group_cols[ngroup++] = col;
            if (!take_punct(c, ",")) break;
        }
        if (c->status == DB_OK && ngroup < c->layout.partition)
            invalid(c, "group by needs the whole partition key");
    }
    ann = NULL;
    ann_col = NULL;
    ann_metric = 0;
    if (c->status == DB_OK && take(c, "order")) {
        expect(c, "by");
        order_given = 1;
        while (c->status == DB_OK) {
            col_t *col;
            int desc;
            col = column_ref(c);
            if (!col) break;
            if (take(c, "ann")) {
                /* ORDER BY v ANN OF [...]: the nearest vectors first, by the
                 * similarity of the vector index on v. */
                db_sql_text_t saved;
                size_t x;
                expect(c, "of");
                if (c->status != DB_OK) break;
                if (norder) { invalid(c, "ANN ordering does not support any other ordering"); break; }
                if (col->kind != 'v') {
                    char message[160];
                    sprintf(message, "ANN ordering is only supported on float vector indexes, not on %.60s",
                            col->name);
                    invalid(c, message);
                    break;
                }
                for (x = 0; x < ds_vec_size(&c->table->indexes) && !ann_metric; x++) {
                    const db_index_t *ix;
                    ix = *(const db_index_t *const *)ds_vec_at(&c->table->indexes, x);
                    if (ix->count == 1 && ix->columns[0] == col->index && ix->options.method == DB_METHOD_HNSW)
                        ann_metric = ix->options.metric ? ix->options.metric : DB_VECTOR_L2;
                }
                c->db->cql_catalog = 1;
                if (!ann_metric) {
                    char message[200];
                    sprintf(message, "ANN ordering by vector requires the column to be indexed using "
                            "'StorageAttachedIndex' (%.60s is not)", col->name);
                    invalid(c, message);
                    break;
                }
                capture_begin(c, &saved);
                if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
                    /* Bare: the vector index reads the bound value. */
                    char named[64];
                    if (cur(c)->kind == K_NAMED) marker_name(c, cur(c), named);
                    put_marker(c, col->type, cur(c)->kind == K_NAMED ? named : col->name);
                    c->at++;
                } else if (punct(c, "[")) vector_term(c, col);
                else fail(c, "expected a vector");
                ann = capture_end(c, &saved);
                ann_col = col;
                c->ann = col;
                order_given = 0;
                break;
            }
            desc = take(c, "desc");
            if (!desc) take(c, "asc");
            if (key_position(c, col) < (int)c->layout.partition) {
                char message[160];
                sprintf(message, "order by is currently only supported on the clustered columns of the PRIMARY "
                        "KEY, got %.40s", col->name);
                invalid(c, message);
                break;
            }
            if (key_position(c, col) != (int)(c->layout.partition + norder)) {
                invalid(c, "order by currently only supports the ordering of columns following their declared "
                        "order in the PRIMARY KEY");
                break;
            }
            if (!norder) order_reversed = desc != c->layout.descending[c->layout.partition];
            else if ((desc != c->layout.descending[c->layout.partition + norder]) != order_reversed) {
                invalid(c, "unsupported order by relation");
                break;
            }
            order_cols[norder] = col;
            order_desc[norder] = desc;
            norder++;
            if (!take_punct(c, ",")) break;
        }
    }
    if (c->status == DB_OK && take(c, "per")) {
        col_t integer;
        expect(c, "partition");
        expect(c, "limit");
        memset(&integer, 0, sizeof(integer));
        describe_type(&integer, "int");
        integer.name = "[per_partition_limit]";
        per_partition = term_text(c, &integer);
    }
    if (c->status == DB_OK && take(c, "limit")) {
        /* A row count is a literal or a bare marker. */
        if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
            char named[64];
            if (cur(c)->kind == K_NAMED) marker_name(c, cur(c), named);
            limit = marker_tag(c, "int", cur(c)->kind == K_NAMED ? named : "[limit]");
            c->at++;
        } else if (cur(c)->kind == K_NUMBER) {
            limit = keep(c, c->src + cur(c)->at, cur(c)->len);
            c->at++;
        } else fail(c, "expected a row count");
    }
    allow = 0;
    if (c->status == DB_OK && take(c, "allow")) {
        expect(c, "filtering");
        allow = 1;
    }
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after SELECT");
    if (c->status == DB_OK && ann && (!limit || (limit[0] != '?' && strtol(limit, NULL, 10) > 1000)))
        invalid(c, "Use of ANN OF in an ORDER BY clause requires a LIMIT that is not greater than 1000");
    if (c->status == DB_OK && ann && (per_partition || distinct || ngroup))
        invalid(c, "ANN ordering is not supported with PER PARTITION LIMIT, DISTINCT or GROUP BY");
    /* Whether the query filters (Cassandra's rules, simplified). */
    filtering = 0;
    partition_eq = 1;
    partition_restricted = 0;
    for (i = 0; c->status == DB_OK && i < c->layout.partition; i++) {
        rel_t *r;
        r = key_rel(c, w, i);
        if (!r) partition_eq = 0;
        else {
            partition_restricted = 1;
            if (r->kind != R_EQ && r->kind != R_IN && r->kind != R_IN_MARK) {
                partition_eq = 0;
                filtering = 1;
            }
            if (r->kind != R_EQ) partition_eq = partition_eq == 1 ? 2 : partition_eq;
        }
    }
    if (partition_restricted && !partition_eq) filtering = 1;
    for (k = 0; c->status == DB_OK && k < w->count; k++) {
        rel_t *r;
        r = &w->rels[k];
        if (r->kind == R_TOKEN) {
            if (partition_restricted) invalid(c, "the partition key cannot be restricted by both a token and its "
                                              "columns");
            continue;
        }
        if (r->indexed) continue;
        if (r->kind == R_NEQ || r->kind == R_LIKE || r->kind == R_CONTAINS || r->kind == R_CONTAINS_KEY ||
            r->kind == R_ENTRY || (r->col && key_position(c, r->col) < 0)) {
            /* A regular column: answered by an index on it, or filtered. */
            if (r->kind == R_EQ && r->col) {
                size_t x;
                int indexed;
                indexed = 0;
                for (x = 0; x < ds_vec_size(&c->table->indexes); x++) {
                    const db_index_t *ix;
                    ix = *(const db_index_t *const *)ds_vec_at(&c->table->indexes, x);
                    if (ix->count >= 1 && ix->columns[0] == r->col->index) indexed = 1;
                }
                if (indexed) continue;
            }
            filtering = 1;
        }
    }
    if (c->status == DB_OK) {
        /* Clustering restrictions: a prefix by = or IN, the last may be a
         * slice; with the partition key restricted. */
        int gap;
        gap = 0;
        for (i = c->layout.partition; i < c->layout.count; i++) {
            rel_t *r;
            int tuple;
            r = key_rel(c, w, i);
            tuple = 0;
            for (k = 0; !r && k < w->count; k++)
                if (w->rels[k].kind == R_TUPLE && i >= w->rels[k].first && i <= w->rels[k].last)
                    tuple = i == w->rels[k].first ? 1 : 2;
            if (tuple == 2) continue;   /* The rest of a tuple already seen. */
            if (!r && !tuple) { gap = 1; continue; }
            if (gap) filtering = 1;
            if (!partition_eq) filtering = 1;
            if (tuple || (r && r->kind == R_SLICE)) gap = 1;
        }
    }
    if (c->status == DB_OK && filtering && !allow)
        invalid(c, "cannot execute this query as it might involve data filtering and thus may have unpredictable "
                "performance; to run it anyway, use ALLOW FILTERING");
    if (c->status == DB_OK && order_given && !partition_eq)
        invalid(c, "ORDER BY is only supported when the partition key is restricted by an EQ or an IN");
    if (c->status == DB_OK && distinct) {
        size_t keys;
        for (i = keys = 0; i < nsel; i++) {
            if (sel[i].col && sel[i].col->is_static) continue;
            if (!sel[i].col || !is_partition(c, sel[i].col)) {
                invalid(c, "SELECT DISTINCT queries must only request partition key columns and/or static columns "
                        "(not clustering columns)");
                break;
            }
            keys++;
        }
        if (c->status == DB_OK && keys != c->layout.partition)
            invalid(c, "SELECT DISTINCT queries must request all the partition key columns");
    }
    if (c->status != DB_OK) goto done;
    /* The SQL, and its columns' CQL types. SELECT JSON: one column, a
     * JSON object per row, its members in groups of 21 selectors (63
     * arguments). */
    put(c, "SELECT ");
    if (json) {
        db_sql_put(&c->columns, "text");
        put(c, "'{' || ");
    }
    for (i = 0; i < nsel; i++) {
        if (json) {
            char key[160];
            json_name(c, &sel[i], key);
            put(c, i % 21 ? ", " : i ? " || ', ' || cql_json_members(" : "cql_json_members(");
            db_sql_text_literal(&c->out, key, strlen(key));
            put(c, ", ");
        } else {
            if (i) db_sql_put(&c->columns, "\n");
            db_sql_put(&c->columns, sel[i].col ? col_full(sel[i].col) : sel[i].full ? sel[i].full : sel[i].type);
            if (i) put(c, ", ");
        }
        if (sel[i].col) {
            int grouped;
            grouped = 1;
            if (ngroup || (aggregates && !distinct)) {
                grouped = 0;
                for (k = 0; k < ngroup; k++) if (group_cols[k] == sel[i].col) grouped = 1;
            }
            if (!grouped) put(c, "ANY_VALUE(");
            put_col(c, sel[i].col);
            if (!grouped) put(c, ")");
            if (!json && (!grouped || sel[i].alias[0] || (c->keeps && key_position(c, sel[i].col) < 0))) {
                put(c, " AS ");
                put_ident(c, sel[i].alias[0] ? sel[i].alias : sel[i].col->name);
            }
        } else {
            int loose;
            /* A function of the columns beside aggregates: of any row. */
            loose = !sel[i].aggregate && (ngroup || (aggregates && !distinct));
            if (loose) put(c, "ANY_VALUE(");
            put(c, sel[i].sql);
            if (loose) put(c, ")");
            if (!json && sel[i].alias[0]) {
                put(c, " AS ");
                put_ident(c, sel[i].alias);
            }
        }
        if (json) {
            const char *type;
            type = sel[i].col ? col_full(sel[i].col) : sel[i].full ? sel[i].full : sel[i].type;
            put(c, ", ");
            db_sql_text_literal(&c->out, type, strlen(type));
            if (i % 21 == 20 || i + 1 == nsel) put(c, ")");
        }
    }
    if (json) put(c, nsel ? " || '}' AS \"[json]\"" : "'}' AS \"[json]\"");
    put(c, " FROM ");
    if (per_partition) {
        /* Ranked within each partition in the query's order. */
        put(c, "(SELECT ");
        for (i = 0; i < c->ncols; i++) {
            /* The system columns too: the query reads cells through them. */
            if (c->cols[i].hidden && !db_system_column_name(c->cols[i].name)) continue;
            put_ident(c, c->cols[i].name);
            put(c, ", ");
        }
        if (c->statics) put(c, "\"cql row times\", \"cql row expiry\", ");
        put(c, "ROW_NUMBER() OVER (PARTITION BY ");
        for (i = 0; i < c->layout.partition; i++) {
            if (i) put(c, ", ");
            put_ident(c, key_col(c, i)->name);
        }
        if (c->layout.partition < c->layout.count) {
            put(c, " ORDER BY ");
            for (i = c->layout.partition; i < c->layout.count; i++) {
                if (i > c->layout.partition) put(c, ", ");
                put_order_column(c, key_col(c, i), c->layout.descending[i] != order_reversed);
            }
        }
        put(c, ") AS \"cql rank\" FROM ");
        put_select_from(c, w);
        put(c, ") AS ");
        put_ident(c, c->name);
        put(c, " WHERE \"cql rank\" <= ");
        put(c, per_partition);
    } else put_select_from(c, w);
    if (distinct || ngroup) {
        size_t count;
        count = distinct ? c->layout.partition : ngroup;
        put(c, " GROUP BY ");
        for (i = 0; i < count; i++) {
            if (i) put(c, ", ");
            put_ident(c, key_col(c, i)->name);
        }
        put(c, " ORDER BY ");
        if (partition_eq != 1) {
            put_token(c, NULL);
            put(c, count > c->layout.partition ? ", " : "");
        }
        for (i = c->layout.partition; i < count; i++) {
            if (i > c->layout.partition) put(c, ", ");
            put_order_column(c, key_col(c, i), c->layout.descending[i]);
        }
        if (partition_eq == 1 && count == c->layout.partition) {
            c->out.size -= 10;
            c->out.data[c->out.size] = '\0';
        }
    } else if (!aggregates) {
        /* Token order, then each partition's clustering order. */
        int written;
        written = 0;
        if (ann) {
            put(c, " ORDER BY ");
            put_ident(c, ann_col->name);
            put(c, ann_metric == DB_VECTOR_COSINE ? " <=> " : ann_metric == DB_VECTOR_IP ? " <#> " :
                ann_metric == DB_VECTOR_L1 ? " <+> " : " <-> ");
            put(c, ann);
        } else if (order_given) {
            put(c, " ORDER BY ");
            for (i = 0; i < norder; i++) {
                if (i) put(c, ", ");
                put_order_column(c, order_cols[i], order_desc[i]);
            }
            written = 1;
        } else {
            if (partition_eq != 1) {
                put(c, " ORDER BY ");
                put_token(c, NULL);
                written = 1;
            }
            for (i = c->layout.partition; i < c->layout.count; i++) {
                put(c, written ? ", " : " ORDER BY ");
                written = 1;
                put_order_column(c, key_col(c, i), c->layout.descending[i]);
            }
        }
    }
    if (limit) {
        put(c, " LIMIT ");
        put(c, limit);
    }
    (void)star;
done:
    where_free(c, w);
    db_free(c->db, w);
    db_free(c->db, sel);
}

/* ---- indexes, drops, truncate, use ---------------------------------------- */

/* CREATE [CUSTOM] INDEX [IF NOT EXISTS] [name] ON [ks.]t (target) [USING
 * 'class' [WITH OPTIONS = {...}]]: SASI, SAI and the default are one
 * kind of index here. A column's index is an index of it; a collection's
 * elements (values(c), the default for a non-frozen collection, keys(m),
 * entries(m)) an index of the JSON array of their terms, which CONTAINS,
 * CONTAINS KEY and m[k] = v read (cql_terms, cql_functions.c); full(f), a
 * frozen collection's, an index of its whole value, for equality. */
static void create_index(cql_t *c)
{
    char name[64], what[16], similarity[32];
    int if_not, named, frozen, mode;
    col_t *col;
    if (take(c, "custom")) { /* SASI and SAI classes: one kind of index here. */ }
    expect(c, "index");
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    named = 0;
    if (!word(c, "on")) {
        if (!ident(c, name)) return;
        named = 1;
    }
    expect(c, "on");
    if (!table_ref(c, 1)) return;
    if (refuse_view(c, "Secondary indexes are not supported on materialized views")) return;
    expect_punct(c, "(");
    what[0] = '\0';
    if ((word(c, "keys") || word(c, "values") || word(c, "entries") || word(c, "full")) &&
        is_punct_at(c, c->at + 1, "(")) {
        strcpy(what, word(c, "keys") ? "keys" : word(c, "values") ? "values" : word(c, "entries") ? "entries" :
               "full");
        c->at += 2;
    }
    col = column_ref(c);
    if (!col) return;
    if (what[0]) expect_punct(c, ")");
    expect_punct(c, ")");
    similarity[0] = '\0';
    if (take(c, "using")) {
        if (cur(c)->kind == K_STRING) {
            /* Cassandra's storage-attached and SASI classes, by name or
             * alias. */
            static const char *const classes[] = {
                "storageattachedindex", "sai", "org.apache.cassandra.index.sai.storageattachedindex", "sasiindex",
                "org.apache.cassandra.index.sasi.sasiindex"
            };
            size_t size, k, known;
            char *given, lower[96];
            given = string_text(c, cur(c), &size);
            if (!given) return;
            for (k = 0; k < size && k + 1 < sizeof(lower); k++)
                lower[k] = (char)(given[k] >= 'A' && given[k] <= 'Z' ? given[k] + 32 : given[k]);
            lower[k] = '\0';
            for (known = 0, k = 0; k < sizeof(classes) / sizeof(classes[0]); k++)
                if (size < sizeof(lower) && !strcmp(lower, classes[k])) known = 1;
            if (!known) {
                char message[160];
                sprintf(message, "Unable to find custom indexer class '%.80s'", given);
                invalid(c, message);
                return;
            }
            c->at++;
        } else fail(c, "expected the index class");
        if (take(c, "with")) {
            expect(c, "options");
            expect_punct(c, "=");
            if (punct(c, "{")) {
                /* {'similarity_function': 'cosine'} for a vector; the rest
                 * is SAI's tuning, read and left. */
                while (cur(c)->kind != K_END && !punct(c, "}")) {
                    if (cur(c)->kind == K_STRING && is_punct_at(c, c->at + 1, ":") &&
                        c->tok[c->at + 2].kind == K_STRING) {
                        size_t size, k;
                        char *key, *value;
                        key = string_text(c, cur(c), &size);
                        value = string_text(c, &c->tok[c->at + 2], &size);
                        if (key && value && !strcmp(key, "similarity_function") && size < sizeof(similarity)) {
                            for (k = 0; k <= size; k++)
                                similarity[k] = (char)(value[k] >= 'A' && value[k] <= 'Z' ? value[k] + 32 : value[k]);
                        }
                        c->at += 3;
                        continue;
                    }
                    c->at++;
                }
                expect_punct(c, "}");
            }
        }
    }
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after CREATE INDEX");
    if (c->status != DB_OK) return;
    if (col->kind == 'v' && !numeric_vector(col)) {
        char message[200];
        sprintf(message, "SAI ANN indexes are only allowed on vector columns with float elements, and %.40s is "
                "%.60s", col->name, col->type);
        invalid(c, message);
        return;
    }
    if (col->kind == 'v') {
        /* A vector's: an HNSW graph by its similarity, cosine unless named. */
        const char *ops;
        ops = !similarity[0] || !strcmp(similarity, "cosine") ? "vector_cosine_ops" :
              !strcmp(similarity, "euclidean") ? "vector_l2_ops" : !strcmp(similarity, "dot_product") ?
              "vector_ip_ops" : NULL;
        if (!ops) {
            char message[160];
            sprintf(message, "Invalid similarity function %.40s: it is one of cosine, euclidean and dot_product",
                    similarity);
            invalid(c, message);
            return;
        }
        if (!named) {
            if (strlen(c->name) + strlen(col->name) + 5 > 57) {
                invalid(c, "name the index: the default name would be too long");
                return;
            }
            strcpy(name, c->name);
            strcat(name, "_");
            strcat(name, col->name);
            strcat(name, "_idx");
        }
        put(c, if_not ? "CREATE INDEX IF NOT EXISTS " : "CREATE INDEX ");
        put_ident(c, name);
        put(c, " ON ");
        put_table(c);
        put(c, " USING hnsw (");
        put_ident(c, col->name);
        put(c, " ");
        put(c, ops);
        put(c, ")");
        return;
    }
    /* What is indexed: Cassandra's rules for each target. */
    frozen = !strncmp(col->type, "frozen<", 7);
    mode = 0;
    if (col->kind == 'l' || col->kind == 's' || col->kind == 'm') {
        char message[320];
        if (!what[0]) strcpy(what, frozen ? "" : "values");
        if (frozen && strcmp(what, "full")) {
            sprintf(message, "Cannot create %.10s() index on frozen column %.60s. Frozen collections are immutable "
                    "and must be fully indexed by using the 'full(%.60s)' modifier", what[0] ? what : "values",
                    col->name, col->name);
            invalid(c, message);
            return;
        }
        if (!frozen && !strcmp(what, "full")) {
            invalid(c, "full() indexes can only be created on frozen collections");
            return;
        }
        if ((!strcmp(what, "keys") || !strcmp(what, "entries")) && col->kind != 'm') {
            sprintf(message, "Cannot create index on %.10s of column %.60s with non-map type", what, col->name);
            invalid(c, message);
            return;
        }
        if (!frozen) mode = (!strcmp(what, "keys") ? 2 : !strcmp(what, "entries") ? 3 : 1) + (col->full ? 4 : 0);
    } else if (what[0]) {
        char message[200];
        sprintf(message, "Cannot create %.10s() index on %.60s: it is not a collection", what, col->name);
        invalid(c, message);
        return;
    } else if (col->kind) {
        unsupported(c, "indexes on tuples and user types are not supported");
        return;
    }
    if (col->counter) {
        invalid(c, "Cannot create secondary index on a counter column");
        return;
    }
    if (key_position(c, col) >= 0 && c->layout.count == 1) {
        invalid(c, "Cannot create secondary index on the only partition key column");
        return;
    }
    {
        /* An index of the same target: one is enough. */
        size_t i;
        for (i = 0; i < ds_vec_size(&c->table->indexes); i++) {
            const db_index_t *ix;
            char column[64];
            int m;
            ix = *(const db_index_t *const *)ds_vec_at((ds_vec_t *)&c->table->indexes, i);
            if (mode ? !db_cql_index_target(c->table, ix, column, &m) || m != mode || strcmp(column, col->name) :
                ix->count != 1 || ix->columns[0] != col->index) continue;
            if (if_not) {
                put(c, "BEGIN ATOMIC END");
                return;
            }
            if (!named) {
                char message[200];
                sprintf(message, "Index %.60s is a duplicate of existing index %.60s",
                        ix->name ? db_bare_name(ix->name) : "", ix->name ? db_bare_name(ix->name) : "");
                invalid(c, message);
                return;
            }
        }
    }
    if (!named) {
        /* table_column_idx, then _1, _2 ... as Cassandra names another. */
        unsigned long n;
        if (strlen(c->name) + strlen(col->name) + 5 > 57) {
            invalid(c, "name the index: the default name would be too long");
            return;
        }
        for (n = 0; n < 1000; n++) {
            char made[200], qualified[300];
            db_table_t *owner;
            db_unique_t *unique;
            if (n) sprintf(made, "%.63s_%.63s_idx_%lu", c->name, col->name, n);
            else sprintf(made, "%.63s_%.63s_idx", c->name, col->name);
            qualified[0] = '\0';
            if (c->schema[0]) {
                strcpy(qualified, c->schema);
                strcat(qualified, ".");
            }
            strcat(qualified, made);
            unique = NULL;
            if (!db_index_named(c->db, qualified, &owner, &unique) && !unique) {
                strcpy(name, made);
                break;
            }
        }
    }
    put(c, if_not ? "CREATE INDEX IF NOT EXISTS " : "CREATE INDEX ");
    put_ident(c, name);
    put(c, " ON ");
    put_table(c);
    if (mode) {
        char number[16];
        sprintf(number, ", %d) AS JSONB))", mode);
        put(c, " USING GIN (CAST(cql_terms(");
        put_ident(c, col->name);
        put(c, number);
        return;
    }
    put(c, " (");
    put_ident(c, col->name);
    put(c, ")");
}

/* ---- user types -------------------------------------------------------------- */

/* [keyspace.]name of a user type: into c->schema, c->name and c->key, the
 * statement's "table" (DB_CQL_TABLE). */
static int type_ref(cql_t *c)
{
    char first[64], second[64];
    free_table(c);
    if (!ident(c, first)) return 0;
    if (take_punct(c, ".")) {
        if (!ident(c, second)) return 0;
        strcpy(c->schema, strcmp(first, "public") ? first : "");
        strcpy(c->name, second);
    } else {
        const char *schema;
        schema = db_name_schema(c->db);
        strcpy(c->schema, schema ? schema : "");
        strcpy(c->name, first);
    }
    if (c->schema[0]) sprintf(c->key, "%s.%s", c->schema, c->name);
    else strcpy(c->key, c->name);
    if (c->schema[0] && !db_schema_exists(c->db, c->schema, strlen(c->schema))) {
        char message[128];
        sprintf(message, "keyspace %.60s does not exist", c->schema);
        invalid(c, message);
        return 0;
    }
    return 1;
}

/* A field's or user type's name: letters, digits and _, so that a type's
 * text can spell it. */
static int plain_name(cql_t *c, const char *name, const char *what)
{
    const char *p;
    for (p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) {
            char message[160];
            sprintf(message, "%s names of letters, digits and _ only are supported", what);
            unsupported(c, message);
            return 0;
        }
    return 1;
}

/* A field's type in a user type: one this front end stores, frozen
 * where it is another user type, no counter. */
static int field_type(cql_t *c, char *type, size_t room)
{
    col_t col;
    if (!read_type(c, type, room, 0)) return 0;
    memset(&col, 0, sizeof(col));
    col.name = "field";
    if (!describe(c, &col, type)) return 0;
    if (col.counter) { invalid(c, "A user type cannot contain counters"); return 0; }
    if (col.kind == 'u' && strncmp(type, "frozen<", 7)) {
        invalid(c, "A user type cannot contain a non-frozen user type");
        return 0;
    }
    return 1;
}

/* The domain of a user type, with its fields' text. */
static void put_udt_check(cql_t *c, const char *fields, size_t n)
{
    put(c, "CONSTRAINT \"cql type\" CHECK (cql_udt(VALUE, ");
    db_sql_text_literal(&c->out, fields, n);
    put(c, "))");
}

static void put_type_domain(cql_t *c)
{
    char name[96];
    if (c->schema[0]) {
        put_ident(c, c->schema);
        put(c, ".");
    }
    sprintf(name, "%s%.63s", UDT_DOMAIN, c->name);
    put_ident(c, name);
}

/* CREATE TYPE [IF NOT EXISTS] [ks.]name (field type, ...): a domain over
 * TEXT whose check keeps the fields. */
static void create_type(cql_t *c)
{
    db_sql_text_t fields;
    char names[DB_CQL_PARTS][64];
    size_t n, i;
    int if_not;
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    if (!type_ref(c) || !plain_name(c, c->name, "type")) return;
    if (scalar_index(c->name) >= 0 || !strcmp(c->name, "list") || !strcmp(c->name, "set") ||
        !strcmp(c->name, "map") || !strcmp(c->name, "frozen") || !strcmp(c->name, "tuple") ||
        !strcmp(c->name, "udt") || !strcmp(c->name, "duration") || !strcmp(c->name, "vector")) {
        char message[128];
        sprintf(message, "%.60s is a reserved type name", c->name);
        invalid(c, message);
        return;
    }
    if (udt_fields(c, c->schema, c->name)) {
        if (if_not) {
            while (cur(c)->kind != K_END) c->at++;
            put(c, "BEGIN ATOMIC END");
            return;
        }
        {
            char message[160];
            sprintf(message, "A user type of name %.60s already exists", c->key);
            fail_at(c, "42710", DB_CONSTRAINT, offset_of(c), message);
            return;
        }
    }
    memset(&fields, 0, sizeof(fields));
    fields.db = c->db;
    n = 0;
    expect_punct(c, "(");
    while (c->status == DB_OK) {
        char type[CQL_TYPE];
        if (n == DB_CQL_PARTS - 2) { unsupported(c, "too many fields"); break; }
        if (!ident(c, names[n]) || !plain_name(c, names[n], "field")) break;
        for (i = 0; i < n && strcmp(names[i], names[n]); i++) {}
        if (i < n) {
            char message[160];
            sprintf(message, "Duplicate field name %.60s in type %.60s", names[n], c->name);
            invalid(c, message);
            break;
        }
        if (!field_type(c, type, sizeof(type))) break;
        if (n) db_sql_put(&fields, ", ");
        put_type_name(&fields, names[n]);
        db_sql_put(&fields, " ");
        db_sql_put(&fields, type);
        n++;
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, ")");
    if (c->status == DB_OK && !n) invalid(c, "a user type needs a field");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after CREATE TYPE");
    if (c->status == DB_OK && fields.failed) c->status = db_alloc_error(c->db);
    if (c->status == DB_OK) {
        put(c, "CREATE DOMAIN ");
        put_type_domain(c);
        put(c, " AS TEXT ");
        put_udt_check(c, fields.data, fields.size);
    }
    db_free(c->db, fields.data);
}

/* ALTER TYPE [ks.]name ADD field type | RENAME f TO g [AND ...]: the
 * domain's check again, with the fields' new text. Values keep their
 * fields by position, so neither touches them. */
static void alter_type(cql_t *c)
{
    const char *fields, *name, *type;
    db_sql_text_t b;
    size_t i;
    if (!type_ref(c)) return;
    fields = udt_fields(c, c->schema, c->name);
    if (!fields) {
        char message[160];
        sprintf(message, "No user type named %.60s exists.", c->key);
        invalid(c, message);
        return;
    }
    memset(&b, 0, sizeof(b));
    b.db = c->db;
    if (take(c, "add")) {
        char field[64], t[CQL_TYPE];
        if (!ident(c, field) || !plain_name(c, field, "field")) return;
        for (i = 0; udt_field(c, fields, i, &name, &type); i++)
            if (!strcmp(name, field)) {
                char message[220];
                sprintf(message, "Cannot add new field %.60s to type %.60s: a field of the same name already exists",
                        field, c->key);
                invalid(c, message);
                return;
            }
        if (i >= DB_CQL_PARTS - 2) { unsupported(c, "too many fields"); return; }
        if (!field_type(c, t, sizeof(t))) return;
        db_sql_put(&b, fields);
        db_sql_put(&b, ", ");
        put_type_name(&b, field);
        db_sql_put(&b, " ");
        db_sql_put(&b, t);
    } else if (take(c, "rename")) {
        char from[DB_CQL_PARTS][64], to[DB_CQL_PARTS][64];
        size_t n, k;
        n = 0;
        do {
            if (n == DB_CQL_PARTS) { unsupported(c, "too many renames"); return; }
            if (!ident(c, from[n])) return;
            expect(c, "to");
            if (!ident(c, to[n]) || !plain_name(c, to[n], "field")) return;
            n++;
        } while (c->status == DB_OK && take(c, "and"));
        if (c->status != DB_OK) return;
        for (k = 0; k < n; k++) {
            int found;
            found = 0;
            for (i = 0; udt_field(c, fields, i, &name, &type); i++) {
                if (!strcmp(name, from[k])) found = 1;
                else if (!strcmp(name, to[k])) found = -1;
                if (found < 0) break;
            }
            if (found <= 0) {
                char message[200];
                if (found < 0) sprintf(message, "Duplicate field name %.60s in type %.60s", to[k], c->key);
                else sprintf(message, "Unknown field %.60s in user type %.60s", from[k], c->key);
                invalid(c, message);
                return;
            }
        }
        for (i = 0; udt_field(c, fields, i, &name, &type); i++) {
            if (i) db_sql_put(&b, ", ");
            for (k = 0; k < n && strcmp(name, from[k]); k++) {}
            put_type_name(&b, k < n ? to[k] : name);
            db_sql_put(&b, " ");
            db_sql_put(&b, type);
        }
    } else if (take(c, "alter")) {
        invalid(c, "Altering of types is not allowed");
        return;
    } else {
        fail(c, "expected ADD or RENAME");
        return;
    }
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after ALTER TYPE");
    if (c->status == DB_OK && b.failed) c->status = db_alloc_error(c->db);
    if (c->status == DB_OK) {
        put(c, "BEGIN ATOMIC ALTER DOMAIN ");
        put_type_domain(c);
        put(c, " DROP CONSTRAINT \"cql type\"; ALTER DOMAIN ");
        put_type_domain(c);
        put(c, " ADD ");
        put_udt_check(c, b.data, b.size);
        put(c, "; END");
    }
    db_free(c->db, b.data);
}

/* Whether a type's text names the user type (as put_type_name spells it). */
static int type_mentions(const char *text, const char *name)
{
    const char *at;
    size_t n;
    n = strlen(name);
    for (at = strstr(text, name); at; at = strstr(at + 1, name)) {
        int before, after;
        before = at == text || at[-1] == '<' || at[-1] == ' ' || at[-1] == ',';
        after = !at[n] || at[n] == '>' || at[n] == ',' || at[n] == ' ';
        if (before && after) return 1;
    }
    return 0;
}

/* DROP TYPE [IF EXISTS] [ks.]name: refused while a table or another user
 * type of the keyspace uses it. */
static void drop_type(cql_t *c)
{
    db_sql_text_t spelled;
    size_t cursor;
    const void *key;
    void *entry;
    int if_exists;
    if_exists = take(c, "if") ? (expect(c, "exists"), 1) : 0;
    if (!type_ref(c)) return;
    if (!udt_fields(c, c->schema, c->name)) {
        if (if_exists) {
            put(c, "BEGIN ATOMIC END");
            return;
        }
        {
            char message[160];
            sprintf(message, "No user type named %.60s exists.", c->key);
            invalid(c, message);
            return;
        }
    }
    memset(&spelled, 0, sizeof(spelled));
    spelled.db = c->db;
    put_type_name(&spelled, c->name);
    if (spelled.failed) {
        c->status = db_alloc_error(c->db);
        return;
    }
    cursor = 0;
    while (c->status == DB_OK && ds_rh_map_next(&c->db->catalog, &cursor, &key, &entry)) {
        const db_table_t *t;
        size_t n, i;
        char message[220];
        t = *(const db_table_t *const *)entry;
        if (!t->name) continue;
        n = db_schema_length(t->name);
        if (n != strlen(c->schema) || (n && strncmp(t->name, c->schema, n))) continue;
        if (db_is_domain(t)) {
            const char *other, *bare;
            bare = db_bare_name(t->name);
            if (strncmp(bare, UDT_DOMAIN, strlen(UDT_DOMAIN)) || !strcmp(bare + strlen(UDT_DOMAIN), c->name))
                continue;
            other = strstr(t->view_text, UDT_CHECK);
            if (other && type_mentions(other, spelled.data)) {
                sprintf(message, "Cannot drop user type %.60s as it is still used by user type %.60s", c->key,
                        bare + strlen(UDT_DOMAIN));
                invalid(c, message);
            }
            continue;
        }
        if (t->view_text || t->info || t->sequence) continue;
        for (i = 0; i < ds_vec_size(&t->columns); i++) {
            const db_column_t *column;
            col_t col;
            column = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
            if (!column->domain) continue;
            memset(&col, 0, sizeof(col));
            column_type(c, column, &col);
            if (type_mentions(col.type, spelled.data)) {
                sprintf(message, "Cannot drop user type %.60s as it is still used by table %.60s", c->key, t->name);
                invalid(c, message);
                break;
            }
        }
    }
    db_free(c->db, spelled.data);
    if (c->status != DB_OK) return;
    put(c, "DROP DOMAIN ");
    put_type_domain(c);
}

static void create_routine(cql_t *c);
static void drop_routine(cql_t *c, int aggregate);

static void drop_statement(cql_t *c)
{
    int if_exists;
    if (take(c, "keyspace") || take(c, "schema")) {
        char name[64];
        if_exists = take(c, "if") ? (expect(c, "exists"), 1) : 0;
        if (!ident(c, name)) return;
        put(c, if_exists ? "DROP SCHEMA IF EXISTS " : "DROP SCHEMA ");
        put_ident(c, name);
        put(c, " CASCADE");
    } else if (take(c, "table") || take(c, "columnfamily")) {
        char views[200];
        if_exists = take(c, "if") ? (expect(c, "exists"), 1) : 0;
        if (!table_ref(c, !if_exists)) return;
        if (refuse_view(c, "Cannot use DROP TABLE on Materialized View")) return;
        if (c->table && views_of(c, views, sizeof(views))) {
            char message[300];
            sprintf(message, "Cannot drop table when materialized views still depend on it (%.200s)", views);
            invalid(c, message);
            return;
        }
        if (c->statics) {
            put(c, "BEGIN ATOMIC DROP TABLE ");
            put_static_name(c);
            put(c, "; ");
        }
        put(c, if_exists ? "DROP TABLE IF EXISTS " : "DROP TABLE ");
        put_table(c);
        if (c->statics) put(c, "; END");
    } else if (take(c, "index")) {
        db_table_t *owner;
        db_unique_t *unique;
        if_exists = take(c, "if") ? (expect(c, "exists"), 1) : 0;
        if (!table_ref(c, 0)) return;
        put(c, if_exists ? "DROP INDEX IF EXISTS " : "DROP INDEX ");
        put_table(c);
        /* The statement's table (DB_CQL_TABLE) is the index's. */
        if (!db_index_named(c->db, c->key, &owner, &unique) && !db_index_named(c->db, c->name, &owner, &unique))
            owner = NULL;
        if (owner && owner->name && strlen(owner->name) < sizeof(c->name)) {
            size_t n;
            n = db_schema_length(owner->name);
            if (n && n < sizeof(c->schema)) {
                memcpy(c->schema, owner->name, n);
                c->schema[n] = '\0';
                strcpy(c->name, owner->name + n + 1);
            } else {
                c->schema[0] = '\0';
                strcpy(c->name, owner->name);
            }
        } else c->name[0] = '\0';
    } else if (take(c, "type")) drop_type(c);
    else if (take(c, "materialized")) {
        expect(c, "view");
        if (c->status == DB_OK) drop_view(c);
    } else if (take(c, "function")) drop_routine(c, 0);
    else if (take(c, "aggregate")) drop_routine(c, 1);
    else unsupported(c, "this DROP is not supported");
}

/* ---- user-defined functions and aggregates ----------------------------------------- */

/* A CQL function is an SQL function of its keyspace named name(types),
 * whose body is the SQL/PSM cql_udf.c makes of its Java, its definition
 * in a comment first (cql_udf.c reads it back). An aggregate is an SQL
 * function of arrays of its arguments' values, which folds its state
 * function over them in order and gives the final function's value; a
 * call of it is a call of that with ARRAY_AGG of its arguments. */

/* The kind Java sees of a CQL type, its SQL type and its full spelling
 * (cql_udf.c's describe). */
static int udf_describe(void *user, const char *cql, char *sql, char *full)
{
    cql_t *c;
    col_t col;
    const char *t;
    c = (cql_t *)user;
    memset(&col, 0, sizeof(col));
    col.index = DB_NONE;
    col.name = "value";
    if (!describe(c, &col, cql)) {
        c->status = DB_OK;
        return 0;
    }
    if (strlen(col.sql) >= DB_CQL_TYPE_SIZE || strlen(col_full(&col)) >= 2 * DB_CQL_TYPE_SIZE) return 0;
    strcpy(sql, col.sql);
    strcpy(full, col_full(&col));
    if (col.full) {
        if (!strncmp(col.full, "udt<", 4) || !strncmp(col.full, "frozen<udt<", 11)) return 'U';
        if (!strncmp(col.full, "tuple<", 6) || !strncmp(col.full, "frozen<tuple<", 13)) return 'T';
        return col.kind == 'm' ? 'M' : col.kind == 's' ? 'S' : col.kind == 'l' ? 'L' : 0;
    }
    if (col.kind == 'l' || col.kind == 'v') return 'L';
    if (col.kind == 's') return 'S';
    if (col.kind == 'm') return 'M';
    t = col.type;
    if (!strcmp(t, "int") || !strcmp(t, "smallint") || !strcmp(t, "tinyint")) return 'i';
    if (!strcmp(t, "bigint") || !strcmp(t, "counter")) return 'l';
    if (!strcmp(t, "float")) return 'f';
    if (!strcmp(t, "double")) return 'd';
    if (!strcmp(t, "decimal")) return 'D';
    if (!strcmp(t, "varint")) return 'I';
    if (!strcmp(t, "boolean")) return 'z';
    if (!strcmp(t, "text") || !strcmp(t, "ascii") || !strcmp(t, "varchar") || !strcmp(t, "inet")) return 's';
    if (!strcmp(t, "uuid") || !strcmp(t, "timeuuid")) return 'u';
    if (!strcmp(t, "timestamp")) return 't';
    if (!strcmp(t, "date")) return 'a';
    if (!strcmp(t, "time")) return 'h';
    if (!strcmp(t, "blob")) return 'b';
    if (!strcmp(t, "duration")) return 'r';
    return 0;
}

/* A routine's SQL name: "keyspace"."name(types)", its keyspace's schema
 * left out for public. */
static void put_routine_name(cql_t *c, const char *keyspace, const char *name, char types[][CQL_TYPE],
                             size_t count)
{
    db_sql_text_t b;
    size_t i;
    memset(&b, 0, sizeof(b));
    b.db = c->db;
    db_sql_put(&b, name);
    db_sql_put(&b, "(");
    for (i = 0; i < count; i++) {
        if (i) db_sql_put(&b, ", ");
        db_sql_put(&b, types[i]);
    }
    db_sql_put(&b, ")");
    if (keyspace[0] && strcmp(keyspace, "public")) {
        put_ident(c, keyspace);
        put(c, ".");
    }
    if (b.failed) c->status = db_alloc_error(c->db);
    else put_ident(c, b.data);
    db_free(c->db, b.data);
}

/* The routine's text as Cassandra names it in a failure: ks.name[types]. */
static void routine_display(const char *keyspace, const char *name, char types[][CQL_TYPE], size_t count,
                            char *out, size_t room)
{
    size_t i, n;
    n = 0;
    out[0] = '\0';
    if (strlen(keyspace) + strlen(name) + 4 >= room) return;
    sprintf(out, "%s.%s[", keyspace[0] ? keyspace : "public", name);
    n = strlen(out);
    for (i = 0; i < count && n + strlen(types[i]) + 4 < room; i++) {
        if (i) strcpy(out + n, ", "), n += 2;
        strcpy(out + n, types[i]);
        n += strlen(types[i]);
    }
    strcpy(out + n, "]");
}

/* The keyspace and name of a routine at the cursor: [ks.]name. */
static int routine_ref(cql_t *c, char *keyspace, char *name)
{
    char first[64];
    const char *schema;
    if (!ident(c, first)) return 0;
    if (take_punct(c, ".")) {
        strcpy(keyspace, first);
        if (!ident(c, name)) return 0;
    } else {
        schema = db_name_schema(c->db);
        strcpy(keyspace, schema ? schema : "public");
        strcpy(name, first);
    }
    if (!keyspace[0]) strcpy(keyspace, "public");
    if (strcmp(keyspace, "public") && !db_schema_exists(c->db, keyspace, strlen(keyspace))) {
        char message[128];
        sprintf(message, "keyspace %.60s does not exist", keyspace);
        invalid(c, message);
        return 0;
    }
    if (!strcmp(keyspace, "system") || !strcmp(keyspace, "system_schema")) {
        invalid(c, "Cannot add functions to the system keyspaces");
        return 0;
    }
    /* The routine's types are its keyspace's. */
    if (strcmp(keyspace, "public")) strcpy(c->schema, keyspace);
    else c->schema[0] = '\0';
    /* The catalog decides what the statement means: prepared again
     * after any change of it. */
    c->db->cql_catalog = 1;
    return plain_name(c, name, "function");
}

/* The routine of keyspace, name (an aggregate or a function) and types,
 * among list; -1 for none. */
static long find_routine(const db_cql_udf_t *list, size_t n, const char *keyspace, const char *name, int aggregate,
                         char types[][CQL_TYPE], size_t count, int any_kind)
{
    size_t i, k;
    for (i = 0; i < n; i++) {
        if (strcmp(list[i].keyspace, keyspace) || strcmp(list[i].name, name) || list[i].count != count ||
            (!any_kind && list[i].aggregate != aggregate))
            continue;
        for (k = 0; k < count && !strcmp(list[i].types[k], types[k]); k++) {}
        if (k == count) return (long)i;
    }
    return -1;
}

static void json_member(db_sql_text_t *b, const char *key, const char *value)
{
    db_sql_put(b, ", ");
    db_cql_json_string(b, key, strlen(key));
    db_sql_put(b, ": ");
    if (value) db_cql_json_string(b, value, strlen(value));
    else db_sql_put(b, "null");
}

static void json_list(db_sql_text_t *b, const char *key, char items[][CQL_TYPE], size_t count)
{
    size_t i;
    db_sql_put(b, ", ");
    db_cql_json_string(b, key, strlen(key));
    db_sql_put(b, ": [");
    for (i = 0; i < count; i++) {
        if (i) db_sql_put(b, ", ");
        db_cql_json_string(b, items[i], strlen(items[i]));
    }
    db_sql_put(b, "]");
}

/* CREATE [OR REPLACE] FUNCTION | AGGREGATE [IF NOT EXISTS] ... */
/* What the protocol's schema change says of a function or aggregate made
 * (updated: one replaced) or dropped: DB_CQL_TABLE's lines are its
 * keyspace, its name, "UPDATED" or "", then its arguments' types. */
static void routine_changed(cql_t *c, const char *keyspace, const char *name, char types[][CQL_TYPE], size_t count,
                            int updated)
{
    db_sql_text_t b;
    size_t i;
    memset(&b, 0, sizeof(b));
    b.db = c->db;
    db_sql_put(&b, keyspace);
    db_sql_put(&b, "\n");
    db_sql_put(&b, name);
    db_sql_put(&b, updated ? "\nUPDATED" : "\n");
    for (i = 0; i < count; i++) {
        db_sql_put(&b, "\n");
        db_sql_put(&b, types[i]);
    }
    if (b.failed) {
        db_free(c->db, b.data);
        c->status = db_alloc_error(c->db);
        return;
    }
    db_free(c->db, c->routine);
    c->routine = b.data;
}

static void create_routine(cql_t *c)
{
    int or_replace, if_not, aggregate;
    char keyspace[64], name[64], display[512];
    char types[DB_CQL_UDF_ARGS][CQL_TYPE], names[DB_CQL_UDF_ARGS][CQL_TYPE];
    size_t count, i;
    db_cql_udf_t *list;
    size_t listed;
    long existing;
    or_replace = 0;
    if (take(c, "or")) {
        expect(c, "replace");
        or_replace = 1;
    }
    aggregate = take(c, "aggregate");
    if (!aggregate) expect(c, "function");
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    if (c->status != DB_OK || !routine_ref(c, keyspace, name)) return;
    if (or_replace && if_not) {
        invalid(c, "Cannot use both 'OR REPLACE' and 'IF NOT EXISTS' directives");
        return;
    }
    /* (name type, ...) for a function, (type, ...) for an aggregate. */
    expect_punct(c, "(");
    count = 0;
    while (c->status == DB_OK && !punct(c, ")")) {
        if (count == DB_CQL_UDF_ARGS) {
            unsupported(c, "too many arguments");
            return;
        }
        if (!aggregate && !ident(c, names[count])) return;
        if (!read_type(c, types[count], CQL_TYPE, 0)) return;
        if (!aggregate) {
            char sql[DB_CQL_TYPE_SIZE], full[2 * DB_CQL_TYPE_SIZE];
            for (i = 0; i < count && strcmp(names[i], names[count]); i++) {}
            if (i < count) {
                char message[320];
                sprintf(message, "Duplicate argument names for given function %.60s.%.60s with argument names %.60s",
                        keyspace, name, names[count]);
                invalid(c, message);
                return;
            }
            if (!udf_describe(c, types[count], sql, full)) {
                if (c->status == DB_OK) unsupported(c, "an argument of this type is not supported here");
                return;
            }
        }
        count++;
        if (!take_punct(c, ",")) break;
    }
    expect_punct(c, ")");
    if (c->status != DB_OK) return;
    routine_display(keyspace, name, types, count, display, sizeof(display));
    if ((c->status = db_cql_udfs(c->db, &list, &listed)) != DB_OK) return;
    existing = find_routine(list, listed, keyspace, name, aggregate, types, count, 1);
    if (existing >= 0 && list[existing].aggregate != aggregate) {
        char message[200];
        sprintf(message, aggregate ? "Aggregate '%.60s.%.60s' cannot replace a function" :
                "Function '%.60s.%.60s' cannot replace an aggregate", keyspace, name);
        db_cql_udfs_free(c->db, list, listed);
        invalid(c, message);
        return;
    }
    if (existing >= 0 && if_not) {
        db_cql_udfs_free(c->db, list, listed);
        while (cur(c)->kind != K_END) c->at++;
        put(c, "BEGIN ATOMIC END");
        return;
    }
    if (existing >= 0 && !or_replace) {
        char message[200];
        sprintf(message, "%s '%.60s.%.60s' already exists", aggregate ? "Aggregate" : "Function", keyspace, name);
        db_cql_udfs_free(c->db, list, listed);
        fail_at(c, "42723", DB_CONSTRAINT, offset_of(c), message);
        return;
    }
    if (!aggregate) {
        /* (CALLED | RETURNS NULL) ON NULL INPUT RETURNS type LANGUAGE java AS body */
        int called;
        char returns[CQL_TYPE], language[64], sql[DB_CQL_TYPE_SIZE], full[2 * DB_CQL_TYPE_SIZE], message[512];
        char *body, *psm, *arg_names[DB_CQL_UDF_ARGS], *arg_types[DB_CQL_UDF_ARGS];
        size_t size;
        db_sql_text_t meta;
        called = take(c, "called");
        if (!called) {
            expect(c, "returns");
            expect(c, "null");
        }
        expect(c, "on");
        expect(c, "null");
        expect(c, "input");
        expect(c, "returns");
        if (c->status != DB_OK || !read_type(c, returns, sizeof(returns), 0)) {
            db_cql_udfs_free(c->db, list, listed);
            return;
        }
        if (existing >= 0 && list[existing].called != called) {
            sprintf(message, "Function '%.60s.%.60s' must have %s directive", keyspace, name,
                    called ? "CALLED ON NULL INPUT" : "RETURNS NULL ON NULL INPUT");
            db_cql_udfs_free(c->db, list, listed);
            invalid(c, message);
            return;
        }
        if (existing >= 0 && strcmp(list[existing].returns, returns)) {
            sprintf(message, "Cannot replace function '%.60s.%.60s', the new return type %.60s is not compatible "
                    "with the return type %.60s of existing function", keyspace, name, returns,
                    list[existing].returns);
            db_cql_udfs_free(c->db, list, listed);
            invalid(c, message);
            return;
        }
        db_cql_udfs_free(c->db, list, listed);
        expect(c, "language");
        if (c->status != DB_OK || !ident(c, language)) return;
        if (strcmp(language, "java")) {
            invalid(c, "Currently only Java UDFs are available in Cassandra. For more information - CASSANDRA-18252 "
                    "and CASSANDRA-17281");
            return;
        }
        expect(c, "as");
        if (c->status != DB_OK) return;
        if (cur(c)->kind != K_STRING && cur(c)->kind != K_DOLLAR) {
            fail(c, "expected the function's body");
            return;
        }
        body = string_text(c, cur(c), &size);
        if (!body) return;
        c->at++;
        if (!at_end(c)) {
            fail(c, "unexpected text after CREATE FUNCTION");
            return;
        }
        if (!udf_describe(c, returns, sql, full)) {
            if (c->status == DB_OK) unsupported(c, "a result of this type is not supported here");
            return;
        }
        for (i = 0; i < count; i++) {
            arg_names[i] = names[i];
            arg_types[i] = types[i];
        }
        if (db_cql_udf_translate(c->db, display, body, size, count, arg_names, arg_types, returns, udf_describe, c,
                                 &psm, message, sizeof(message)) != DB_OK) {
            if (c->status == DB_OK) invalid(c, message[0] ? message : "Java source compilation failed");
            return;
        }
        put(c, or_replace ? "CREATE OR REPLACE FUNCTION " : "CREATE FUNCTION ");
        put_routine_name(c, keyspace, name, types, count);
        put(c, "(");
        for (i = 0; i < count; i++) {
            char arg_sql[DB_CQL_TYPE_SIZE], arg_full[2 * DB_CQL_TYPE_SIZE];
            udf_describe(c, types[i], arg_sql, arg_full);
            if (i) put(c, ", ");
            put_ident(c, names[i]);
            put(c, " ");
            put(c, arg_sql);
        }
        put(c, ") RETURNS ");
        put(c, sql);
        put(c, called ? " CALLED ON NULL INPUT" : " RETURNS NULL ON NULL INPUT");
        put(c, " LANGUAGE SQL BEGIN ATOMIC /*cql {");
        memset(&meta, 0, sizeof(meta));
        meta.db = c->db;
        db_cql_json_string(&meta, "kind", 4);
        db_sql_put(&meta, ": \"function\"");
        json_member(&meta, "keyspace", keyspace);
        json_member(&meta, "name", name);
        json_list(&meta, "names", names, count);
        json_list(&meta, "types", types, count);
        json_member(&meta, "returns", returns);
        db_sql_put(&meta, called ? ", \"called\": true" : ", \"called\": false");
        json_member(&meta, "language", "java");
        db_sql_put(&meta, ", ");
        db_cql_json_string(&meta, "body", 4);
        db_sql_put(&meta, ": ");
        db_cql_json_string(&meta, body, size);
        if (meta.failed) c->status = db_alloc_error(c->db);
        else db_sql_add(&c->out, meta.data, meta.size);
        db_free(c->db, meta.data);
        put(c, "}*/ ");
        put(c, psm);
        put(c, " END");
        db_free(c->db, psm);
        routine_changed(c, keyspace, name, types, count, existing >= 0);
        return;
    }
    {
        /* SFUNC f STYPE t [FINALFUNC g] [INITCOND term] */
        char sfunc[64], ffunc[64], stype[CQL_TYPE], returns[CQL_TYPE], message[400];
        char state_args[DB_CQL_UDF_ARGS][CQL_TYPE];
        char ssql[DB_CQL_TYPE_SIZE], sfull[2 * DB_CQL_TYPE_SIZE], rsql[DB_CQL_TYPE_SIZE], rfull[2 * DB_CQL_TYPE_SIZE];
        long sf, ff;
        char *initcond_sql, initcond_text[512];
        int state_called;
        db_sql_text_t meta;
        col_t state;
        initcond_sql = NULL;
        initcond_text[0] = '\0';
        ffunc[0] = '\0';
        expect(c, "sfunc");
        if (c->status != DB_OK || !ident(c, sfunc)) goto aggregate_done;
        expect(c, "stype");
        if (c->status != DB_OK || !read_type(c, stype, sizeof(stype), 0)) goto aggregate_done;
        if (take(c, "finalfunc") && !ident(c, ffunc)) goto aggregate_done;
        memset(&state, 0, sizeof(state));
        state.index = DB_NONE;
        state.name = "initcond";
        if (!describe(c, &state, stype)) goto aggregate_done;
        if (take(c, "initcond")) {
            db_sql_text_t saved;
            size_t from;
            from = c->at;
            capture_begin(c, &saved);
            term(c, &state);
            initcond_sql = capture_end(c, &saved);
            if (!initcond_sql) goto aggregate_done;
            selector_name(c, from, c->at, initcond_text);
        }
        if (c->status == DB_OK && !at_end(c)) {
            fail(c, "unexpected text after CREATE AGGREGATE");
            goto aggregate_done;
        }
        /* The state function takes the state, then the arguments. */
        strcpy(state_args[0], stype);
        for (i = 0; i < count && i + 1 < DB_CQL_UDF_ARGS; i++) strcpy(state_args[i + 1], types[i]);
        sf = find_routine(list, listed, keyspace, sfunc, 0, state_args, count + 1, 0);
        if (sf < 0) {
            char wanted[512];
            routine_display(keyspace, sfunc, state_args, count + 1, wanted, sizeof(wanted));
            wanted[strlen(wanted) - 1] = ')';
            *strchr(wanted, '[') = '(';
            sprintf(message, "State function %.300s doesn't exist", wanted);
            invalid(c, message);
            goto aggregate_done;
        }
        if (strcmp(list[sf].returns, stype)) {
            sprintf(message, "State function %.60s.%.60s return type must be the same as the first argument type - "
                    "check STYPE, argument and return types", keyspace, sfunc);
            invalid(c, message);
            goto aggregate_done;
        }
        state_called = list[sf].called;
        ff = -1;
        if (ffunc[0]) {
            ff = find_routine(list, listed, keyspace, ffunc, 0, state_args, 1, 0);
            if (ff < 0) {
                sprintf(message, "Final function %.60s.%.60s(%.100s) doesn't exist", keyspace, ffunc, stype);
                invalid(c, message);
                goto aggregate_done;
            }
        }
        strcpy(returns, ff >= 0 ? list[ff].returns : stype);
        if (existing >= 0 && strcmp(list[existing].returns, returns)) {
            sprintf(message, "Cannot replace aggregate '%.60s.%.60s', the new return type %.60s isn't compatible with "
                    "the return type %.60s of existing function", keyspace, name, returns, list[existing].returns);
            invalid(c, message);
            goto aggregate_done;
        }
        for (i = 0; i < count; i++) {
            char sql[DB_CQL_TYPE_SIZE], full[2 * DB_CQL_TYPE_SIZE];
            int kind;
            kind = udf_describe(c, types[i], sql, full);
            if (!kind || kind == 'L' || kind == 'S' || kind == 'M') {
                if (c->status == DB_OK) unsupported(c, "aggregates of collections are not supported here");
                goto aggregate_done;
            }
        }
        if (!udf_describe(c, stype, ssql, sfull) || !udf_describe(c, returns, rsql, rfull)) {
            if (c->status == DB_OK) unsupported(c, "an aggregate of this state is not supported here");
            goto aggregate_done;
        }
        put(c, or_replace ? "CREATE OR REPLACE FUNCTION " : "CREATE FUNCTION ");
        put_routine_name(c, keyspace, name, types, count);
        put(c, "(");
        for (i = 0; i < count; i++) {
            char sql[DB_CQL_TYPE_SIZE], full[2 * DB_CQL_TYPE_SIZE], arg[24];
            udf_describe(c, types[i], sql, full);
            if (i) put(c, ", ");
            sprintf(arg, "\"#a%lu\" ", (unsigned long)i + 1);
            put(c, arg);
            put(c, sql);
            put(c, " ARRAY");
        }
        put(c, ") RETURNS ");
        put(c, rsql);
        put(c, " CALLED ON NULL INPUT LANGUAGE SQL BEGIN ATOMIC /*cql {");
        memset(&meta, 0, sizeof(meta));
        meta.db = c->db;
        db_cql_json_string(&meta, "kind", 4);
        db_sql_put(&meta, ": \"aggregate\"");
        json_member(&meta, "keyspace", keyspace);
        json_member(&meta, "name", name);
        json_list(&meta, "types", types, count);
        json_member(&meta, "sfunc", sfunc);
        json_member(&meta, "stype", stype);
        json_member(&meta, "finalfunc", ffunc[0] ? ffunc : NULL);
        json_member(&meta, "initcond", initcond_text[0] ? initcond_text : NULL);
        json_member(&meta, "returns", returns);
        if (meta.failed) c->status = db_alloc_error(c->db);
        else db_sql_add(&c->out, meta.data, meta.size);
        db_free(c->db, meta.data);
        put(c, "}*/ DECLARE \"#state\" ");
        put(c, ssql);
        put(c, "; SET \"#state\" = ");
        put(c, initcond_sql ? initcond_sql : "NULL");
        put(c, "; FOR \"#r\" AS SELECT ");
        for (i = 0; i < count; i++) {
            char column[24];
            sprintf(column, "%s\"#e%lu\"", i ? ", " : "", (unsigned long)i + 1);
            put(c, column);
        }
        if (!count) put(c, "\"#o\"");
        put(c, " FROM UNNEST(");
        for (i = 0; i < count; i++) {
            char column[24];
            sprintf(column, "%s\"#a%lu\"", i ? ", " : "", (unsigned long)i + 1);
            put(c, column);
        }
        put(c, ") WITH ORDINALITY AS \"#t\"(");
        for (i = 0; i < count; i++) {
            char column[24];
            sprintf(column, "\"#e%lu\", ", (unsigned long)i + 1);
            put(c, column);
        }
        put(c, "\"#o\") ORDER BY \"#o\" DO ");
        if (!state_called) {
            /* RETURNS NULL ON NULL INPUT: a null leaves the state. */
            put(c, "IF \"#state\" IS NOT NULL");
            for (i = 0; i < count; i++) {
                char column[40];
                sprintf(column, " AND \"#e%lu\" IS NOT NULL", (unsigned long)i + 1);
                put(c, column);
            }
            put(c, " THEN ");
        }
        put(c, "SET \"#state\" = ");
        put_routine_name(c, keyspace, sfunc, state_args, count + 1);
        put(c, "(\"#state\"");
        for (i = 0; i < count; i++) {
            char column[24];
            sprintf(column, ", \"#e%lu\"", (unsigned long)i + 1);
            put(c, column);
        }
        put(c, "); ");
        if (!state_called) put(c, "END IF; ");
        put(c, "END FOR; RETURN ");
        if (ff >= 0) {
            put_routine_name(c, keyspace, ffunc, state_args, 1);
            put(c, "(\"#state\")");
        } else put(c, "\"#state\"");
        put(c, "; END");
        routine_changed(c, keyspace, name, types, count, existing >= 0);
    aggregate_done:
        db_cql_udfs_free(c->db, list, listed);
        return;
    }
}

/* DROP FUNCTION | AGGREGATE [IF EXISTS] [ks.]name [(types)] */
static void drop_routine(cql_t *c, int aggregate)
{
    int if_exists, typed;
    char keyspace[64], name[64], types[DB_CQL_UDF_ARGS][CQL_TYPE], message[700];
    size_t count, listed, i, matches;
    db_cql_udf_t *list;
    long found;
    if_exists = 0;
    if (take(c, "if")) {
        expect(c, "exists");
        if_exists = 1;
    }
    if (c->status != DB_OK || !routine_ref(c, keyspace, name)) return;
    count = 0;
    typed = take_punct(c, "(");
    while (typed && c->status == DB_OK && !punct(c, ")")) {
        if (count == DB_CQL_UDF_ARGS) {
            unsupported(c, "too many arguments");
            return;
        }
        if (!read_type(c, types[count], CQL_TYPE, 0)) return;
        count++;
        if (!take_punct(c, ",")) break;
    }
    if (typed) expect_punct(c, ")");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after DROP");
    if (c->status != DB_OK) return;
    if ((c->status = db_cql_udfs(c->db, &list, &listed)) != DB_OK) return;
    found = -1;
    if (typed) found = find_routine(list, listed, keyspace, name, aggregate, types, count, 0);
    else {
        for (matches = 0, i = 0; i < listed; i++)
            if (!strcmp(list[i].keyspace, keyspace) && !strcmp(list[i].name, name) && list[i].aggregate == aggregate) {
                found = (long)i;
                matches++;
            }
        if (matches > 1) {
            sprintf(message, "'DROP %s %.60s.%.60s' matches multiple function definitions; specify the argument types "
                    "by issuing a statement like 'DROP %s %.60s.%.60s (type, type, ...)'. Hint: use cqlsh 'DESCRIBE "
                    "%s %.60s.%.60s' command to find all overloads", aggregate ? "AGGREGATE" : "FUNCTION", keyspace,
                    name, aggregate ? "AGGREGATE" : "FUNCTION", keyspace, name, aggregate ? "AGGREGATE" : "FUNCTION",
                    keyspace, name);
            db_cql_udfs_free(c->db, list, listed);
            invalid(c, message);
            return;
        }
    }
    if (found < 0) {
        db_cql_udfs_free(c->db, list, listed);
        if (if_exists) {
            put(c, "BEGIN ATOMIC END");
            return;
        }
        sprintf(message, "%s '%.60s.%.60s' doesn't exist", aggregate ? "Aggregate" : "Function", keyspace, name);
        fail_at(c, "42883", DB_NOT_FOUND, offset_of(c), message);
        return;
    }
    if (!aggregate)
        for (i = 0; i < listed; i++) {
            /* An aggregate's state or final function stays while it does. */
            if (!list[i].aggregate || strcmp(list[i].keyspace, keyspace) ||
                (strcmp(list[i].state_func, name) && strcmp(list[i].final_func, name)))
                continue;
            if (!strcmp(list[i].state_func, name) && list[found].count != list[i].count + 1) continue;
            if (strcmp(list[i].state_func, name) && list[found].count != 1) continue;
            if (strcmp(list[found].types[0], list[i].state_type)) continue;
            sprintf(message, "Function '%.60s.%.60s' is still referenced by aggregate '%.60s.%.60s'", keyspace, name,
                    keyspace, list[i].name);
            db_cql_udfs_free(c->db, list, listed);
            invalid(c, message);
            return;
        }
    put(c, "DROP FUNCTION ");
    {
        char found_types[DB_CQL_UDF_ARGS][CQL_TYPE];
        for (i = 0; i < list[found].count; i++) strcpy(found_types[i], list[found].types[i]);
        put_routine_name(c, keyspace, name, found_types, list[found].count);
        routine_changed(c, keyspace, name, found_types, list[found].count, 0);
    }
    db_cql_udfs_free(c->db, list, listed);
}

/* A call of a function or aggregate CQL made: [ks.]name(args), at the
 * cursor's name; 0 when no routine has the name (the cursor kept). An
 * argument is typed by the routine's parameter; of overloads, the one
 * the arguments' types match. */
static int udf_call(cql_t *c)
{
    char keyspace[64], name[64], message[400];
    size_t mark, listed, i, k, count, depth, matches;
    db_cql_udf_t *list;
    long chosen;
    char *args[DB_CQL_UDF_ARGS], arg_types[DB_CQL_UDF_ARGS][CQL_TYPE];
    mark = c->at;
    if (!ident(c, name)) return 0;
    if (take_punct(c, ".")) {
        strcpy(keyspace, name);
        if (!ident(c, name)) return 0;
    } else {
        const char *schema;
        schema = db_name_schema(c->db);
        strcpy(keyspace, schema && schema[0] ? schema : "public");
    }
    if (!punct(c, "(")) {
        c->at = mark;
        return 0;
    }
    c->db->cql_catalog = 1;
    if ((c->status = db_cql_udfs(c->db, &list, &listed)) != DB_OK) return 1;
    /* The arguments' count, from the tokens. */
    count = 0;
    depth = 0;
    for (k = c->at + 1; k < c->count && c->tok[k].kind != K_END; k++) {
        if (is_punct_at(c, k, "(") || is_punct_at(c, k, "[") || is_punct_at(c, k, "{")) depth++;
        else if (is_punct_at(c, k, ")") || is_punct_at(c, k, "]") || is_punct_at(c, k, "}")) {
            if (!depth) break;
            depth--;
        } else if (!depth && is_punct_at(c, k, ",")) count++;
    }
    if (k > c->at + 1) count++;
    chosen = -1;
    for (matches = 0, i = 0; i < listed; i++)
        if (!strcmp(list[i].keyspace, keyspace) && !strcmp(list[i].name, name) && list[i].count == count) {
            chosen = (long)i;
            matches++;
        }
    if (!matches) {
        int named;
        for (named = 0, i = 0; i < listed; i++)
            if (!strcmp(list[i].keyspace, keyspace) && !strcmp(list[i].name, name)) named = 1;
        db_cql_udfs_free(c->db, list, listed);
        if (!named) {
            c->at = mark;
            return 0;
        }
        sprintf(message, "Invalid number of arguments in call to function %.60s.%.60s: none of its overloads takes "
                "%lu", keyspace, name, (unsigned long)count);
        invalid(c, message);
        return 1;
    }
    if (matches > 1) {
        /* The arguments' own types choose among the overloads. */
        size_t at;
        at = c->at;
        c->at++;
        for (k = 0; k < count && c->status == DB_OK; k++) {
            db_sql_text_t saved;
            capture_begin(c, &saved);
            term(c, NULL);
            strcpy(arg_types[k], c->last_type);
            (void)capture_end(c, &saved);
            if (k + 1 < count) expect_punct(c, ",");
        }
        c->at = at;
        if (c->status != DB_OK) {
            db_cql_udfs_free(c->db, list, listed);
            return 1;
        }
        chosen = -1;
        for (matches = 0, i = 0; i < listed; i++) {
            if (strcmp(list[i].keyspace, keyspace) || strcmp(list[i].name, name) || list[i].count != count) continue;
            for (k = 0; k < count && (!arg_types[k][0] || !strcmp(arg_types[k], list[i].types[k])); k++) {}
            if (k == count) {
                chosen = (long)i;
                matches++;
            }
        }
        if (matches != 1) {
            size_t n;
            n = (size_t)sprintf(message, "Ambiguous call to function %.60s.%.60s (can be matched by following "
                                "signatures: ", keyspace, name);
            for (i = 0; i < listed && n < 300; i++) {
                if (strcmp(list[i].keyspace, keyspace) || strcmp(list[i].name, name) || list[i].count != count)
                    continue;
                n += (size_t)sprintf(message + n, "%s%.40s.%.40s : (%.60s%s) -> %.40s", message[n - 1] == ' ' ? "" :
                                     ", ", keyspace, name, list[i].count ? list[i].types[0] : "",
                                     list[i].count > 1 ? ", ..." : "", list[i].returns);
            }
            if (n < 340) strcpy(message + n, "): use type casts to disambiguate");
            db_cql_udfs_free(c->db, list, listed);
            invalid(c, message);
            return 1;
        }
    }
    /* The call: its arguments typed by its parameters. */
    expect_punct(c, "(");
    for (k = 0; k < count && c->status == DB_OK; k++) {
        db_sql_text_t saved;
        col_t typed;
        memset(&typed, 0, sizeof(typed));
        typed.index = DB_NONE;
        typed.name = list[chosen].count && !list[chosen].aggregate ? list[chosen].names[k] : "value";
        if (!describe(c, &typed, list[chosen].types[k])) break;
        capture_begin(c, &saved);
        term(c, &typed);
        args[k] = capture_end(c, &saved);
        if (!args[k]) break;
        if (k + 1 < count) expect_punct(c, ",");
    }
    expect_punct(c, ")");
    if (c->status == DB_OK) {
        char types[DB_CQL_UDF_ARGS][CQL_TYPE];
        for (k = 0; k < count; k++) strcpy(types[k], list[chosen].types[k]);
        put_routine_name(c, keyspace, name, types, count);
        put(c, "(");
        for (k = 0; k < count; k++) {
            if (k) put(c, ", ");
            if (list[chosen].aggregate) put(c, "ARRAY_AGG(");
            put(c, args[k]);
            if (list[chosen].aggregate && c->table && c->layout.count) {
                /* Folded in the rows' order, as Cassandra reads them: by
                 * token, then each partition's clustering order. */
                size_t o;
                put(c, " ORDER BY ");
                put_token(c, NULL);
                for (o = c->layout.partition; o < c->layout.count; o++) {
                    put(c, ", ");
                    put_order_column(c, key_col(c, o), c->layout.descending[o]);
                }
            }
            if (list[chosen].aggregate) put(c, ")");
        }
        put(c, ")");
        set_type(c, list[chosen].returns);
        if (list[chosen].aggregate) c->last_aggregate = 1;
        if (!is_punct_at(c, mark + 1, ".") && c->udf_named < sizeof(c->udf_names) / sizeof(c->udf_names[0]))
            c->udf_names[c->udf_named++] = mark;
    }
    db_cql_udfs_free(c->db, list, listed);
    return 1;
}

/* ---- materialized views ------------------------------------------------------ */

/* The statement's table is a CQL materialized view: an incremental view of
 * one table made WITH (cql_view = ...), matview.c's registry. */
static int is_view(const cql_t *c)
{
    db_text_t base, where_clause;
    /* The answer is the catalog's: a view made or dropped prepares the
     * statement again. */
    c->db->cql_catalog = 1;
    return c->table && db_cql_view_of(c->db, c->key, &base, &where_clause);
}

/* A write, a TRUNCATE or an index of a view, refused as Cassandra does. */
static int refuse_view(cql_t *c, const char *message)
{
    if (c->status != DB_OK || !is_view(c)) return 0;
    invalid(c, message);
    return 1;
}

/* The views of the statement's table, "ks.{a, b}" into out, as Cassandra
 * names them; 0 when it has none. */
static int views_of(cql_t *c, char *out, size_t room)
{
    size_t i, n, at;
    db_text_t name, base, where_clause;
    int found;
    found = 0;
    at = 0;
    n = db_cql_view_count(c->db);
    for (i = 0; i < n; i++) {
        size_t bare;
        if (!db_cql_view_at(c->db, i, &name, &base, &where_clause) || base.size != strlen(c->key) ||
            memcmp(base.data, c->key, base.size)) continue;
        bare = db_schema_length(c->key) ? db_schema_length(c->key) + 1 : 0;
        if (!found) {
            const char *keyspace;
            keyspace = c->schema[0] ? c->schema : "public";
            if (strlen(keyspace) + 3 < room) {
                strcpy(out, keyspace);
                strcat(out, ".{");
                at = strlen(out);
            }
        } else if (at + 2 < room) {
            memcpy(out + at, ", ", 2);
            at += 2;
        }
        if (name.size > bare && at + name.size - bare + 2 < room) {
            memcpy(out + at, name.data + bare, name.size - bare);
            at += name.size - bare;
        }
        found = 1;
    }
    if (found && at + 2 <= room) {
        out[at++] = '}';
        out[at] = '\0';
    }
    return found;
}

/* CREATE MATERIALIZED VIEW [IF NOT EXISTS] [ks.]v AS SELECT * | columns
 * FROM [ks.]base WHERE relations PRIMARY KEY (...) [WITH options]: an
 * incremental materialized view (incremental.c) of the base's rows that
 * meet the relations, keyed by the view's primary key, and with their
 * write times and TTLs, so every write to the base (CQL's, SQL's, any)
 * keeps it in its own statement, and it reads as a CQL table does. */
static void create_view(cql_t *c)
{
    char vschema[64], vname[64], first[64], second[64], vkey[130], names[DB_MAX_COLUMNS][64];
    new_col_t *vcols;
    col_t *picked[DB_MAX_COLUMNS], *keyed[DB_MAX_COLUMNS];
    unsigned char not_null[DB_MAX_COLUMNS], descending[DB_MAX_COLUMNS];
    size_t nnames, npicked, nkey, partition, nv, i, k, key[DB_MAX_COLUMNS], others;
    db_sql_text_t where_sql, where_cql, list;
    char *comment;
    long ttl;
    int if_not, all;
    const char *current;
    if_not = 0;
    if (take(c, "if")) {
        expect(c, "not");
        expect(c, "exists");
        if_not = 1;
    }
    if (!ident(c, first)) return;
    current = db_name_schema(c->db);
    if (take_punct(c, ".")) {
        if (!ident(c, second)) return;
        strcpy(vschema, strcmp(first, "public") ? first : "");
        strcpy(vname, second);
    } else {
        strcpy(vschema, current ? current : "");
        strcpy(vname, first);
    }
    if (vschema[0]) sprintf(vkey, "%s.%s", vschema, vname);
    else strcpy(vkey, vname);
    expect(c, "as");
    expect(c, "select");
    if (c->status != DB_OK) return;
    nnames = 0;
    all = take_punct(c, "*");
    while (!all && c->status == DB_OK) {
        if (nnames == DB_MAX_COLUMNS) { unsupported(c, "too many columns"); return; }
        if (!ident(c, names[nnames])) return;
        if (punct(c, "(")) { invalid(c, "Cannot use function when defining a materialized view"); return; }
        if (word(c, "as")) { invalid(c, "Cannot use alias when defining a materialized view"); return; }
        nnames++;
        if (!take_punct(c, ",")) break;
    }
    expect(c, "from");
    if (c->status != DB_OK || !table_ref(c, 1)) return;
    if (strcmp(c->schema, vschema)) {
        invalid(c, "Cannot create a materialized view on a table in a separate keyspace");
        return;
    }
    if (is_view(c)) { invalid(c, "Materialized views cannot be created against other materialized views"); return; }
    for (i = 0; i < c->ncols; i++)
        if (c->cols[i].counter) { invalid(c, "Materialized views are not supported on counter tables"); return; }
    if (c->statics) {
        unsupported(c, "materialized views of tables with static columns are not supported");
        return;
    }
    {
        const char *k0;
        k0 = vkey;
        if (ds_rh_map_contains(&c->db->catalog, &k0) && !if_not) {
            char message[200];
            sprintf(message, "Cannot add already existing table \"%.60s\" to keyspace \"%.60s\"", vname,
                    vschema[0] ? vschema : "public");
            fail_at(c, "42P07", DB_CONSTRAINT, offset_of(c), message);
            return;
        }
    }
    npicked = 0;
    for (i = 0; i < nnames; i++) {
        col_t *col;
        col = find_col(c, names[i]);
        if (!col) {
            char message[160];
            sprintf(message, "Unknown column name detected in CREATE MATERIALIZED VIEW statement: %.60s", names[i]);
            invalid(c, message);
            return;
        }
        for (k = 0; k < npicked && picked[k] != col; k++) {}
        if (k == npicked) picked[npicked++] = col;
    }
    /* WHERE: IS NOT NULL on any column, comparisons and IN with literals. */
    memset(&where_sql, 0, sizeof(where_sql));
    where_sql.db = c->db;
    where_cql = where_sql;
    memset(not_null, 0, sizeof(not_null));
    expect(c, "where");
    while (c->status == DB_OK) {
        col_t *col;
        size_t from, at;
        char op[3];
        col = column_ref(c);
        if (!col) break;
        if (where_sql.size) {
            db_sql_put(&where_sql, " AND ");
            db_sql_put(&where_cql, " AND ");
        }
        put_ident_to(&where_sql, col->name);
        db_cql_put_name(&where_cql, col->name);
        if (take(c, "is")) {
            expect(c, "not");
            expect(c, "null");
            db_sql_put(&where_sql, " IS NOT NULL");
            db_sql_put(&where_cql, " IS NOT NULL");
            not_null[col->index] = 1;
        } else if (take(c, "in")) {
            expect_punct(c, "(");
            db_sql_put(&where_sql, " IN (");
            db_sql_put(&where_cql, " IN (");
            while (c->status == DB_OK) {
                char *t;
                if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
                    invalid(c, "Bind variables are not allowed in CREATE MATERIALIZED VIEW statements");
                    break;
                }
                from = c->at;
                t = term_text(c, col);
                if (!t) break;
                db_sql_put(&where_sql, t);
                at = c->tok[c->at - 1].at + c->tok[c->at - 1].len;
                db_sql_add(&where_cql, c->src + c->tok[from].at, at - c->tok[from].at);
                if (!take_punct(c, ",")) break;
                db_sql_put(&where_sql, ", ");
                db_sql_put(&where_cql, ", ");
            }
            expect_punct(c, ")");
            db_sql_put(&where_sql, ")");
            db_sql_put(&where_cql, ")");
        } else {
            char *t;
            op[0] = '\0';
            if (take_punct(c, "=")) strcpy(op, "=");
            else if (take_punct(c, "<=")) strcpy(op, "<=");
            else if (take_punct(c, ">=")) strcpy(op, ">=");
            else if (take_punct(c, "<")) strcpy(op, "<");
            else if (take_punct(c, ">")) strcpy(op, ">");
            else if (take_punct(c, "!=")) strcpy(op, "<>");
            if (!op[0]) { fail(c, "expected IS NOT NULL or a comparison"); break; }
            if (col->kind && strcmp(op, "=")) { invalid(c, "collections compare only for equality"); break; }
            if (cur(c)->kind == K_MARK || cur(c)->kind == K_NAMED) {
                invalid(c, "Bind variables are not allowed in CREATE MATERIALIZED VIEW statements");
                break;
            }
            db_sql_put(&where_sql, " ");
            db_sql_put(&where_sql, op);
            db_sql_put(&where_sql, " ");
            db_sql_put(&where_cql, " ");
            db_sql_put(&where_cql, strcmp(op, "<>") ? op : "!=");
            db_sql_put(&where_cql, " ");
            from = c->at;
            t = term_text(c, col);
            if (!t) break;
            db_sql_put(&where_sql, t);
            at = c->tok[c->at - 1].at + c->tok[c->at - 1].len;
            db_sql_add(&where_cql, c->src + c->tok[from].at, at - c->tok[from].at);
        }
        if (!take(c, "and")) break;
    }
    /* PRIMARY KEY ((a, b), c) or (a, c), of the base's columns. */
    nkey = partition = 0;
    expect(c, "primary");
    expect(c, "key");
    expect_punct(c, "(");
    if (c->status == DB_OK && take_punct(c, "(")) {
        while (c->status == DB_OK) {
            col_t *col;
            col = column_ref(c);
            if (!col) break;
            if (nkey == DB_MAX_COLUMNS) { unsupported(c, "too many columns"); break; }
            keyed[nkey++] = col;
            if (!take_punct(c, ",")) break;
        }
        expect_punct(c, ")");
        partition = nkey;
    }
    while (c->status == DB_OK && !punct(c, ")")) {
        col_t *col;
        if (nkey && !take_punct(c, ",") && partition) { expect_punct(c, ","); break; }
        col = column_ref(c);
        if (!col) break;
        if (nkey == DB_MAX_COLUMNS) { unsupported(c, "too many columns"); break; }
        keyed[nkey++] = col;
        if (!partition) partition = 1;
    }
    expect_punct(c, ")");
    if (c->status == DB_OK && !nkey) invalid(c, "a materialized view needs a PRIMARY KEY");
    others = 0;
    for (i = 0; c->status == DB_OK && i < nkey; i++) {
        char message[200];
        for (k = 0; k < i; k++)
            if (keyed[k] == keyed[i]) invalid(c, "a column is in the PRIMARY KEY twice");
        if (keyed[i]->kind && strncmp(keyed[i]->type, "frozen<", 7))
            invalid(c, "a PRIMARY KEY column cannot be a non-frozen collection");
        if (keyed[i]->full) unsupported(c, "tuples and user types cannot be part of the PRIMARY KEY here");
        if (key_position(c, keyed[i]) < 0) others++;
        if (c->status == DB_OK && !not_null[keyed[i]->index]) {
            sprintf(message, "Primary key column '%.60s' is required to be filtered by 'IS NOT NULL'", keyed[i]->name);
            invalid(c, message);
        }
    }
    if (c->status == DB_OK && others > 1) {
        char message[300];
        size_t at;
        strcpy(message, "Cannot include more than one non-primary key column in materialized view primary key (got ");
        at = strlen(message);
        for (i = 0, k = 0; i < nkey && at + 70 < sizeof(message); i++) {
            if (key_position(c, keyed[i]) >= 0) continue;
            if (k++) { strcpy(message + at, ", "); at += 2; }
            sprintf(message + at, "%.60s", keyed[i]->name);
            at = strlen(message);
        }
        strcpy(message + at, ")");
        invalid(c, message);
    }
    for (i = 0; c->status == DB_OK && i < c->layout.count; i++) {
        col_t *col;
        col = &c->cols[c->layout.columns[i]];
        for (k = 0; k < nkey && keyed[k] != col; k++) {}
        if (k == nkey) {
            char message[300];
            sprintf(message, "Cannot create materialized view %.60s without primary key columns %.60s from base %.60s",
                    vname, col->name, c->name);
            invalid(c, message);
        }
    }
    if (c->status != DB_OK) {
        db_free(c->db, where_sql.data);
        db_free(c->db, where_cql.data);
        return;
    }
    /* The view's columns: its key's, then the others it selects. */
    vcols = (new_col_t *)db_alloc(c->db, DB_MAX_COLUMNS * sizeof(new_col_t));
    if (!vcols) {
        db_free(c->db, where_sql.data);
        db_free(c->db, where_cql.data);
        c->status = db_alloc_error(c->db);
        return;
    }
    nv = 0;
    for (i = 0; i < nkey; i++) {
        strcpy(vcols[nv].name, keyed[i]->name);
        vcols[nv].col = *keyed[i];
        key[i] = nv++;
    }
    for (i = 0; i < c->ncols; i++) {
        col_t *col;
        col = &c->cols[i];
        if (col->hidden) continue;
        for (k = 0; k < nkey && keyed[k] != col; k++) {}
        if (k < nkey) continue;
        if (!all) {
            for (k = 0; k < npicked && picked[k] != col; k++) {}
            if (k == npicked) continue;
        }
        strcpy(vcols[nv].name, col->name);
        vcols[nv].col = *col;
        nv++;
    }
    memset(descending, 0, sizeof(descending));
    table_options(c, vcols, nv, key, nkey, partition, descending, &comment, &ttl);
    if (c->status == DB_OK && ttl > 0)
        invalid(c, "Cannot set default_time_to_live for a materialized view. Data in a materialized view always "
                "expire at the same time than the corresponding data in the parent table.");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after CREATE MATERIALIZED VIEW");
    if (c->status != DB_OK || where_sql.failed || where_cql.failed) {
        if (c->status == DB_OK) c->status = db_alloc_error(c->db);
        db_free(c->db, vcols);
        db_free(c->db, where_sql.data);
        db_free(c->db, where_cql.data);
        return;
    }
    put(c, "BEGIN ATOMIC ");
    put(c, if_not ? "CREATE INCREMENTAL MATERIALIZED VIEW IF NOT EXISTS " : "CREATE INCREMENTAL MATERIALIZED VIEW ");
    if (vschema[0]) {
        put_ident(c, vschema);
        put(c, ".");
    }
    put_ident(c, vname);
    put(c, " WITH (primary_key = ");
    memset(&list, 0, sizeof(list));
    list.db = c->db;
    db_sql_add(&list, "(", 1);
    for (i = 0; i < nkey; i++) {
        if (i) db_sql_add(&list, ", ", 2);
        put_ident_to(&list, vcols[i].name);
    }
    db_sql_add(&list, ")", 1);
    db_sql_quoted(&c->out, list.failed ? "" : list.data, '\'');
    list.size = 0;
    db_sql_add(&list, "(", 1);
    for (i = 0; i < partition; i++) {
        if (i) db_sql_add(&list, ", ", 2);
        put_ident_to(&list, vcols[i].name);
    }
    db_sql_add(&list, ")", 1);
    put(c, ", partition_key = ");
    db_sql_quoted(&c->out, list.failed ? "" : list.data, '\'');
    if (partition < nkey) {
        list.size = 0;
        db_sql_add(&list, "(", 1);
        for (i = partition; i < nkey; i++) {
            if (i > partition) db_sql_add(&list, ", ", 2);
            put_ident_to(&list, vcols[i].name);
            db_sql_put(&list, descending[i] ? " DESC" : " ASC");
        }
        db_sql_add(&list, ")", 1);
        put(c, ", clustering_order = ");
        db_sql_quoted(&c->out, list.failed ? "" : list.data, '\'');
    }
    put(c, ", cql_view = ");
    db_sql_quoted(&c->out, where_cql.data, '\'');
    put(c, ") AS SELECT ");
    for (i = 0; i < nv; i++) {
        if (i) put(c, ", ");
        put_ident(c, vcols[i].name);
    }
    if (c->keeps) put(c, ", \".cql\", \".ttl\"");
    put(c, " FROM ");
    put_table(c);
    put(c, " WHERE ");
    put(c, where_sql.data);
    put(c, "; ");
    if (partition < nkey) {
        /* Rows are read by partition, as a table's (create_table). */
        char index[100];
        sprintf(index, "%.48s_partition_key", vname);
        put(c, if_not ? "CREATE INDEX IF NOT EXISTS " : "CREATE INDEX ");
        put_ident(c, index);
        put(c, " ON ");
        if (vschema[0]) {
            put_ident(c, vschema);
            put(c, ".");
        }
        put_ident(c, vname);
        put(c, " (");
        for (i = 0; i < partition; i++) {
            if (i) put(c, ", ");
            put_ident(c, vcols[i].name);
        }
        put(c, "); ");
    }
    put(c, "END");
    if (list.failed) c->status = db_alloc_error(c->db);
    db_free(c->db, list.data);
    db_free(c->db, vcols);
    db_free(c->db, where_sql.data);
    db_free(c->db, where_cql.data);
    /* The statement's table (DB_CQL_TABLE) is the view. */
    free_table(c);
    strcpy(c->schema, vschema);
    strcpy(c->name, vname);
    strcpy(c->key, vkey);
}

/* ALTER MATERIALIZED VIEW [ks.]v WITH options: their values are kept by
 * none of the view's rows, so the view must exist and the options read;
 * a default TTL is refused, as Cassandra refuses it. */
static void alter_view(cql_t *c)
{
    new_col_t *none;
    unsigned char descending[1];
    size_t key[1];
    char *comment;
    long ttl;
    if (!table_ref(c, 0)) return;
    if (!is_view(c)) {
        char message[200];
        sprintf(message, "Materialized view '%.60s' doesn't exist", c->name);
        invalid(c, message);
        return;
    }
    if (!word(c, "with")) { fail(c, "expected WITH"); return; }
    none = NULL;
    descending[0] = 0;
    key[0] = 0;
    if (word(c, "with") && is_word_at(c, c->at + 1, "clustering")) {
        invalid(c, "Cannot change the clustering order of a materialized view");
        return;
    }
    table_options(c, none, 0, key, 0, 0, descending, &comment, &ttl);
    if (c->status == DB_OK && ttl > 0)
        invalid(c, "Cannot set or alter default_time_to_live for a materialized view. Data in a materialized view "
                "always expire at the same time than the corresponding data in the parent table.");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after ALTER MATERIALIZED VIEW");
    if (c->status == DB_OK) put(c, "BEGIN ATOMIC END");
}

/* DROP MATERIALIZED VIEW [IF EXISTS] [ks.]v. */
static void drop_view(cql_t *c)
{
    int if_exists;
    if_exists = take(c, "if") ? (expect(c, "exists"), 1) : 0;
    if (!table_ref(c, 0)) return;
    if (!is_view(c)) {
        if (if_exists && !c->table) {
            put(c, "BEGIN ATOMIC END");
            return;
        }
        {
            char message[200];
            sprintf(message, "Materialized view '%.60s' doesn't exist", c->name);
            invalid(c, message);
        }
        return;
    }
    put(c, "DROP MATERIALIZED VIEW ");
    put_table(c);
}

/* ---- statements -------------------------------------------------------------- */

static void statement(cql_t *c);

static void batch_statement(cql_t *c)
{
    size_t n;
    if (take(c, "unlogged") || take(c, "logged") || take(c, "counter")) {}
    expect(c, "batch");
    using_clause(c);
    if (c->status == DB_OK && c->using_ttl)
        invalid(c, "a BATCH takes USING TIMESTAMP only: give its statements the TTL");
    if (c->status == DB_OK && c->using_ts && strstr(c->using_ts, "?/*cql:"))
        unsupported(c, "a bind marker for a BATCH's timestamp is not supported");
    put(c, "BEGIN ATOMIC ");
    c->in_batch = 1;
    n = 0;
    while (c->status == DB_OK && !word(c, "apply")) {
        if (!word(c, "insert") && !word(c, "update") && !word(c, "delete")) {
            fail(c, "a BATCH holds INSERT, UPDATE and DELETE statements");
            break;
        }
        /* Each statement up to the next ; or statement word. */
        {
            size_t start, end, depth;
            cql_t inner;
            start = c->at;
            depth = 0;
            for (end = c->at + 1; end < c->count; end++) {
                if (is_punct_at(c, end, "(") || is_punct_at(c, end, "[") || is_punct_at(c, end, "{")) depth++;
                else if (is_punct_at(c, end, ")") || is_punct_at(c, end, "]") || is_punct_at(c, end, "}")) {
                    if (depth) depth--;
                }
                if (depth) continue;
                if (is_punct_at(c, end, ";") || c->tok[end].kind == K_END || is_word_at(c, end, "apply") ||
                    is_word_at(c, end, "insert") || is_word_at(c, end, "delete") ||
                    (is_word_at(c, end, "update") && !is_word_at(c, end - 1, "on")))
                    break;
            }
            memset(&inner, 0, sizeof(inner));
            inner.db = c->db;
            inner.src = c->src;
            inner.size = c->tok[end].at;
            inner.tok = c->tok;
            inner.count = end + 1;
            inner.at = start;
            inner.in_batch = 1;
            inner.batch_ts = c->using_ts;
            inner.out.db = c->db;
            /* The batch's markers, numbered across its statements: one
             * repeated in a statement written as several is one parameter. */
            inner.marker_names = c->marker_names;
            inner.marker_count = c->marker_count;
            inner.marker_room = c->marker_room;
            /* The inner statement sees K_END at its end. */
            {
                token_t saved_token;
                saved_token = c->tok[end];
                c->tok[end].kind = K_END;
                statement(&inner);
                c->tok[end] = saved_token;
            }
            {
                size_t k, first;
                first = c->marker_count;
                c->marker_names = inner.marker_names;
                c->marker_count = inner.marker_count;
                c->marker_room = inner.marker_room;
                /* The names the statement kept, kept by the batch. */
                for (k = first; k < c->marker_count; k++) {
                    c->marker_names[k] = keep(c, c->marker_names[k], strlen(c->marker_names[k]));
                    if (!c->marker_names[k]) c->marker_names[k] = "";
                }
            }
            if (inner.status == DB_OK && inner.out.failed) inner.status = db_alloc_error(c->db);
            if (inner.status != DB_OK) c->status = inner.status;
            else {
                put_n(c, inner.out.data ? inner.out.data : "", inner.out.size);
                put(c, "; ");
            }
            db_free(c->db, inner.out.data);
            {
                size_t i;
                for (i = 0; i < inner.kept_count; i++) db_free(c->db, inner.kept[i]);
                db_free(c->db, inner.kept);
            }
            free_table(&inner);
            c->at = end;
            take_punct(c, ";");
            n++;
        }
    }
    expect(c, "apply");
    expect(c, "batch");
    put(c, "END");
    if (c->status == DB_OK && !n) invalid(c, "an empty BATCH");
}

static void statement(cql_t *c)
{
    if (take(c, "select")) select_statement(c);
    else if (take(c, "insert")) insert_statement(c);
    else if (take(c, "update")) update_statement(c);
    else if (take(c, "delete")) delete_statement(c);
    else if (word(c, "begin")) {
        c->at++;
        batch_statement(c);
    } else if (take(c, "use")) {
        char name[64];
        if (!ident(c, name)) return;
        if (strcmp(name, "public") && !db_schema_exists(c->db, name, strlen(name))) {
            char message[128];
            sprintf(message, "keyspace '%.60s' does not exist", name);
            invalid(c, message);
            return;
        }
        put(c, "SET SCHEMA ");
        db_sql_text_literal(&c->out, name, strlen(name));
    } else if (take(c, "create")) {
        if (take(c, "keyspace") || take(c, "schema")) create_keyspace(c);
        else if (take(c, "table") || take(c, "columnfamily")) create_table(c);
        else if (word(c, "index") || word(c, "custom")) create_index(c);
        else if (take(c, "type")) create_type(c);
        else if (take(c, "materialized")) {
            expect(c, "view");
            if (c->status == DB_OK) create_view(c);
        } else if (word(c, "or") || word(c, "function") || word(c, "aggregate")) create_routine(c);
        else unsupported(c, "this CREATE is not supported: triggers and roles are not");
    } else if (take(c, "alter")) {
        if (take(c, "keyspace") || take(c, "schema")) {
            char name[64];
            if (!ident(c, name)) return;
            if (strcmp(name, "public") && !db_schema_exists(c->db, name, strlen(name))) {
                char message[128];
                sprintf(message, "keyspace '%.60s' does not exist", name);
                invalid(c, message);
                return;
            }
            keyspace_options(c);
            put(c, "BEGIN ATOMIC END");
        } else if (take(c, "table") || take(c, "columnfamily")) alter_table(c);
        else if (take(c, "type")) alter_type(c);
        else if (take(c, "materialized")) {
            expect(c, "view");
            if (c->status == DB_OK) alter_view(c);
        } else unsupported(c, "this ALTER is not supported");
    } else if (take(c, "drop")) drop_statement(c);
    else if (take(c, "describe") || take(c, "desc")) describe_statement(c);
    else if (take(c, "truncate")) {
        if (!take(c, "table")) take(c, "columnfamily");
        if (!table_ref(c, 1)) return;
        if (refuse_view(c, "Cannot TRUNCATE materialized view directly; must truncate base table instead")) return;
        if (c->statics) {
            put(c, "BEGIN ATOMIC TRUNCATE TABLE ");
            put_static_name(c);
            put(c, "; ");
        }
        put(c, "TRUNCATE TABLE ");
        put_table(c);
        if (c->statics) put(c, "; END");
    } else fail(c, "expected a CQL statement");
    if (c->status == DB_OK && !at_end(c)) fail(c, "unexpected text after the statement");
}

/* The markers' tags out of the SQL: their types and names, the result's
 * columns (none for EXPLAIN's) and the statement's table into
 * db->cql_info, for db_cql_info. */
static db_status_t take_markers(cql_t *c, int explain)
{
    db_sql_text_t types, names;
    char *sql;
    size_t i, k, n;
    int markers, named;
    unsigned char *seen;
    for (i = 0; i < 4; i++) {
        db_free(c->db, c->db->cql_info[i]);
        c->db->cql_info[i] = NULL;
    }
    memset(&types, 0, sizeof(types));
    types.db = c->db;
    names = types;
    sql = c->out.data;
    n = c->out.size;
    markers = 0;
    named = 0;
    seen = NULL;
    if (sql && c->marker_count) {
        /* A marker the SQL holds more than once (a statement written as
         * several, a table's static columns' among them): each becomes
         * $cqlN, one parameter wherever it is, in the order the markers
         * first appear (put_prelude puts them in the statement's order). */
        seen = (unsigned char *)db_alloc(c->db, c->marker_count);
        if (!seen) return db_alloc_error(c->db);
        memset(seen, 0, c->marker_count);
        for (i = 0; i + 7 <= n; i++) {
            size_t end, hash;
            unsigned long number;
            if (sql[i] != '?' || memcmp(sql + i + 1, "/*cql:", 6)) continue;
            for (end = i + 7; end + 1 < n && !(sql[end] == '*' && sql[end + 1] == '/'); end++) {}
            for (hash = end; hash > i + 7 && sql[hash - 1] != '#'; hash--) {}
            if (hash <= i + 7) continue;
            number = strtoul(sql + hash, NULL, 10);
            if (number < c->marker_count && seen[number]++) named = 1;
        }
        memset(seen, 0, c->marker_count);
    }
    for (i = 0, k = 0; sql && i < n; ) {
        if (sql[i] == '\'' || sql[i] == '"') {
            /* A literal or a name, its doubled quotes included; E'..'
             * escapes with backslashes. */
            char quote;
            int escapes;
            quote = sql[i];
            escapes = quote == '\'' && i > 0 && (sql[i - 1] == 'E' || sql[i - 1] == 'e');
            sql[k++] = sql[i++];
            while (i < n) {
                if (escapes && sql[i] == '\\' && i + 1 < n) {
                    sql[k++] = sql[i++];
                    sql[k++] = sql[i++];
                    continue;
                }
                if (sql[i] == quote) {
                    if (i + 1 < n && sql[i + 1] == quote) {
                        sql[k++] = sql[i++];
                        sql[k++] = sql[i++];
                        continue;
                    }
                    break;
                }
                sql[k++] = sql[i++];
            }
            if (i < n) sql[k++] = sql[i++];
        } else if (sql[i] == '?' && i + 7 <= n && !memcmp(sql + i + 1, "/*cql:", 6)) {
            size_t end, hash;
            unsigned long number;
            int first;
            for (end = i + 7; end + 1 < n && !(sql[end] == '*' && sql[end + 1] == '/'); end++) {}
            for (hash = end; hash > i + 7 && sql[hash - 1] != '#'; hash--) {}
            number = hash > i + 7 ? strtoul(sql + hash, NULL, 10) : (unsigned long)-1;
            /* Seen already: the same parameter, no line of its own. */
            first = !named || number >= c->marker_count || !seen[number]++;
            if (first) {
                if (markers++) {
                    db_sql_put(&types, "\n");
                    db_sql_put(&names, "\n");
                }
                if (hash > i + 7) {
                    db_sql_add(&types, sql + i + 7, hash - 1 - (i + 7));
                    if (number < c->marker_count) db_sql_put(&names, c->marker_names[number]);
                } else db_sql_add(&types, sql + i + 7, end - (i + 7));
            }
            if (named && number < c->marker_count) {
                /* $cqlN is never longer than the tag it replaces. */
                char mark[32];
                sprintf(mark, "$cql%lu", number);
                memcpy(sql + k, mark, strlen(mark));
                k += strlen(mark);
            } else sql[k++] = '?';
            i = end + 2;
        } else sql[k++] = sql[i++];
    }
    db_free(c->db, seen);
    if (sql) {
        sql[k] = '\0';
        c->out.size = k;
    }
    if (types.failed || names.failed) {
        db_free(c->db, types.data);
        db_free(c->db, names.data);
        return db_alloc_error(c->db);
    }
    if (markers) {
        c->db->cql_info[DB_CQL_MARKER_TYPES] = types.data ? types.data : db_copy(c->db, "", 0);
        c->db->cql_info[DB_CQL_MARKER_NAMES] = names.data ? names.data : db_copy(c->db, "", 0);
        if (!c->db->cql_info[DB_CQL_MARKER_TYPES] || !c->db->cql_info[DB_CQL_MARKER_NAMES])
            return db_alloc_error(c->db);
    } else {
        db_free(c->db, types.data);
        db_free(c->db, names.data);
    }
    if (!explain && c->columns.size) {
        c->db->cql_info[DB_CQL_COLUMN_TYPES] = db_copy(c->db, c->columns.data, c->columns.size);
        if (!c->db->cql_info[DB_CQL_COLUMN_TYPES]) return db_alloc_error(c->db);
    }
    if (c->routine) {
        c->db->cql_info[DB_CQL_TABLE] = c->routine;
        c->routine = NULL;
    } else if (c->name[0]) {
        /* The keyspace, then the table. */
        char *line;
        const char *keyspace;
        keyspace = c->schema[0] ? c->schema : "public";
        line = (char *)db_alloc(c->db, strlen(keyspace) + strlen(c->name) + 2);
        if (!line) return db_alloc_error(c->db);
        sprintf(line, "%s\n%s", keyspace, c->name);
        c->db->cql_info[DB_CQL_TABLE] = line;
    }
    return DB_OK;
}

/* Statements every language shares: kept as they are. */
static int shared(cql_t *c)
{
    if (word(c, "set") || word(c, "reset") || word(c, "show") || word(c, "commit") || word(c, "rollback") ||
        word(c, "savepoint") || word(c, "release") || word(c, "start") || word(c, "checkpoint") ||
        word(c, "prepare") || word(c, "execute") || word(c, "deallocate"))
        return 1;
    if (word(c, "begin"))
        return !is_word_at(c, c->at + 1, "batch") && !is_word_at(c, c->at + 1, "unlogged") &&
               !is_word_at(c, c->at + 1, "logged") && !is_word_at(c, c->at + 1, "counter");
    return 0;
}

db_status_t db_cql_rewrite(db_t *db, const char *sql, size_t size, char **out)
{
    cql_t c;
    size_t i;
    int explain;
    *out = NULL;
    db->cql_catalog = 0;
    memset(&c, 0, sizeof(c));
    c.db = db;
    c.src = sql;
    c.size = size;
    c.out.db = db;
    c.status = lex(&c);
    if (c.status == DB_OK && shared(&c)) {
        db_free(db, c.tok);
        return DB_OK;
    }
    explain = 0;
    if (c.status == DB_OK && take(&c, "explain")) {
        explain = 1;
        put(&c, "EXPLAIN ");
        if (take_punct(&c, "(")) {
            /* EXPLAIN's options, as SQL has them. */
            put(&c, "(");
            while (c.status == DB_OK && !punct(&c, ")") && cur(&c)->kind != K_END) {
                put_n(&c, c.src + cur(&c)->at, cur(&c)->len);
                put(&c, " ");
                c.at++;
            }
            expect_punct(&c, ")");
            put(&c, ") ");
        } else if (take(&c, "analyze")) put(&c, "ANALYZE ");
    }
    c.columns.db = db;
    if (c.status == DB_OK) statement(&c);
    if (c.status == DB_OK && (c.out.failed || c.columns.failed)) c.status = db_alloc_error(db);
    if (c.status == DB_OK) c.status = take_markers(&c, explain);
    if (c.status == DB_OK) *out = c.out.data;
    else db_free(db, c.out.data);
    db_free(db, c.columns.data);
    db_free(db, c.routine);
    for (i = 0; i < c.kept_count; i++) db_free(db, c.kept[i]);
    db_free(db, c.kept);
    db_free(db, c.marker_names);
    free_table(&c);
    db_free(db, c.tok);
    return c.status;
}

void db_cql_column_type(db_t *db, const char *keyspace, const db_column_t *column, char *out)
{
    cql_t c;
    col_t col;
    size_t i;
    memset(&c, 0, sizeof(c));
    c.db = db;
    if (strcmp(keyspace, "public") && strlen(keyspace) < sizeof(c.schema)) strcpy(c.schema, keyspace);
    memset(&col, 0, sizeof(col));
    column_type(&c, column, &col);
    strcpy(out, col.type);
    for (i = 0; i < c.kept_count; i++) db_free(db, c.kept[i]);
    db_free(db, c.kept);
    if (c.status != DB_OK) db_clear_error(db);
}
