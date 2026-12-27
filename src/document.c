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
} dparse_t;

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

static void put_type(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_put(b, "json_type(doc, ");
    put_path(p, b, field);
    db_sql_put(b, ")");
}

static void put_number(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_put(b, "JSON_VALUE(doc, ");
    put_path(p, b, field);
    db_sql_put(b, " RETURNING DOUBLE PRECISION)");
}

static void put_text(dparse_t *p, db_sql_text_t *b, const char *field)
{
    db_sql_put(b, "JSON_VALUE(doc, ");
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
        } else if (m->key[0] == '$') {
            return fail(p, "an operator this API does not support at the top of a filter ($and $or $nor)");
        } else if (!put_field(p, b, m->key, m))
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

/* An update document's operators as the new doc: $set, $unset, $inc. */
static int put_update(dparse_t *p, db_sql_text_t *b, const dnode_t *u)
{
    db_sql_text_t inner;
    const dnode_t *op, *f;
    if (u->kind != '{' || !u->first) return fail(p, "an update is an object of $set, $unset or $inc");
    memset(&inner, 0, sizeof(inner));
    inner.db = p->db;
    db_sql_put(&inner, "doc");
    for (op = u->first; op; op = op->next) {
        if (op->kind != '{') return fail(p, "$set, $unset and $inc take an object");
        for (f = op->first; f; f = f->next) {
            db_sql_text_t next;
            memset(&next, 0, sizeof(next));
            next.db = p->db;
            if (!strcmp(op->key, "$set")) {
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
                return fail(p, "an update operator this API does not support (it has $set $unset $inc)");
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
    } else if (method_is(m, mn, "drop")) {
        call(p, "drop", args, 0, &count);
        if (p->error) return 0;
        db_sql_put(b, "DROP TABLE ");
        put_name(b, collection);
    } else
        return fail(p, "an unknown method (the API has insertOne insertMany find findOne countDocuments "
                       "updateOne updateMany replaceOne deleteOne deleteMany createIndex drop)");
    if (!ok) return 0;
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
