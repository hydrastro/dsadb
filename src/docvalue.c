/* The aggregation pipeline's values (document.c): SQL functions over a
 * document value's JSON text, NULL for a missing one, in MongoDB's
 * meaning. Each reads its operand once, so that an expression's SQL
 * grows as the expression does, and each does in C what a CASE over
 * json_type would do in many nodes.
 *
 *   dsadb_doc_rank(j)              0 missing, 1 null, 2 numbers, 3 strings,
 *                                  4 objects, 5 arrays, 6 Booleans
 *   dsadb_doc_compare(a, b)        -1, 0, 1 in MongoDB's order: by rank,
 *                                  then numbers by value, strings by their
 *                                  bytes, objects field by field (the
 *                                  value's rank, the name, the value),
 *                                  arrays element by element, false first
 *   dsadb_doc_number(j, strict)    a number's value; NULL for null, missing
 *                                  and (lenient) anything else, which is
 *                                  an error when strict
 *   dsadb_doc_string(j, mode)      a string's text: 0 lenient, 1 strict,
 *                                  2 coerced (null and missing "", a
 *                                  number its text), 3 strict and null
 *                                  refused
 *   dsadb_doc_truth(j)             null, false, 0 and missing are false
 *   dsadb_doc_type(j)              $type's name
 *   dsadb_doc_check(x, code)       x, a whole number (1) or one not below 0 (2)
 *   dsadb_doc_round(x, places)     rounded half to even
 *   dsadb_doc_size(j)              an array's length
 *   dsadb_doc_element(a, i)        $arrayElemAt
 *   dsadb_doc_in(v, a)             $in
 *   dsadb_doc_concat(a, b)         $concatArrays of two
 *   dsadb_doc_if_null(a, b)        a unless null or missing, else b
 *   dsadb_doc_to_string(j)         $toString
 *   dsadb_doc_to_number(j, whole)  $toDouble, $toInt and $toLong
 *   dsadb_doc_matches(l, f)        $lookup's equality: an array on either
 *                                  side by its elements, null and missing
 *                                  as one
 *   dsadb_doc_filter(doc, filter)  a find's filter, MongoDB's way: arrays
 *                                  by their elements, paths through them
 *   dsadb_doc_push(a, values, position, slice), dsadb_doc_add_to_set(a,
 *   values), dsadb_doc_pull(a, condition), dsadb_doc_pull_all(a, values),
 *   dsadb_doc_pop(a, end)          the array update operators' new arrays
 *   dsadb_doc_array_update(doc, op, path, operand [, position, slice])
 *                                  the document with one of them applied */
#include "internal.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DOC_DEPTH 128

typedef struct jtext {
    const char *s;
    size_t n, at;
} jtext_t;

static void space(jtext_t *j)
{
    while (j->at < j->n && (j->s[j->at] == ' ' || j->s[j->at] == '\t' || j->s[j->at] == '\n' ||
                            j->s[j->at] == '\r'))
        j->at++;
}

/* The kind of the value at j: { [ " t f n, '0' a number; 0 for none. */
static int kind(jtext_t *j)
{
    int c;
    space(j);
    if (j->at >= j->n) return 0;
    c = (unsigned char)j->s[j->at];
    if (c == '-' || (c >= '0' && c <= '9')) return '0';
    return c == '{' || c == '[' || c == '"' || c == 't' || c == 'f' || c == 'n' ? c : 0;
}

static int rank_of(int k)
{
    switch (k) {
    case 'n': return 1;
    case '0': return 2;
    case '"': return 3;
    case '{': return 4;
    case '[': return 5;
    case 't': case 'f': return 6;
    default: return 0;
    }
}

/* Past a string at j (its opening quote). */
static int skip_string(jtext_t *j)
{
    j->at++;
    while (j->at < j->n) {
        char c;
        c = j->s[j->at++];
        if (c == '"') return 1;
        if (c == '\\') {
            if (j->at >= j->n) return 0;
            j->at++;
        }
    }
    return 0;
}

/* Past the value at j. */
static int skip(jtext_t *j, int depth)
{
    int k;
    if (depth > DOC_DEPTH) return 0;
    k = kind(j);
    switch (k) {
    case '"': return skip_string(j);
    case '0':
        while (j->at < j->n && strchr("+-0123456789.eE", j->s[j->at])) j->at++;
        return 1;
    case 't': case 'n':
        if (j->n - j->at < 4) return 0;
        j->at += 4;
        return 1;
    case 'f':
        if (j->n - j->at < 5) return 0;
        j->at += 5;
        return 1;
    case '{': case '[':
        j->at++;
        space(j);
        if (j->at < j->n && j->s[j->at] == (k == '{' ? '}' : ']')) {
            j->at++;
            return 1;
        }
        for (;;) {
            if (k == '{') {
                if (kind(j) != '"' || !skip_string(j)) return 0;
                space(j);
                if (j->at >= j->n || j->s[j->at] != ':') return 0;
                j->at++;
            }
            if (!skip(j, depth + 1)) return 0;
            space(j);
            if (j->at >= j->n) return 0;
            if (j->s[j->at] == ',') {
                j->at++;
                continue;
            }
            if (j->s[j->at] != (k == '{' ? '}' : ']')) return 0;
            j->at++;
            return 1;
        }
    default: return 0;
    }
}

static unsigned hex_digit(char c)
{
    return c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) :
           c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16;
}

static int hex4(const char *s, unsigned long *out)
{
    unsigned long v;
    int i;
    for (v = 0, i = 0; i < 4; i++) {
        unsigned d;
        d = hex_digit(s[i]);
        if (d > 15) return 0;
        v = v * 16 + d;
    }
    *out = v;
    return 1;
}

/* The string at j decoded into out (its raw length is room enough):
 * *size its bytes. */
static int read_string(jtext_t *j, char *out, size_t *size)
{
    size_t w;
    j->at++;
    w = 0;
    while (j->at < j->n) {
        char c;
        unsigned long u;
        c = j->s[j->at++];
        if (c == '"') {
            *size = w;
            return 1;
        }
        if (c != '\\') {
            out[w++] = c;
            continue;
        }
        if (j->at >= j->n) return 0;
        c = j->s[j->at++];
        switch (c) {
        case 'b': out[w++] = '\b'; break;
        case 'f': out[w++] = '\f'; break;
        case 'n': out[w++] = '\n'; break;
        case 'r': out[w++] = '\r'; break;
        case 't': out[w++] = '\t'; break;
        case 'u':
            if (j->n - j->at < 4 || !hex4(j->s + j->at, &u)) return 0;
            j->at += 4;
            if (u >= 0xD800 && u < 0xDC00 && j->n - j->at >= 6 && j->s[j->at] == '\\' && j->s[j->at + 1] == 'u') {
                unsigned long low;
                if (hex4(j->s + j->at + 2, &low) && low >= 0xDC00 && low < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                    j->at += 6;
                }
            }
            if (u < 0x80) out[w++] = (char)u;
            else if (u < 0x800) {
                out[w++] = (char)(0xC0 | (u >> 6));
                out[w++] = (char)(0x80 | (u & 0x3F));
            } else if (u < 0x10000) {
                out[w++] = (char)(0xE0 | (u >> 12));
                out[w++] = (char)(0x80 | ((u >> 6) & 0x3F));
                out[w++] = (char)(0x80 | (u & 0x3F));
            } else {
                out[w++] = (char)(0xF0 | (u >> 18));
                out[w++] = (char)(0x80 | ((u >> 12) & 0x3F));
                out[w++] = (char)(0x80 | ((u >> 6) & 0x3F));
                out[w++] = (char)(0x80 | (u & 0x3F));
            }
            break;
        default: out[w++] = c; break;
        }
    }
    return 0;
}

/* The string at j, decoded, in memory of its own (free it). */
static char *string_copy(jtext_t *j, size_t *size)
{
    jtext_t probe;
    char *out;
    probe = *j;
    if (!skip_string(&probe)) return NULL;
    out = (char *)malloc(probe.at - j->at + 1);
    if (!out) return NULL;
    if (!read_string(j, out, size)) {
        free(out);
        return NULL;
    }
    out[*size] = '\0';
    return out;
}

/* The number at j. */
static int read_number(jtext_t *j, double *out)
{
    char room[64], *text, *end;
    size_t start, len;
    start = j->at;
    if (!skip(j, 0)) return 0;
    len = j->at - start;
    text = len < sizeof(room) ? room : (char *)malloc(len + 1);
    if (!text) return 0;
    memcpy(text, j->s + start, len);
    text[len] = '\0';
    *out = strtod(text, &end);
    len = *end == '\0' && len;
    if (text != room) free(text);
    return (int)len;
}

/* a against b, both at a value: -1, 0, 1 into *out; 0 for bad JSON. */
static int compare(jtext_t *a, jtext_t *b, int depth, int *out);

static int compare_strings(jtext_t *a, jtext_t *b, int *out)
{
    char *x, *y;
    const char *ra, *rb;
    size_t xn, yn;
    int c;
    /* Without escapes, the bytes between the quotes are the string's. */
    ra = a->s + a->at + 1;
    rb = b->s + b->at + 1;
    xn = a->n - a->at - 1;
    yn = b->n - b->at - 1;
    x = (char *)memchr(ra, '"', xn);
    y = (char *)memchr(rb, '"', yn);
    if (x && y && !memchr(ra, '\\', (size_t)(x - ra)) && !memchr(rb, '\\', (size_t)(y - rb))) {
        xn = (size_t)(x - ra);
        yn = (size_t)(y - rb);
        c = memcmp(ra, rb, xn < yn ? xn : yn);
        *out = c < 0 ? -1 : c > 0 ? 1 : xn < yn ? -1 : xn > yn ? 1 : 0;
        return 1;
    }
    x = string_copy(a, &xn);
    y = x ? string_copy(b, &yn) : NULL;
    if (!y) {
        free(x);
        return 0;
    }
    c = memcmp(x, y, xn < yn ? xn : yn);
    *out = c < 0 ? -1 : c > 0 ? 1 : xn < yn ? -1 : xn > yn ? 1 : 0;
    free(x);
    free(y);
    return 1;
}

