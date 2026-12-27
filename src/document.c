/* The Document API: the MongoDB shell's collection calls as statements,
 * compiled into SQL at prepare time, so documents share the kernel's
 * transactions, logging, indexes and planner with every other model.
 *
 *   db.createCollection("users")
 *   db.users.insertOne({name: "Ada", age: 36, tags: ["math"]})
 *   db.users.find({age: {$gte: 30}, "address.city": "London"}).sort({age: -1}).limit(10)
 *   db.users.updateMany({name: "Ada"}, {$set: {"address.city": "Paris"}, $inc: {visits: 1}})
 *   db.users.deleteOne({age: {$lt: 18}})
 *
 * A collection is a table (id INTEGER identity primary key, doc TEXT
 * holding a JSON object). Filters compare by JSON type as MongoDB does:
 * {age: 30} matches the number 30, not the string "30"; {x: null}
 * matches a null or a missing x; $ne and $nin match missing fields.
 * find returns (id, doc). Arrays are matched as values: {tags: "math"}
 * does not look inside the array tags.
 *
 * The documents' text, and the filters' and updates' values, go into the
 * SQL as literals; names go in as quoted identifiers. */
#include "internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- a relaxed JSON reader ------------------------------------------- */

typedef struct dnode {
    int kind;                      /* '{' '[' '"' '0' (number) 't' 'f' 'n' */
    char *text;                    /* '"': decoded, NUL-terminated; '0': the spelling. */
    size_t size;
    char *key;                     /* As a member: its name, decoded. */
    struct dnode *first, *next;    /* Members or elements, in order. */
    struct dnode *chain;           /* Every node, for freeing. */
} dnode_t;

typedef struct dparse {
    db_t *db;
    const char *s;
    size_t n, pos;
    dnode_t *nodes;
    const char *error;
    size_t error_at;
    const char *column;            /* The documents' column filters read: doc, or a stage's sN.doc. */
    unsigned aliases;              /* The aggregation pipeline's aliases, counted. */
    const char *collection;        /* The call's collection. */
    char drops[32][64];            /* The guards (CHECKs) a write drops first. */
    size_t drop_count;
} dparse_t;

/* The kinds of SQL an aggregation expression compiles to (the pipeline,
 * below, has them), and what a place asks one for. */
enum { EX_JSON, EX_NUMBER, EX_STRING, EX_BOOL, EX_ARITH, EX_TEXT, EX_COERCED, EX_REQUIRED };

static int put_expression(dparse_t *p, db_sql_text_t *b, const dnode_t *e, const char *src, int want);

