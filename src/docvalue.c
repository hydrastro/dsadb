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
 *                                  as one */
#include "internal.h"

#include <errno.h>
#include <math.h>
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

db_status_t db_doc_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    (void)s;
    (void)args;
    switch (ins->op) {
    case OP_DOC_RANK: case OP_DOC_COMPARE: case OP_DOC_SIZE: *out = DB_INTEGER; break;
    case OP_DOC_NUMBER: case OP_DOC_CHECK: case OP_DOC_ROUND: case OP_DOC_TO_NUMBER: *out = DB_DOUBLE; break;
    case OP_DOC_TRUTH: case OP_DOC_IN: case OP_DOC_MATCHES: *out = DB_BOOLEAN; break;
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