static int skip_rest(jtext_t *j, char close, int depth);

static int compare_containers(jtext_t *a, jtext_t *b, int object, int depth, int *out)
{
    char close;
    close = object ? '}' : ']';
    a->at++;
    b->at++;
    for (;;) {
        int ea, eb, c;
        space(a);
        space(b);
        if (a->at >= a->n || b->at >= b->n) return 0;
        ea = a->s[a->at] == close;
        eb = b->s[b->at] == close;
        if (ea || eb) {
            *out = ea && eb ? 0 : ea ? -1 : 1;
            /* The longer one's rest is passed over. */
            if (ea && !eb && !skip_rest(b, close, depth)) return 0;
            if (eb && !ea && !skip_rest(a, close, depth)) return 0;
            if (ea) a->at++;
            if (eb) b->at++;
            return 1;
        }
        if (object) {
            /* The value's rank, then the name, then the value. */
            jtext_t na, nb;
            int ra, rb;
            na = *a;
            nb = *b;
            if (kind(a) != '"' || !skip_string(a) || kind(b) != '"' || !skip_string(b)) return 0;
            space(a);
            space(b);
            if (a->at >= a->n || a->s[a->at] != ':' || b->at >= b->n || b->s[b->at] != ':') return 0;
            a->at++;
            b->at++;
            ra = rank_of(kind(a));
            rb = rank_of(kind(b));
            if (ra != rb) c = ra < rb ? -1 : 1;
            else if (!compare_strings(&na, &nb, &c)) return 0;
            if (c) {
                *out = c;
                return skip(a, depth + 1) && skip_rest(a, close, depth) && skip(b, depth + 1) &&
                       skip_rest(b, close, depth);
            }
        }
        if (!compare(a, b, depth + 1, &c)) return 0;
        if (c) {
            *out = c;
            return skip_rest(a, close, depth) && skip_rest(b, close, depth);
        }
        space(a);
        space(b);
        if (a->at < a->n && a->s[a->at] == ',') a->at++;
        if (b->at < b->n && b->s[b->at] == ',') b->at++;
    }
}

/* Past the rest of a container: its remaining members and its close. */
static int skip_rest(jtext_t *j, char close, int depth)
{
    for (;;) {
        space(j);
        if (j->at >= j->n) return 0;
        if (j->s[j->at] == close) {
            j->at++;
            return 1;
        }
        if (j->s[j->at] == ',') {
            j->at++;
            continue;
        }
        if (close == '}') {
            if (kind(j) != '"' || !skip_string(j)) return 0;
            space(j);
            if (j->at >= j->n || j->s[j->at] != ':') return 0;
            j->at++;
        }
        if (!skip(j, depth + 1)) return 0;
    }
}

static int compare(jtext_t *a, jtext_t *b, int depth, int *out)
{
    int ka, kb, ra, rb;
    if (depth > DOC_DEPTH) return 0;
    ka = kind(a);
    kb = kind(b);
    ra = rank_of(ka);
    rb = rank_of(kb);
    if (!ra || !rb) return 0;
    if (ra != rb) {
        *out = ra < rb ? -1 : 1;
        return skip(a, depth) && skip(b, depth);
    }
    switch (ka) {
    case '0': {
        double x, y;
        if (!read_number(a, &x) || !read_number(b, &y)) return 0;
        *out = x < y ? -1 : x > y ? 1 : 0;
        return 1;
    }
    case '"': {
        jtext_t sa, sb;
        sa = *a;
        sb = *b;
        if (!skip(a, depth) || !skip(b, depth)) return 0;
        return compare_strings(&sa, &sb, out);
    }
    case '{': case '[':
        return compare_containers(a, b, ka == '{', depth, out);
    default:
        /* null, or Booleans: false before true. */
        *out = ka == kb ? 0 : ka == 'f' ? -1 : 1;
        return skip(a, depth) && skip(b, depth);
    }
}

/* ---- the functions ------------------------------------------------------- */

static db_status_t bad_json(db_t *db, const db_instruction_t *ins)
{
    return db_fail_state(db, "22032", DB_TYPE, ins->offset, "invalid JSON text");
}

static db_status_t refused(db_t *db, const db_instruction_t *ins, const char *message)
{
    return db_fail_state(db, "22023", DB_TYPE, ins->offset, message);
}

/* The JSON text of an argument: 0 for NULL (missing), -1 for a value
 * that is no text. */
static int json_arg(const db_value_t *v, jtext_t *j)
{
    memset(j, 0, sizeof(*j));
    if (v->type == DB_NULL) return 0;
    if (v->type != DB_TEXT) return -1;
    j->s = v->u.basic.text.data;
    j->n = v->u.basic.text.size;
    return 1;
}

static long integer_arg(const db_value_t *v)
{
    return v->type == DB_INTEGER ? v->u.basic.integer : (long)db_to_double(v);
}

static db_status_t put_text(db_stmt_t *s, const char *text, size_t size, db_value_t *out)
{
    char *copy;
    copy = (char *)db_text_alloc(s, size + 1);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, text, size);
    copy[size] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = size;
    return DB_OK;
}

static db_status_t put_integer(long v, db_value_t *out)
{
    out->type = DB_INTEGER;
    out->u.basic.integer = v;
    return DB_OK;
}

static db_status_t put_boolean(int v, db_value_t *out)
{
    out->type = DB_BOOLEAN;
    out->u.basic.integer = v != 0;
    return DB_OK;
}

/* The value at j as a whole: its kind, the value checked to the end. */
static int whole_kind(jtext_t *j)
{
    jtext_t probe;
    int k;
    k = kind(j);
    probe = *j;
    if (!k || !skip(&probe, 0)) return -1;
    space(&probe);
    return probe.at == probe.n ? k : -1;
}

/* The kind of the value at j, which may be followed by more text. */
static int value_kind(jtext_t *j)
{
    jtext_t probe;
    int k;
    k = kind(j);
    probe = *j;
    return k && skip(&probe, 0) ? k : -1;
}

/* An object's one member of name (a wrapper's): its string, or NULL. */
static char *wrapper_string(jtext_t *j, const char *name, size_t *size)
{
    jtext_t w;
    char *key, *value;
    size_t kn;
    w = *j;
    w.at++;
    if (kind(&w) != '"') return NULL;
    key = string_copy(&w, &kn);
    if (!key) return NULL;
    if (strcmp(key, name)) {
        free(key);
        return NULL;
    }
    free(key);
    space(&w);
    if (w.at >= w.n || w.s[w.at] != ':') return NULL;
    w.at++;
    if (kind(&w) != '"') return NULL;
    value = string_copy(&w, size);
    if (!value) return NULL;
    space(&w);
    if (w.at >= w.n || w.s[w.at] != '}') {
        free(value);
        return NULL;
    }
    return value;
}

/* The array at j's elements: count, or the n-th one's place. */
static int array_elements(jtext_t *j, long want, size_t *count, size_t *from, size_t *to)
{
    jtext_t w;
    size_t c;
    w = *j;
    w.at++;
    space(&w);
    c = 0;
    if (w.at < w.n && w.s[w.at] == ']') {
        *count = 0;
        return 1;
    }
    for (;;) {
        size_t start;
        space(&w);
        start = w.at;
        if (!skip(&w, 1)) return 0;
        if ((long)c == want) {
            *from = start;
            *to = w.at;
        }
        c++;
        space(&w);
        if (w.at >= w.n) return 0;
        if (w.s[w.at] == ',') {
            w.at++;
            continue;
        }
        if (w.s[w.at] != ']') return 0;
        *count = c;
        return 1;
    }
}

/* Whether a value of the array at arr equals v (MongoDB's equality). */
static int array_holds(const jtext_t *arr, const jtext_t *v, int *found)
{
    jtext_t w;
    w = *arr;
    w.at++;
    space(&w);
    *found = 0;
    if (w.at < w.n && w.s[w.at] == ']') return 1;
    for (;;) {
        jtext_t x;
        int c;
        x = *v;
        space(&w);
        if (!compare(&w, &x, 1, &c)) return 0;
        if (!c) *found = 1;
        space(&w);
        if (w.at >= w.n) return 0;
        if (w.s[w.at] == ',') {
            w.at++;
            continue;
        }
        return w.s[w.at] == ']';
    }
}

/* ---- MongoDB's filters (dsadb_doc_filter) ------------------------------- *
 *
 * A field's values, as MongoDB finds them: a path's names through
 * objects, and through an array to each of its objects (a numeric name
 * to its element as well); missing where an object has no such member.
 * At the end an array counts as itself and as each of its elements, so
 * {tags: "a"} matches an array holding "a". Operators compare values of
 * one class (numbers, strings, dates, ObjectIds, decimals, objects,
 * arrays, Booleans), as MongoDB brackets types. */

#define CANDIDATES_MAX 100000

typedef struct candidate {
    size_t at;                     /* The value's place in the document's text. */
    int missing, element;          /* No value; an element of an array at the end. */
} candidate_t;

typedef struct candidates {
    candidate_t *items;
    size_t count, room;
    int failed;
} candidates_t;

enum { CL_MISSING, CL_NULL, CL_NUMBER, CL_STRING, CL_OBJECT, CL_ARRAY, CL_BOOL, CL_DATE, CL_OID, CL_DECIMAL,
       CL_OTHER };