static int blank(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static void space(dparse_t *p)
{
    while (p->pos < p->n && blank((unsigned char)p->s[p->pos])) p->pos++;
}

static int peek(dparse_t *p)
{
    return p->pos < p->n ? (unsigned char)p->s[p->pos] : -1;
}

static int take(dparse_t *p, int c)
{
    space(p);
    if (peek(p) != c) return 0;
    p->pos++;
    return 1;
}

static int fail(dparse_t *p, const char *message)
{
    if (!p->error) {
        p->error = message;
        p->error_at = p->pos;
    }
    return 0;
}

static dnode_t *node(dparse_t *p, int kind)
{
    dnode_t *d;
    d = (dnode_t *)db_calloc(p->db, 1, sizeof(*d));
    if (!d) {
        fail(p, "out of memory");
        return NULL;
    }
    d->kind = kind;
    d->chain = p->nodes;
    p->nodes = d;
    return d;
}

static void free_nodes(dparse_t *p)
{
    while (p->nodes) {
        dnode_t *next;
        next = p->nodes->chain;
        db_free(p->db, p->nodes->text);
        db_free(p->db, p->nodes->key);
        db_free(p->db, p->nodes);
        p->nodes = next;
    }
}

static int ident_start(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static int ident_part(int c)
{
    return ident_start(c) || (c >= '0' && c <= '9');
}

static int hex(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static size_t utf8(unsigned long cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int hex4(dparse_t *p, unsigned long *out)
{
    int i, h;
    *out = 0;
    for (i = 0; i < 4; i++) {
        h = hex(peek(p));
        if (h < 0) return fail(p, "\\u needs four hexadecimal digits");
        *out = *out * 16 + (unsigned long)h;
        p->pos++;
    }
    return 1;
}

/* A quoted string ('"' or '\''), decoded: a NUL-terminated copy. */
static char *string(dparse_t *p, size_t *size)
{
    int quote;
    size_t cap, used;
    char *out;
    quote = peek(p);
    p->pos++;
    cap = 16;
    used = 0;
    out = (char *)db_alloc(p->db, cap);
    if (!out) {
        fail(p, "out of memory");
        return NULL;
    }
    for (;;) {
        int c;
        char bytes[4];
        size_t k;
        c = peek(p);
        if (c < 0) {
            fail(p, "unterminated string");
            break;
        }
        p->pos++;
        if (c == quote) {
            out[used] = 0;
            *size = used;
            return out;
        }
        if (c < 0x20) {
            fail(p, "a control character in a string");
            break;
        }
        k = 1;
        bytes[0] = (char)c;
        if (c == '\\') {
            c = peek(p);
            p->pos++;
            switch (c) {
            case '"': case '\'': case '\\': case '/': bytes[0] = (char)c; break;
            case 'b': bytes[0] = '\b'; break;
            case 'f': bytes[0] = '\f'; break;
            case 'n': bytes[0] = '\n'; break;
            case 'r': bytes[0] = '\r'; break;
            case 't': bytes[0] = '\t'; break;
            case 'u': {
                unsigned long cp, low;
                if (!hex4(p, &cp)) goto bad;
                if (cp >= 0xD800 && cp < 0xDC00) {
                    if (peek(p) != '\\' || (p->pos + 1 < p->n && p->s[p->pos + 1] != 'u')) {
                        fail(p, "an unpaired surrogate");
                        goto bad;
                    }
                    p->pos += 2;
                    if (!hex4(p, &low)) goto bad;
                    if (low < 0xDC00 || low >= 0xE000) {
                        fail(p, "an unpaired surrogate");
                        goto bad;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                } else if (cp >= 0xDC00 && cp < 0xE000) {
                    fail(p, "an unpaired surrogate");
                    goto bad;
                }
                if (!cp) {
                    fail(p, "NUL in a string");
                    goto bad;
                }
                k = utf8(cp, bytes);
                break;
            }
            default:
                fail(p, "an unknown escape in a string");
                goto bad;
            }
        }
        if (used + k + 1 > cap) {
            char *grown;
            cap = (used + k + 1) * 2;
            grown = (char *)db_alloc(p->db, cap);
            if (!grown) {
                fail(p, "out of memory");
                break;
            }
            memcpy(grown, out, used);
            db_free(p->db, out);
            out = grown;
        }
        memcpy(out + used, bytes, k);
        used += k;
    }
bad:
    db_free(p->db, out);
    return NULL;
}

static int digits(dparse_t *p)
{
    size_t start;
    start = p->pos;
    while (peek(p) >= '0' && peek(p) <= '9') p->pos++;
    return p->pos > start;
}

static dnode_t *value(dparse_t *p, int depth);

static dnode_t *container(dparse_t *p, int object, int depth)
{
    dnode_t *d, **tail;
    d = node(p, object ? '{' : '[');
    if (!d) return NULL;
    tail = &d->first;
    if (take(p, object ? '}' : ']')) return d;
    for (;;) {
        dnode_t *item;
        char *key;
        size_t key_size;
        key = NULL;
        if (object) {
            space(p);
            if (peek(p) == '"' || peek(p) == '\'') {
                key = string(p, &key_size);
                if (!key) return NULL;
            } else if (ident_start(peek(p))) {
                size_t start;
                start = p->pos;
                while (ident_part(peek(p)) || peek(p) == '.') p->pos++;
                key = (char *)db_alloc(p->db, p->pos - start + 1);
                if (!key) {
                    fail(p, "out of memory");
                    return NULL;
                }
                memcpy(key, p->s + start, p->pos - start);
                key[p->pos - start] = 0;
            } else {
                fail(p, "expected a member name");
                return NULL;
            }
            if (!take(p, ':')) {
                db_free(p->db, key);
                fail(p, "expected ':'");
                return NULL;
            }
        }
        item = value(p, depth + 1);
        if (!item) {
            db_free(p->db, key);
            return NULL;
        }
        item->key = key;
        *tail = item;
        tail = &item->next;
        if (take(p, ',')) continue;
        if (take(p, object ? '}' : ']')) return d;
        fail(p, object ? "expected ',' or '}'" : "expected ',' or ']'");
        return NULL;
    }
}

static dnode_t *value(dparse_t *p, int depth)
{
    dnode_t *d;
    int c;
    if (depth > 100) {
        fail(p, "nesting too deep");
        return NULL;
    }
    space(p);
    c = peek(p);
    if (c == '{' || c == '[') {
        p->pos++;
        return container(p, c == '{', depth);
    }
    if (c == '"' || c == '\'') {
        d = node(p, '"');
        if (d) d->text = string(p, &d->size);
        return d && d->text ? d : NULL;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start;
        start = p->pos;
        if (c == '-') p->pos++;
        if (peek(p) == '0') p->pos++;
        else if (!digits(p)) {
            fail(p, "a malformed number");
            return NULL;
        }
        if (peek(p) == '.') {
            p->pos++;
            if (!digits(p)) {
                fail(p, "a malformed number");
                return NULL;
            }
        }
        if (peek(p) == 'e' || peek(p) == 'E') {
            p->pos++;
            if (peek(p) == '+' || peek(p) == '-') p->pos++;
            if (!digits(p)) {
                fail(p, "a malformed number");
                return NULL;
            }
        }
        d = node(p, '0');
        if (!d) return NULL;
        d->size = p->pos - start;
        d->text = (char *)db_alloc(p->db, d->size + 1);
        if (!d->text) {
            fail(p, "out of memory");
            return NULL;
        }
        memcpy(d->text, p->s + start, d->size);
        d->text[d->size] = 0;
        return d;
    }
    if (p->n - p->pos >= 4 && !memcmp(p->s + p->pos, "true", 4)) {
        p->pos += 4;
        return node(p, 't');
    }
    if (p->n - p->pos >= 5 && !memcmp(p->s + p->pos, "false", 5)) {
        p->pos += 5;
        return node(p, 'f');
    }
    if (p->n - p->pos >= 4 && !memcmp(p->s + p->pos, "null", 4)) {
        p->pos += 4;
        return node(p, 'n');
    }
    fail(p, "expected a JSON value");
    return NULL;
}

/* ---- SQL text ------------------------------------------------------------ */

/* A string literal whose bytes no escape setting changes. */
static void put_literal(db_sql_text_t *b, const char *text)
{
    db_sql_text_literal(b, text, strlen(text));
}

/* A value as strict JSON. */
static void put_json(db_sql_text_t *b, const dnode_t *d)
{
    const dnode_t *c;
    size_t i;
    switch (d->kind) {
    case '{': case '[':
        db_sql_put(b, d->kind == '{' ? "{" : "[");
        for (c = d->first; c; c = c->next) {
            if (c != d->first) db_sql_put(b, ",");
            if (d->kind == '{') {
                dnode_t name;
                memset(&name, 0, sizeof(name));
                name.kind = '"';
                name.text = c->key;
                name.size = strlen(c->key);
                put_json(b, &name);
                db_sql_put(b, ":");
            }
            put_json(b, c);
        }
        db_sql_put(b, d->kind == '{' ? "}" : "]");
        return;
    case '"':
        db_sql_put(b, "\"");
        for (i = 0; i < d->size; i++) {
            unsigned char ch;
            char esc[8];
            ch = (unsigned char)d->text[i];
            if (ch == '"' || ch == '\\') {
                esc[0] = '\\';
                esc[1] = (char)ch;
                db_sql_add(b, esc, 2);
            } else if (ch < 0x20) {
                static const char digits16[] = "0123456789abcdef";
                memcpy(esc, "\\u00", 4);
                esc[4] = digits16[ch >> 4];
                esc[5] = digits16[ch & 15];
                db_sql_add(b, esc, 6);
            } else db_sql_add(b, (const char *)&d->text[i], 1);
        }
        db_sql_put(b, "\"");
        return;
    case '0': db_sql_add(b, d->text, d->size); return;
    case 't': db_sql_put(b, "true"); return;
    case 'f': db_sql_put(b, "false"); return;
    default: db_sql_put(b, "null"); return;
    }
}

/* A value as a SQL string literal of its JSON. */
static int put_json_literal(dparse_t *p, db_sql_text_t *b, const dnode_t *d)
{
    db_sql_text_t j;
    memset(&j, 0, sizeof(j));
    j.db = p->db;
    put_json(&j, d);
    db_sql_put(&j, "");
    if (j.failed || !j.data) {
        db_free(p->db, j.data);
        return fail(p, "out of memory");
    }
    put_literal(b, j.data);
    db_free(p->db, j.data);
    return 1;
}

/* A dotted field ("address.city", "tags.0") as a quoted SQL/JSON path
 * literal: members quoted, numbers as array slots. */
static int put_path(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_text_t j;
    const char *part, *end;
    memset(&j, 0, sizeof(j));
    j.db = p->db;
    db_sql_put(&j, "$");
    part = field;
    if (!*field) return fail(p, "an empty field name");
    for (;;) {
        size_t n, i, numeric;
        end = strchr(part, '.');
        n = end ? (size_t)(end - part) : strlen(part);
        if (!n) {
            db_free(p->db, j.data);
            return fail(p, "an empty part in a field name");
        }
        numeric = 1;
        for (i = 0; i < n; i++)
            if (part[i] < '0' || part[i] > '9') numeric = 0;
        if (numeric && n < 10) {
            db_sql_put(&j, "[");
            db_sql_add(&j, part, n);
            db_sql_put(&j, "]");
        } else {
            dnode_t name;
            char *copy;
            copy = (char *)db_alloc(p->db, n + 1);
            if (!copy) {
                db_free(p->db, j.data);
                return fail(p, "out of memory");
            }
            memcpy(copy, part, n);
            copy[n] = 0;
            memset(&name, 0, sizeof(name));
            name.kind = '"';
            name.text = copy;
            name.size = n;
            db_sql_put(&j, ".");
            put_json(&j, &name);
            db_free(p->db, copy);
        }
        if (!end) break;
        part = end + 1;
    }
    db_sql_put(&j, "");
    if (j.failed || !j.data) {
        db_free(p->db, j.data);
        return fail(p, "out of memory");
    }
    put_literal(b, j.data);
    db_free(p->db, j.data);
    return 1;
}

static void put_column(dparse_t *p, db_sql_text_t *b)
{
    db_sql_put(b, p->column ? p->column : "doc");
}

static void put_type(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_put(b, "json_type(");
    put_column(p, b);
    db_sql_put(b, ", ");
    put_path(p, b, field);
    db_sql_put(b, ")");
}

static void put_number(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_put(b, "JSON_VALUE(");
    put_column(p, b);
    db_sql_put(b, ", ");
    put_path(p, b, field);
    db_sql_put(b, " RETURNING DOUBLE PRECISION)");
}

static void put_text(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_put(b, "JSON_VALUE(");
    put_column(p, b);
    db_sql_put(b, ", ");
    put_path(p, b, field);
    db_sql_put(b, ")");
}

static void put_constant(db_sql_text_t *b, const dnode_t *v)
{
    if (v->kind == '0') {
        db_sql_put(b, "CAST(");
        put_literal(b, v->text);
        db_sql_put(b, " AS DOUBLE PRECISION)");
    } else put_literal(b, v->text);
}

/* An Extended JSON scalar kept as its wrapper: {"$oid": ...}, {"$date":
 * ...} or {"$numberDecimal": ...}, its text a string. */
static int scalar_wrapper(const dnode_t *v)
{
    return v->kind == '{' && v->first && !v->first->next && v->first->kind == '"' &&
           (!strcmp(v->first->key, "$oid") || !strcmp(v->first->key, "$date") ||
            !strcmp(v->first->key, "$numberDecimal"));
}

/* field <op> v, true only for a field of v's type: numbers with numbers,
 * strings with strings (by code point), Booleans and null by equality.
 * Positive: NULL where false, as WHERE takes it; under NOT the caller
 * makes it two-valued. */
static int put_compare(dparse_t *p, db_sql_text_t *b, const char *field, const char *op, const dnode_t *v)
{
    int eq;
    eq = !strcmp(op, "=");
    switch (v->kind) {
    case '0': case '"':
        db_sql_put(b, "(");
        if (v->kind == '0') put_number(p, b, field);
        else put_text(p, b, field);
        db_sql_put(b, " ");
        db_sql_put(b, op);
        db_sql_put(b, " ");
        put_constant(b, v);
        db_sql_put(b, " AND ");
        put_type(p, b, field);
        db_sql_put(b, v->kind == '0' ? " = 'number')" : " = 'string')");
        return 1;
    case 't': case 'f':
        if (!eq) return fail(p, "Booleans compare by equality only");
        db_sql_put(b, "(");
        put_type(p, b, field);
        db_sql_put(b, " = 'boolean' AND ");
        put_text(p, b, field);
        db_sql_put(b, v->kind == 't' ? " = 'true')" : " = 'false')");
        return 1;
    case 'n':
        if (!eq) return fail(p, "null compares by equality only");
        db_sql_put(b, "(");
        put_type(p, b, field);
        db_sql_put(b, " IS NULL OR ");
        put_type(p, b, field);
        db_sql_put(b, " = 'null')");
        return 1;
    case '{':
        if (scalar_wrapper(v)) {
            /* Extended JSON's scalars, kept as their wrappers (bson.h): an
             * ObjectId and a date compare by their text (an ISO date's in
             * its order), a decimal by its number, each with its own type. */
            char *inner;
            size_t n;
            int decimal;
            decimal = !strcmp(v->first->key, "$numberDecimal");
            n = strlen(field);
            inner = (char *)db_alloc(p->db, n + strlen(v->first->key) + 2);
            if (!inner) return fail(p, "out of memory");
            memcpy(inner, field, n);
            inner[n] = '.';
            strcpy(inner + n + 1, v->first->key);
            db_sql_put(b, "(");
            if (decimal) {
                db_sql_put(b, "CAST(");
                put_text(p, b, inner);
                db_sql_put(b, " AS DOUBLE PRECISION)");
            } else put_text(p, b, inner);
            db_sql_put(b, " ");
            db_sql_put(b, op);
            db_sql_put(b, " ");
            if (decimal) db_sql_put(b, "CAST(");
            put_literal(b, v->first->text);
            if (decimal) db_sql_put(b, " AS DOUBLE PRECISION)");
            db_sql_put(b, " AND ");
            put_type(p, b, field);
            db_sql_put(b, " = 'object')");
            db_free(p->db, inner);
            return 1;
        }
        return fail(p, "comparing a field with a whole object or array is not supported");
    default:
        return fail(p, "comparing a field with a whole object or array is not supported");
    }
}

static void put_name(db_sql_text_t *b, const char *name);

static int put_filter(dparse_t *p, db_sql_text_t *b, const dnode_t *f);

static void put_not(db_sql_text_t *b)
{
    db_sql_put(b, "NOT COALESCE(");
}

/* The conditions on one field: a value (equality), or an object of
 * operators, all of which must hold. */
static int put_field(dparse_t *p, db_sql_text_t *b, const char *field, const dnode_t *v)
{
    const dnode_t *op;
    int any;
    if (v->kind != '{' || !v->first || v->first->key[0] != '$' || scalar_wrapper(v))
        return put_compare(p, b, field, "=", v);
    db_sql_put(b, "(");
    any = 0;
    for (op = v->first; op; op = op->next) {
        const char *name;
        name = op->key;
        if (any) db_sql_put(b, " AND ");
        any = 1;
        if (!strcmp(name, "$eq")) {
            if (!put_compare(p, b, field, "=", op)) return 0;
        } else if (!strcmp(name, "$ne")) {
            put_not(b);
            if (!put_compare(p, b, field, "=", op)) return 0;
            db_sql_put(b, ", FALSE)");
        } else if (!strcmp(name, "$gt") || !strcmp(name, "$gte") || !strcmp(name, "$lt") || !strcmp(name, "$lte")) {
            if (op->kind != '0' && op->kind != '"' && op->kind != '{')
                return fail(p, "$gt, $gte, $lt and $lte take a number, a string, a date or an ObjectId");
            if (!put_compare(p, b, field, !strcmp(name, "$gt") ? ">" : !strcmp(name, "$gte") ? ">=" :
                             !strcmp(name, "$lt") ? "<" : "<=", op))
                return 0;
        } else if (!strcmp(name, "$in") || !strcmp(name, "$nin")) {
            const dnode_t *item;
            if (op->kind != '[') return fail(p, "$in and $nin take an array");
            if (name[1] == 'n') put_not(b);
            db_sql_put(b, "(FALSE");
            for (item = op->first; item; item = item->next) {
                db_sql_put(b, " OR ");
                if (!put_compare(p, b, field, "=", item)) return 0;
            }
            db_sql_put(b, name[1] == 'n' ? "), FALSE)" : ")");
        } else if (!strcmp(name, "$exists")) {
            put_type(p, b, field);
            db_sql_put(b, op->kind == 'f' || (op->kind == '0' && !strcmp(op->text, "0")) || op->kind == 'n'
                              ? " IS NULL" : " IS NOT NULL");
        } else if (!strcmp(name, "$type")) {
            const char *t;
            if (op->kind != '"') return fail(p, "$type takes a type name");
            t = op->text;
            if (!strcmp(t, "double") || !strcmp(t, "int") || !strcmp(t, "long") || !strcmp(t, "decimal") ||
                !strcmp(t, "number"))
                t = "number";
            else if (!strcmp(t, "bool")) t = "boolean";
            else if (strcmp(t, "string") && strcmp(t, "object") && strcmp(t, "array") && strcmp(t, "null"))
                return fail(p, "an unknown $type");
            db_sql_put(b, "COALESCE(");
            put_type(p, b, field);
            db_sql_put(b, " = ");
            put_literal(b, t);
            db_sql_put(b, ", FALSE)");
        } else if (!strcmp(name, "$not")) {
            if (op->kind != '{') return fail(p, "$not takes an object of operators");
            put_not(b);
            if (!put_field(p, b, field, op)) return 0;
            db_sql_put(b, ", FALSE)");
        } else {
            return fail(p, "an operator this API does not support (it has $eq $ne $gt $gte $lt $lte $in $nin "
                           "$exists $type $not)");
        }
    }
    db_sql_put(b, ")");
    return 1;
}

/* ---- fields that hold no arrays ------------------------------------------ *
 *
 * MongoDB's filters find a value in an array as in a field, {tags: "a"}
 * matching ["a", "b"], and a path goes through arrays to their objects:
 * dsadb_doc_filter (docvalue.c) reads a filter so. An index of a field's
 * text or number answers a filter only where the field holds no arrays,
 * so createIndex keeps an indexed field free of them while it is: a CHECK
 * named "<collection>.<field> scalar" that no value on the path is an
 * array. There a filter's SQL reads the field directly, as the index does;
 * a write of this API that puts an array there drops the CHECK first, the
 * field read MongoDB's way from then on. */

#define GUARD_SUFFIX " scalar"
#define GUARDS_MAX 32

/* The collection's table, as a statement names it: the session's
 * temporary one, else its schema's, else public's. */
static const db_table_t *collection_table(dparse_t *p, const char *name)
{
    char key[96];
    const char *k, *schema;
    db_table_t **found;
    db_t *db;
    db = p->db;
    if (db->temp_id && strlen(name) < 32) {
        sprintf(key, "pg_temp_%lu.", db->temp_id);
        strcat(key, name);
        k = key;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (found) return *found;
    }
    schema = db_name_schema(db);
    if (schema && strlen(schema) + 1 + strlen(name) <= 63) {
        strcpy(key, schema);
        strcat(key, ".");
        strcat(key, name);
        k = key;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (found) return *found;
    }
    k = name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found ? *found : NULL;
}

/* "<collection>.<path> scalar" into out (64 bytes); 0 when longer. */
static int guard_name(char *out, const char *collection, const char *path)
{
    if (strlen(collection) + 1 + strlen(path) + strlen(GUARD_SUFFIX) > 63) return 0;
    strcpy(out, collection);
    strcat(out, ".");
    strcat(out, path);
    strcat(out, GUARD_SUFFIX);
    return 1;
}

/* A path a guard can keep: names, none of them a number. */
static int plain_path(const char *path)
{
    const char *c, *start;
    int digits;
    if (!*path) return 0;
    for (start = c = path, digits = 1;; c++) {
        if (*c == '.' || !*c) {
            if (c == start || digits) return 0;
            if (!*c) return 1;
            start = c + 1;
            digits = 1;
        } else if (*c < '0' || *c > '9')
            digits = 0;
    }
}

static int has_check(const db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->checks); i++) {
        const db_check_t *c;
        c = (const db_check_t *)ds_vec_at((ds_vec_t *)&t->checks, i);
        if (c->name && !strcmp(c->name, name)) return 1;
    }
    return 0;
}

/* Whether the base documents' path holds no arrays: its guard is there. */
static int guarded(dparse_t *p, const char *path)
{
    char name[64];
    const db_table_t *t;
    if (p->column || !p->collection || !plain_path(path) || !guard_name(name, p->collection, path)) return 0;
    t = collection_table(p, p->collection);
    return t && has_check(t, name);
}

/* The guards' paths (in their CHECKs' names), into paths[]. */
static size_t guard_paths(dparse_t *p, const char *collection, const char **paths, size_t *sizes)
{
    const db_table_t *t;
    size_t i, n, c, s;
    t = collection_table(p, collection);
    if (!t) return 0;
    c = strlen(collection);
    s = strlen(GUARD_SUFFIX);
    for (n = 0, i = 0; i < ds_vec_size((ds_vec_t *)&t->checks) && n < GUARDS_MAX; i++) {
        const db_check_t *k;
        size_t len;
        k = (const db_check_t *)ds_vec_at((ds_vec_t *)&t->checks, i);
        if (!k->name) continue;
        len = strlen(k->name);
        if (len <= c + 1 + s || strncmp(k->name, collection, c) || k->name[c] != '.' ||
            strcmp(k->name + len - s, GUARD_SUFFIX))
            continue;
        paths[n] = k->name + c + 1;
        sizes[n++] = len - c - 1 - s;
    }
    return n;
}

/* Whether a value on path (each of its prefixes) is an array (none 0),
 * or none is (none 1). */
static int put_arrays_on(dparse_t *p, db_sql_text_t *b, const char *path, int none)
{
    char prefix[512];
    size_t i, n;
    int first;
    n = strlen(path);
    if (n >= sizeof(prefix)) return fail(p, "a field path is too long");
    db_sql_put(b, "(");
    for (first = 1, i = 1; i <= n; i++) {
        if (i < n && path[i] != '.') continue;
        memcpy(prefix, path, i);
        prefix[i] = '\0';
        if (!first) db_sql_put(b, none ? " AND " : " OR ");
        first = 0;
        db_sql_put(b, none ? "COALESCE(json_type(doc, " : "json_type(doc, ");
        if (!put_path(p, b, prefix)) return 0;
        db_sql_put(b, none ? "), '') <> 'array'" : ") = 'array'");
    }
    db_sql_put(b, ")");
    return 1;
}

/* Whether the node puts an array on path (dotted, n bytes) of it. */
static int node_puts_array(const dnode_t *d, const char *path, size_t n)
{
    const dnode_t *m;
    size_t hn;
    if (!d) return 0;
    if (d->kind == '[') return 1;
    if (!n || d->kind != '{') return 0;
    for (hn = 0; hn < n && path[hn] != '.'; hn++) continue;
    for (m = d->first; m; m = m->next)
        if (strlen(m->key) == hn && !memcmp(m->key, path, hn))
            return node_puts_array(m, hn < n ? path + hn + 1 : path + n, hn < n ? n - hn - 1 : 0);
    return 0;
}

static int numeric_name_in(const char *s, size_t n)
{
    size_t i, start;
    int digits;
    for (start = 0, digits = 1, i = 0; i <= n; i++) {
        if (i == n || s[i] == '.') {
            if (i > start && digits) return 1;
            start = i + 1;
            digits = 1;
        } else if (s[i] < '0' || s[i] > '9')
            digits = 0;
    }
    return 0;
}

/* Whether an update puts an array on a guarded path g (gn bytes). */
static int update_puts_array(const dnode_t *u, const char *g, size_t gn)
{
    const dnode_t *op, *f;
    for (op = u->first; op; op = op->next) {
        int arrays, sets;
        arrays = !strcmp(op->key, "$push") || !strcmp(op->key, "$addToSet");
        sets = !strcmp(op->key, "$set") || !strcmp(op->key, "$setOnInsert");
        if ((!arrays && !sets) || op->kind != '{') continue;
        for (f = op->first; f; f = f->next) {
            size_t kn;
            kn = strlen(f->key);
            if (kn == gn && !memcmp(f->key, g, gn)) {
                if (arrays || f->kind == '[') return 1;
            } else if (kn < gn && !memcmp(f->key, g, kn) && g[kn] == '.') {
                /* An object or an array set above it. */
                if (arrays || node_puts_array(f, g + kn + 1, gn - kn - 1)) return 1;
            } else if (kn > gn && !memcmp(f->key, g, gn) && f->key[gn] == '.') {
                /* Below it: an array slot made on the way, to be safe. */
                if (numeric_name_in(f->key + gn + 1, kn - gn - 1)) return 1;
            }
        }
    }
    return 0;
}

/* The guards a write's documents or update break: dropped first. */
static void note_drops(dparse_t *p, const char *collection, const dnode_t *docs, const dnode_t *update)
{
    const char *paths[GUARDS_MAX];
    size_t sizes[GUARDS_MAX], n, i;
    n = guard_paths(p, collection, paths, sizes);
    for (i = 0; i < n; i++) {
        int breaks;
        breaks = 0;
        if (update) breaks = update_puts_array(update, paths[i], sizes[i]);
        else if (docs && docs->kind == '[') {
            const dnode_t *d;
            for (d = docs->first; d && !breaks; d = d->next) breaks = node_puts_array(d, paths[i], sizes[i]);
        } else breaks = node_puts_array(docs, paths[i], sizes[i]);
        if (breaks && p->drop_count < GUARDS_MAX) {
            char name[64];
            if (sizes[i] + strlen(collection) + 1 + strlen(GUARD_SUFFIX) > 63) continue;
            memcpy(name, paths[i], sizes[i]);
            name[sizes[i]] = '\0';
            guard_name(p->drops[p->drop_count++], collection, name);
        }
    }
}

/* BEGIN ATOMIC ALTER TABLE ... DROP CONSTRAINT ...; the write; END. */
static int wrap_drops(dparse_t *p, db_sql_text_t *b, const char *collection)
{
    db_sql_text_t w;
    size_t i;
    if (!p->drop_count) return 1;
    memset(&w, 0, sizeof(w));
    w.db = p->db;
    db_sql_put(&w, "BEGIN ATOMIC ");
    for (i = 0; i < p->drop_count; i++) {
        db_sql_put(&w, "ALTER TABLE ");
        put_name(&w, collection);
        db_sql_put(&w, " DROP CONSTRAINT ");
        put_name(&w, p->drops[i]);
        db_sql_put(&w, "; ");
    }
    db_sql_add(&w, b->data, b->size);
    db_sql_put(&w, "; END");
    if (w.failed) {
        db_free(p->db, w.data);
        return fail(p, "out of memory");
    }
    db_free(p->db, b->data);
    *b = w;
    return 1;
}

/* ---- MongoDB's filters, checked ------------------------------------------ */

static int validate_filter(dparse_t *p, const dnode_t *f, int depth);

static int type_name_known(const dnode_t *t)
{
    static const char *const names[] = {
        "double", "string", "object", "array", "binData", "objectId", "bool", "date", "null", "regex", "int",
        "timestamp", "long", "decimal", "number", "minKey", "maxKey", "1", "2", "3", "4", "5", "7", "8", "9", "10",
        "11", "16", "17", "18", "19", "-1", "127"
    };
    size_t i;
    if (t->kind != '"' && t->kind != '0') return 0;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(t->text, names[i])) return 1;
    return 0;
}

/* An object of operators, not a wrapper's or an object's value. */
static int operators_node(const dnode_t *v)
{
    return v->kind == '{' && v->first && v->first->key[0] == '$' && !scalar_wrapper(v);
}

static int validate_operators(dparse_t *p, const dnode_t *ops, int depth)
{
    const dnode_t *op, *item;
    if (depth > 32) return fail(p, "a filter nests too deeply");
    for (op = ops->first; op; op = op->next) {
        const char *n;
        n = op->key;
        if (!strcmp(n, "$eq") || !strcmp(n, "$ne") || !strcmp(n, "$gt") || !strcmp(n, "$gte") || !strcmp(n, "$lt") ||
            !strcmp(n, "$lte") || !strcmp(n, "$exists"))
            continue;
        if (!strcmp(n, "$in") || !strcmp(n, "$nin") || !strcmp(n, "$all")) {
            if (op->kind != '[') return fail(p, "$in, $nin and $all take an array");
            if (n[1] == 'a')
                for (item = op->first; item; item = item->next)
                    if (operators_node(item)) {
                        if (strcmp(item->first->key, "$elemMatch") || item->first->next)
                            return fail(p, "$all takes values, or {$elemMatch: ...} each");
                        if (!validate_operators(p, item, depth + 1)) return 0;
                    }
        } else if (!strcmp(n, "$type")) {
            if (op->kind == '[') {
                if (!op->first) return fail(p, "$type takes a type's name or number");
                for (item = op->first; item; item = item->next)
                    if (!type_name_known(item)) return fail(p, "$type takes a type's name or number");
            } else if (!type_name_known(op))
                return fail(p, "$type takes a type's name or number");
        } else if (!strcmp(n, "$size")) {
            if (op->kind != '0' || op->text[0] == '-' || strtod(op->text, NULL) != floor(strtod(op->text, NULL)))
                return fail(p, "$size takes a whole number not below 0");
        } else if (!strcmp(n, "$elemMatch")) {
            if (op->kind != '{') return fail(p, "$elemMatch takes an object");
            if (operators_node(op) && strcmp(op->first->key, "$and") && strcmp(op->first->key, "$or") &&
                strcmp(op->first->key, "$nor")) {
                if (!validate_operators(p, op, depth + 1)) return 0;
            } else if (!validate_filter(p, op, depth + 1))
                return 0;
        } else if (!strcmp(n, "$not")) {
            if (!operators_node(op)) return fail(p, "$not takes an object of operators");
            if (!validate_operators(p, op, depth + 1)) return 0;
        } else if (!strcmp(n, "$mod")) {
            if (op->kind != '[' || !op->first || op->first->kind != '0' || !op->first->next ||
                op->first->next->kind != '0' || op->first->next->next)
                return fail(p, "$mod takes [divisor, remainder]");
            if (strtod(op->first->text, NULL) > -1 && strtod(op->first->text, NULL) < 1) return fail(p, "$mod by zero");
        } else
            return fail(p, "an operator this API does not support (it has $eq $ne $gt $gte $lt $lte $in $nin $all "
                           "$exists $type $size $elemMatch $not $mod)");
    }
    return 1;
}

static int validate_filter(dparse_t *p, const dnode_t *f, int depth)
{
    const dnode_t *m, *c;
    if (depth > 32) return fail(p, "a filter nests too deeply");
    if (f->kind != '{') return fail(p, "a filter is an object");
    for (m = f->first; m; m = m->next) {
        if (!strcmp(m->key, "$and") || !strcmp(m->key, "$or") || !strcmp(m->key, "$nor")) {
            if (m->kind != '[' || !m->first) return fail(p, "$and, $or and $nor take a non-empty array");
            for (c = m->first; c; c = c->next)
                if (!validate_filter(p, c, depth + 1)) return 0;
        } else if (m->key[0] == '$')
            return fail(p, "an operator this API does not support at the top of a filter ($and $or $nor $expr)");
        else if (!*m->key)
            return fail(p, "an empty field name");
        else if (operators_node(m) && !validate_operators(p, m, depth + 1))
            return 0;
    }
    return 1;
}

static int simple_operand(const dnode_t *v)
{
    return v->kind == '"' || v->kind == '0' || v->kind == 't' || v->kind == 'f' || v->kind == 'n' ||
           scalar_wrapper(v);
}

/* A field's condition the SQL of a guarded field answers exactly. */
static int sql_condition(dparse_t *p, const dnode_t *m)
{
    const dnode_t *op, *item;
    if (!guarded(p, m->key)) return 0;
    if (!operators_node(m)) return simple_operand(m);
    for (op = m->first; op; op = op->next) {
        if (!strcmp(op->key, "$eq") || !strcmp(op->key, "$ne")) {
            if (!simple_operand(op)) return 0;
        } else if (!strcmp(op->key, "$gt") || !strcmp(op->key, "$gte") || !strcmp(op->key, "$lt") ||
                   !strcmp(op->key, "$lte")) {
            if (op->kind != '0' && op->kind != '"' && !scalar_wrapper(op)) return 0;
        } else if (!strcmp(op->key, "$in") || !strcmp(op->key, "$nin")) {
            if (op->kind != '[') return 0;
            for (item = op->first; item; item = item->next)
                if (!simple_operand(item)) return 0;
        } else if (strcmp(op->key, "$exists"))
            return 0;
    }
    return 1;
}

/* dsadb_doc_filter(doc, '{"field": condition}'). */
static int put_doc_filter(dparse_t *p, db_sql_text_t *b, const dnode_t *m)
{
    dnode_t one, wrap;
    if (operators_node(m) && !validate_operators(p, m, 1)) return 0;
    one = *m;
    one.next = NULL;
    memset(&wrap, 0, sizeof(wrap));
    wrap.kind = '{';
    wrap.first = &one;
    db_sql_put(b, "dsadb_doc_filter(");
    put_column(p, b);
    db_sql_put(b, ", ");
    if (!put_json_literal(p, b, &wrap)) return 0;
    db_sql_put(b, ")");
    return 1;
}

/* A filter document: every member must hold. */
static int put_filter(dparse_t *p, db_sql_text_t *b, const dnode_t *f)
{
    const dnode_t *m;
    if (f->kind != '{') return fail(p, "a filter is an object");
    if (!f->first) {
        db_sql_put(b, "TRUE");
        return 1;
    }
    db_sql_put(b, "(");
    for (m = f->first; m; m = m->next) {
        if (m != f->first) db_sql_put(b, " AND ");
        if (!strcmp(m->key, "$and") || !strcmp(m->key, "$or") || !strcmp(m->key, "$nor")) {
            const dnode_t *c;
            int nor;
            if (m->kind != '[' || !m->first) return fail(p, "$and, $or and $nor take a non-empty array");
            nor = !strcmp(m->key, "$nor");
            if (nor) put_not(b);
            db_sql_put(b, "(");
            for (c = m->first; c; c = c->next) {
                if (c != m->first) db_sql_put(b, !strcmp(m->key, "$and") ? " AND " : " OR ");
                if (!put_filter(p, b, c)) return 0;
            }
            db_sql_put(b, nor ? "), FALSE)" : ")");
        } else if (!strcmp(m->key, "$expr")) {
            /* An aggregation expression's truth, of the document. */
            if (!put_expression(p, b, m, p->column ? p->column : "doc", EX_BOOL)) return 0;
        } else if (m->key[0] == '$') {
            return fail(p, "an operator this API does not support at the top of a filter ($and $or $nor $expr)");
        } else if (sql_condition(p, m)) {
            /* A field that holds no arrays: read as its index reads it. */
            if (!put_field(p, b, m->key, m)) return 0;
        } else if (!put_doc_filter(p, b, m))
            return 0;
    }
    db_sql_put(b, ")");
    return 1;
}

/* MongoDB's order across types: null or missing, numbers, strings,
 * objects, arrays, Booleans; then within the type. */
static int put_sort(dparse_t *p, db_sql_text_t *b, const dnode_t *s)
{
    const dnode_t *k;
    if (s->kind != '{') return fail(p, "sort takes an object");
    for (k = s->first; k; k = k->next) {
        const char *dir;
        if (k->kind != '0' || (strcmp(k->text, "1") && strcmp(k->text, "-1")))
            return fail(p, "a sort direction is 1 or -1");
        dir = k->text[0] == '-' ? " DESC" : "";
        db_sql_put(b, "CASE ");
        put_type(p, b, k->key);
        db_sql_put(b, " WHEN 'number' THEN 1 WHEN 'string' THEN 2 WHEN 'object' THEN 3 WHEN 'array' THEN 4 "
                      "WHEN 'boolean' THEN 5 ELSE 0 END");
        db_sql_put(b, dir);
        db_sql_put(b, ", CASE ");
        put_type(p, b, k->key);
        db_sql_put(b, " WHEN 'number' THEN ");
        put_number(p, b, k->key);
        db_sql_put(b, " END");
        db_sql_put(b, dir);
        db_sql_put(b, ", ");
        put_text(p, b, k->key);
        db_sql_put(b, dir);
        db_sql_put(b, ", ");
    }
    return 1;
}

/* An array update's operand: the values ($each's, or the one) as an
 * array, and $push's $position and $slice. */
static int put_array_operand(dparse_t *p, db_sql_text_t *b, const char *op, const dnode_t *v)
{
    const dnode_t *m, *each, *position, *slice;
    dnode_t one, wrap;
    each = position = slice = NULL;
    if (!strcmp(op, "$push") || !strcmp(op, "$addToSet")) {
        if (v->kind == '{' && v->first && !strcmp(v->first->key, "$each")) {
            for (m = v->first; m; m = m->next) {
                if (!strcmp(m->key, "$each") && m->kind == '[') each = m;
                else if (op[1] == 'p' && !strcmp(m->key, "$position") && m->kind == '0') position = m;
                else if (op[1] == 'p' && !strcmp(m->key, "$slice") && m->kind == '0') slice = m;
                else return fail(p, op[1] == 'p' ? "$push takes a value, or {$each: [...]} with $position and $slice"
                                                 : "$addToSet takes a value, or {$each: [...]}");
            }
            if (!each) return fail(p, "$each takes an array");
            if (!put_json_literal(p, b, each)) return 0;
        } else {
            one = *v;
            one.next = NULL;
            memset(&wrap, 0, sizeof(wrap));
            wrap.kind = '[';
            wrap.first = &one;
            if (!put_json_literal(p, b, &wrap)) return 0;
        }
        if (op[1] == 'p') {
            db_sql_put(b, ", ");
            if (position) put_constant(b, position);
            else db_sql_put(b, "NULL");
            db_sql_put(b, ", ");
            if (slice) put_constant(b, slice);
            else db_sql_put(b, "NULL");
        }
        return 1;
    }
    if (!strcmp(op, "$pop")) {
        if (v->kind != '0' || (strcmp(v->text, "1") && strcmp(v->text, "-1"))) return fail(p, "$pop takes 1 or -1");
        db_sql_put(b, v->text);
        return 1;
    }
    if (!strcmp(op, "$pullAll") && v->kind != '[') return fail(p, "$pullAll takes an array");
    if (!strcmp(op, "$pull")) {
        if (operators_node(v)) {
            if (!validate_operators(p, v, 1)) return 0;
        } else if (v->kind == '{' && !scalar_wrapper(v) && !validate_filter(p, v, 1))
            return 0;
    }
    return put_json_literal(p, b, v);
}

/* An update document's operators as the new doc: $set, $unset, $inc, and
 * the array ones ($push, $addToSet, $pull, $pullAll, $pop). */
static int put_update(dparse_t *p, db_sql_text_t *b, const dnode_t *u)
{
    db_sql_text_t inner;
    const dnode_t *op, *f;
    if (u->kind != '{' || !u->first) return fail(p, "an update is an object of operators ($set $unset $inc ...)");
    memset(&inner, 0, sizeof(inner));
    inner.db = p->db;
    db_sql_put(&inner, "doc");
    for (op = u->first; op; op = op->next) {
        if (op->kind != '{') return fail(p, "an update operator takes an object of fields");
        for (f = op->first; f; f = f->next) {
            db_sql_text_t next;
            memset(&next, 0, sizeof(next));
            next.db = p->db;
            if (!strcmp(op->key, "$push") || !strcmp(op->key, "$addToSet") || !strcmp(op->key, "$pull") ||
                !strcmp(op->key, "$pullAll") || !strcmp(op->key, "$pop")) {
                /* The array's new value spliced into the document (docvalue.c). */
                db_sql_put(&next, "dsadb_doc_array_update(");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, ", ");
                put_literal(&next, op->key);
                db_sql_put(&next, ", ");
                put_literal(&next, f->key);
                db_sql_put(&next, ", ");
                if (!put_array_operand(p, &next, op->key, f)) {
                    db_free(p->db, inner.data);
                    db_free(p->db, next.data);
                    return 0;
                }
                db_sql_put(&next, ")");
            } else if (!strcmp(op->key, "$set")) {
                db_sql_put(&next, "json_set(");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, ", ");
                put_path(p, &next, f->key);
                db_sql_put(&next, ", ");
                put_json_literal(p, &next, f);
                db_sql_put(&next, ")");
            } else if (!strcmp(op->key, "$unset")) {
                db_sql_put(&next, "json_remove(");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, ", ");
                put_path(p, &next, f->key);
                db_sql_put(&next, ")");
            } else if (!strcmp(op->key, "$inc")) {
                /* A number or a missing field: added to; anything else is
                 * left as it is. */
                if (f->kind != '0') {
                    db_free(p->db, inner.data);
                    return fail(p, "$inc takes numbers");
                }
                db_sql_put(&next, "CASE WHEN COALESCE(json_type(");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, ", ");
                put_path(p, &next, f->key);
                db_sql_put(&next, "), 'number') = 'number' THEN json_set(");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, ", ");
                put_path(p, &next, f->key);
                db_sql_put(&next, ", CAST(COALESCE(JSON_VALUE(");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, ", ");
                put_path(p, &next, f->key);
                db_sql_put(&next, " RETURNING DOUBLE PRECISION), 0) + ");
                put_constant(&next, f);
                db_sql_put(&next, " AS VARCHAR(40))) ELSE ");
                db_sql_add(&next, inner.data, inner.size);
                db_sql_put(&next, " END");
            } else {
                db_free(p->db, inner.data);
                return fail(p, "an update operator this API does not support (it has $set $unset $inc $push "
                               "$addToSet $pull $pullAll $pop)");
            }
            db_free(p->db, inner.data);
            inner = next;
        }
    }
    db_sql_add(b, inner.data, inner.size);
    db_free(p->db, inner.data);
    return 1;
}

/* ---- the statement ------------------------------------------------------- */

static void put_name(db_sql_text_t *b, const char *name)
{
    db_sql_quoted(b, name, '"');
}

/* `name(` ... `)`: the arguments, at most four. */
static int call(dparse_t *p, const char *name, dnode_t **args, size_t most, size_t *count)
{
    size_t n;
    n = strlen(name);
    space(p);
    if (p->n - p->pos < n || memcmp(p->s + p->pos, name, n) || ident_part(p->pos + n < p->n ? p->s[p->pos + n] : 0))
        return 0;
    p->pos += n;
    if (!take(p, '(')) return fail(p, "expected '('");
    *count = 0;
    if (take(p, ')')) return 1;
    for (;;) {
        if (*count == most) return fail(p, "too many arguments");
        args[*count] = value(p, 0);
        if (!args[*count]) return 0;
        (*count)++;
        if (take(p, ',')) continue;
        if (take(p, ')')) return 1;
        return fail(p, "expected ',' or ')'");
    }
}

static int method_is(const char *m, size_t n, const char *name)
{
    return strlen(name) == n && !memcmp(m, name, n);
}

static int count_value(dparse_t *p, const dnode_t *d, const char *what)
{
    size_t i;
    if (d->kind != '0' || d->text[0] == '-') return fail(p, what);
    for (i = 0; i < d->size; i++)
        if (d->text[i] < '0' || d->text[i] > '9') return fail(p, what);
    return 1;
}

static int where(dparse_t *p, db_sql_text_t *b, dnode_t **args, size_t count)
{
    db_sql_put(b, " WHERE ");
    if (!count) {
        db_sql_put(b, "TRUE");
        return 1;
    }
    return put_filter(p, b, args[0]);
}

/* One document, in its first match by id. */
static int where_one(dparse_t *p, db_sql_text_t *b, const char *collection, dnode_t **args, size_t count)
{
    db_sql_put(b, " WHERE id = (SELECT min(id) FROM ");
    put_name(b, collection);
    if (!where(p, b, args, count)) return 0;
    db_sql_put(b, ")");
    return 1;
}

/* ---- the aggregation pipeline ------------------------------------------- *
 *
 * db.c.aggregate([stage, ...]): each stage a query over the one before,
 * aliased sN (N counting the statement's stages): its documents (doc)
 * and their order (ord: the table's id at first, a $sort's row number
 * after). The last stage is read in that order.
 *
 * An expression compiles to SQL of one kind: JSON text (NULL for a
 * missing value), a DOUBLE PRECISION number or a string (NULL for null
 * and missing alike), or a Boolean (never NULL). A place asks for a kind
 * and a value of another is converted: leniently where it is only
 * tested (a comparison's number is NULL for a string), strictly where an
 * operator takes one kind (arithmetic on a string is an error, as in
 * MongoDB), or coerced (the case operators take null as "" and a number
 * as its text). Truth is MongoDB's: null, false, 0 and missing are false.
 *
 * Field paths follow objects only: a path through an array is missing,
 * as in this API's filters. */

#define SPEC_ITEMS 64
#define PATH_ROOM 512

static void put_alias(db_sql_text_t *b, const char *letter, unsigned n, const char *column)
{
    char name[48];
    sprintf(name, "%s%u", letter, n);
    db_sql_put(b, name);
    if (column) {
        db_sql_put(b, ".");
        db_sql_put(b, column);
    }
}

static void put_raise(db_sql_text_t *b, const char *message)
{
    db_sql_put(b, "RAISE_ERROR('22023', ");
    put_literal(b, message);
    db_sql_put(b, ")");
}

/* An error where x is not NULL (a value of a kind the place refuses). */
static void put_refused(db_sql_text_t *b, const char *x, const char *type, const char *message)
{
    db_sql_put(b, "CAST((CASE WHEN ");
    db_sql_put(b, x);
    db_sql_put(b, " IS NOT NULL THEN ");
    put_raise(b, message);
    db_sql_put(b, " END) AS ");
    db_sql_put(b, type);
    db_sql_put(b, ")");
}

/* A value of kind `kind` (its SQL: x) as the kind `want`; the document
 * value functions (docvalue.c) read JSON text once each. */
static void put_converted(db_sql_text_t *b, const char *x, int kind, int want)
{
    static const char *const from_json[] = {
        NULL, "dsadb_doc_number(%, 0)", "dsadb_doc_string(%, 0)", "dsadb_doc_truth(%)", "dsadb_doc_number(%, 1)",
        "dsadb_doc_string(%, 1)", "dsadb_doc_string(%, 2)", "dsadb_doc_string(%, 3)"
    };
    const char *pattern, *at;
    if (kind == want || (kind == EX_NUMBER && want == EX_ARITH) ||
        (kind == EX_STRING && (want == EX_TEXT || want == EX_REQUIRED))) {
        db_sql_put(b, x);
        return;
    }
    if (want == EX_JSON) {
        if (kind == EX_BOOL) {
            db_sql_put(b, "(CASE WHEN ");
            db_sql_put(b, x);
            db_sql_put(b, " THEN 'true' ELSE 'false' END)");
        } else {
            db_sql_put(b, "JSON_QUERY(JSON_OBJECT('v' VALUE ");
            db_sql_put(b, x);
            db_sql_put(b, "), '$.\"v\"')");
        }
        return;
    }
    if (kind == EX_JSON) {
        pattern = from_json[want];
        at = strchr(pattern, '%');
        db_sql_add(b, pattern, (size_t)(at - pattern));
        db_sql_put(b, x);
        db_sql_put(b, at + 1);
        return;
    }
    switch (want) {
    case EX_NUMBER: case EX_STRING:
        db_sql_put(b, want == EX_NUMBER ? "CAST(NULL AS DOUBLE PRECISION)" : "CAST(NULL AS VARCHAR)");
        return;
    case EX_BOOL:
        db_sql_put(b, "COALESCE(");
        db_sql_put(b, x);
        db_sql_put(b, kind == EX_NUMBER ? " <> 0, FALSE)" : " IS NOT NULL, FALSE)");
        return;
    case EX_COERCED:
        if (kind != EX_BOOL) {
            db_sql_put(b, kind == EX_NUMBER ? "COALESCE(CAST(" : "COALESCE(");
            db_sql_put(b, x);
            db_sql_put(b, kind == EX_NUMBER ? " AS VARCHAR), '')" : ", '')");
            return;
        }
        put_refused(b, x, "VARCHAR", "a string operator takes strings");
        return;
    default:
        /* A number or a Boolean where a string is wanted, or the reverse. */
        put_refused(b, x, want == EX_ARITH ? "DOUBLE PRECISION" : "VARCHAR",
                    want == EX_ARITH ? "an arithmetic operator takes numbers" : "a string operator takes strings");
        return;
    }
}