static void add_candidate(candidates_t *c, size_t at, int missing, int element)
{
    if (c->failed) return;
    if (c->count == c->room) {
        candidate_t *grown;
        size_t room;
        room = c->room ? c->room * 2 : 8;
        if (room > CANDIDATES_MAX) {
            c->failed = 1;
            return;
        }
        grown = (candidate_t *)realloc(c->items, room * sizeof(*grown));
        if (!grown) {
            c->failed = 1;
            return;
        }
        c->items = grown;
        c->room = room;
    }
    c->items[c->count].at = at;
    c->items[c->count].missing = missing;
    c->items[c->count++].element = element;
}

/* The member of the object at j named name (n bytes): 1 with *value at
 * it, 0 when there is none, -1 for bad JSON. */
static int member(const jtext_t *j, const char *name, size_t n, jtext_t *value)
{
    jtext_t w;
    w = *j;
    w.at++;
    space(&w);
    if (w.at < w.n && w.s[w.at] == '}') return 0;
    for (;;) {
        char room[64], *key;
        size_t kn;
        int same;
        jtext_t k;
        if (kind(&w) != '"') return -1;
        k = w;
        if (!skip_string(&w)) return -1;
        /* The key decoded when it has escapes, else compared in place. */
        if (!memchr(k.s + k.at + 1, '\\', w.at - k.at - 2))
            same = w.at - k.at - 2 == n && !memcmp(k.s + k.at + 1, name, n);
        else {
            key = w.at - k.at < sizeof(room) ? room : (char *)malloc(w.at - k.at);
            if (!key || !read_string(&k, key, &kn)) {
                if (key != room) free(key);
                return -1;
            }
            same = kn == n && !memcmp(key, name, n);
            if (key != room) free(key);
        }
        space(&w);
        if (w.at >= w.n || w.s[w.at] != ':') return -1;
        w.at++;
        space(&w);
        if (same) {
            *value = w;
            return 1;
        }
        if (!skip(&w, 1)) return -1;
        space(&w);
        if (w.at >= w.n) return -1;
        if (w.s[w.at] == ',') {
            w.at++;
            space(&w);
            continue;
        }
        return w.s[w.at] == '}' ? 0 : -1;
    }
}

/* The values at path (names[from..n)) from the value at j. */
static int path_values(const jtext_t *j, const char *const *names, const size_t *sizes, size_t from, size_t n,
                       candidates_t *out, int depth)
{
    jtext_t w;
    int k;
    if (depth > DOC_DEPTH) return 0;
    w = *j;
    k = kind(&w);
    if (from == n) {
        add_candidate(out, w.at, 0, 0);
        if (k == '[') {
            jtext_t e;
            e = w;
            e.at++;
            space(&e);
            if (e.at < e.n && e.s[e.at] == ']') return 1;
            for (;;) {
                space(&e);
                add_candidate(out, e.at, 0, 1);
                if (!skip(&e, depth + 1)) return 0;
                space(&e);
                if (e.at >= e.n) return 0;
                if (e.s[e.at] == ',') {
                    e.at++;
                    continue;
                }
                return e.s[e.at] == ']';
            }
        }
        return 1;
    }
    if (k == '{') {
        jtext_t v;
        int found;
        found = member(&w, names[from], sizes[from], &v);
        if (found < 0) return 0;
        if (!found) {
            add_candidate(out, 0, 1, 0);
            return 1;
        }
        return path_values(&v, names, sizes, from + 1, n, out, depth + 1);
    }
    if (k == '[') {
        jtext_t e;
        size_t before, index, i, numeric;
        before = out->count;
        for (numeric = sizes[from] > 0, i = 0; i < sizes[from]; i++)
            if (names[from][i] < '0' || names[from][i] > '9') numeric = 0;
        index = 0;
        if (numeric)
            for (i = 0; i < sizes[from] && index < 100000000UL; i++)
                index = index * 10 + (size_t)(names[from][i] - '0');
        e = w;
        e.at++;
        space(&e);
        if (e.at < e.n && e.s[e.at] != ']')
            for (i = 0;; i++) {
                int ek;
                space(&e);
                ek = kind(&e);
                /* An element by its position; each object element by the name. */
                if (numeric && i == index && !path_values(&e, names, sizes, from + 1, n, out, depth + 1)) return 0;
                if (ek == '{' && !path_values(&e, names, sizes, from, n, out, depth + 1)) return 0;
                if (!skip(&e, depth + 1)) return 0;
                space(&e);
                if (e.at >= e.n) return 0;
                if (e.s[e.at] == ',') {
                    e.at++;
                    continue;
                }
                if (e.s[e.at] != ']') return 0;
                break;
            }
        if (out->count == before) add_candidate(out, 0, 1, 0);
        return 1;
    }
    add_candidate(out, 0, 1, 0);
    return 1;
}

static int value_class(jtext_t *j)
{
    jtext_t w;
    char *key;
    size_t kn;
    int k, c;
    w = *j;
    k = kind(&w);
    switch (k) {
    case 'n': return CL_NULL;
    case '0': return CL_NUMBER;
    case '"': return CL_STRING;
    case '[': return CL_ARRAY;
    case 't': case 'f': return CL_BOOL;
    case '{': break;
    default: return CL_OTHER;
    }
    w.at++;
    if (kind(&w) != '"') return CL_OBJECT;
    key = string_copy(&w, &kn);
    if (!key) return CL_OBJECT;
    c = !strcmp(key, "$date") ? CL_DATE : !strcmp(key, "$oid") ? CL_OID : !strcmp(key, "$numberDecimal") ? CL_DECIMAL :
        key[0] == '$' && (!strcmp(key, "$binary") || !strcmp(key, "$timestamp") || !strcmp(key, "$regularExpression")
                          || !strcmp(key, "$minKey") || !strcmp(key, "$maxKey") || !strcmp(key, "$code")) ? CL_OTHER :
        CL_OBJECT;
    free(key);
    return c;
}

/* A wrapper's one member's value, for its class's order. */
static int wrapped(const jtext_t *j, jtext_t *inner)
{
    jtext_t w;
    w = *j;
    w.at++;
    if (kind(&w) != '"' || !skip_string(&w)) return 0;
    space(&w);
    if (w.at >= w.n || w.s[w.at] != ':') return 0;
    w.at++;
    space(&w);
    *inner = w;
    return 1;
}

/* a against b of one class: -1, 0, 1 into *out; 0 for bad JSON. */
static int class_compare(jtext_t *a, jtext_t *b, int cls, int *out)
{
    jtext_t x, y;
    if (cls == CL_DATE || cls == CL_OID || cls == CL_DECIMAL) {
        if (!wrapped(a, &x) || !wrapped(b, &y)) return 0;
        if (cls == CL_DECIMAL && kind(&x) == '"' && kind(&y) == '"') {
            char *p, *q;
            size_t pn, qn;
            double u, v;
            p = string_copy(&x, &pn);
            q = p ? string_copy(&y, &qn) : NULL;
            if (!q) {
                free(p);
                return 0;
            }
            u = strtod(p, NULL);
            v = strtod(q, NULL);
            free(p);
            free(q);
            *out = u < v ? -1 : u > v ? 1 : 0;
            return 1;
        }
        return compare(&x, &y, 1, out);
    }
    x = *a;
    y = *b;
    return compare(&x, &y, 1, out);
}

/* Whether v (a filter's value) equals a candidate, null and missing alike. */
static int equals(const jtext_t *doc, const candidate_t *c, jtext_t *v, int *out)
{
    jtext_t x;
    int vc, cc, r;
    vc = value_class(v);
    if (c->missing) {
        *out = vc == CL_NULL;
        return 1;
    }
    x = *doc;
    x.at = c->at;
    cc = value_class(&x);
    if (cc != vc) {
        *out = 0;
        return 1;
    }
    if (!class_compare(&x, v, cc, &r)) return 0;
    *out = r == 0;
    return 1;
}

static int any_equals(const jtext_t *doc, const candidates_t *cs, jtext_t *v, int *out)
{
    size_t i;
    *out = 0;
    for (i = 0; i < cs->count && !*out; i++)
        if (!equals(doc, &cs->items[i], v, out)) return 0;
    return 1;
}