/* An expression into its own text (NUL-terminated), in the kind want. */
static int compiled(dparse_t *p, db_sql_text_t *t, const dnode_t *e, const char *src, int want)
{
    memset(t, 0, sizeof(*t));
    t->db = p->db;
    db_sql_put(t, "(");
    if (!put_expression(p, t, e, src, want)) {
        db_free(p->db, t->data);
        t->data = NULL;
        return 0;
    }
    db_sql_put(t, ")");
    if (t->failed) {
        db_free(p->db, t->data);
        t->data = NULL;
        return fail(p, "out of memory");
    }
    return 1;
}

static int put_operand(dparse_t *p, db_sql_text_t *b, const dnode_t *e, const char *src, int want)
{
    db_sql_put(b, "(");
    if (!put_expression(p, b, e, src, want)) return 0;
    db_sql_put(b, ")");
    return 1;
}

/* fn(operand, ...): each operand in the kind its place wants, then a tail. */
static int put_call(dparse_t *p, db_sql_text_t *b, const char *fn, const dnode_t **a, const int *kinds, size_t n,
                    const char *src, const char *tail)
{
    size_t i;
    db_sql_put(b, fn);
    db_sql_put(b, "(");
    for (i = 0; i < n; i++) {
        if (i) db_sql_put(b, ", ");
        if (!put_operand(p, b, a[i], src, kinds[i])) return 0;
    }
    db_sql_put(b, tail);
    return 1;
}

/* The operands of an operator: its array's elements, or the one value. */
static size_t operands(const dnode_t *v, const dnode_t **out, size_t most)
{
    const dnode_t *e;
    size_t n;
    if (v->kind != '[') {
        out[0] = v;
        return 1;
    }
    for (n = 0, e = v->first; e && n < most; e = e->next) out[n++] = e;
    return e ? most + 1 : n;
}

/* MongoDB's order of kinds: missing, null, numbers, strings, objects,
 * arrays, Booleans. j: JSON text. */
static void put_rank(db_sql_text_t *b, const char *j)
{
    db_sql_put(b, "dsadb_doc_rank(");
    db_sql_put(b, j);
    db_sql_put(b, ")");
}

/* x <op> y in MongoDB's order (dsadb_doc_compare): by kind, then by
 * value; equal only to an equal value, missing only to missing. */
static int put_comparison(dparse_t *p, db_sql_text_t *b, const char *op, const dnode_t *x, const dnode_t *y,
                          const char *src)
{
    db_sql_put(b, "(dsadb_doc_compare(");
    if (!put_operand(p, b, x, src, EX_JSON)) return 0;
    db_sql_put(b, ", ");
    if (!put_operand(p, b, y, src, EX_JSON)) return 0;
    db_sql_put(b, ")");
    db_sql_put(b, op);
    db_sql_put(b, "0)");
    return 1;
}

/* A field path's value: "$a.b" (src's member), "$$ROOT" (src), and
 * "$$REMOVE" (missing). */
static int put_field_path(dparse_t *p, db_sql_text_t *b, const char *path, const char *src, int want)
{
    const char *c;
    db_sql_text_t t;
    if (!strcmp(path, "$$ROOT") || !strcmp(path, "$$CURRENT") || !strcmp(path, "$$REMOVE")) {
        put_converted(b, path[2] == 'R' && path[3] == 'E' ? "CAST(NULL AS VARCHAR)" : src, EX_JSON, want);
        return 1;
    }
    if (path[1] == '$') return fail(p, "an unknown variable: the pipeline has $$ROOT, $$CURRENT and $$REMOVE");
    if (!path[1]) return fail(p, "an empty field path");
    for (c = path + 1; *c; c++)
        if (*c == '.' && (c == path + 1 || !c[1] || c[1] == '.' || c[1] == '$'))
            return fail(p, "a field path's names are not empty and do not begin with $");
    memset(&t, 0, sizeof(t));
    t.db = p->db;
    db_sql_put(&t, "JSON_QUERY(");
    db_sql_put(&t, src);
    db_sql_put(&t, ", ");
    if (!put_path(p, &t, path + 1)) {
        db_free(p->db, t.data);
        return 0;
    }
    db_sql_put(&t, ")");
    if (t.failed) {
        db_free(p->db, t.data);
        return fail(p, "out of memory");
    }
    put_converted(b, t.data, EX_JSON, want);
    db_free(p->db, t.data);
    return 1;
}

static const char *const unary_numbers[][2] = {
    {"$abs", "ABS"}, {"$ceil", "CEIL"}, {"$floor", "FLOOR"}, {"$exp", "EXP"}, {"$sqrt", "SQRT"}, {"$ln", "LN"}
};

/* Arithmetic: of numbers, null when one is null or missing; the SQL
 * functions' own errors where MongoDB has one (a division by zero, a
 * square root of a negative number). */
static int put_arithmetic(dparse_t *p, db_sql_text_t *t, const char *name, const dnode_t **a, size_t n,
                          const char *src)
{
    static const int arith[2] = {EX_ARITH, EX_ARITH};
    size_t i;
    if (!strcmp(name, "$add") || !strcmp(name, "$multiply")) {
        if (!n) {
            db_sql_put(t, name[1] == 'a' ? "0" : "1");
            return 1;
        }
        db_sql_put(t, "(");
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(t, name[1] == 'a' ? " + " : " * ");
            if (!put_operand(p, t, a[i], src, EX_ARITH)) return 0;
        }
        db_sql_put(t, ")");
        return 1;
    }
    for (i = 0; i < sizeof(unary_numbers) / sizeof(unary_numbers[0]); i++)
        if (!strcmp(name, unary_numbers[i][0])) {
            if (n != 1) return fail(p, "a numeric operator takes one operand");
            return put_call(p, t, unary_numbers[i][1], a, arith, 1, src, ")");
        }
    if (!strcmp(name, "$round") || !strcmp(name, "$trunc")) {
        if (n < 1 || n > 2) return fail(p, "$round and $trunc take a number and its places");
        if (name[1] == 'r') {
            /* Half to even, as MongoDB rounds. */
            db_sql_put(t, "dsadb_doc_round(");
            if (!put_operand(p, t, a[0], src, EX_ARITH)) return 0;
            db_sql_put(t, ", ");
            if (n == 2) {
                db_sql_put(t, "CAST(");
                if (!put_operand(p, t, a[1], src, EX_ARITH)) return 0;
                db_sql_put(t, " AS INTEGER))");
            } else db_sql_put(t, "0)");
            return 1;
        }
        if (n == 1) return put_call(p, t, "TRUNC", a, arith, 1, src, ")");
        {
            db_sql_text_t scale;
            memset(&scale, 0, sizeof(scale));
            scale.db = p->db;
            db_sql_put(&scale, "POWER(10, CAST(");
            if (!put_operand(p, &scale, a[1], src, EX_ARITH)) {
                db_free(p->db, scale.data);
                return 0;
            }
            db_sql_put(&scale, " AS INTEGER))");
            db_sql_put(t, "(TRUNC(");
            if (!put_operand(p, t, a[0], src, EX_ARITH)) {
                db_free(p->db, scale.data);
                return 0;
            }
            db_sql_put(t, " * ");
            db_sql_add(t, scale.data, scale.size);
            db_sql_put(t, ") / ");
            db_sql_add(t, scale.data, scale.size);
            db_sql_put(t, ")");
            db_free(p->db, scale.data);
            return 1;
        }
    }
    if (n != 2) return fail(p, "$subtract, $divide, $mod and $pow take two operands");
    if (!strcmp(name, "$mod")) return put_call(p, t, "MOD", a, arith, 2, src, ")");
    if (!strcmp(name, "$pow")) return put_call(p, t, "POWER", a, arith, 2, src, ")");
    db_sql_put(t, "(");
    if (!put_operand(p, t, a[0], src, EX_ARITH)) return 0;
    db_sql_put(t, name[1] == 's' ? " - " : " / ");
    if (!put_operand(p, t, a[1], src, EX_ARITH)) return 0;
    db_sql_put(t, ")");
    return 1;
}

static int put_string_operator(dparse_t *p, db_sql_text_t *t, const char *name, const dnode_t **a, size_t n,
                               const char *src)
{
    static const int one[1] = {EX_COERCED}, required[1] = {EX_REQUIRED};
    size_t i;
    if (!strcmp(name, "$concat")) {
        if (!n) {
            db_sql_put(t, "''");
            return 1;
        }
        db_sql_put(t, "(");
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(t, " || ");
            if (!put_operand(p, t, a[i], src, EX_TEXT)) return 0;
        }
        db_sql_put(t, ")");
        return 1;
    }
    if (!strcmp(name, "$toUpper") || !strcmp(name, "$toLower")) {
        if (n != 1) return fail(p, "$toUpper and $toLower take one operand");
        return put_call(p, t, name[3] == 'U' ? "UPPER" : "LOWER", a, one, 1, src, ")");
    }
    if (!strcmp(name, "$strLenCP")) {
        if (n != 1) return fail(p, "$strLenCP takes one operand");
        return put_call(p, t, "CHAR_LENGTH", a, required, 1, src, ")");
    }
    if (!strcmp(name, "$substrCP")) {
        if (n != 3) return fail(p, "$substrCP takes a string, a start and a length");
        db_sql_put(t, "SUBSTRING(");
        if (!put_operand(p, t, a[0], src, EX_COERCED)) return 0;
        db_sql_put(t, " FROM CAST(dsadb_doc_check(");
        if (!put_operand(p, t, a[1], src, EX_ARITH)) return 0;
        db_sql_put(t, ", 2) AS INTEGER) + 1 FOR CAST(dsadb_doc_check(");
        if (!put_operand(p, t, a[2], src, EX_ARITH)) return 0;
        db_sql_put(t, ", 2) AS INTEGER))");
        return 1;
    }
    return -1;
}

/* Array operators: $size, $arrayElemAt, $in, $isArray, $concatArrays. */
static int put_array_operator(dparse_t *p, db_sql_text_t *t, const char *name, const dnode_t **a, size_t n,
                              const char *src, int *kind)
{
    static const int json[2] = {EX_JSON, EX_JSON}, element[2] = {EX_JSON, EX_ARITH};
    size_t i;
    if (!strcmp(name, "$size") || !strcmp(name, "$isArray")) {
        if (n != 1) return fail(p, "$size and $isArray take one operand");
        *kind = name[1] == 'i' ? EX_BOOL : EX_NUMBER;
        if (name[1] == 's') return put_call(p, t, "dsadb_doc_size", a, json, 1, src, ")");
        return put_call(p, t, "(dsadb_doc_rank", a, json, 1, src, ") = 5)");
    }
    if (!strcmp(name, "$arrayElemAt")) {
        if (n != 2) return fail(p, "$arrayElemAt takes an array and an index");
        *kind = EX_JSON;
        return put_call(p, t, "dsadb_doc_element", a, element, 2, src, ")");
    }
    if (!strcmp(name, "$in")) {
        if (n != 2) return fail(p, "$in takes a value and an array");
        *kind = EX_BOOL;
        return put_call(p, t, "dsadb_doc_in", a, json, 2, src, ")");
    }
    if (!strcmp(name, "$concatArrays")) {
        *kind = EX_JSON;
        if (!n) {
            db_sql_put(t, "'[]'");
            return 1;
        }
        for (i = 1; i < n; i++) db_sql_put(t, "dsadb_doc_concat(");
        if (!put_operand(p, t, a[0], src, EX_JSON)) return 0;
        if (n == 1) {
            /* One: itself, or null, or an error, as with more. */
            db_sql_put(t, "");
            *kind = EX_JSON;
        }
        for (i = 1; i < n; i++) {
            db_sql_put(t, ", ");
            if (!put_operand(p, t, a[i], src, EX_JSON)) return 0;
            db_sql_put(t, ")");
        }
        return 1;
    }
    return -1;
}

/* $type, $toString, $toDouble, $toInt, $toLong, $toBool. */
static int put_type_operator(dparse_t *p, db_sql_text_t *t, const char *name, const dnode_t **a, size_t n,
                             const char *src, int *kind)
{
    static const int json[1] = {EX_JSON};
    db_sql_text_t x;
    if (strcmp(name, "$type") && strcmp(name, "$toString") && strcmp(name, "$toDouble") && strcmp(name, "$toInt") &&
        strcmp(name, "$toLong") && strcmp(name, "$toBool"))
        return -1;
    if (n != 1) return fail(p, "a conversion takes one operand");
    if (!strcmp(name, "$type") || !strcmp(name, "$toString")) {
        *kind = EX_STRING;
        return put_call(p, t, name[1] == 't' && name[2] == 'y' ? "dsadb_doc_type" : "dsadb_doc_to_string", a, json, 1,
                        src, ")");
    }
    if (strcmp(name, "$toBool")) {
        *kind = EX_NUMBER;
        return put_call(p, t, "dsadb_doc_to_number", a, json, 1, src, strcmp(name, "$toDouble") ? ", 1)" : ", 0)");
    }
    *kind = EX_JSON;
    if (!compiled(p, &x, a[0], src, EX_JSON)) return 0;
    db_sql_put(t, "(CASE WHEN dsadb_doc_rank(");
    db_sql_put(t, x.data);
    db_sql_put(t, ") <= 1 THEN 'null' WHEN dsadb_doc_truth(");
    db_sql_put(t, x.data);
    db_sql_put(t, ") THEN 'true' ELSE 'false' END)");
    db_free(p->db, x.data);
    return 1;
}

/* An operator's value, in its own kind (*kind), into t. */
static int put_operator(dparse_t *p, db_sql_text_t *t, const char *name, const dnode_t *v, const char *src, int *kind)
{
    const dnode_t *a[16];
    size_t n, i;
    int done;
    if (!strcmp(name, "$literal")) {
        *kind = EX_JSON;
        return put_json_literal(p, t, v);
    }
    n = operands(v, a, 16);
    if (n > 16) return fail(p, "an operator takes at most 16 operands");
    if (!strcmp(name, "$add") || !strcmp(name, "$multiply") || !strcmp(name, "$subtract") ||
        !strcmp(name, "$divide") || !strcmp(name, "$mod") || !strcmp(name, "$pow") || !strcmp(name, "$sqrt") ||
        !strcmp(name, "$ln") || !strcmp(name, "$round") || !strcmp(name, "$trunc") || !strcmp(name, "$abs") ||
        !strcmp(name, "$ceil") || !strcmp(name, "$floor") || !strcmp(name, "$exp")) {
        *kind = EX_NUMBER;
        return put_arithmetic(p, t, name, a, n, src);
    }
    *kind = !strcmp(name, "$strLenCP") ? EX_NUMBER : EX_STRING;
    done = put_string_operator(p, t, name, a, n, src);
    if (done >= 0) return done;
    done = put_array_operator(p, t, name, a, n, src, kind);
    if (done >= 0) return done;
    done = put_type_operator(p, t, name, a, n, src, kind);
    if (done >= 0) return done;
    if (!strcmp(name, "$eq") || !strcmp(name, "$ne") || !strcmp(name, "$gt") || !strcmp(name, "$gte") ||
        !strcmp(name, "$lt") || !strcmp(name, "$lte")) {
        const char *op;
        if (n != 2) return fail(p, "a comparison takes two operands");
        *kind = EX_BOOL;
        op = !strcmp(name, "$eq") ? "=" : !strcmp(name, "$ne") ? "<>" : !strcmp(name, "$gt") ? " > " :
             !strcmp(name, "$gte") ? " >= " : !strcmp(name, "$lt") ? " < " : " <= ";
        return put_comparison(p, t, op, a[0], a[1], src);
    }
    if (!strcmp(name, "$cmp")) {
        static const int json[2] = {EX_JSON, EX_JSON};
        if (n != 2) return fail(p, "$cmp takes two operands");
        *kind = EX_NUMBER;
        return put_call(p, t, "dsadb_doc_compare", a, json, 2, src, ")");
    }
    if (!strcmp(name, "$and") || !strcmp(name, "$or")) {
        *kind = EX_BOOL;
        if (!n) {
            db_sql_put(t, name[1] == 'a' ? "TRUE" : "FALSE");
            return 1;
        }
        db_sql_put(t, "(");
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(t, name[1] == 'a' ? " AND " : " OR ");
            if (!put_operand(p, t, a[i], src, EX_BOOL)) return 0;
        }
        db_sql_put(t, ")");
        return 1;
    }
    if (!strcmp(name, "$not")) {
        if (n != 1) return fail(p, "$not takes one operand");
        *kind = EX_BOOL;
        db_sql_put(t, "(NOT ");
        if (!put_operand(p, t, a[0], src, EX_BOOL)) return 0;
        db_sql_put(t, ")");
        return 1;
    }
    if (!strcmp(name, "$cond")) {
        const dnode_t *c[3];
        if (v->kind == '{') {
            const dnode_t *m;
            c[0] = c[1] = c[2] = NULL;
            for (m = v->first; m; m = m->next) {
                if (!strcmp(m->key, "if")) c[0] = m;
                else if (!strcmp(m->key, "then")) c[1] = m;
                else if (!strcmp(m->key, "else")) c[2] = m;
                else return fail(p, "$cond takes if, then and else");
            }
            if (!c[0] || !c[1] || !c[2]) return fail(p, "$cond takes if, then and else");
        } else {
            if (n != 3) return fail(p, "$cond takes if, then and else");
            c[0] = a[0];
            c[1] = a[1];
            c[2] = a[2];
        }
        *kind = EX_JSON;
        db_sql_put(t, "(CASE WHEN ");
        if (!put_operand(p, t, c[0], src, EX_BOOL)) return 0;
        db_sql_put(t, " THEN ");
        if (!put_operand(p, t, c[1], src, EX_JSON)) return 0;
        db_sql_put(t, " ELSE ");
        if (!put_operand(p, t, c[2], src, EX_JSON)) return 0;
        db_sql_put(t, " END)");
        return 1;
    }
    if (!strcmp(name, "$switch")) {
        const dnode_t *m, *branches, *otherwise, *br;
        branches = otherwise = NULL;
        if (v->kind != '{') return fail(p, "$switch takes {branches: [...], default: ...}");
        for (m = v->first; m; m = m->next) {
            if (!strcmp(m->key, "branches") && m->kind == '[' && m->first) branches = m;
            else if (!strcmp(m->key, "default")) otherwise = m;
            else return fail(p, "$switch takes {branches: [...], default: ...}");
        }
        if (!branches) return fail(p, "$switch takes a non-empty array of branches");
        *kind = EX_JSON;
        db_sql_put(t, "(CASE");
        for (br = branches->first; br; br = br->next) {
            const dnode_t *when, *then;
            when = then = NULL;
            if (br->kind != '{') return fail(p, "a $switch branch is {case: ..., then: ...}");
            for (m = br->first; m; m = m->next) {
                if (!strcmp(m->key, "case")) when = m;
                else if (!strcmp(m->key, "then")) then = m;
                else return fail(p, "a $switch branch is {case: ..., then: ...}");
            }
            if (!when || !then) return fail(p, "a $switch branch is {case: ..., then: ...}");
            db_sql_put(t, " WHEN ");
            if (!put_operand(p, t, when, src, EX_BOOL)) return 0;
            db_sql_put(t, " THEN ");
            if (!put_operand(p, t, then, src, EX_JSON)) return 0;
        }
        db_sql_put(t, " ELSE ");
        if (otherwise) {
            if (!put_operand(p, t, otherwise, src, EX_JSON)) return 0;
        } else put_raise(t, "$switch found no branch and has no default");
        db_sql_put(t, " END)");
        return 1;
    }
    if (!strcmp(name, "$ifNull")) {
        /* The first that is neither null nor missing, else the last. */
        if (n < 2) return fail(p, "$ifNull takes values and a replacement");
        *kind = EX_JSON;
        for (i = 0; i + 1 < n; i++) {
            db_sql_put(t, "dsadb_doc_if_null(");
            if (!put_operand(p, t, a[i], src, EX_JSON)) return 0;
            db_sql_put(t, ", ");
        }
        if (!put_operand(p, t, a[n - 1], src, EX_JSON)) return 0;
        for (i = 0; i + 1 < n; i++) db_sql_put(t, ")");
        return 1;
    }
    return fail(p, "an expression operator the pipeline does not support (it has the arithmetic, string, "
                   "comparison, Boolean, conditional and conversion operators, $size, $arrayElemAt, $in, "
                   "$isArray, $concatArrays and $type)");
}

static int put_expression(dparse_t *p, db_sql_text_t *b, const dnode_t *e, const char *src, int want)
{
    db_sql_text_t t;
    int kind, ok;
    if (e->kind == '"' && e->text[0] == '$') return put_field_path(p, b, e->text, src, want);
    memset(&t, 0, sizeof(t));
    t.db = p->db;
    ok = 1;
    kind = EX_JSON;
    switch (e->kind) {
    case '"':
        kind = EX_STRING;
        put_literal(&t, e->text);
        break;
    case '0':
        kind = EX_NUMBER;
        put_constant(&t, e);
        break;
    case 't': case 'f':
        kind = EX_BOOL;
        db_sql_put(&t, e->kind == 't' ? "TRUE" : "FALSE");
        break;
    case 'n':
        db_sql_put(&t, "'null'");
        break;
    case '[': {
        const dnode_t *x;
        if (!e->first) {
            db_sql_put(&t, "'[]'");
            break;
        }
        db_sql_put(&t, "JSON_ARRAY(");
        for (x = e->first; ok && x; x = x->next) {
            if (x != e->first) db_sql_put(&t, ", ");
            ok = put_operand(p, &t, x, src, EX_JSON);
            db_sql_put(&t, " FORMAT JSON");
        }
        db_sql_put(&t, " NULL ON NULL)");
        break;
    }
    default:
        if (scalar_wrapper(e)) {
            ok = put_json_literal(p, &t, e);
            break;
        }
        if (e->first && e->first->key[0] == '$') {
            if (e->first->next) ok = fail(p, "an operator's object has one member");
            else ok = put_operator(p, &t, e->first->key, e->first, src, &kind);
            break;
        }
        /* An object: each member an expression, missing ones left out. */
        if (!e->first) {
            db_sql_put(&t, "'{}'");
            break;
        }
        {
            const dnode_t *m;
            db_sql_put(&t, "JSON_OBJECT(");
            for (m = e->first; ok && m; m = m->next) {
                if (m->key[0] == '$' || strchr(m->key, '.')) {
                    ok = fail(p, "an object's field names do not begin with $ and have no dot");
                    break;
                }
                if (m != e->first) db_sql_put(&t, ", ");
                put_literal(&t, m->key);
                db_sql_put(&t, " VALUE ");
                ok = put_operand(p, &t, m, src, EX_JSON);
                db_sql_put(&t, " FORMAT JSON");
            }
            db_sql_put(&t, " ABSENT ON NULL)");
        }
        break;
    }
    if (ok && t.failed) ok = fail(p, "out of memory");
    if (ok) put_converted(b, t.data, kind, want);
    db_free(p->db, t.data);
    return ok;
}

/* ---- setting a field ------------------------------------------------------ */

/* field's first n names (n of its dotted names), as a path. */
static int put_prefix(dparse_t *p, db_sql_text_t *b, const char *field, size_t names)
{
    char part[PATH_ROOM];
    const char *c;
    size_t i;
    for (c = field, i = 0; *c; c++)
        if (*c == '.' && ++i == names) break;
    if ((size_t)(c - field) >= sizeof(part)) return fail(p, "a field path is too long");
    memcpy(part, field, (size_t)(c - field));
    part[c - field] = '\0';
    return put_path(p, b, part);
}

/* {k: {...: v}}: the names of field after its first `skip`, around v. */
static int put_nested(dparse_t *p, db_sql_text_t *b, const char *field, size_t skip, const char *v)
{
    const char *c, *start;
    size_t i, depth;
    char name[PATH_ROOM];
    for (c = field, i = 0; i < skip; c++)
        if (*c == '.') i++;
    for (depth = 0; *c; depth++) {
        start = c;
        while (*c && *c != '.') c++;
        if ((size_t)(c - start) >= sizeof(name)) return fail(p, "a field name is too long");
        memcpy(name, start, (size_t)(c - start));
        name[c - start] = '\0';
        db_sql_put(b, "JSON_OBJECT(");
        put_literal(b, name);
        db_sql_put(b, " VALUE ");
        if (*c) c++;
    }
    db_sql_put(b, v);
    for (i = 0; i < depth; i++) db_sql_put(b, " FORMAT JSON ABSENT ON NULL)");
    return 1;
}

/* x with field set to v (JSON text; NULL, when it may be, removes it):
 * MongoDB's way, through objects, replacing anything else on the way
 * with one (an array is left as it is). */
static int put_set(dparse_t *p, db_sql_text_t *b, const char *x, const char *field, const char *v, int may_miss)
{
    size_t names, i;
    const char *c;
    for (names = 1, c = field; *c; c++)
        if (*c == '.') names++;
    if (names > 1) db_sql_put(b, "CASE");
    for (i = 1; i < names; i++) {
        db_sql_put(b, " WHEN json_type(");
        db_sql_put(b, x);
        db_sql_put(b, ", ");
        if (!put_prefix(p, b, field, i)) return 0;
        db_sql_put(b, ") = 'array' THEN ");
        db_sql_put(b, x);
        db_sql_put(b, " WHEN COALESCE(json_type(");
        db_sql_put(b, x);
        db_sql_put(b, ", ");
        put_prefix(p, b, field, i);
        db_sql_put(b, "), '') <> 'object' THEN json_set(");
        db_sql_put(b, x);
        db_sql_put(b, ", ");
        put_prefix(p, b, field, i);
        db_sql_put(b, ", ");
        if (!put_nested(p, b, field, i, v)) return 0;
        db_sql_put(b, ")");
    }
    if (names > 1) db_sql_put(b, " ELSE ");
    if (may_miss) {
        db_sql_put(b, "CASE WHEN ");
        db_sql_put(b, v);
        db_sql_put(b, " IS NULL THEN json_remove(");
        db_sql_put(b, x);
        db_sql_put(b, ", ");
        if (!put_path(p, b, field)) return 0;
        db_sql_put(b, ") ELSE ");
    }
    db_sql_put(b, "json_set(");
    db_sql_put(b, x);
    db_sql_put(b, ", ");
    if (!put_path(p, b, field)) return 0;
    db_sql_put(b, ", ");
    db_sql_put(b, v);
    db_sql_put(b, ")");
    if (may_miss) db_sql_put(b, " END");
    if (names > 1) db_sql_put(b, " END");
    return 1;
}

/* ---- projections ---------------------------------------------------------- */

/* prefix.name (name's first nn bytes) into out: 0 if it does not fit. */
static int join_path(char *out, size_t room, const char *prefix, const char *name, size_t nn)
{
    size_t plen;
    plen = strlen(prefix);
    if (plen + nn + 2 > room) return 0;
    memcpy(out, prefix, plen);
    if (plen) out[plen++] = '.';
    memcpy(out + plen, name, nn);
    out[plen + nn] = '\0';
    return 1;
}

typedef struct spec_item {
    const dnode_t *node;           /* The value. */
    const char *key;               /* Its path below this level. */
} spec_item_t;

static int is_flag(const dnode_t *v)
{
    return v->kind == '0' || v->kind == 't' || v->kind == 'f';
}

static int is_zero(const dnode_t *v)
{
    return v->kind == 'f' || (v->kind == '0' && strtod(v->text, NULL) == 0);
}

/* A nested specification: an object of fields, not an expression. */
static int is_nested(const dnode_t *v)
{
    return v->kind == '{' && v->first && v->first->key[0] != '$' && !scalar_wrapper(v);
}

/* The items of an object, as (node, key). */
static int spec_items(dparse_t *p, const dnode_t *spec, spec_item_t *items, size_t *n)
{
    const dnode_t *m;
    for (*n = 0, m = spec->first; m; m = m->next) {
        if (*n == SPEC_ITEMS) return fail(p, "a specification has at most 64 fields at a level");
        if (!*m->key || m->key[0] == '$') return fail(p, "a field name is not empty and does not begin with $");
        items[*n].node = m;
        items[(*n)++].key = m->key;
    }
    return 1;
}

/* The items below head among items[from..n): dotted keys' rests, nested
 * objects' members; *leaf: the one item that is head itself. */
static int items_below(dparse_t *p, const spec_item_t *items, size_t from, size_t n, const char *head, size_t hn,
                       spec_item_t *sub, size_t *count, const dnode_t **leaf)
{
    size_t j;
    *count = 0;
    *leaf = NULL;
    for (j = from; j < n; j++) {
        const char *k;
        k = items[j].key;
        if (strncmp(k, head, hn) || (k[hn] && k[hn] != '.')) continue;
        if (k[hn] == '.') {
            if (*count == SPEC_ITEMS) return fail(p, "a specification has at most 64 fields at a level");
            sub[*count].node = items[j].node;
            sub[(*count)++].key = k + hn + 1;
        } else if (is_nested(items[j].node)) {
            const dnode_t *m;
            for (m = items[j].node->first; m; m = m->next) {
                if (*count == SPEC_ITEMS) return fail(p, "a specification has at most 64 fields at a level");
                if (!*m->key || m->key[0] == '$')
                    return fail(p, "a field name is not empty and does not begin with $");
                sub[*count].node = m;
                sub[(*count)++].key = m->key;
            }
        } else {
            if (*leaf) return fail(p, "a specification names a field twice");
            *leaf = items[j].node;
        }
    }
    if (*leaf && *count) return fail(p, "a specification names a field and a field inside it");
    return 1;
}

/* Whether a head appears among items[0..i): to take each head once. */
static int head_seen(const spec_item_t *items, size_t i, const char *head, size_t hn)
{
    size_t j;
    for (j = 0; j < i; j++)
        if (!strncmp(items[j].key, head, hn) && (!items[j].key[hn] || items[j].key[hn] == '.')) return 1;
    return 0;
}

static size_t head_size(const char *key)
{
    const char *dot;
    dot = strchr(key, '.');
    return dot ? (size_t)(dot - key) : strlen(key);
}

/* What a specification holds: zero flags, other flags, expressions. */
static int spec_kinds(dparse_t *p, const spec_item_t *items, size_t n, int top, int *zeros, int *ones, int *exprs)
{
    size_t i;
    for (i = 0; i < n; i++) {
        const char *k;
        k = items[i].key;
        if (top && !strcmp(k, "_id") && !is_nested(items[i].node)) continue;
        if (is_nested(items[i].node)) {
            spec_item_t sub[SPEC_ITEMS];
            size_t c;
            if (!spec_items(p, items[i].node, sub, &c) || !spec_kinds(p, sub, c, 0, zeros, ones, exprs)) return 0;
        } else if (is_flag(items[i].node)) {
            if (is_zero(items[i].node)) (*zeros)++;
            else (*ones)++;
        } else (*exprs)++;
    }
    return 1;
}

/* An inclusion's object at path prefix ("" at the top) of src. */
static int put_inclusion(dparse_t *p, db_sql_text_t *b, const spec_item_t *items, size_t n, const char *prefix,
                         const char *src, int top, int keep_id)
{
    size_t i;
    int any;
    db_sql_put(b, "JSON_OBJECT(");
    any = 0;
    if (top && keep_id && !head_seen(items, n, "_id", 3)) {
        db_sql_put(b, "'_id' VALUE JSON_QUERY(");
        db_sql_put(b, src);
        db_sql_put(b, ", '$.\"_id\"') FORMAT JSON");
        any = 1;
    }
    for (i = 0; i < n; i++) {
        spec_item_t sub[SPEC_ITEMS];
        const dnode_t *leaf;
        size_t hn, count;
        char head[PATH_ROOM], path[PATH_ROOM];
        hn = head_size(items[i].key);
        if (head_seen(items, i, items[i].key, hn)) continue;
        if (hn >= sizeof(head) || !join_path(path, sizeof(path), prefix, items[i].key, hn))
            return fail(p, "a field path is too long");
        memcpy(head, items[i].key, hn);
        head[hn] = '\0';
        if (!items_below(p, items, i, n, head, hn, sub, &count, &leaf)) return 0;
        if (leaf && top && !strcmp(head, "_id") && is_flag(leaf) && is_zero(leaf)) continue;
        if (leaf && is_flag(leaf) && is_zero(leaf))
            return fail(p, "$project includes fields or excludes them, not both (but _id)");
        if (any++) db_sql_put(b, ", ");
        put_literal(b, head);
        db_sql_put(b, " VALUE ");
        if (!leaf) {
            int zeros, ones, exprs;
            zeros = ones = exprs = 0;
            if (!spec_kinds(p, sub, count, 0, &zeros, &ones, &exprs)) return 0;
            if (!exprs) {
                db_sql_put(b, "CASE WHEN json_type(");
                db_sql_put(b, src);
                db_sql_put(b, ", ");
                if (!put_path(p, b, path)) return 0;
                db_sql_put(b, ") = 'object' THEN ");
            }
            if (!put_inclusion(p, b, sub, count, path, src, 0, 1)) return 0;
            if (!exprs) db_sql_put(b, " END");
        } else if (is_flag(leaf)) {
            db_sql_put(b, "JSON_QUERY(");
            db_sql_put(b, src);
            db_sql_put(b, ", ");
            if (!put_path(p, b, path)) return 0;
            db_sql_put(b, ")");
        } else if (!put_operand(p, b, leaf, src, EX_JSON))
            return 0;
        db_sql_put(b, " FORMAT JSON");
    }
    db_sql_put(b, " ABSENT ON NULL)");
    return 1;
}