/* MongoDB's $type names (and codes) of a value. */
static int type_matches(jtext_t *x, jtext_t *t, int *out)
{
    static const char *const codes[][2] = {
        {"1", "double"}, {"2", "string"}, {"3", "object"}, {"4", "array"}, {"5", "binData"}, {"7", "objectId"},
        {"8", "bool"}, {"9", "date"}, {"10", "null"}, {"11", "regex"}, {"16", "int"}, {"17", "timestamp"},
        {"18", "long"}, {"19", "decimal"}, {"-1", "minKey"}, {"127", "maxKey"}
    };
    char room[48], *name;
    const char *want;
    size_t n, i;
    int k, cls;
    jtext_t w;
    w = *t;
    k = kind(&w);
    if (k == '0') {
        size_t start;
        start = w.at;
        if (!skip(&w, 0) || w.at - start >= sizeof(room)) return 0;
        memcpy(room, t->s + start, w.at - start);
        room[w.at - start] = '\0';
        for (want = NULL, i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
            if (!strcmp(room, codes[i][0])) want = codes[i][1];
        if (!want) return 0;
        name = NULL;
    } else if (k == '"') {
        name = string_copy(&w, &n);
        if (!name) return 0;
        want = name;
    } else return 0;
    w = *x;
    cls = value_class(&w);
    k = kind(&w);
    if (!strcmp(want, "number")) *out = cls == CL_NUMBER || cls == CL_DECIMAL;
    else if (!strcmp(want, "double") || !strcmp(want, "int") || !strcmp(want, "long")) {
        *out = 0;
        if (cls == CL_NUMBER) {
            jtext_t probe;
            size_t start;
            int integral;
            double v;
            probe = w;
            start = probe.at;
            if (!skip(&probe, 0)) {
                free(name);
                return 0;
            }
            for (integral = 1, i = start; i < probe.at; i++)
                if (w.s[i] == '.' || w.s[i] == 'e' || w.s[i] == 'E') integral = 0;
            probe = w;
            if (!read_number(&probe, &v)) {
                free(name);
                return 0;
            }
            *out = !strcmp(want, "double") ? !integral : integral && (!strcmp(want, "int") ? fabs(v) < 2147483648.0
                                                                       : fabs(v) >= 2147483648.0);
        }
    } else if (!strcmp(want, "string")) *out = cls == CL_STRING;
    else if (!strcmp(want, "object")) *out = cls == CL_OBJECT;
    else if (!strcmp(want, "array")) *out = k == '[';
    else if (!strcmp(want, "bool")) *out = cls == CL_BOOL;
    else if (!strcmp(want, "null")) *out = cls == CL_NULL;
    else if (!strcmp(want, "date")) *out = cls == CL_DATE;
    else if (!strcmp(want, "objectId")) *out = cls == CL_OID;
    else if (!strcmp(want, "decimal")) *out = cls == CL_DECIMAL;
    else if (!strcmp(want, "binData") || !strcmp(want, "regex") || !strcmp(want, "timestamp") ||
             !strcmp(want, "minKey") || !strcmp(want, "maxKey")) {
        static const char *const keys[][2] = {
            {"binData", "$binary"}, {"regex", "$regularExpression"}, {"timestamp", "$timestamp"},
            {"minKey", "$minKey"}, {"maxKey", "$maxKey"}
        };
        jtext_t inner;
        *out = 0;
        if (k == '{' && wrapped(&w, &inner)) {
            jtext_t kw;
            char *key;
            size_t kn;
            kw = w;
            kw.at++;
            key = string_copy(&kw, &kn);
            for (i = 0; key && i < sizeof(keys) / sizeof(keys[0]); i++)
                if (!strcmp(want, keys[i][0]) && !strcmp(key, keys[i][1])) *out = 1;
            free(key);
        }
    } else {
        free(name);
        return 0;
    }
    free(name);
    return 1;
}

static int filter_matches(const jtext_t *doc, const jtext_t *filter, int depth, int *out, const char **error);

/* Whether the value at j is an object of operators (not a wrapper). */
static int operators_object(const jtext_t *j)
{
    jtext_t w;
    int cls;
    w = *j;
    if (kind(&w) != '{') return 0;
    w.at++;
    space(&w);
    if (w.at >= w.n || w.s[w.at] != '"' || w.at + 1 >= w.n || w.s[w.at + 1] != '$') return 0;
    w = *j;
    cls = value_class(&w);
    return cls == CL_OBJECT;
}

/* The operators of ops (an object) over a field's values. */
static int operators_match(const jtext_t *doc, candidates_t *cs, const jtext_t *ops, int depth, int *out,
                           const char **error);

/* $elemMatch of spec over the arrays among the values. */
static int elem_match(const jtext_t *doc, candidates_t *cs, const jtext_t *spec, int depth, int *out,
                      const char **error)
{
    size_t i;
    int value_form;
    jtext_t w;
    if (depth > DOC_DEPTH) return 0;
    w = *spec;
    if (kind(&w) != '{') {
        *error = "$elemMatch takes an object";
        return 0;
    }
    /* Operators of the element's value, or a filter of an object element. */
    value_form = operators_object(spec);
    if (value_form) {
        jtext_t k;
        char *key;
        size_t kn;
        k = w;
        k.at++;
        key = string_copy(&k, &kn);
        if (!key) return 0;
        if (!strcmp(key, "$and") || !strcmp(key, "$or") || !strcmp(key, "$nor")) value_form = 0;
        free(key);
    }
    *out = 0;
    for (i = 0; i < cs->count && !*out; i++) {
        jtext_t a, e;
        if (cs->items[i].missing || cs->items[i].element) continue;
        a = *doc;
        a.at = cs->items[i].at;
        if (kind(&a) != '[') continue;
        e = a;
        e.at++;
        space(&e);
        if (e.at < e.n && e.s[e.at] == ']') continue;
        for (;;) {
            int m;
            space(&e);
            m = 0;
            if (value_form) {
                candidates_t one;
                memset(&one, 0, sizeof(one));
                add_candidate(&one, e.at, 0, 0);
                if (one.failed || !operators_match(doc, &one, spec, depth + 1, &m, error)) {
                    free(one.items);
                    return 0;
                }
                free(one.items);
            } else if (kind(&e) == '{') {
                jtext_t element;
                element = e;
                element.s = doc->s;
                if (!filter_matches(&element, spec, depth + 1, &m, error)) return 0;
            }
            if (m) {
                *out = 1;
                break;
            }
            if (!skip(&e, depth + 1)) return 0;
            space(&e);
            if (e.at >= e.n) return 0;
            if (e.s[e.at] == ',') {
                e.at++;
                continue;
            }
            break;
        }
    }
    return 1;
}

/* A number of a filter's value: 1 when it is one. */
static int number_of(jtext_t *v, double *out)
{
    jtext_t w;
    w = *v;
    return kind(&w) == '0' && read_number(&w, out);
}

static int operator_match(const jtext_t *doc, candidates_t *cs, const char *op, jtext_t *v, int depth, int *out,
                          const char **error)
{
    size_t i;
    jtext_t w;
    if (!strcmp(op, "$eq")) return any_equals(doc, cs, v, out);
    if (!strcmp(op, "$ne")) {
        if (!any_equals(doc, cs, v, out)) return 0;
        *out = !*out;
        return 1;
    }
    if (!strcmp(op, "$gt") || !strcmp(op, "$gte") || !strcmp(op, "$lt") || !strcmp(op, "$lte")) {
        int vc, strict, wants_greater;
        vc = value_class(v);
        strict = op[3] != 'e';
        wants_greater = op[1] == 'g';
        if (vc == CL_NULL) {
            /* $gte and $lte of null: as $eq; $gt and $lt: none. */
            if (strict) {
                *out = 0;
                return 1;
            }
            return any_equals(doc, cs, v, out);
        }
        *out = 0;
        for (i = 0; i < cs->count && !*out; i++) {
            jtext_t x;
            int r;
            if (cs->items[i].missing) continue;
            x = *doc;
            x.at = cs->items[i].at;
            if (value_class(&x) != vc) continue;
            if (!class_compare(&x, v, vc, &r)) return 0;
            *out = wants_greater ? (strict ? r > 0 : r >= 0) : (strict ? r < 0 : r <= 0);
        }
        return 1;
    }
    if (!strcmp(op, "$in") || !strcmp(op, "$nin") || !strcmp(op, "$all")) {
        int all;
        w = *v;
        if (kind(&w) != '[') {
            *error = "$in, $nin and $all take an array";
            return 0;
        }
        all = op[1] == 'a';
        w.at++;
        space(&w);
        *out = 0;
        if (w.at < w.n && w.s[w.at] == ']') {
            *out = !strcmp(op, "$nin");
            return 1;
        }
        *out = all;
        for (;;) {
            jtext_t item;
            int m;
            space(&w);
            item = w;
            if (all && operators_object(&item)) {
                /* {$all: [{$elemMatch: ...}, ...]} */
                jtext_t inner;
                if (!wrapped(&item, &inner)) return 0;
                if (!elem_match(doc, cs, &inner, depth + 1, &m, error)) return 0;
            } else if (!any_equals(doc, cs, &item, &m))
                return 0;
            if (all && !m) *out = 0;
            if (!all && m) *out = 1;
            if (!skip(&w, depth + 1)) return 0;
            space(&w);
            if (w.at >= w.n) return 0;
            if (w.s[w.at] == ',') {
                w.at++;
                continue;
            }
            break;
        }
        if (!strcmp(op, "$nin")) *out = !*out;
        return 1;
    }
    if (!strcmp(op, "$exists")) {
        int want;
        {
            double d;
            jtext_t probe;
            probe = *v;
            want = kind(&probe) == 't' || (number_of(&probe, &d) && d != 0) || kind(&probe) == '"' ||
                   kind(&probe) == '{' || kind(&probe) == '[';
        }
        *out = 0;
        for (i = 0; i < cs->count; i++)
            if (!cs->items[i].missing) *out = 1;
        if (!want) *out = !*out;
        return 1;
    }
    if (!strcmp(op, "$type")) {
        *out = 0;
        w = *v;
        for (i = 0; i < cs->count && !*out; i++) {
            jtext_t x;
            if (cs->items[i].missing) continue;
            x = *doc;
            x.at = cs->items[i].at;
            if (kind(&w) == '[') {
                /* Any of the types. */
                jtext_t t;
                t = w;
                t.at++;
                space(&t);
                while (t.at < t.n && t.s[t.at] != ']' && !*out) {
                    if (!type_matches(&x, &t, out)) {
                        *error = "$type takes a type's name or number";
                        return 0;
                    }
                    if (!skip(&t, 1)) return 0;
                    space(&t);
                    if (t.at < t.n && t.s[t.at] == ',') t.at++;
                    space(&t);
                }
            } else if (!type_matches(&x, &w, out)) {
                *error = "$type takes a type's name or number";
                return 0;
            }
        }
        return 1;
    }
    if (!strcmp(op, "$size")) {
        double n;
        if (!number_of(v, &n) || n != floor(n) || n < 0) {
            *error = "$size takes a whole number not below 0";
            return 0;
        }
        *out = 0;
        for (i = 0; i < cs->count && !*out; i++) {
            jtext_t x;
            size_t count, from, to;
            if (cs->items[i].missing || cs->items[i].element) continue;
            x = *doc;
            x.at = cs->items[i].at;
            if (kind(&x) != '[') continue;
            if (!array_elements(&x, -1, &count, &from, &to)) return 0;
            *out = (double)count == n;
        }
        return 1;
    }
    if (!strcmp(op, "$elemMatch")) return elem_match(doc, cs, v, depth, out, error);
    if (!strcmp(op, "$not")) {
        if (!operators_object(v)) {
            *error = "$not takes an object of operators";
            return 0;
        }
        if (!operators_match(doc, cs, v, depth + 1, out, error)) return 0;
        *out = !*out;
        return 1;
    }
    if (!strcmp(op, "$mod")) {
        double d, r;
        jtext_t a;
        size_t count, from, to;
        w = *v;
        if (kind(&w) != '[' || !array_elements(&w, -1, &count, &from, &to) || count != 2) {
            *error = "$mod takes [divisor, remainder]";
            return 0;
        }
        a = w;
        a.at++;
        space(&a);
        if (!read_number(&a, &d)) {
            *error = "$mod takes [divisor, remainder]";
            return 0;
        }
        space(&a);
        a.at++;
        space(&a);
        if (!read_number(&a, &r) || (d = d < 0 ? ceil(d) : floor(d)) == 0) {
            *error = d == 0 ? "$mod by zero" : "$mod takes [divisor, remainder]";
            return 0;
        }
        r = r < 0 ? ceil(r) : floor(r);
        *out = 0;
        for (i = 0; i < cs->count && !*out; i++) {
            jtext_t x;
            double c;
            if (cs->items[i].missing) continue;
            x = *doc;
            x.at = cs->items[i].at;
            if (kind(&x) != '0' || !read_number(&x, &c)) continue;
            c = c < 0 ? ceil(c) : floor(c);
            *out = fmod(c, d) == r;
        }
        return 1;
    }
    *error = "a filter operator this API does not support";
    return 0;
}

static int operators_match(const jtext_t *doc, candidates_t *cs, const jtext_t *ops, int depth, int *out,
                           const char **error)
{
    jtext_t w;
    if (depth > DOC_DEPTH) return 0;
    w = *ops;
    w.at++;
    space(&w);
    *out = 1;
    if (w.at < w.n && w.s[w.at] == '}') return 1;
    for (;;) {
        char *op;
        size_t on;
        int m;
        jtext_t v;
        if (kind(&w) != '"') return 0;
        op = string_copy(&w, &on);
        if (!op) return 0;
        space(&w);
        if (w.at >= w.n || w.s[w.at] != ':') {
            free(op);
            return 0;
        }
        w.at++;
        space(&w);
        v = w;
        if (!operator_match(doc, cs, op, &v, depth, &m, error)) {
            free(op);
            return 0;
        }
        free(op);
        if (!m) *out = 0;
        if (!skip(&w, depth + 1)) return 0;
        space(&w);
        if (w.at >= w.n) return 0;
        if (w.s[w.at] == ',') {
            w.at++;
            space(&w);
            continue;
        }
        return w.s[w.at] == '}';
    }
}

/* A field's condition (a value, or an object of operators) at path. */
static int field_matches(const jtext_t *doc, const char *path, size_t plen, const jtext_t *cond, int depth,
                         int *out, const char **error)
{
    const char *names[64];
    size_t sizes[64], n, i, start;
    candidates_t cs;
    jtext_t c;
    int ok;
    for (n = 0, start = 0, i = 0; i <= plen; i++)
        if (i == plen || path[i] == '.') {
            if (n == 64 || i == start) {
                *error = "a field path is a name or dotted names";
                return 0;
            }
            names[n] = path + start;
            sizes[n++] = i - start;
            start = i + 1;
        }
    memset(&cs, 0, sizeof(cs));
    if (!path_values(doc, names, sizes, 0, n, &cs, depth) || cs.failed) {
        free(cs.items);
        return 0;
    }
    c = *cond;
    ok = operators_object(&c) ? operators_match(doc, &cs, &c, depth + 1, out, error) : any_equals(doc, &cs, &c, out);
    free(cs.items);
    return ok;
}

static int filter_matches(const jtext_t *doc, const jtext_t *filter, int depth, int *out, const char **error)
{
    jtext_t w;
    if (depth > DOC_DEPTH) return 0;
    w = *filter;
    if (kind(&w) != '{') {
        *error = "a filter is an object";
        return 0;
    }
    w.at++;
    space(&w);
    *out = 1;
    if (w.at < w.n && w.s[w.at] == '}') return 1;
    for (;;) {
        char *key;
        size_t kn;
        int m;
        jtext_t v;
        if (kind(&w) != '"') return 0;
        key = string_copy(&w, &kn);
        if (!key) return 0;
        space(&w);
        if (w.at >= w.n || w.s[w.at] != ':') {
            free(key);
            return 0;
        }
        w.at++;
        space(&w);
        v = w;
        m = 1;
        if (!strcmp(key, "$and") || !strcmp(key, "$or") || !strcmp(key, "$nor")) {
            jtext_t e;
            int any, all;
            e = v;
            if (kind(&e) != '[') {
                *error = "$and, $or and $nor take a non-empty array";
                free(key);
                return 0;
            }
            e.at++;
            space(&e);
            any = 0;
            all = 1;
            while (e.at < e.n && e.s[e.at] != ']') {
                int sub;
                jtext_t f;
                f = e;
                if (!filter_matches(doc, &f, depth + 1, &sub, error)) {
                    free(key);
                    return 0;
                }
                if (sub) any = 1;
                else all = 0;
                if (!skip(&e, depth + 1)) {
                    free(key);
                    return 0;
                }
                space(&e);
                if (e.at < e.n && e.s[e.at] == ',') e.at++;
                space(&e);
            }
            m = key[1] == 'a' ? all : key[1] == 'o' ? any : !any;
        } else if (key[0] == '$') {
            *error = "an operator this API does not support at the top of a filter ($and $or $nor $expr)";
            free(key);
            return 0;
        } else if (!field_matches(doc, key, kn, &v, depth + 1, &m, error)) {
            free(key);
            return 0;
        }
        free(key);
        if (!m) *out = 0;
        if (!skip(&w, depth + 1)) return 0;
        space(&w);
        if (w.at >= w.n) return 0;
        if (w.s[w.at] == ',') {
            w.at++;
            space(&w);
            continue;
        }
        return w.s[w.at] == '}';
    }
}

/* ---- the array update operators ----------------------------------------- */

/* The JSON of an array's elements [from, to) and more, into t. */
static void put_elements(db_sql_text_t *t, const char *s, size_t from, size_t to, int *first)
{
    while (from < to && strchr(" \t\r\n", s[from])) from++;
    while (to > from && strchr(" \t\r\n", s[to - 1])) to--;
    if (to <= from) return;
    if (!*first) db_sql_put(t, ",");
    db_sql_add(t, s + from, to - from);
    *first = 0;
}

/* The elements of the array at j, one place each: their starts and ends
 * into *places (2 per element, malloc'd), *count of them. */
static int element_places(const jtext_t *j, size_t **places, size_t *count)
{
    jtext_t e;
    size_t room, n;
    size_t *p;
    *places = NULL;
    *count = 0;
    e = *j;
    if (kind(&e) != '[') return 0;
    e.at++;
    space(&e);
    if (e.at < e.n && e.s[e.at] == ']') return 1;
    room = 16;
    p = (size_t *)malloc(room * sizeof(*p));
    if (!p) return 0;
    for (n = 0;;) {
        space(&e);
        if (n + 2 > room) {
            size_t *grown;
            room *= 2;
            grown = (size_t *)realloc(p, room * sizeof(*p));
            if (!grown) {
                free(p);
                return 0;
            }
            p = grown;
        }
        p[n] = e.at;
        if (!skip(&e, 1)) {
            free(p);
            return 0;
        }
        p[n + 1] = e.at;
        n += 2;
        space(&e);
        if (e.at >= e.n) {
            free(p);
            return 0;
        }
        if (e.s[e.at] == ',') {
            e.at++;
            continue;
        }
        if (e.s[e.at] != ']') {
            free(p);
            return 0;
        }
        break;
    }
    *places = p;
    *count = n / 2;
    return 1;
}

/* Whether the element at e equals any element of the array at among. */
static int holds_equal(const jtext_t *among, const jtext_t *e, int *found)
{
    jtext_t x;
    x = *e;
    return array_holds(among, &x, found);
}

/* The array an update operator makes of the array at a (have_a 0:
 * missing) and its operand v, into t ("[...]"); *none when it leaves a
 * missing field missing ($pull and $pop). op: OP_DOC_PUSH and the rest;
 * extra: $push's position and slice, $pop's end. */
static db_status_t new_array(db_stmt_t *s, const db_instruction_t *ins, int op, jtext_t *a, int have_a, jtext_t *v,
                             int have_v, const db_value_t *extra, db_sql_text_t *t, int *none)
{
    db_t *db;
    int ka, kv, first;
    size_t *places, *vplaces, count, vcount, i;
    db_status_t status;
    const char *name;
    db = s->db;
    *none = 0;
    name = op == OP_DOC_PUSH ? "$push" : op == OP_DOC_ADD_TO_SET ? "$addToSet" : op == OP_DOC_PULL ? "$pull" :
           op == OP_DOC_PULL_ALL ? "$pullAll" : "$pop";
    ka = have_a ? value_kind(a) : 0;
    kv = have_v ? value_kind(v) : 0;
    if (ka < 0 || kv < 0) return bad_json(db, ins);
    if (ka && ka != '[') {
        char message[96];
        sprintf(message, "%s takes an array field", name);
        return refused(db, ins, message);
    }
    if (!ka && op != OP_DOC_PUSH && op != OP_DOC_ADD_TO_SET) {
        *none = 1;
        return DB_OK;
    }
    places = vplaces = NULL;
    count = vcount = 0;
    if (ka && !element_places(a, &places, &count)) return bad_json(db, ins);
    first = 1;
    db_sql_put(t, "[");
    status = DB_OK;
    switch (op) {
    case OP_DOC_PUSH: case OP_DOC_ADD_TO_SET: {
        /* The values (an array: $each's, or one): appended, or for
         * $addToSet those not there yet (nor among those before). */
        double position, slice;
        int positioned, sliced;
        size_t at, total, keep_from, keep_to, k;
        size_t *all;
        if (kv != '[' || !element_places(v, &vplaces, &vcount)) {
            status = bad_json(db, ins);
            break;
        }
        positioned = op == OP_DOC_PUSH && extra && extra[0].type != DB_NULL;
        sliced = op == OP_DOC_PUSH && extra && extra[1].type != DB_NULL;
        position = positioned ? db_to_double(&extra[0]) : 0;
        slice = sliced ? db_to_double(&extra[1]) : 0;
        if ((positioned && position != floor(position)) || (sliced && slice != floor(slice))) {
            status = refused(db, ins, "$position and $slice take whole numbers");
            break;
        }
        all = (size_t *)malloc((count + vcount + 1) * 2 * sizeof(*all));
        if (!all) {
            status = db_alloc_error(db);
            break;
        }
        /* The elements as (text, start, end): 0 the array's, 1 the values'. */
        at = !positioned ? count : position < 0 ? (-position >= (double)count ? 0 : count - (size_t)-position) :
             position > (double)count ? count : (size_t)position;
        total = 0;
        for (k = 0; k < at; k++) {
            all[2 * total] = places[2 * k];
            all[2 * total++ + 1] = places[2 * k + 1];
        }
        {
            for (k = 0; k < vcount; k++) {
                if (op == OP_DOC_ADD_TO_SET) {
                    /* Not if the array, or a value before it, holds it. */
                    int found;
                    jtext_t e;
                    size_t m;
                    e = *v;
                    e.at = vplaces[2 * k];
                    found = 0;
                    if (ka && !holds_equal(a, &e, &found)) {
                        status = bad_json(db, ins);
                        break;
                    }
                    for (m = 0; !found && m < k; m++) {
                        jtext_t x, y;
                        int c;
                        x = *v;
                        x.at = vplaces[2 * m];
                        y = e;
                        if (!compare(&x, &y, 1, &c)) {
                            status = bad_json(db, ins);
                            break;
                        }
                        found = !c;
                    }
                    if (status != DB_OK) break;
                    if (found) continue;
                }
                all[2 * total] = vplaces[2 * k] | ((size_t)1 << (sizeof(size_t) * 8 - 1));
                all[2 * total++ + 1] = vplaces[2 * k + 1];
            }
        }
        if (status != DB_OK) {
            free(all);
            break;
        }
        for (k = at; k < count; k++) {
            all[2 * total] = places[2 * k];
            all[2 * total++ + 1] = places[2 * k + 1];
        }
        keep_from = 0;
        keep_to = total;
        if (sliced) {
            if (slice >= 0) keep_to = slice < (double)total ? (size_t)slice : total;
            else keep_from = -slice < (double)total ? total - (size_t)-slice : 0;
        }
        for (k = keep_from; k < keep_to; k++) {
            size_t from;
            int value;
            value = (all[2 * k] >> (sizeof(size_t) * 8 - 1)) & 1;
            from = all[2 * k] & ~((size_t)1 << (sizeof(size_t) * 8 - 1));
            put_elements(t, value ? v->s : a->s, from, all[2 * k + 1], &first);
        }
        free(all);
        break;
    }
    case OP_DOC_PULL: case OP_DOC_PULL_ALL: {
        /* $pull: those equal to a value, matching operators, or (an
         * object of fields) those objects the filter matches; $pullAll:
         * those equal to any of the values. */
        int ops, filter;
        ops = op == OP_DOC_PULL && operators_object(v);
        filter = op == OP_DOC_PULL && !ops && kv == '{' && value_class(v) == CL_OBJECT;
        if (op == OP_DOC_PULL_ALL && kv != '[') {
            status = refused(db, ins, "$pullAll takes an array");
            break;
        }
        for (i = 0; i < count; i++) {
            jtext_t e;
            int gone;
            const char *error;
            e = *a;
            e.at = places[2 * i];
            error = NULL;
            gone = 0;
            if (ops) {
                candidates_t one;
                memset(&one, 0, sizeof(one));
                add_candidate(&one, e.at, 0, 0);
                if (one.failed || !operators_match(a, &one, v, 1, &gone, &error)) {
                    free(one.items);
                    status = error ? refused(db, ins, error) : bad_json(db, ins);
                    break;
                }
                free(one.items);
            } else if (filter) {
                if (kind(&e) == '{' && !filter_matches(&e, v, 1, &gone, &error)) {
                    status = error ? refused(db, ins, error) : bad_json(db, ins);
                    break;
                }
            } else if (op == OP_DOC_PULL_ALL) {
                if (!holds_equal(v, &e, &gone)) {
                    status = bad_json(db, ins);
                    break;
                }
            } else {
                jtext_t x, y;
                int c;
                x = e;
                y = *v;
                if (!compare(&x, &y, 1, &c)) {
                    status = bad_json(db, ins);
                    break;
                }
                gone = !c;
            }
            if (!gone) put_elements(t, a->s, places[2 * i], places[2 * i + 1], &first);
        }
        break;
    }
    default: {
        /* $pop: 1 the last, -1 the first. */
        double dir;
        size_t from, to;
        dir = extra ? db_to_double(&extra[0]) : 0;
        if (dir != 1 && dir != -1) {
            status = refused(db, ins, "$pop takes 1 or -1");
            break;
        }
        from = dir < 0 ? 1 : 0;
        to = dir < 0 || !count ? count : count - 1;
        for (i = from; i < to; i++) put_elements(t, a->s, places[2 * i], places[2 * i + 1], &first);
        break;
    }
    }
    free(places);
    free(vplaces);
    db_sql_put(t, "]");
    if (status == DB_OK && t->failed) status = db_alloc_error(db);
    return status;
}

static db_status_t array_update(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t extra[2];
    jtext_t a, v;
    int have_a, have_v, none;
    db_sql_text_t t;
    db_status_t status;
    have_a = json_arg(&args[0], &a);
    have_v = ins->op == OP_DOC_POP ? 0 : json_arg(&args[1], &v);
    if (have_a < 0 || have_v < 0)
        return db_fail_state(s->db, "42804", DB_TYPE, ins->offset, "a document value is JSON text");
    memset(&t, 0, sizeof(t));
    t.db = s->db;
    memset(extra, 0, sizeof(extra));
    extra[0].type = extra[1].type = DB_NULL;
    if (ins->op == OP_DOC_POP) extra[0] = args[1];
    else if (ins->op == OP_DOC_PUSH) {
        if (ins->index > 2) extra[0] = args[2];
        if (ins->index > 3) extra[1] = args[3];
    }
    status = new_array(s, ins, (int)ins->op, &a, have_a, &v, have_v, extra, &t, &none);
    if (status == DB_OK && !none) status = put_text(s, t.data, t.size, out);
    db_free(s->db, t.data);
    return status;
}


/* A JSON string of n bytes of text, into t. */
static void put_json_string(db_sql_text_t *t, const char *text, size_t n)
{
    size_t i;
    db_sql_put(t, "\"");
    for (i = 0; i < n; i++) {
        unsigned char c;
        char esc[8];
        c = (unsigned char)text[i];
        if (c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            db_sql_add(t, esc, 2);
        } else if (c < 0x20) {
            sprintf(esc, "\\u%04x", c);
            db_sql_add(t, esc, 6);
        } else db_sql_add(t, text + i, 1);
    }
    db_sql_put(t, "\"");
}

/* dsadb_doc_array_update(doc, op, path, operand [, position, slice]):
 * the document with an array update operator applied at a dotted path
 * (a number its array's element), the path's missing objects made for
 * $push and $addToSet; a path through a value that is no object (or an
 * array's missing element) leaves it as it was, as this API's $set does. */
static db_status_t doc_array_update(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                    db_value_t *out)
{
    db_t *db;
    jtext_t doc, node, v;
    const char *path, *opname;
    size_t plen, start, i, close_at, made_from;
    int op, have_v, none, blocked, found;
    db_value_t extra[2];
    db_sql_text_t arr, t;
    db_status_t status;
    db = s->db;
    if (args[0].type == DB_NULL) return DB_OK;
    if (json_arg(&args[0], &doc) <= 0 || args[1].type != DB_TEXT || args[2].type != DB_TEXT)
        return db_fail_state(db, "42804", DB_TYPE, ins->offset, "a document, an operator and a path are text");
    opname = args[1].u.basic.text.data;
    op = !strcmp(opname, "$push") ? OP_DOC_PUSH : !strcmp(opname, "$addToSet") ? OP_DOC_ADD_TO_SET :
         !strcmp(opname, "$pull") ? OP_DOC_PULL : !strcmp(opname, "$pullAll") ? OP_DOC_PULL_ALL :
         !strcmp(opname, "$pop") ? OP_DOC_POP : 0;
    if (!op) return refused(db, ins, "an array update operator: $push $addToSet $pull $pullAll $pop");
    memset(extra, 0, sizeof(extra));
    extra[0].type = extra[1].type = DB_NULL;
    have_v = 0;
    if (op == OP_DOC_POP) extra[0] = args[3];
    else {
        have_v = json_arg(&args[3], &v);
        if (have_v <= 0) return db_fail_state(db, "42804", DB_TYPE, ins->offset, "an operand is JSON text");
        if (ins->index > 4) extra[0] = args[4];
        if (ins->index > 5) extra[1] = args[5];
    }
    if (whole_kind(&doc) != '{') return bad_json(db, ins);
    path = args[2].u.basic.text.data;
    plen = args[2].u.basic.text.size;
    /* The path's value: found [node.at, end), or missing below the object
     * that closes at close_at, its names from made_from on to be made. */
    node = doc;
    space(&node);
    blocked = 0;
    found = 1;
    close_at = 0;
    made_from = 0;
    for (start = 0, i = 0; i <= plen && found && !blocked; i++) {
        size_t n;
        int k;
        if (i < plen && path[i] != '.') continue;
        n = i - start;
        if (!n) return refused(db, ins, "a field path is a name or dotted names");
        k = kind(&node);
        if (k == '{') {
            jtext_t value;
            int m;
            m = member(&node, path + start, n, &value);
            if (m < 0) return bad_json(db, ins);
            if (m) node = value;
            else {
                jtext_t probe;
                probe = node;
                if (!skip(&probe, 0)) return bad_json(db, ins);
                close_at = probe.at - 1;
                made_from = start;
                found = 0;
            }
        } else if (k == '[') {
            size_t count, from, to, j;
            unsigned long index;
            for (index = 0, j = start; j < i; j++) {
                if (path[j] < '0' || path[j] > '9' || index > 100000000UL) {
                    blocked = 1;
                    break;
                }
                index = index * 10 + (unsigned long)(path[j] - '0');
            }
            if (!blocked) {
                if (!array_elements(&node, (long)index, &count, &from, &to)) return bad_json(db, ins);
                if (index >= count) blocked = 1;
                else node.at = from;
            }
        } else blocked = 1;
        start = i + 1;
    }
    if (blocked) {
        *out = args[0];
        return DB_OK;
    }
    memset(&arr, 0, sizeof(arr));
    arr.db = db;
    status = new_array(s, ins, op, &node, found, &v, have_v, extra, &arr, &none);
    if (status != DB_OK || none) {
        db_free(db, arr.data);
        if (status == DB_OK) *out = args[0];
        return status;
    }
    memset(&t, 0, sizeof(t));
    t.db = db;
    if (found) {
        jtext_t end;
        end = node;
        if (!skip(&end, 0)) {
            db_free(db, arr.data);
            return bad_json(db, ins);
        }
        db_sql_add(&t, doc.s, node.at);
        db_sql_add(&t, arr.data, arr.size);
        db_sql_add(&t, doc.s + end.at, doc.n - end.at);
    } else {
        /* "name":{"name":...[...]}, before the object's close. */
        size_t back, depth, k;
        int empty;
        back = close_at;
        while (back > 0 && strchr(" \t\r\n", doc.s[back - 1])) back--;
        empty = back > 0 && doc.s[back - 1] == '{';
        db_sql_add(&t, doc.s, close_at);
        if (!empty) db_sql_put(&t, ",");
        for (depth = 0, start = made_from, k = made_from; k <= plen; k++) {
            if (k < plen && path[k] != '.') continue;
            if (depth++) db_sql_put(&t, "{");
            put_json_string(&t, path + start, k - start);
            db_sql_put(&t, ":");
            start = k + 1;
        }
        db_sql_add(&t, arr.data, arr.size);
        while (--depth) db_sql_put(&t, "}");
        db_sql_add(&t, doc.s + close_at, doc.n - close_at);
    }
    db_free(db, arr.data);
    if (t.failed) {
        db_free(db, t.data);
        return db_alloc_error(db);
    }
    status = put_text(s, t.data, t.size, out);
    db_free(db, t.data);
    return status;
}

static db_status_t doc_filter(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    jtext_t doc, filter;
    int have_doc, have_filter, m;
    const char *error;
    have_doc = json_arg(&args[0], &doc);
    have_filter = json_arg(&args[1], &filter);
    if (have_doc < 0 || have_filter <= 0)
        return db_fail_state(s->db, "42804", DB_TYPE, ins->offset, "a document and its filter are JSON text");
    if (!have_doc) return DB_OK;
    space(&doc);
    error = NULL;
    if (!filter_matches(&doc, &filter, 0, &m, &error))
        return error ? refused(s->db, ins, error) : bad_json(s->db, ins);
    return put_boolean(m, out);
}

db_status_t db_doc_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    (void)s;
    (void)args;
    switch (ins->op) {
    case OP_DOC_RANK: case OP_DOC_COMPARE: case OP_DOC_SIZE: *out = DB_INTEGER; break;
    case OP_DOC_NUMBER: case OP_DOC_CHECK: case OP_DOC_ROUND: case OP_DOC_TO_NUMBER: *out = DB_DOUBLE; break;
    case OP_DOC_TRUTH: case OP_DOC_IN: case OP_DOC_MATCHES: case OP_DOC_FILTER: *out = DB_BOOLEAN; break;
    default: *out = DB_TEXT; break;
    }
    return DB_OK;
}

db_status_t db_doc_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    jtext_t a, b;
    int have_a, have_b, k;
    db = s->db;
    if (ins->op == OP_DOC_FILTER) return doc_filter(s, ins, args, out);
    if (ins->op >= OP_DOC_PUSH && ins->op <= OP_DOC_POP) return array_update(s, ins, args, out);
    if (ins->op == OP_DOC_ARRAY_UPDATE) return doc_array_update(s, ins, args, out);
    have_a = ins->index > 0 ? json_arg(&args[0], &a) : 0;
    have_b = ins->index > 1 ? json_arg(&args[1], &b) : 0;
    /* A number where a JSON value goes (the rounding's and the index's
     * are numbers, the modes integers). */
    if (ins->op == OP_DOC_CHECK || ins->op == OP_DOC_ROUND) have_a = 0;
    if (ins->op != OP_DOC_COMPARE && ins->op != OP_DOC_IN && ins->op != OP_DOC_CONCAT &&
        ins->op != OP_DOC_IF_NULL && ins->op != OP_DOC_MATCHES)
        have_b = 0;
    if (have_a < 0 || have_b < 0)
        return db_fail_state(db, "42804", DB_TYPE, ins->offset, "a document value is JSON text");
    switch (ins->op) {
    case OP_DOC_RANK:
        if (!have_a) return put_integer(0, out);
        k = whole_kind(&a);
        if (k < 0) return bad_json(db, ins);
        return put_integer(rank_of(k), out);
    case OP_DOC_COMPARE: {
        int c, ra, rb;
        ra = have_a ? whole_kind(&a) : 0;
        rb = have_b ? whole_kind(&b) : 0;
        if (ra < 0 || rb < 0) return bad_json(db, ins);
        if (!have_a || !have_b) return put_integer(have_a == have_b ? 0 : have_a ? 1 : -1, out);
        if (!compare(&a, &b, 0, &c)) return bad_json(db, ins);
        return put_integer(c, out);
    }
    case OP_DOC_NUMBER: case OP_DOC_STRING: case OP_DOC_TRUTH: case OP_DOC_TYPE: case OP_DOC_TO_STRING:
    case OP_DOC_TO_NUMBER: case OP_DOC_SIZE: {
        long mode;
        mode = ins->index > 1 ? integer_arg(&args[1]) : 0;
        k = have_a ? whole_kind(&a) : 0;
        if (k < 0) return bad_json(db, ins);
        if (ins->op == OP_DOC_TRUTH) {
            double x;
            if (k == '0') {
                if (!read_number(&a, &x)) return bad_json(db, ins);
                return put_boolean(x != 0, out);
            }
            return put_boolean(k && k != 'n' && k != 'f', out);
        }
        if (ins->op == OP_DOC_SIZE) {
            size_t count, from, to;
            if (k != '[') return refused(db, ins, "$size takes an array");
            if (!array_elements(&a, -1, &count, &from, &to)) return bad_json(db, ins);
            return put_integer((long)count, out);
        }
        if (ins->op == OP_DOC_TYPE) {
            static const char *const wrappers[][2] = {
                {"$oid", "objectId"}, {"$date", "date"}, {"$numberDecimal", "decimal"}, {"$numberLong", "long"},
                {"$binary", "binData"}, {"$timestamp", "timestamp"}, {"$regularExpression", "regex"},
                {"$minKey", "minKey"}, {"$maxKey", "maxKey"}, {"$code", "javascript"}
            };
            const char *name;
            switch (k) {
            case 0: name = "missing"; break;
            case 'n': name = "null"; break;
            case 't': case 'f': name = "bool"; break;
            case '"': name = "string"; break;
            case '[': name = "array"; break;
            case '0': {
                size_t i;
                double x;
                int integral;
                for (integral = 1, i = a.at; i < a.n; i++)
                    if (a.s[i] == '.' || a.s[i] == 'e' || a.s[i] == 'E') integral = 0;
                if (!read_number(&a, &x)) return bad_json(db, ins);
                name = !integral ? "double" : fabs(x) < 2147483648.0 ? "int" : fabs(x) < 9.2233720368547758e18 ?
                       "long" : "double";
                break;
            }
            default: {
                /* An Extended JSON wrapper: its one member's name. */
                jtext_t w;
                char *key;
                size_t i, kn;
                name = "object";
                w = a;
                w.at++;
                if (kind(&w) == '"') {
                    key = string_copy(&w, &kn);
                    if (!key) return db_alloc_error(db);
                    for (i = 0; i < sizeof(wrappers) / sizeof(wrappers[0]); i++)
                        if (!strcmp(key, wrappers[i][0])) name = wrappers[i][1];
                    free(key);
                }
                break;
            }
            }
            return put_text(s, name, strlen(name), out);
        }
        if (ins->op == OP_DOC_NUMBER || ins->op == OP_DOC_TO_NUMBER) {
            double x;
            char *text, *end;
            size_t size;
            if (!k || k == 'n') return DB_OK;
            if (k == '0') {
                if (!read_number(&a, &x)) return bad_json(db, ins);
                if (ins->op == OP_DOC_TO_NUMBER && mode) x = x < 0 ? ceil(x) : floor(x);
                return db_double_value(db, x, ins->offset, out);
            }
            if (ins->op == OP_DOC_NUMBER)
                return mode ? refused(db, ins, "an arithmetic operator takes numbers") : DB_OK;
            if (k == 't' || k == 'f') return db_double_value(db, k == 't' ? 1.0 : 0.0, ins->offset, out);
            text = NULL;
            if (k == '"') text = string_copy(&a, &size);
            else if (k == '{') {
                text = wrapper_string(&a, "$numberDecimal", &size);
                if (!text) text = wrapper_string(&a, "$numberLong", &size);
            }
            if (!text) return refused(db, ins, "a conversion takes a number, a numeric string or a Boolean");
            errno = 0;
            x = strtod(text, &end);
            if (!size || *end || errno == ERANGE || (mode && x != floor(x))) {
                free(text);
                return refused(db, ins, mode ? "a string that is no whole number" : "a string that is no number");
            }
            free(text);
            return db_double_value(db, x, ins->offset, out);
        }
        if (ins->op == OP_DOC_TO_STRING) {
            char *text;
            size_t size;
            static const char *const names[] = {"$oid", "$date", "$numberDecimal", "$numberLong"};
            size_t i;
            if (!k || k == 'n') return DB_OK;
            if (k == '0' || k == 't' || k == 'f') {
                jtext_t probe;
                size_t start;
                probe = a;
                space(&probe);
                start = probe.at;
                if (!skip(&probe, 0)) return bad_json(db, ins);
                return put_text(s, a.s + start, probe.at - start, out);
            }
            text = NULL;
            if (k == '"') text = string_copy(&a, &size);
            else if (k == '{')
                for (i = 0; !text && i < sizeof(names) / sizeof(names[0]); i++)
                    text = wrapper_string(&a, names[i], &size);
            if (!text) return refused(db, ins, "$toString takes a scalar");
            {
                db_status_t status;
                status = put_text(s, text, size, out);
                free(text);
                return status;
            }
        }
        /* OP_DOC_STRING */
        if (k == '"') {
            char *text;
            size_t size;
            db_status_t status;
            text = string_copy(&a, &size);
            if (!text) return bad_json(db, ins);
            status = put_text(s, text, size, out);
            free(text);
            return status;
        }
        if (mode == 3 && (!k || k == 'n')) return refused(db, ins, "a string is wanted, not null");
        if (mode == 2 && (!k || k == 'n')) return put_text(s, "", 0, out);
        if (mode == 2 && k == '0') {
            jtext_t probe;
            size_t start;
            probe = a;
            space(&probe);
            start = probe.at;
            if (!skip(&probe, 0)) return bad_json(db, ins);
            return put_text(s, a.s + start, probe.at - start, out);
        }
        if (!k || k == 'n' || !mode) return DB_OK;
        return refused(db, ins, "a string operator takes strings");
    }
    case OP_DOC_CHECK: case OP_DOC_ROUND: {
        double x, scale, y, f;
        long code;
        if (args[0].type == DB_NULL || (ins->index > 1 && args[1].type == DB_NULL)) return DB_OK;
        x = db_to_double(&args[0]);
        code = ins->index > 1 ? integer_arg(&args[1]) : 0;
        if (ins->op == OP_DOC_CHECK) {
            if (x != floor(x) || (code == 2 && x < 0))
                return db_fail_state(db, "22003", DB_RANGE, ins->offset,
                                     code == 2 ? "a whole number not below 0 is wanted" : "a whole number is wanted");
            return db_double_value(db, x, ins->offset, out);
        }
        /* Half to even, as MongoDB rounds. */
        scale = code ? pow(10.0, (double)code) : 1.0;
        y = x * scale;
        f = floor(y);
        if (y - f > 0.5 || (y - f == 0.5 && fmod(f, 2.0) != 0.0)) f += 1.0;
        return db_double_value(db, f / scale, ins->offset, out);
    }
    case OP_DOC_ELEMENT: {
        double i;
        size_t count, from, to;
        long n;
        k = have_a ? whole_kind(&a) : 0;
        if (k < 0) return bad_json(db, ins);
        if (!k || k == 'n' || args[1].type == DB_NULL) return put_text(s, "null", 4, out);
        if (k != '[') return refused(db, ins, "$arrayElemAt takes an array");
        i = db_to_double(&args[1]);
        if (i != floor(i)) return db_fail_state(db, "22003", DB_RANGE, ins->offset, "$arrayElemAt takes a whole index");
        if (!array_elements(&a, -1, &count, &from, &to)) return bad_json(db, ins);
        if (i < -(double)count || i >= (double)count) return DB_OK;
        n = (long)(i < 0 ? i + (double)count : i);
        if (!array_elements(&a, n, &count, &from, &to)) return bad_json(db, ins);
        return put_text(s, a.s + from, to - from, out);
    }
    case OP_DOC_IN: {
        int found;
        k = have_b ? whole_kind(&b) : 0;
        if (k < 0 || (have_a && whole_kind(&a) < 0)) return bad_json(db, ins);
        if (k != '[') return refused(db, ins, "$in takes an array");
        if (!have_a) return put_boolean(0, out);
        if (!array_holds(&b, &a, &found)) return bad_json(db, ins);
        return put_boolean(found, out);
    }
    case OP_DOC_CONCAT: {
        int ka, kb;
        size_t ca, cb, from, to;
        db_sql_text_t t;
        db_status_t status;
        ka = have_a ? whole_kind(&a) : 0;
        kb = have_b ? whole_kind(&b) : 0;
        if (ka < 0 || kb < 0) return bad_json(db, ins);
        if (!ka || ka == 'n' || !kb || kb == 'n') return put_text(s, "null", 4, out);
        if (ka != '[' || kb != '[') return refused(db, ins, "$concatArrays takes arrays");
        if (!array_elements(&a, -1, &ca, &from, &to) || !array_elements(&b, -1, &cb, &from, &to))
            return bad_json(db, ins);
        memset(&t, 0, sizeof(t));
        t.db = db;
        db_sql_put(&t, "[");
        {
            jtext_t x;
            const jtext_t *parts[2];
            int p;
            parts[0] = &a;
            parts[1] = &b;
            for (p = 0; p < 2; p++) {
                size_t start, end;
                x = *parts[p];
                space(&x);
                start = x.at + 1;
                if (!skip(&x, 0)) return bad_json(db, ins);
                end = x.at - 1;
                while (start < end && strchr(" \t\r\n", x.s[start])) start++;
                while (end > start && strchr(" \t\r\n", x.s[end - 1])) end--;
                if (end > start) {
                    if (t.size > 1) db_sql_put(&t, ",");
                    db_sql_add(&t, x.s + start, end - start);
                }
            }
        }
        db_sql_put(&t, "]");
        if (t.failed) {
            db_free(db, t.data);
            return db_alloc_error(db);
        }
        status = put_text(s, t.data, t.size, out);
        db_free(db, t.data);
        return status;
    }
    case OP_DOC_IF_NULL:
        k = have_a ? whole_kind(&a) : 0;
        if (k < 0) return bad_json(db, ins);
        if (k && k != 'n') {
            *out = args[0];
            return DB_OK;
        }
        if (args[1].type == DB_NULL) return DB_OK;
        *out = args[1];
        return DB_OK;
    case OP_DOC_MATCHES: {
        /* local's value, or each element of it, against foreign's value or
         * an element of it; missing as null. */
        jtext_t local, foreign, w;
        int lk, fk, match;
        static const char null_text[] = "null";
        local.s = null_text;
        local.n = 4;
        local.at = 0;
        foreign = local;
        if (have_a) local = a;
        if (have_b) foreign = b;
        lk = whole_kind(&local);
        fk = whole_kind(&foreign);
        if (lk < 0 || fk < 0) return bad_json(db, ins);
        match = 0;
        w = local;
        if (lk == '[') {
            space(&w);
            w.at++;
            space(&w);
            if (w.at < w.n && w.s[w.at] == ']') return put_boolean(0, out);
        }
        for (;;) {
            jtext_t e, f;
            int c, found;
            e = w;
            f = foreign;
            space(&e);
            if (!compare(&e, &f, 1, &c)) return bad_json(db, ins);
            if (!c) match = 1;
            if (!match && fk == '[') {
                jtext_t probe;
                probe = w;
                space(&probe);
                if (!array_holds(&foreign, &probe, &found)) return bad_json(db, ins);
                if (found) match = 1;
            }
            if (match || lk != '[') break;
            w = e;
            space(&w);
            if (w.at >= w.n) return bad_json(db, ins);
            if (w.s[w.at] == ',') {
                w.at++;
                continue;
            }
            break;
        }
        return put_boolean(match, out);
    }
    default:
        return db_fail(db, DB_ERROR, ins->offset, "invalid document function");
    }
}