/* An exclusion's json_remove of each zero flag's path (nested too). */
static int put_exclusion(dparse_t *p, const spec_item_t *items, size_t n, const char *prefix, db_sql_text_t *inner)
{
    size_t i;
    for (i = 0; i < n; i++) {
        char path[PATH_ROOM];
        if (!join_path(path, sizeof(path), prefix, items[i].key, strlen(items[i].key)))
            return fail(p, "a field path is too long");
        if (is_nested(items[i].node)) {
            spec_item_t sub[SPEC_ITEMS];
            size_t c;
            if (!spec_items(p, items[i].node, sub, &c) || !put_exclusion(p, sub, c, path, inner)) return 0;
        } else if (is_zero(items[i].node)) {
            db_sql_text_t next;
            memset(&next, 0, sizeof(next));
            next.db = p->db;
            db_sql_put(&next, "json_remove(");
            db_sql_add(&next, inner->data, inner->size);
            db_sql_put(&next, ", ");
            if (!put_path(p, &next, path)) {
                db_free(p->db, next.data);
                return 0;
            }
            db_sql_put(&next, ")");
            db_free(p->db, inner->data);
            *inner = next;
        }
    }
    return 1;
}

/* ---- the stages ------------------------------------------------------------ */

/* A pipeline's state: the query so far. */
typedef struct pipeline {
    db_sql_text_t q;
} pipeline_t;

/* The query so far as this stage's FROM: (q) AS sN. */
static void stage_from(pipeline_t *pl, db_sql_text_t *b, unsigned s)
{
    db_sql_put(b, " FROM (");
    db_sql_add(b, pl->q.data, pl->q.size);
    db_sql_put(b, ") AS ");
    put_alias(b, "s", s, NULL);
}

static int stage_done(dparse_t *p, pipeline_t *pl, db_sql_text_t *b, int ok)
{
    if (!ok || b->failed) {
        db_free(p->db, b->data);
        return ok ? fail(p, "out of memory") : 0;
    }
    db_free(p->db, pl->q.data);
    pl->q = *b;
    return 1;
}

static void stage_begin(dparse_t *p, db_sql_text_t *b, unsigned *s, char *src)
{
    memset(b, 0, sizeof(*b));
    b->db = p->db;
    *s = ++p->aliases;
    sprintf(src, "s%u.doc", *s);
}

/* A stage of one document per row: SELECT <doc_sql> AS doc, sN.ord. */
static int stage_document(dparse_t *p, pipeline_t *pl, const char *doc_sql, unsigned s)
{
    db_sql_text_t b;
    memset(&b, 0, sizeof(b));
    b.db = p->db;
    db_sql_put(&b, "SELECT ");
    db_sql_put(&b, doc_sql);
    db_sql_put(&b, " AS doc, ");
    put_alias(&b, "s", s, "ord");
    db_sql_put(&b, " AS ord");
    stage_from(pl, &b, s);
    return stage_done(p, pl, &b, 1);
}

static int stage_project(dparse_t *p, pipeline_t *pl, const dnode_t *v)
{
    spec_item_t items[SPEC_ITEMS];
    db_sql_text_t d;
    size_t n, i;
    unsigned s;
    char src[48];
    int zeros, ones, exprs, keep_id, ok;
    if (v->kind != '{' || !v->first) return fail(p, "$project takes an object of fields");
    if (!spec_items(p, v, items, &n)) return 0;
    zeros = ones = exprs = 0;
    if (!spec_kinds(p, items, n, 1, &zeros, &ones, &exprs)) return 0;
    if (zeros && (ones || exprs)) return fail(p, "$project includes fields or excludes them, not both (but _id)");
    keep_id = 1;
    for (i = 0; i < n; i++)
        if (!strcmp(items[i].key, "_id") && is_flag(items[i].node) && is_zero(items[i].node)) keep_id = 0;
    stage_begin(p, &d, &s, src);
    if (zeros || (!ones && !exprs && !keep_id)) {
        db_sql_put(&d, src);
        ok = put_exclusion(p, items, n, "", &d);
    } else
        ok = put_inclusion(p, &d, items, n, "", src, 1, keep_id);
    if (ok && d.failed) ok = fail(p, "out of memory");
    if (ok) ok = stage_document(p, pl, d.data, s);
    db_free(p->db, d.data);
    return ok;
}

/* $addFields' (and $set's) fields as dotted paths: nested objects of
 * fields into their members. */
static int field_paths(dparse_t *p, const dnode_t *spec, const char *prefix, const dnode_t **nodes, char **paths,
                       size_t *n)
{
    const dnode_t *m;
    size_t plen;
    plen = strlen(prefix);
    for (m = spec->first; m; m = m->next) {
        char *path;
        if (!*m->key || m->key[0] == '$') return fail(p, "a field name is not empty and does not begin with $");
        if (*n == SPEC_ITEMS) return fail(p, "$addFields takes at most 64 fields");
        path = (char *)db_alloc(p->db, plen + strlen(m->key) + 2);
        if (!path) return fail(p, "out of memory");
        sprintf(path, "%s%s%s", prefix, plen ? "." : "", m->key);
        if (is_nested(m)) {
            int ok;
            ok = field_paths(p, m, path, nodes, paths, n);
            db_free(p->db, path);
            if (!ok) return 0;
            continue;
        }
        nodes[*n] = m;
        paths[(*n)++] = path;
    }
    return 1;
}

static int stage_add_fields(dparse_t *p, pipeline_t *pl, const dnode_t *v)
{
    const dnode_t *nodes[SPEC_ITEMS];
    char *paths[SPEC_ITEMS];
    db_sql_text_t b;
    size_t n, i, j;
    unsigned s;
    char src[48], level[48], column[24];
    int ok;
    if (v->kind != '{' || !v->first) return fail(p, "$addFields takes an object of fields");
    n = 0;
    ok = field_paths(p, v, "", nodes, paths, &n);
    for (i = 0; ok && i < n; i++)
        for (j = 0; ok && j < n; j++) {
            size_t len;
            len = strlen(paths[i]);
            if (i != j && !strncmp(paths[i], paths[j], len) && (!paths[j][len] || paths[j][len] == '.'))
                ok = fail(p, "$addFields names a field twice, or a field and a field inside it");
        }
    stage_begin(p, &b, &s, src);
    /* The values first, all of the input document; then one level per
     * field, each setting its value. */
    if (ok) {
        db_sql_put(&b, "SELECT ");
        put_alias(&b, "s", s, "doc");
        db_sql_put(&b, " AS doc, ");
        put_alias(&b, "s", s, "ord");
        db_sql_put(&b, " AS ord");
        for (i = 0; ok && i < n; i++) {
            db_sql_put(&b, ", ");
            ok = put_operand(p, &b, nodes[i], src, EX_JSON);
            sprintf(column, " AS v%lu", (unsigned long)i);
            db_sql_put(&b, column);
        }
        stage_from(pl, &b, s);
    }
    for (i = 0; ok && i < n; i++) {
        db_sql_text_t next;
        char x[64], value[64];
        sprintf(level, "a%u_%lu", s, (unsigned long)i);
        sprintf(x, "%s.doc", level);
        sprintf(value, "%s.v%lu", level, (unsigned long)i);
        memset(&next, 0, sizeof(next));
        next.db = p->db;
        db_sql_put(&next, "SELECT ");
        ok = put_set(p, &next, x, paths[i], value, 1);
        db_sql_put(&next, " AS doc, ");
        db_sql_put(&next, level);
        db_sql_put(&next, ".ord AS ord");
        for (j = i + 1; j < n; j++) {
            sprintf(column, ".v%lu", (unsigned long)j);
            db_sql_put(&next, ", ");
            db_sql_put(&next, level);
            db_sql_put(&next, column);
            db_sql_put(&next, " AS ");
            db_sql_put(&next, column + 1);
        }
        db_sql_put(&next, " FROM (");
        db_sql_add(&next, b.data, b.size);
        db_sql_put(&next, ") AS ");
        db_sql_put(&next, level);
        db_free(p->db, b.data);
        b = next;
    }
    for (i = 0; i < n; i++) db_free(p->db, paths[i]);
    return stage_done(p, pl, &b, ok);
}

/* $unset (a name or names) and an exclusion's names: json_remove each. */
static int stage_unset(dparse_t *p, pipeline_t *pl, const dnode_t *v)
{
    db_sql_text_t d;
    const dnode_t *m;
    unsigned s;
    char src[48];
    int ok;
    if (v->kind != '"' && (v->kind != '[' || !v->first)) return fail(p, "$unset takes field names");
    stage_begin(p, &d, &s, src);
    db_sql_put(&d, src);
    ok = 1;
    for (m = v->kind == '"' ? v : v->first; ok && m; m = v->kind == '"' ? NULL : m->next) {
        db_sql_text_t next;
        if (m->kind != '"' || !*m->text || m->text[0] == '$') {
            ok = fail(p, "$unset takes field names");
            break;
        }
        memset(&next, 0, sizeof(next));
        next.db = p->db;
        db_sql_put(&next, "json_remove(");
        db_sql_add(&next, d.data, d.size);
        db_sql_put(&next, ", ");
        ok = put_path(p, &next, m->text);
        db_sql_put(&next, ")");
        db_free(p->db, d.data);
        d = next;
    }
    if (ok && d.failed) ok = fail(p, "out of memory");
    if (ok) ok = stage_document(p, pl, d.data, s);
    db_free(p->db, d.data);
    return ok;
}

/* The accumulators of $group, over the group's rows (gN.doc, gN.wK). */
static int put_accumulator(dparse_t *p, db_sql_text_t *b, const dnode_t *acc, unsigned g, unsigned *window)
{
    const char *name;
    const dnode_t *e;
    char src[48];
    if (acc->kind != '{' || !acc->first || acc->first->next || acc->first->key[0] != '$')
        return fail(p, "a $group field is an accumulator: {$sum: ...}");
    name = acc->first->key;
    e = acc->first;
    if (e->kind == '[' && strcmp(name, "$count"))
        return fail(p, "an accumulator takes one expression, not an array");
    sprintf(src, "g%u.doc", g);
    if (!strcmp(name, "$sum") && e->kind == '0') {
        /* {$sum: 1}: a count, times the number (an integer stays one). */
        size_t i;
        for (i = e->text[0] == '-'; e->text[i] >= '0' && e->text[i] <= '9'; i++) continue;
        db_sql_put(b, "JSON_QUERY(JSON_OBJECT('v' VALUE COUNT(*) * ");
        if (!e->text[i] && i < 10 && i > (size_t)(e->text[0] == '-')) db_sql_put(b, e->text);
        else put_constant(b, e);
        db_sql_put(b, "), '$.\"v\"')");
        return 1;
    }
    if (!strcmp(name, "$sum") || !strcmp(name, "$avg") || !strcmp(name, "$stdDevPop") ||
        !strcmp(name, "$stdDevSamp")) {
        /* Of doubles, as MongoDB's averages are: an integer function's
         * values (dsadb_doc_size) too. */
        db_sql_put(b, "JSON_QUERY(JSON_OBJECT('v' VALUE ");
        db_sql_put(b, !strcmp(name, "$sum") ? "COALESCE(SUM(" : !strcmp(name, "$avg") ? "AVG(" :
                      name[7] == 'P' ? "STDDEV_POP(" : "STDDEV_SAMP(");
        db_sql_put(b, "CAST(");
        if (!put_operand(p, b, e, src, EX_NUMBER)) return 0;
        db_sql_put(b, !strcmp(name, "$sum") ? " AS DOUBLE PRECISION)), 0)), '$.\"v\"')" :
                      " AS DOUBLE PRECISION))), '$.\"v\"')");
        return 1;
    }
    if (!strcmp(name, "$count")) {
        if (e->kind != '{' || e->first) return fail(p, "$count takes {}");
        db_sql_put(b, "JSON_QUERY(JSON_OBJECT('v' VALUE COUNT(*)), '$.\"v\"')");
        return 1;
    }
    if (!strcmp(name, "$push")) {
        db_sql_put(b, "('[' || COALESCE(STRING_AGG(");
        if (!put_operand(p, b, e, src, EX_JSON)) return 0;
        db_sql_put(b, ", ',' ORDER BY ");
        put_alias(b, "g", g, "ord");
        db_sql_put(b, "), '') || ']')");
        return 1;
    }
    if (!strcmp(name, "$addToSet")) {
        db_sql_put(b, "('[' || COALESCE(STRING_AGG(DISTINCT CAST(CAST(");
        if (!put_operand(p, b, e, src, EX_JSON)) return 0;
        db_sql_put(b, " AS JSONB) AS VARCHAR), ','), '') || ']')");
        return 1;
    }
    if (!strcmp(name, "$first") || !strcmp(name, "$last") || !strcmp(name, "$min") || !strcmp(name, "$max")) {
        char column[24];
        sprintf(column, "w%u", (*window)++);
        db_sql_put(b, "COALESCE(MIN(");
        put_alias(b, "g", g, column);
        db_sql_put(b, "), 'null')");
        return 1;
    }
    return fail(p, "an accumulator the pipeline does not support (it has $sum $avg $min $max $first $last "
                   "$push $addToSet $count $stdDevPop $stdDevSamp)");
}

/* The windows of $first, $last, $min and $max in the group's input: wK.
 * $min and $max: the first value in MongoDB's order, nulls after all. */
static int put_windows(dparse_t *p, db_sql_text_t *b, const dnode_t *spec, const char *key, unsigned s)
{
    const dnode_t *m;
    unsigned w;
    char src[48];
    sprintf(src, "s%u.doc", s);
    for (w = 0, m = spec->first; m; m = m->next) {
        const char *name;
        char column[24];
        db_sql_text_t x;
        int ordered;
        if (!strcmp(m->key, "_id") || m->kind != '{' || !m->first) continue;
        name = m->first->key;
        if (strcmp(name, "$first") && strcmp(name, "$last") && strcmp(name, "$min") && strcmp(name, "$max")) continue;
        if (!compiled(p, &x, m->first, src, EX_JSON)) return 0;
        ordered = name[1] == 'f' || name[1] == 'l';
        db_sql_put(b, !strcmp(name, "$last") ? ", LAST_VALUE(" : ", FIRST_VALUE(");
        db_sql_put(b, x.data);
        db_sql_put(b, ") OVER (PARTITION BY ");
        db_sql_put(b, key);
        db_sql_put(b, " ORDER BY ");
        if (!ordered) {
            const char *dir;
            dir = name[2] == 'a' ? " DESC, " : ", ";
            db_sql_put(b, "CASE WHEN COALESCE(json_type(");
            db_sql_put(b, x.data);
            db_sql_put(b, ", '$'), 'null') = 'null' THEN 1 ELSE 0 END, ");
            put_rank(b, x.data);
            db_sql_put(b, dir);
            put_converted(b, x.data, EX_JSON, EX_NUMBER);
            db_sql_put(b, dir);
            put_converted(b, x.data, EX_JSON, EX_STRING);
            db_sql_put(b, dir);
            db_sql_put(b, x.data);
            db_sql_put(b, dir);
        }
        put_alias(b, "s", s, "ord");
        db_sql_put(b, " ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) AS ");
        sprintf(column, "w%u", w++);
        db_sql_put(b, column);
        db_free(p->db, x.data);
    }
    return 1;
}

static int stage_group(dparse_t *p, pipeline_t *pl, const dnode_t *spec)
{
    db_sql_text_t b, key, text;
    const dnode_t *m, *id;
    unsigned s, window;
    char src[48];
    int ok;
    if (spec->kind != '{') return fail(p, "$group takes an object");
    for (id = spec->first; id && strcmp(id->key, "_id"); id = id->next) continue;
    if (!id) return fail(p, "$group needs an _id");
    for (m = spec->first; m; m = m->next)
        if (strcmp(m->key, "_id") && (strchr(m->key, '.') || m->key[0] == '$' || !*m->key))
            return fail(p, "a $group field's name has no dot and does not begin with $");
    stage_begin(p, &b, &s, src);
    if (!compiled(p, &text, id, src, EX_JSON)) return 0;
    memset(&key, 0, sizeof(key));
    key.db = p->db;
    db_sql_put(&key, "CAST(COALESCE(");
    db_sql_put(&key, text.data);
    db_sql_put(&key, ", 'null') AS JSONB)");
    ok = !key.failed;
    if (!ok) fail(p, "out of memory");
    db_sql_put(&b, "SELECT JSON_OBJECT('_id' VALUE MIN(");
    put_alias(&b, "g", s, "kt");
    db_sql_put(&b, ") FORMAT JSON");
    window = 0;
    for (m = spec->first; ok && m; m = m->next) {
        if (!strcmp(m->key, "_id")) continue;
        db_sql_put(&b, ", ");
        put_literal(&b, m->key);
        db_sql_put(&b, " VALUE ");
        ok = put_accumulator(p, &b, m, s, &window);
        db_sql_put(&b, " FORMAT JSON");
    }
    db_sql_put(&b, ") AS doc, ROW_NUMBER() OVER (ORDER BY ");
    put_alias(&b, "g", s, "k");
    db_sql_put(&b, ") AS ord FROM (SELECT ");
    put_alias(&b, "s", s, "doc");
    db_sql_put(&b, ", ");
    put_alias(&b, "s", s, "ord");
    db_sql_put(&b, ", ");
    if (ok) db_sql_add(&b, key.data, key.size);
    db_sql_put(&b, " AS k, COALESCE(");
    if (ok) db_sql_put(&b, text.data);
    db_sql_put(&b, ", 'null') AS kt");
    if (ok) ok = put_windows(p, &b, spec, key.data, s);
    stage_from(pl, &b, s);
    db_sql_put(&b, ") AS ");
    put_alias(&b, "g", s, NULL);
    db_sql_put(&b, " GROUP BY ");
    put_alias(&b, "g", s, "k");
    db_free(p->db, key.data);
    db_free(p->db, text.data);
    return stage_done(p, pl, &b, ok);
}

/* $unwind: "$path" or {path, includeArrayIndex, preserveNullAndEmptyArrays}. */
static int stage_unwind(dparse_t *p, pipeline_t *pl, const dnode_t *spec)
{
    db_sql_text_t b;
    const char *path, *index;
    int preserve, ok;
    unsigned s;
    char src[48], e[32];
    path = index = NULL;
    preserve = 0;
    if (spec->kind == '"') path = spec->text;
    else if (spec->kind == '{') {
        const dnode_t *m;
        for (m = spec->first; m; m = m->next) {
            if (!strcmp(m->key, "path") && m->kind == '"') path = m->text;
            else if (!strcmp(m->key, "includeArrayIndex") && m->kind == '"') index = m->text;
            else if (!strcmp(m->key, "preserveNullAndEmptyArrays") && (m->kind == 't' || m->kind == 'f'))
                preserve = m->kind == 't';
            else return fail(p, "$unwind takes path, includeArrayIndex and preserveNullAndEmptyArrays");
        }
    }
    if (!path || path[0] != '$' || path[1] == '$' || !path[1]) return fail(p, "$unwind takes a field path: \"$a\"");
    if (index && (!*index || index[0] == '$')) return fail(p, "includeArrayIndex names a field");
    stage_begin(p, &b, &s, src);
    sprintf(e, "e%u", s);
    /* doc with the element in the array's place; a document kept without
     * one keeps its value (an empty array is taken out). */
    db_sql_put(&b, "SELECT CASE WHEN ");
    db_sql_put(&b, e);
    db_sql_put(&b, ".v IS NULL THEN CASE WHEN json_type(");
    db_sql_put(&b, src);
    db_sql_put(&b, ", ");
    ok = put_path(p, &b, path + 1);
    db_sql_put(&b, ") = 'array' THEN json_remove(");
    db_sql_put(&b, src);
    db_sql_put(&b, ", ");
    put_path(p, &b, path + 1);
    db_sql_put(&b, ") ELSE ");
    db_sql_put(&b, src);
    db_sql_put(&b, " END ELSE json_set(");
    db_sql_put(&b, src);
    db_sql_put(&b, ", ");
    put_path(p, &b, path + 1);
    db_sql_put(&b, ", CAST(");
    db_sql_put(&b, e);
    db_sql_put(&b, ".v AS VARCHAR)) END AS doc, ");
    if (index) {
        /* Its index: null for a value that is no array. */
        db_sql_put(&b, "CASE WHEN ");
        db_sql_put(&b, e);
        db_sql_put(&b, ".v IS NOT NULL AND json_type(");
        db_sql_put(&b, src);
        db_sql_put(&b, ", ");
        put_path(p, &b, path + 1);
        db_sql_put(&b, ") = 'array' THEN CAST(");
        db_sql_put(&b, e);
        db_sql_put(&b, ".n - 1 AS VARCHAR) ELSE 'null' END AS ix, ");
    }
    db_sql_put(&b, "ROW_NUMBER() OVER (ORDER BY ");
    put_alias(&b, "s", s, "ord");
    db_sql_put(&b, ", ");
    db_sql_put(&b, e);
    db_sql_put(&b, ".n) AS ord");
    stage_from(pl, &b, s);
    db_sql_put(&b, preserve ? " LEFT JOIN LATERAL " : " CROSS JOIN LATERAL ");
    /* An array's elements; any other value but null as an array of one. */
    db_sql_put(&b, "jsonb_array_elements(CAST(CASE json_type(");
    db_sql_put(&b, src);
    db_sql_put(&b, ", ");
    put_path(p, &b, path + 1);
    db_sql_put(&b, ") WHEN 'array' THEN JSON_QUERY(");
    db_sql_put(&b, src);
    db_sql_put(&b, ", ");
    put_path(p, &b, path + 1);
    db_sql_put(&b, ") WHEN 'null' THEN NULL ELSE '[' || JSON_QUERY(");
    db_sql_put(&b, src);
    db_sql_put(&b, ", ");
    put_path(p, &b, path + 1);
    db_sql_put(&b, ") || ']' END AS JSONB)) WITH ORDINALITY AS ");
    db_sql_put(&b, e);
    db_sql_put(&b, "(v, n)");
    if (preserve) db_sql_put(&b, " ON TRUE");
    if (ok && index) {
        /* The index as a field, set over the stage's rows. */
        db_sql_text_t outer;
        char u[32], x[48], ix[48];
        sprintf(u, "u%u", s);
        sprintf(x, "%s.doc", u);
        sprintf(ix, "%s.ix", u);
        memset(&outer, 0, sizeof(outer));
        outer.db = p->db;
        db_sql_put(&outer, "SELECT ");
        ok = put_set(p, &outer, x, index, ix, 0);
        db_sql_put(&outer, " AS doc, ");
        db_sql_put(&outer, u);
        db_sql_put(&outer, ".ord AS ord FROM (");
        db_sql_add(&outer, b.data, b.size);
        db_sql_put(&outer, ") AS ");
        db_sql_put(&outer, u);
        db_free(p->db, b.data);
        b = outer;
    }
    return stage_done(p, pl, &b, ok);
}

/* $lookup {from, localField, foreignField, as}: the documents of from
 * whose foreignField equals localField, MongoDB's way: an array on
 * either side matches by its elements; null and missing are one. */
static int stage_lookup(dparse_t *p, pipeline_t *pl, const dnode_t *spec)
{
    db_sql_text_t b, l, f;
    const dnode_t *m;
    const char *from, *local, *foreign, *as;
    unsigned s;
    char src[48], fa[32], la[32], x[48], v[48];
    int ok;
    from = local = foreign = as = NULL;
    if (spec->kind != '{') return fail(p, "$lookup takes an object");
    for (m = spec->first; m; m = m->next) {
        if (m->kind != '"') return fail(p, "$lookup takes from, localField, foreignField and as (not a pipeline)");
        if (!strcmp(m->key, "from")) from = m->text;
        else if (!strcmp(m->key, "localField")) local = m->text;
        else if (!strcmp(m->key, "foreignField")) foreign = m->text;
        else if (!strcmp(m->key, "as")) as = m->text;
        else return fail(p, "$lookup takes from, localField, foreignField and as (not a pipeline)");
    }
    if (!from || !local || !foreign || !as || !*as || as[0] == '$')
        return fail(p, "$lookup takes from, localField, foreignField and as");
    stage_begin(p, &b, &s, src);
    sprintf(fa, "f%u", s);
    sprintf(la, "l%u", s);
    memset(&l, 0, sizeof(l));
    l.db = p->db;
    memset(&f, 0, sizeof(f));
    f.db = p->db;
    db_sql_put(&l, "JSON_QUERY(");
    db_sql_put(&l, src);
    db_sql_put(&l, ", ");
    ok = put_path(p, &l, local);
    db_sql_put(&l, ")");
    db_sql_put(&f, "JSON_QUERY(");
    db_sql_put(&f, fa);
    db_sql_put(&f, ".doc, ");
    if (ok) ok = put_path(p, &f, foreign);
    db_sql_put(&f, ")");
    if (ok && (l.failed || f.failed)) ok = fail(p, "out of memory");
    sprintf(x, "%s.doc", la);
    sprintf(v, "%s.v", la);
    db_sql_put(&b, "SELECT ");
    if (ok) ok = put_set(p, &b, x, as, v, 0);
    db_sql_put(&b, " AS doc, ");
    db_sql_put(&b, la);
    db_sql_put(&b, ".ord AS ord FROM (SELECT ");
    put_alias(&b, "s", s, "doc");
    db_sql_put(&b, ", ");
    put_alias(&b, "s", s, "ord");
    db_sql_put(&b, ", COALESCE((SELECT '[' || STRING_AGG(");
    db_sql_put(&b, fa);
    db_sql_put(&b, ".doc, ',' ORDER BY ");
    db_sql_put(&b, fa);
    db_sql_put(&b, ".id) || ']' FROM ");
    put_name(&b, from);
    db_sql_put(&b, " AS ");
    db_sql_put(&b, fa);
    db_sql_put(&b, " WHERE dsadb_doc_matches(");
    if (ok) {
        db_sql_add(&b, l.data, l.size);
        db_sql_put(&b, ", ");
        db_sql_add(&b, f.data, f.size);
    }
    db_sql_put(&b, ")), '[]') AS v");
    stage_from(pl, &b, s);
    db_sql_put(&b, ") AS ");
    db_sql_put(&b, la);
    db_free(p->db, l.data);
    db_free(p->db, f.data);
    return stage_done(p, pl, &b, ok);
}

static int pipeline_stages(dparse_t *p, pipeline_t *pl, const dnode_t *stages, int facet);

/* $facet {name: [stages], ...}: one document of each sub-pipeline's
 * documents, every one over this stage's input. */
static int stage_facet(dparse_t *p, pipeline_t *pl, const dnode_t *spec)
{
    db_sql_text_t b;
    const dnode_t *m;
    int ok;
    if (spec->kind != '{' || !spec->first) return fail(p, "$facet takes an object of pipelines");
    memset(&b, 0, sizeof(b));
    b.db = p->db;
    db_sql_put(&b, "SELECT JSON_OBJECT(");
    ok = 1;
    for (m = spec->first; ok && m; m = m->next) {
        pipeline_t sub;
        unsigned x;
        if (m->kind != '[' || !*m->key || m->key[0] == '$' || strchr(m->key, '.'))
            return stage_done(p, pl, &b, fail(p, "$facet takes an object of pipelines"));
        memset(&sub, 0, sizeof(sub));
        sub.q.db = p->db;
        db_sql_add(&sub.q, pl->q.data, pl->q.size);
        ok = pipeline_stages(p, &sub, m, 1);
        if (ok && sub.q.failed) ok = fail(p, "out of memory");
        x = ++p->aliases;
        if (m != spec->first) db_sql_put(&b, ", ");
        put_literal(&b, m->key);
        db_sql_put(&b, " VALUE (SELECT '[' || COALESCE(STRING_AGG(");
        put_alias(&b, "x", x, "doc");
        db_sql_put(&b, ", ',' ORDER BY ");
        put_alias(&b, "x", x, "ord");
        db_sql_put(&b, "), '') || ']' FROM (");
        if (ok) db_sql_add(&b, sub.q.data, sub.q.size);
        db_sql_put(&b, ") AS ");
        put_alias(&b, "x", x, NULL);
        db_sql_put(&b, ") FORMAT JSON");
        db_free(p->db, sub.q.data);
    }
    db_sql_put(&b, ") AS doc, 1 AS ord");
    return stage_done(p, pl, &b, ok);
}

/* $unionWith "c" or {coll, pipeline}: then the documents of another
 * collection, through its pipeline. */
static int stage_union(dparse_t *p, pipeline_t *pl, const dnode_t *spec)
{
    db_sql_text_t b;
    pipeline_t other;
    const char *coll;
    const dnode_t *m, *stages;
    unsigned s, t;
    int ok;
    coll = NULL;
    stages = NULL;
    if (spec->kind == '"') coll = spec->text;
    else if (spec->kind == '{')
        for (m = spec->first; m; m = m->next) {
            if (!strcmp(m->key, "coll") && m->kind == '"') coll = m->text;
            else if (!strcmp(m->key, "pipeline") && m->kind == '[') stages = m;
            else return fail(p, "$unionWith takes a collection, or {coll, pipeline}");
        }
    if (!coll || !*coll) return fail(p, "$unionWith takes a collection, or {coll, pipeline}");
    memset(&other, 0, sizeof(other));
    other.q.db = p->db;
    db_sql_put(&other.q, "SELECT doc, id AS ord FROM ");
    put_name(&other.q, coll);
    ok = !stages || pipeline_stages(p, &other, stages, 1);
    if (ok && other.q.failed) ok = fail(p, "out of memory");
    s = ++p->aliases;
    t = ++p->aliases;
    memset(&b, 0, sizeof(b));
    b.db = p->db;
    db_sql_put(&b, "SELECT ");
    put_alias(&b, "u", s, "doc");
    db_sql_put(&b, ", ROW_NUMBER() OVER (ORDER BY ");
    put_alias(&b, "u", s, "part");
    db_sql_put(&b, ", ");
    put_alias(&b, "u", s, "ord");
    db_sql_put(&b, ") AS ord FROM (SELECT ");
    put_alias(&b, "s", s, "doc");
    db_sql_put(&b, ", ");
    put_alias(&b, "s", s, "ord");
    db_sql_put(&b, ", 0 AS part");
    stage_from(pl, &b, s);
    db_sql_put(&b, " UNION ALL SELECT ");
    put_alias(&b, "s", t, "doc");
    db_sql_put(&b, ", ");
    put_alias(&b, "s", t, "ord");
    db_sql_put(&b, ", 1 AS part FROM (");
    if (ok) db_sql_add(&b, other.q.data, other.q.size);
    db_sql_put(&b, ") AS ");
    put_alias(&b, "s", t, NULL);
    db_sql_put(&b, ") AS ");
    put_alias(&b, "u", s, NULL);
    db_free(p->db, other.q.data);
    return stage_done(p, pl, &b, ok);
}

static int pipeline_stage(dparse_t *p, pipeline_t *pl, const dnode_t *stage, int facet)
{
    const char *name;
    const dnode_t *v;
    db_sql_text_t b;
    unsigned s;
    char src[48];
    int ok;
    if (stage->kind != '{' || !stage->first || stage->first->next || stage->first->key[0] != '$')
        return fail(p, "a pipeline stage is an object of one $stage");
    name = stage->first->key;
    v = stage->first;
    if (!strcmp(name, "$match")) {
        if (v->kind != '{') return fail(p, "$match takes a filter");
        stage_begin(p, &b, &s, src);
        db_sql_put(&b, "SELECT ");
        put_alias(&b, "s", s, "doc");
        db_sql_put(&b, ", ");
        put_alias(&b, "s", s, "ord");
        stage_from(pl, &b, s);
        db_sql_put(&b, " WHERE ");
        p->column = src;
        ok = put_filter(p, &b, v);
        p->column = NULL;
        return stage_done(p, pl, &b, ok);
    }
    if (!strcmp(name, "$sort")) {
        if (v->kind != '{' || !v->first) return fail(p, "$sort takes an object of fields");
        stage_begin(p, &b, &s, src);
        db_sql_put(&b, "SELECT ");
        put_alias(&b, "s", s, "doc");
        db_sql_put(&b, ", ROW_NUMBER() OVER (ORDER BY ");
        p->column = src;
        ok = put_sort(p, &b, v);
        p->column = NULL;
        put_alias(&b, "s", s, "ord");
        db_sql_put(&b, ") AS ord");
        stage_from(pl, &b, s);
        return stage_done(p, pl, &b, ok);
    }
    if (!strcmp(name, "$skip") || !strcmp(name, "$limit") || !strcmp(name, "$sample")) {
        const dnode_t *count;
        count = v;
        if (name[2] == 'a') {
            const dnode_t *m;
            if (v->kind != '{') return fail(p, "$sample takes {size: n}");
            for (count = NULL, m = v->first; m; m = m->next)
                if (!strcmp(m->key, "size")) count = m;
                else return fail(p, "$sample takes {size: n}");
            if (!count) return fail(p, "$sample takes {size: n}");
        }
        if (!count_value(p, count, "$skip, $limit and $sample take a count")) return 0;
        if (name[1] == 'l' && !strtol(count->text, NULL, 10)) return fail(p, "$limit takes a count above 0");
        stage_begin(p, &b, &s, src);
        db_sql_put(&b, "SELECT ");
        put_alias(&b, "s", s, "doc");
        db_sql_put(&b, ", ");
        put_alias(&b, "s", s, "ord");
        if (name[2] == 'a') {
            /* $sample: in a random order, the first n. */
            db_sql_put(&b, " FROM (SELECT ");
            put_alias(&b, "r", s, "doc");
            db_sql_put(&b, ", ROW_NUMBER() OVER (ORDER BY RANDOM()) AS ord FROM (");
            db_sql_add(&b, pl->q.data, pl->q.size);
            db_sql_put(&b, ") AS ");
            put_alias(&b, "r", s, NULL);
            db_sql_put(&b, ") AS ");
            put_alias(&b, "s", s, NULL);
        } else stage_from(pl, &b, s);
        db_sql_put(&b, " ORDER BY ");
        put_alias(&b, "s", s, "ord");
        db_sql_put(&b, name[2] == 'k' ? " OFFSET " : " LIMIT ");
        db_sql_put(&b, count->text);
        return stage_done(p, pl, &b, 1);
    }
    if (!strcmp(name, "$project")) return stage_project(p, pl, v);
    if (!strcmp(name, "$addFields") || !strcmp(name, "$set")) return stage_add_fields(p, pl, v);
    if (!strcmp(name, "$unset")) return stage_unset(p, pl, v);
    if (!strcmp(name, "$replaceRoot") || !strcmp(name, "$replaceWith")) {
        const dnode_t *root;
        db_sql_text_t x;
        root = v;
        if (!strcmp(name, "$replaceRoot")) {
            const dnode_t *m;
            if (v->kind != '{') return fail(p, "$replaceRoot takes {newRoot: ...}");
            for (root = NULL, m = v->first; m; m = m->next)
                if (!strcmp(m->key, "newRoot")) root = m;
                else return fail(p, "$replaceRoot takes {newRoot: ...}");
            if (!root) return fail(p, "$replaceRoot takes {newRoot: ...}");
        }
        stage_begin(p, &b, &s, src);
        if (!compiled(p, &x, root, src, EX_JSON)) return 0;
        db_sql_put(&b, "CASE WHEN json_type(");
        db_sql_put(&b, x.data);
        db_sql_put(&b, ", '$') = 'object' THEN ");
        db_sql_put(&b, x.data);
        db_sql_put(&b, " ELSE ");
        put_raise(&b, "the new root is no document");
        db_sql_put(&b, " END");
        db_free(p->db, x.data);
        ok = !b.failed || fail(p, "out of memory");
        if (ok) ok = stage_document(p, pl, b.data, s);
        db_free(p->db, b.data);
        return ok;
    }
    if (!strcmp(name, "$count")) {
        if (v->kind != '"' || !*v->text || v->text[0] == '$' || strchr(v->text, '.'))
            return fail(p, "$count takes a field name");
        stage_begin(p, &b, &s, src);
        db_sql_put(&b, "SELECT JSON_OBJECT(");
        put_literal(&b, v->text);
        db_sql_put(&b, " VALUE COUNT(*)) AS doc, 1 AS ord");
        stage_from(pl, &b, s);
        db_sql_put(&b, " HAVING COUNT(*) > 0");
        return stage_done(p, pl, &b, 1);
    }
    if (!strcmp(name, "$group")) return stage_group(p, pl, v);
    if (!strcmp(name, "$sortByCount")) {
        /* {$group: {_id: expr, count: {$sum: 1}}}, then the most first. */
        dnode_t group, id, count, one;
        memset(&group, 0, sizeof(group));
        memset(&count, 0, sizeof(count));
        memset(&one, 0, sizeof(one));
        if (v->kind == '{' && !(v->first && v->first->key[0] == '$'))
            return fail(p, "$sortByCount takes an expression");
        id = *v;
        id.key = (char *)"_id";
        id.next = &count;
        one.kind = '0';
        one.text = (char *)"1";
        one.size = 1;
        one.key = (char *)"$sum";
        count.kind = '{';
        count.key = (char *)"count";
        count.first = &one;
        group.kind = '{';
        group.first = &id;
        if (!stage_group(p, pl, &group)) return 0;
        stage_begin(p, &b, &s, src);
        db_sql_put(&b, "SELECT ");
        put_alias(&b, "s", s, "doc");
        db_sql_put(&b, ", ROW_NUMBER() OVER (ORDER BY JSON_VALUE(");
        db_sql_put(&b, src);
        db_sql_put(&b, ", '$.\"count\"' RETURNING DOUBLE PRECISION) DESC, ");
        put_alias(&b, "s", s, "ord");
        db_sql_put(&b, ") AS ord");
        stage_from(pl, &b, s);
        return stage_done(p, pl, &b, 1);
    }
    if (!strcmp(name, "$unwind")) return stage_unwind(p, pl, v);
    if (!strcmp(name, "$lookup")) return stage_lookup(p, pl, v);
    if (!strcmp(name, "$unionWith")) return stage_union(p, pl, v);
    if (!strcmp(name, "$facet")) {
        if (facet) return fail(p, "$facet does not take $facet");
        return stage_facet(p, pl, v);
    }
    return fail(p, "a stage the pipeline does not support (it has $match $sort $skip $limit $sample $project "
                   "$addFields $set $unset $replaceRoot $replaceWith $count $group $sortByCount $unwind "
                   "$lookup $unionWith $facet)");
}

static int pipeline_stages(dparse_t *p, pipeline_t *pl, const dnode_t *stages, int facet)
{
    const dnode_t *stage;
    if (stages->kind != '[') return fail(p, "a pipeline is an array of stages");
    for (stage = stages->first; stage; stage = stage->next)
        if (!pipeline_stage(p, pl, stage, facet)) return 0;
    return 1;
}

/* SELECT doc FROM (the pipeline's last stage) ORDER BY ord. */
static int put_pipeline(dparse_t *p, db_sql_text_t *b, const char *collection, const dnode_t *stages)
{
    pipeline_t pl;
    const dnode_t *first;
    memset(&pl, 0, sizeof(pl));
    pl.q.db = p->db;
    if (stages->kind != '[') return fail(p, "aggregate takes an array of stages");
    db_sql_put(&pl.q, "SELECT doc, id AS ord FROM ");
    put_name(&pl.q, collection);
    first = stages->first;
    if (first && first->kind == '{' && first->first && !first->first->next && !strcmp(first->first->key, "$match") &&
        first->first->kind == '{') {
        /* A first $match filters the collection itself, as a find's filter
         * does: its fields' indexes answer it. */
        db_sql_put(&pl.q, " WHERE ");
        if (!put_filter(p, &pl.q, first->first)) {
            db_free(p->db, pl.q.data);
            return 0;
        }
        first = first->next;
    }
    for (; first; first = first->next)
        if (!pipeline_stage(p, &pl, first, 0)) {
            db_free(p->db, pl.q.data);
            return 0;
        }
    if (pl.q.failed) {
        db_free(p->db, pl.q.data);
        return fail(p, "out of memory");
    }
    db_sql_put(b, "SELECT r.doc FROM (");
    db_sql_add(b, pl.q.data, pl.q.size);
    db_sql_put(b, ") AS r ORDER BY r.ord");
    db_free(p->db, pl.q.data);
    return 1;
}

static int compile(dparse_t *p, db_sql_text_t *b)
{
    char *collection;
    const char *m;
    size_t mn, count, i;
    dnode_t *args[4];
    int ok, numeric;
    collection = NULL;
    p->pos += 3;                  /* "db." */
    space(p);
    if (call(p, "createCollection", args, 2, &count)) {
        if (count < 1 || args[0]->kind != '"') return fail(p, "createCollection takes a name");
        db_sql_put(b, "CREATE TABLE ");
        put_name(b, args[0]->text);
        db_sql_put(b, " (id INTEGER GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY, "
                      "doc TEXT NOT NULL CHECK (doc IS JSON OBJECT))");
        goto end;
    }
    if (p->error) return 0;
    if (call(p, "getCollection", args, 1, &count)) {
        if (count != 1 || args[0]->kind != '"') return fail(p, "getCollection takes a name");
        collection = args[0]->text;
    } else {
        size_t start;
        if (p->error) return 0;
        start = p->pos;
        if (!ident_start(peek(p)) || peek(p) == '$') return fail(p, "expected a collection name");
        while (ident_part(peek(p))) p->pos++;
        collection = (char *)db_alloc(p->db, p->pos - start + 1);
        if (!collection) return fail(p, "out of memory");
        memcpy(collection, p->s + start, p->pos - start);
        collection[p->pos - start] = 0;
        {
            dnode_t *holder;
            holder = node(p, '"');
            if (!holder) {
                db_free(p->db, collection);
                return 0;
            }
            holder->text = collection;
        }
    }
    if (!take(p, '.')) return fail(p, "expected '.' and a method");
    space(p);
    p->collection = collection;
    m = p->s + p->pos;
    mn = 0;
    while (ident_part(peek(p))) {
        p->pos++;
        mn++;
    }
    p->pos -= mn;
    ok = 1;
    if (method_is(m, mn, "insertOne") || method_is(m, mn, "insertMany")) {
        call(p, method_is(m, mn, "insertOne") ? "insertOne" : "insertMany", args, 2, &count);
        if (p->error) return 0;
        if (count < 1) return fail(p, "insertOne takes a document; insertMany an array of them");
        note_drops(p, collection, args[0], NULL);
        db_sql_put(b, "INSERT INTO ");
        put_name(b, collection);
        db_sql_put(b, " (doc) VALUES ");
        if (method_is(m, mn, "insertOne")) {
            if (args[0]->kind != '{') return fail(p, "a document is an object");
            db_sql_put(b, "(");
            put_json_literal(p, b, args[0]);
            db_sql_put(b, ")");
        } else {
            const dnode_t *d;
            if (args[0]->kind != '[' || !args[0]->first) return fail(p, "insertMany takes a non-empty array");
            for (d = args[0]->first; d; d = d->next) {
                if (d->kind != '{') return fail(p, "a document is an object");
                db_sql_put(b, d == args[0]->first ? "(" : ", (");
                put_json_literal(p, b, d);
                db_sql_put(b, ")");
            }
        }
    } else if (method_is(m, mn, "find") || method_is(m, mn, "findOne")) {
        dnode_t *sort, *skip, *limit, *more[1];
        int one;
        one = method_is(m, mn, "findOne");
        call(p, one ? "findOne" : "find", args, 2, &count);
        if (p->error) return 0;
        if (count == 2 && (args[1]->kind != '{' || args[1]->first))
            return fail(p, "projections are not supported: find returns whole documents");
        sort = skip = limit = NULL;
        while (!one && take(p, '.')) {
            size_t c;
            if (call(p, "sort", more, 1, &c) && c == 1) sort = more[0];
            else if (!p->error && call(p, "skip", more, 1, &c) && c == 1) skip = more[0];
            else if (!p->error && call(p, "limit", more, 1, &c) && c == 1) limit = more[0];
            else return fail(p, "find takes .sort({...}), .skip(n) and .limit(n)");
        }
        if (p->error) return 0;
        db_sql_put(b, "SELECT id, doc FROM ");
        put_name(b, collection);
        if (!where(p, b, args, count)) return 0;
        db_sql_put(b, " ORDER BY ");
        if (sort && !put_sort(p, b, sort)) return 0;
        db_sql_put(b, "id");
        if (one) db_sql_put(b, " LIMIT 1");
        if (limit) {
            if (!count_value(p, limit, "limit takes a count")) return 0;
            db_sql_put(b, " LIMIT ");
            db_sql_put(b, limit->text);
        }
        if (skip) {
            if (!count_value(p, skip, "skip takes a count")) return 0;
            db_sql_put(b, " OFFSET ");
            db_sql_put(b, skip->text);
        }
    } else if (method_is(m, mn, "aggregate")) {
        call(p, "aggregate", args, 2, &count);
        if (p->error) return 0;
        if (count < 1) return fail(p, "aggregate takes an array of stages");
        ok = put_pipeline(p, b, collection, args[0]);
    } else if (method_is(m, mn, "countDocuments")) {
        call(p, "countDocuments", args, 1, &count);
        if (p->error) return 0;
        db_sql_put(b, "SELECT count(*) AS count FROM ");
        put_name(b, collection);
        ok = where(p, b, args, count);
    } else if (method_is(m, mn, "deleteOne") || method_is(m, mn, "deleteMany")) {
        int one;
        one = method_is(m, mn, "deleteOne");
        call(p, one ? "deleteOne" : "deleteMany", args, 1, &count);
        if (p->error) return 0;
        if (count != 1) return fail(p, "delete takes a filter");
        db_sql_put(b, "DELETE FROM ");
        put_name(b, collection);
        ok = one ? where_one(p, b, collection, args, count) : where(p, b, args, count);
    } else if (method_is(m, mn, "updateOne") || method_is(m, mn, "updateMany") || method_is(m, mn, "replaceOne")) {
        int replace, one;
        replace = method_is(m, mn, "replaceOne");
        one = !method_is(m, mn, "updateMany");
        call(p, replace ? "replaceOne" : one ? "updateOne" : "updateMany", args, 2, &count);
        if (p->error) return 0;
        if (count != 2) return fail(p, "an update takes a filter and an update");
        note_drops(p, collection, replace ? args[1] : NULL, replace ? NULL : args[1]);
        db_sql_put(b, "UPDATE ");
        put_name(b, collection);
        db_sql_put(b, " SET doc = ");
        if (replace) {
            if (args[1]->kind != '{' || (args[1]->first && args[1]->first->key[0] == '$'))
                return fail(p, "replaceOne takes a document without operators");
            put_json_literal(p, b, args[1]);
        } else if (!put_update(p, b, args[1]))
            return 0;
        ok = one ? where_one(p, b, collection, args, 1) : where(p, b, args, 1);
    } else if (method_is(m, mn, "createIndex")) {
        const dnode_t *k;
        call(p, "createIndex", args, 2, &count);
        if (p->error) return 0;
        if (count < 1 || args[0]->kind != '{' || !args[0]->first)
            return fail(p, "createIndex takes an object of fields");
        /* An index on each field as filters read it: its text (strings,
         * Booleans), or with {kind: "number"} its number (numbers,
         * ranges). Named collection_field_1[_number]. */
        numeric = 0;
        if (count == 2) {
            const dnode_t *o;
            if (args[1]->kind != '{') return fail(p, "createIndex options are an object");
            for (o = args[1]->first; o; o = o->next) {
                if (!strcmp(o->key, "kind") && o->kind == '"' && !strcmp(o->text, "number")) numeric = 1;
                else if (!strcmp(o->key, "kind") && o->kind == '"' && !strcmp(o->text, "text")) numeric = 0;
                else if (strcmp(o->key, "name") && strcmp(o->key, "background"))
                    return fail(p, "createIndex takes the option kind: \"text\" or \"number\"");
            }
        }
        db_sql_put(b, "CREATE INDEX ");
        {
            db_sql_text_t name;
            memset(&name, 0, sizeof(name));
            name.db = p->db;
            db_sql_put(&name, collection);
            for (k = args[0]->first; k; k = k->next) {
                db_sql_put(&name, "_");
                db_sql_put(&name, k->key);
                db_sql_put(&name, "_1");
            }
            if (numeric) db_sql_put(&name, "_number");
            db_sql_put(&name, "");
            if (name.failed || !name.data) return fail(p, "out of memory");
            put_name(b, name.data);
            db_free(p->db, name.data);
        }
        db_sql_put(b, " ON ");
        put_name(b, collection);
        db_sql_put(b, " (");
        for (k = args[0]->first; k; k = k->next) {
            if (k != args[0]->first) db_sql_put(b, ", ");
            db_sql_put(b, "(");
            if (numeric) put_number(p, b, k->key);
            else put_text(p, b, k->key);
            db_sql_put(b, ")");
        }
        db_sql_put(b, ")");
        {
            /* Each field's guard, when no document holds an array on it:
             * the index answers filters of the field while it holds none. */
            db_sql_text_t guards;
            const db_table_t *t;
            memset(&guards, 0, sizeof(guards));
            guards.db = p->db;
            t = collection_table(p, collection);
            for (k = args[0]->first; k; k = k->next) {
                char name[64];
                if (!plain_path(k->key) || !guard_name(name, collection, k->key) || (t && has_check(t, name)))
                    continue;
                db_sql_put(&guards, " IF NOT EXISTS (SELECT 1 FROM ");
                put_name(&guards, collection);
                db_sql_put(&guards, " WHERE ");
                if (!put_arrays_on(p, &guards, k->key, 0)) {
                    db_free(p->db, guards.data);
                    return 0;
                }
                db_sql_put(&guards, ") THEN ALTER TABLE ");
                put_name(&guards, collection);
                db_sql_put(&guards, " ADD CONSTRAINT ");
                put_name(&guards, name);
                db_sql_put(&guards, " CHECK ");
                if (!put_arrays_on(p, &guards, k->key, 1)) {
                    db_free(p->db, guards.data);
                    return 0;
                }
                db_sql_put(&guards, "; END IF;");
            }
            if (guards.size) {
                db_sql_text_t block;
                memset(&block, 0, sizeof(block));
                block.db = p->db;
                db_sql_put(&block, "BEGIN ATOMIC ");
                db_sql_add(&block, b->data, b->size);
                db_sql_put(&block, ";");
                db_sql_add(&block, guards.data, guards.size);
                db_sql_put(&block, " END");
                db_free(p->db, b->data);
                *b = block;
            }
            db_free(p->db, guards.data);
            if (b->failed) return fail(p, "out of memory");
        }
    } else if (method_is(m, mn, "drop")) {
        call(p, "drop", args, 0, &count);
        if (p->error) return 0;
        db_sql_put(b, "DROP TABLE ");
        put_name(b, collection);
    } else
        return fail(p, "an unknown method (the API has insertOne insertMany find findOne countDocuments "
                       "updateOne updateMany replaceOne deleteOne deleteMany createIndex drop)");
    if (!ok) return 0;
    if (!wrap_drops(p, b, collection)) return 0;
end:
    (void)i;
    take(p, ';');
    space(p);
    if (p->pos != p->n) return fail(p, "extra text after the call");
    return 1;
}

db_status_t db_document_rewrite(db_t *db, const char *sql, size_t size, char **out)
{
    dparse_t p;
    db_sql_text_t b;
    size_t i;
    *out = NULL;
    for (i = 0; i < size && blank((unsigned char)sql[i]); i++) continue;
    if (size - i < 4 || memcmp(sql + i, "db.", 3) || !ident_start((unsigned char)sql[i + 3])) return DB_OK;
    memset(&p, 0, sizeof(p));
    p.db = db;
    p.s = sql;
    p.n = size;
    p.pos = i;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (!compile(&p, &b) || b.failed) {
        db_status_t status;
        status = p.error && strcmp(p.error, "out of memory")
                     ? db_fail_state(db, "42601", DB_SYNTAX, p.error_at, p.error)
                     : db_alloc_error(db);
        free_nodes(&p);
        db_free(db, b.data);
        return status;
    }
    free_nodes(&p);
    db_sql_put(&b, "");
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    *out = b.data;
    return DB_OK;
}
