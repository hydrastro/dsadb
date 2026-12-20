/* Binary documents (src/jsonb.c) against a model: random documents
 * written as JSON text with random whitespace and escapes, encoded, then
 * printed back and compared with the model's own canonical printing;
 * every member and element found by navigation; the encoding unchanged
 * through text and back. Then fuzzing: texts and encodings changed at
 * random are refused, or accepted only as a document's one encoding.
 * DSADB_FUZZ_ROUNDS and DSADB_FUZZ_SEED run it longer, or otherwise. */
#include "jsonb.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_jsonb.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

static unsigned long state = 2463534242UL;

static unsigned long next(unsigned long n)
{
    state ^= (state << 13) & 0xFFFFFFFFUL;
    state ^= state >> 17;
    state ^= (state << 5) & 0xFFFFFFFFUL;
    state &= 0xFFFFFFFFUL;
    return n ? state % n : 0;
}

/* ---- growable text -------------------------------------------------------- */

typedef struct buf {
    char *data;
    size_t size, cap;
} buf_t;

static void add(buf_t *b, const char *s, size_t n)
{
    if (b->size + n + 1 > b->cap) {
        b->cap = (b->size + n + 1) * 2;
        b->data = (char *)realloc(b->data, b->cap);
        CHECK(b->data != NULL);
    }
    memcpy(b->data + b->size, s, n);
    b->size += n;
    b->data[b->size] = '\0';
}

static void adds(buf_t *b, const char *s)
{
    add(b, s, strlen(s));
}

/* ---- the model ------------------------------------------------------------ */

typedef struct node {
    int kind;                       /* 'n' 't' 'f' '0' (number) 's' '[' '{' */
    buf_t text;                     /* A number's spelling, a string's UTF-8. */
    struct node **items;
    buf_t *keys;
    size_t count;
} node_t;

static const char *const pool[] = {"a", "b", "ab", "", "id", "name", "\xc3\xa9t\xc3\xa9", "a\"b", "x\ny", "z"};

/* A code point's UTF-8. */
static size_t utf8(unsigned long c, char *o)
{
    if (c < 0x80UL) { o[0] = (char)c; return 1; }
    if (c < 0x800UL) { o[0] = (char)(0xC0UL | c >> 6); o[1] = (char)(0x80UL | (c & 63UL)); return 2; }
    if (c < 0x10000UL) {
        o[0] = (char)(0xE0UL | c >> 12); o[1] = (char)(0x80UL | (c >> 6 & 63UL)); o[2] = (char)(0x80UL | (c & 63UL));
        return 3;
    }
    o[0] = (char)(0xF0UL | c >> 18); o[1] = (char)(0x80UL | (c >> 12 & 63UL));
    o[2] = (char)(0x80UL | (c >> 6 & 63UL)); o[3] = (char)(0x80UL | (c & 63UL));
    return 4;
}

static unsigned long code_point(void)
{
    unsigned long c;
    switch (next(6)) {
    case 0: return next(32);
    case 1: return 0x80UL + next(0x780UL);
    case 2:
        do c = 0x800UL + next(0xF800UL); while (c >= 0xD800UL && c <= 0xDFFFUL);
        return c;
    case 3: return 0x10000UL + next(0x100000UL);
    case 4: return "\"\\/"[next(3)];
    default: return 32 + next(95);
    }
}

static void random_string(buf_t *b, size_t max)
{
    char o[4];
    size_t i, n;
    n = next(max + 1);
    for (i = 0; i < n; i++) add(b, o, utf8(code_point(), o));
    if (!b->data) add(b, "", 0);
}

static void random_number(buf_t *b)
{
    char d[2];
    size_t i, n;
    d[1] = '\0';
    if (next(3) == 0) adds(b, "-");
    if (next(4) == 0) adds(b, "0");
    else {
        d[0] = (char)('1' + next(9));
        adds(b, d);
        n = next(19);
        for (i = 0; i < n; i++) { d[0] = (char)('0' + next(10)); adds(b, d); }
    }
    if (next(3) == 0) {
        adds(b, ".");
        n = 1 + next(6);
        for (i = 0; i < n; i++) { d[0] = (char)('0' + next(10)); adds(b, d); }
    }
    if (next(4) == 0) {
        adds(b, next(2) ? "e" : "E");
        if (next(2)) adds(b, next(2) ? "+" : "-");
        n = 1 + next(3);
        for (i = 0; i < n; i++) { d[0] = (char)('0' + next(10)); adds(b, d); }
    }
}

/* A value: containers of up to width items, nested to below deepest. */
static node_t *generate(int depth, int deepest, size_t width)
{
    node_t *v;
    size_t i;
    unsigned long kind;
    v = (node_t *)calloc(1, sizeof(*v));
    CHECK(v != NULL);
    kind = next(depth < deepest ? 10 : 6);
    if (kind == 0) v->kind = 'n';
    else if (kind == 1) v->kind = next(2) ? 't' : 'f';
    else if (kind == 2 || kind == 3) { v->kind = '0'; random_number(&v->text); }
    else if (kind == 4 || kind == 5) { v->kind = 's'; random_string(&v->text, 12); }
    else {
        v->kind = kind < 8 ? '[' : '{';
        v->count = next(width + 1);
        v->items = (node_t **)calloc(v->count + 1, sizeof(node_t *));
        v->keys = (buf_t *)calloc(v->count + 1, sizeof(buf_t));
        CHECK(v->items && v->keys);
        for (i = 0; i < v->count; i++) {
            v->items[i] = generate(depth + 1, deepest, width);
            if (v->kind == '{') {
                if (next(3)) adds(&v->keys[i], pool[next(sizeof(pool) / sizeof(*pool))]);
                else random_string(&v->keys[i], 6);
            }
        }
    }
    return v;
}

static void release(node_t *v)
{
    size_t i;
    for (i = 0; i < v->count; i++) {
        release(v->items[i]);
        free(v->keys[i].data);
    }
    free(v->items);
    free(v->keys);
    free(v->text.data);
    free(v);
}

/* Whether member i is the last of its key (the one kept). */
static int kept(const node_t *v, size_t i)
{
    size_t j;
    for (j = i + 1; j < v->count; j++)
        if (v->keys[j].size == v->keys[i].size && !memcmp(v->keys[j].data, v->keys[i].data, v->keys[i].size))
            return 0;
    return 1;
}

static void canonical_string(buf_t *b, const buf_t *s)
{
    char esc[8];
    size_t i;
    adds(b, "\"");
    for (i = 0; i < s->size; i++) {
        unsigned char c;
        c = (unsigned char)s->data[i];
        if (c == '"') adds(b, "\\\"");
        else if (c == '\\') adds(b, "\\\\");
        else if (c == '\n') adds(b, "\\n");
        else if (c == '\r') adds(b, "\\r");
        else if (c == '\t') adds(b, "\\t");
        else if (c == 8) adds(b, "\\b");
        else if (c == 12) adds(b, "\\f");
        else if (c < 32) {
            sprintf(esc, "\\u%04x", c);
            adds(b, esc);
        } else add(b, (const char *)&s->data[i], 1);
    }
    adds(b, "\"");
}

/* ---- the model's numbers: expanded in full --------------------------------- */

typedef struct expanded {
    int negative;
    buf_t whole, fraction;          /* No leading, no trailing zeros. */
    long position, scale;           /* value = 0.digits x 10^position; PostgreSQL's scale. */
} expanded_t;

static void expand(const buf_t *spelling, expanded_t *x)
{
    buf_t digits;
    const char *t;
    size_t i, n, point, k;
    long e, at;
    memset(x, 0, sizeof(*x));
    memset(&digits, 0, sizeof(digits));
    t = spelling->data;
    n = spelling->size;
    i = 0;
    if (t[0] == '-') {
        x->negative = 1;
        i = 1;
    }
    point = (size_t)-1;
    for (; i < n && t[i] != 'e' && t[i] != 'E'; i++) {
        if (t[i] == '.') point = digits.size;
        else add(&digits, t + i, 1);
    }
    if (point == (size_t)-1) point = digits.size;
    e = 0;
    if (i < n) {
        int minus;
        i++;
        minus = t[i] == '-';
        if (t[i] == '-' || t[i] == '+') i++;
        for (; i < n; i++) e = e * 10 + (t[i] - '0');
        if (minus) e = -e;
    }
    x->scale = (long)(digits.size - point) - e;
    if (x->scale < 0) x->scale = 0;
    /* The point moved by the exponent: the digits before it are whole. */
    at = (long)point + e;
    for (k = 0; (long)k < at; k++) add(&x->whole, k < digits.size ? digits.data + k : "0", 1);
    for (; at < 0; at++) add(&x->fraction, "0", 1);
    for (k = (size_t)at; k < digits.size; k++) add(&x->fraction, digits.data + k, 1);
    for (k = 0; k < x->whole.size && x->whole.data[k] == '0'; k++) {}
    if (k) {
        memmove(x->whole.data, x->whole.data + k, x->whole.size - k);
        x->whole.size -= k;
    }
    while (x->fraction.size && x->fraction.data[x->fraction.size - 1] == '0') x->fraction.size--;
    if (x->whole.size) x->position = (long)x->whole.size;
    else {
        for (k = 0; k < x->fraction.size && x->fraction.data[k] == '0'; k++) {}
        x->position = -(long)k;
    }
    if (!x->whole.size && !x->fraction.size) {
        x->negative = 0;
        x->position = 0;
    }
    free(digits.data);
}

static void expanded_free(expanded_t *x)
{
    free(x->whole.data);
    free(x->fraction.data);
}

static int model_numbers(const buf_t *a, const buf_t *b)
{
    expanded_t x, y;
    int c, sx, sy;
    size_t i, n;
    expand(a, &x);
    expand(b, &y);
    sx = !x.whole.size && !x.fraction.size ? 0 : x.negative ? -1 : 1;
    sy = !y.whole.size && !y.fraction.size ? 0 : y.negative ? -1 : 1;
    c = 0;
    if (sx != sy) c = sx < sy ? -1 : 1;
    else if (sx) {
        if (x.whole.size != y.whole.size) c = x.whole.size < y.whole.size ? -1 : 1;
        else if (x.whole.size && (c = memcmp(x.whole.data, y.whole.data, x.whole.size)) != 0) c = c < 0 ? -1 : 1;
        if (!c) {
            n = x.fraction.size < y.fraction.size ? x.fraction.size : y.fraction.size;
            for (i = 0; i < n && !c; i++)
                if (x.fraction.data[i] != y.fraction.data[i]) c = x.fraction.data[i] < y.fraction.data[i] ? -1 : 1;
            if (!c && x.fraction.size != y.fraction.size) c = x.fraction.size < y.fraction.size ? -1 : 1;
        }
        if (sx < 0) c = -c;
    }
    expanded_free(&x);
    expanded_free(&y);
    return c;
}

/* A number as PostgreSQL prints it, from its expansion. */
static void model_plain(buf_t *b, const buf_t *spelling)
{
    expanded_t x;
    long i;
    expand(spelling, &x);
    if (x.position > 1000 || x.position < -1000 || x.scale > 1000) add(b, spelling->data, spelling->size);
    else {
        if (x.negative) adds(b, "-");
        if (x.whole.size) add(b, x.whole.data, x.whole.size);
        else adds(b, "0");
        if (x.scale) adds(b, ".");
        for (i = 0; i < x.scale; i++) add(b, (size_t)i < x.fraction.size ? x.fraction.data + i : "0", 1);
    }
    expanded_free(&x);
}

/* The model printed as the codec must print it. */
static void canonical(buf_t *b, const node_t *v)
{
    size_t i;
    int first;
    switch (v->kind) {
    case 'n': adds(b, "null"); return;
    case 't': adds(b, "true"); return;
    case 'f': adds(b, "false"); return;
    case '0': add(b, v->text.data, v->text.size); return;
    case 's': canonical_string(b, &v->text); return;
    case '[':
        adds(b, "[");
        for (i = 0; i < v->count; i++) {
            if (i) adds(b, ",");
            canonical(b, v->items[i]);
        }
        adds(b, "]");
        return;
    default:
        adds(b, "{");
        first = 1;
        for (i = 0; i < v->count; i++) {
            if (!kept(v, i)) continue;
            if (!first) adds(b, ",");
            first = 0;
            canonical_string(b, &v->keys[i]);
            adds(b, ":");
            canonical(b, v->items[i]);
        }
        adds(b, "}");
    }
}

static int model_key_order(const buf_t *a, const buf_t *b)
{
    int c;
    if (a->size != b->size) return a->size < b->size ? -1 : 1;
    c = memcmp(a->data, b->data, a->size);
    return c < 0 ? -1 : c > 0;
}

/* Object v's kept members, in key order. */
static size_t sorted_kept(const node_t *v, size_t *out)
{
    size_t n, i, j, t;
    n = 0;
    for (i = 0; i < v->count; i++)
        if (kept(v, i)) out[n++] = i;
    for (i = 1; i < n; i++) {
        t = out[i];
        for (j = i; j > 0 && model_key_order(&v->keys[out[j - 1]], &v->keys[t]) > 0; j--) out[j] = out[j - 1];
        out[j] = t;
    }
    return n;
}

/* The model printed as PostgreSQL prints jsonb. */
static void canonical_sql(buf_t *b, const node_t *v)
{
    size_t *order, i, n;
    switch (v->kind) {
    case '0': model_plain(b, &v->text); return;
    case '[':
        adds(b, "[");
        for (i = 0; i < v->count; i++) {
            if (i) adds(b, ", ");
            canonical_sql(b, v->items[i]);
        }
        adds(b, "]");
        return;
    case '{':
        order = (size_t *)malloc((v->count + 1) * sizeof(size_t));
        CHECK(order != NULL);
        n = sorted_kept(v, order);
        adds(b, "{");
        for (i = 0; i < n; i++) {
            if (i) adds(b, ", ");
            canonical_string(b, &v->keys[order[i]]);
            adds(b, ": ");
            canonical_sql(b, v->items[order[i]]);
        }
        adds(b, "}");
        free(order);
        return;
    default:
        canonical(b, v);
    }
}

static int model_rank(const node_t *v)
{
    switch (v->kind) {
    case 'n': return 0;
    case 's': return 1;
    case '0': return 2;
    case 'f': case 't': return 3;
    case '[': return 4;
    default: return 5;
    }
}

static int bytes_order(const buf_t *a, const buf_t *b)
{
    int c;
    c = memcmp(a->data, b->data, a->size < b->size ? a->size : b->size);
    if (c) return c < 0 ? -1 : 1;
    return a->size < b->size ? -1 : a->size > b->size;
}

/* PostgreSQL's jsonb order over the model. */
static int model_compare(const node_t *a, const node_t *b)
{
    size_t *x, *y, n, m, i;
    int c;
    if (model_rank(a) != model_rank(b)) return model_rank(a) < model_rank(b) ? -1 : 1;
    switch (a->kind) {
    case 'n': return 0;
    case 'f': case 't': return a->kind == b->kind ? 0 : a->kind == 'f' ? -1 : 1;
    case 's': return bytes_order(&a->text, &b->text);
    case '0': return model_numbers(&a->text, &b->text);
    case '[':
        if (a->count != b->count) return a->count < b->count ? -1 : 1;
        for (i = 0; i < a->count; i++)
            if ((c = model_compare(a->items[i], b->items[i])) != 0) return c;
        return 0;
    default:
        x = (size_t *)malloc((a->count + 1) * sizeof(size_t));
        y = (size_t *)malloc((b->count + 1) * sizeof(size_t));
        CHECK(x && y);
        n = sorted_kept(a, x);
        m = sorted_kept(b, y);
        c = n == m ? 0 : n < m ? -1 : 1;
        for (i = 0; i < n && !c; i++) {
            c = bytes_order(&a->keys[x[i]], &b->keys[y[i]]);
            if (!c) c = model_compare(a->items[x[i]], b->items[y[i]]);
        }
        free(x);
        free(y);
        return c;
    }
}

/* The order of whole documents: an empty array below every scalar, as
 * PostgreSQL keeps a scalar document as an array of one. */
static int model_top_compare(const node_t *a, const node_t *b)
{
    int ea, eb;
    ea = a->kind == '[' && !a->count;
    eb = b->kind == '[' && !b->count;
    if (ea && model_rank(b) < 4) return -1;
    if (eb && model_rank(a) < 4) return 1;
    return model_compare(a, b);
}

/* A number spelled another way, of the same value. */
static void respell(const buf_t *spelling, buf_t *out)
{
    expanded_t x;
    char e[32];
    size_t i;
    expand(spelling, &x);
    if (!x.whole.size && !x.fraction.size) {
        static const char *const zeros[] = {"0", "-0", "0.000", "0e5", "-0.0E-3"};
        adds(out, zeros[next(5)]);
        expanded_free(&x);
        return;
    }
    if (x.negative) adds(out, "-");
    switch (next(3)) {
    case 0:
        /* Plain, with zeros after. */
        if (x.whole.size) add(out, x.whole.data, x.whole.size);
        else adds(out, "0");
        if (x.fraction.size || next(2)) {
            adds(out, ".");
            if (x.fraction.size) add(out, x.fraction.data, x.fraction.size);
            for (i = next(3) + (x.fraction.size ? 0 : 1); i; i--) adds(out, "0");
        }
        break;
    case 1:
        /* 0.digits e position */
        adds(out, "0.");
        if (x.whole.size) add(out, x.whole.data, x.whole.size);
        if (x.fraction.size) add(out, x.fraction.data + (x.whole.size ? 0 : (size_t)-x.position),
                                 x.fraction.size - (x.whole.size ? 0 : (size_t)-x.position));
        sprintf(e, "e%ld", x.position);
        adds(out, e);
        break;
    default:
        /* The digits as an integer, and an exponent. */
        {
            buf_t digits;
            memset(&digits, 0, sizeof(digits));
            if (x.whole.size) add(&digits, x.whole.data, x.whole.size);
            if (x.fraction.size) add(&digits, x.fraction.data, x.fraction.size);
            for (i = 0; i + 1 < digits.size && digits.data[i] == '0'; i++) {}
            add(out, digits.data + i, digits.size - i);
            sprintf(e, "E%+ld", -(long)x.fraction.size);
            adds(out, e);
            free(digits.data);
        }
    }
    expanded_free(&x);
}

/* The model again, its values the same but spelled and placed otherwise:
 * numbers respelled, objects' kept members shuffled. */
static node_t *vary(const node_t *m)
{
    node_t *v;
    size_t i, j, n, t, *order;
    v = (node_t *)calloc(1, sizeof(*v));
    CHECK(v != NULL);
    v->kind = m->kind;
    if (m->kind == '0') respell(&m->text, &v->text);
    else if (m->kind == 's') add(&v->text, m->text.data, m->text.size);
    else if (m->kind == '[' || m->kind == '{') {
        order = (size_t *)malloc((m->count + 1) * sizeof(size_t));
        CHECK(order != NULL);
        n = 0;
        for (i = 0; i < m->count; i++)
            if (m->kind == '[' || kept(m, i)) order[n++] = i;
        if (m->kind == '{')
            for (i = n; i > 1; i--) {
                j = next((unsigned long)i);
                t = order[i - 1];
                order[i - 1] = order[j];
                order[j] = t;
            }
        v->count = n;
        v->items = (node_t **)calloc(n + 1, sizeof(node_t *));
        v->keys = (buf_t *)calloc(n + 1, sizeof(buf_t));
        CHECK(v->items && v->keys);
        for (i = 0; i < n; i++) {
            v->items[i] = vary(m->items[order[i]]);
            if (m->kind == '{') add(&v->keys[i], m->keys[order[i]].data, m->keys[order[i]].size);
        }
        free(order);
    }
    return v;
}

static void blank(buf_t *b)
{
    static const char *const spaces[] = {"", "", "", " ", "\n", "\t", "\r\n  "};
    adds(b, spaces[next(sizeof(spaces) / sizeof(*spaces))]);
}

/* A string as input: any character escaped at random, as JSON allows. */
static void input_string(buf_t *b, const buf_t *s)
{
    char esc[16];
    size_t i, k;
    unsigned long c;
    adds(b, "\"");
    for (i = 0; i < s->size; i += k) {
        const unsigned char *p;
        p = (const unsigned char *)s->data + i;
        if (p[0] < 0x80) { c = p[0]; k = 1; }
        else if (p[0] < 0xE0) { c = (unsigned long)(p[0] & 31) << 6 | (p[1] & 63); k = 2; }
        else if (p[0] < 0xF0) {
            c = (unsigned long)(p[0] & 15) << 12 | (unsigned long)(p[1] & 63) << 6 | (p[2] & 63);
            k = 3;
        }
        else {
            c = (unsigned long)(p[0] & 7) << 18 | (unsigned long)(p[1] & 63) << 12 | (unsigned long)(p[2] & 63) << 6 |
                (p[3] & 63);
            k = 4;
        }
        if (c == '"' || c == '\\' || c < 32 || next(5) == 0) {
            if (c == '/' && next(2)) adds(b, "\\/");
            else if (c >= 0x10000UL) {
                sprintf(esc, next(2) ? "\\u%04lx\\u%04lx" : "\\u%04lX\\u%04lX", 0xD800UL + ((c - 0x10000UL) >> 10),
                        0xDC00UL + ((c - 0x10000UL) & 1023UL));
                adds(b, esc);
            } else if (c == '"') adds(b, "\\\"");
            else if (c == '\\') adds(b, "\\\\");
            else if (c == '\n' && next(2)) adds(b, "\\n");
            else {
                sprintf(esc, next(2) ? "\\u%04lx" : "\\u%04lX", c);
                adds(b, esc);
            }
        } else add(b, (const char *)p, k);
    }
    adds(b, "\"");
}

static void input(buf_t *b, const node_t *v)
{
    size_t i;
    blank(b);
    switch (v->kind) {
    case 'n': adds(b, "null"); break;
    case 't': adds(b, "true"); break;
    case 'f': adds(b, "false"); break;
    case '0': add(b, v->text.data, v->text.size); break;
    case 's': input_string(b, &v->text); break;
    default:
        adds(b, v->kind == '[' ? "[" : "{");
        for (i = 0; i < v->count; i++) {
            if (i) adds(b, ",");
            if (v->kind == '{') {
                blank(b);
                input_string(b, &v->keys[i]);
                blank(b);
                adds(b, ":");
            }
            input(b, v->items[i]);
        }
        blank(b);
        adds(b, v->kind == '[' ? "]" : "}");
    }
    blank(b);
}

/* ---- the codec against the model ------------------------------------------ */

static char *text_in(const db_jsonb_t *v, int form, size_t *n)
{
    char *t;
    *n = db_jsonb_text(v, form, NULL, 0);
    t = (char *)malloc(*n + 1);
    CHECK(t != NULL);
    CHECK(db_jsonb_text(v, form, t, *n + 1) == *n);
    t[*n] = '\0';
    return t;
}

static char *text_of(const db_jsonb_t *v, size_t *n)
{
    return text_in(v, DB_JSONB_TEXT_DOCUMENT, n);
}

static void same_text(const db_jsonb_t *v, const node_t *m)
{
    buf_t want;
    char *got;
    size_t n;
    memset(&want, 0, sizeof(want));
    canonical(&want, m);
    got = text_of(v, &n);
    CHECK(n == want.size && !memcmp(got, want.data, n));
    free(got);
    free(want.data);
}

/* PostgreSQL's form, and a prefix of it written into too little room. */
static void same_sql_text(const db_jsonb_t *v, const node_t *m)
{
    buf_t want;
    char *got, part[8];
    size_t n;
    memset(&want, 0, sizeof(want));
    canonical_sql(&want, m);
    got = text_in(v, DB_JSONB_TEXT_SQL, &n);
    if (n != want.size || memcmp(got, want.data, n)) {
        fprintf(stderr, "%s, not %s\n", got, want.data);
        CHECK(0);
    }
    CHECK(db_jsonb_text(v, DB_JSONB_TEXT_SQL, part, sizeof(part)) == n);
    CHECK(!memcmp(part, want.data, n < sizeof(part) ? n : sizeof(part)));
    free(got);
    free(want.data);
}

static unsigned long lookups;

/* Every member and element reached by navigation. */
static void navigate(const db_jsonb_t *v, const node_t *m)
{
    db_jsonb_t found;
    db_text_t key, s;
    size_t i, k;
    switch (m->kind) {
    case 'n': CHECK(db_jsonb_kind(v) == DB_JSONB_NULL); return;
    case 't': CHECK(db_jsonb_kind(v) == DB_JSONB_TRUE); return;
    case 'f': CHECK(db_jsonb_kind(v) == DB_JSONB_FALSE); return;
    case '0': case 's':
        CHECK(db_jsonb_kind(v) == (m->kind == '0' ? DB_JSONB_NUMBER : DB_JSONB_STRING));
        CHECK(db_jsonb_scalar(v, &s) && s.size == m->text.size && !memcmp(s.data, m->text.data, s.size));
        return;
    case '[':
        CHECK(db_jsonb_kind(v) == DB_JSONB_ARRAY && db_jsonb_count(v) == m->count);
        for (i = 0; i < m->count; i++) {
            CHECK(db_jsonb_element(v, i, &found));
            navigate(&found, m->items[i]);
        }
        CHECK(!db_jsonb_element(v, m->count, &found));
        CHECK(!db_jsonb_member(v, "a", 1, &found));
        return;
    default:
        CHECK(db_jsonb_kind(v) == DB_JSONB_OBJECT);
        {
            size_t *order, n;
            order = (size_t *)malloc((m->count + 1) * sizeof(size_t));
            CHECK(order != NULL);
            n = sorted_kept(m, order);
            for (i = 0; i < n; i++) {
                CHECK(db_jsonb_member_sorted(v, i, &key, &found));
                CHECK(key.size == m->keys[order[i]].size && !memcmp(key.data, m->keys[order[i]].data, key.size));
            }
            CHECK(!db_jsonb_member_sorted(v, n, &key, &found));
            free(order);
        }
        k = 0;
        for (i = 0; i < m->count; i++) {
            if (!kept(m, i)) continue;
            CHECK(db_jsonb_member(v, m->keys[i].data, m->keys[i].size, &found));
            same_text(&found, m->items[i]);
            navigate(&found, m->items[i]);
            CHECK(db_jsonb_member_at(v, k, &key, &found));
            CHECK(key.size == m->keys[i].size && !memcmp(key.data, m->keys[i].data, key.size));
            k++;
            lookups++;
        }
        CHECK(db_jsonb_count(v) == k && !db_jsonb_member_at(v, k, &key, &found));
        CHECK(!db_jsonb_member(v, "no such key \x01", 14, &found) && !db_jsonb_element(v, 0, &found));
    }
}

/* doc is accepted only as its one encoding: printed and encoded again, the
 * same bytes. */
static void one_encoding(db_t *db, const unsigned char *doc, size_t size)
{
    db_jsonb_t root;
    unsigned char *again;
    size_t n, again_size;
    char *t;
    db_jsonb_root(doc, size, &root);
    t = text_of(&root, &n);
    CHECK(db_jsonb_encode(db, t, n, &again, &again_size, NULL) == DB_OK);
    CHECK(again_size == size && !memcmp(again, doc, size));
    db_free(db, again);
    free(t);
}

static unsigned char work[1 << 20];

/* Encodings changed at random: refused, or accepted only as an encoding. */
static unsigned long fuzz_bytes(db_t *db, const unsigned char *doc, size_t size)
{
    size_t n, at, len, i;
    unsigned long accepted, round;
    accepted = 0;
    for (round = 0; round < 40; round++) {
        if (size > sizeof(work) / 2) break;
        memcpy(work, doc, size);
        n = size;
        for (i = 0; i <= next(3); i++) {
            at = next((unsigned long)n);
            switch (next(7)) {
            case 0: work[at] ^= (unsigned char)(1u << next(8)); break;
            case 1: work[at] = (unsigned char)next(256); break;
            case 2: work[at] = (unsigned char)next(10); break;
            case 3: n = at; break;
            case 4:
                len = next((unsigned long)(n - at)) + 1;
                memmove(work + at, work + at + len, n - at - len);
                n -= len;
                break;
            case 5:
                len = next((unsigned long)(n - at)) + 1;
                if (n + len > sizeof(work)) break;
                memmove(work + at + len, work + at, n - at);
                n += len;
                break;
            default:
                if (at + 1 < n) {
                    unsigned char t;
                    t = work[at];
                    work[at] = work[at + 1];
                    work[at + 1] = t;
                }
            }
            if (!n) break;
        }
        if (db_jsonb_check(work, n)) {
            accepted++;
            one_encoding(db, work, n);
        }
    }
    return accepted;
}

/* Texts changed at random: refused, or encoded as a checked document. */
static unsigned long fuzz_text(db_t *db, const char *text, size_t size)
{
    static const char marks[] = "{}[]\",:\\ 0-.eE\x01\x80\xc3\xed\xf4tfnu";
    static char t[1 << 16];
    unsigned char *doc;
    size_t n, at, doc_size, error_at, i;
    unsigned long accepted, round;
    accepted = 0;
    if (size + 8 > sizeof(t)) return 0;
    for (round = 0; round < 20; round++) {
        memcpy(t, text, size);
        n = size;
        for (i = 0; i <= next(2); i++) {
            at = next((unsigned long)n + 1);
            switch (next(3)) {
            case 0:
                if (at < n) t[at] = marks[next(sizeof(marks) - 1)];
                break;
            case 1:
                if (at < n) {
                    memmove(t + at, t + at + 1, n - at - 1);
                    n--;
                }
                break;
            default:
                memmove(t + at + 1, t + at, n - at);
                t[at] = marks[next(sizeof(marks) - 1)];
                n++;
            }
        }
        if (db_jsonb_encode(db, t, n, &doc, &doc_size, &error_at) == DB_OK) {
            accepted++;
            CHECK(db_jsonb_check(doc, doc_size));
            one_encoding(db, doc, doc_size);
            db_free(db, doc);
        } else {
            CHECK(db_last_error(db)->code == DB_FORMAT && error_at <= n);
        }
    }
    return accepted;
}

static void encodes_as(db_t *db, const char *text, const char *want)
{
    unsigned char *doc;
    size_t size, n;
    db_jsonb_t root;
    char *got;
    CHECK(db_jsonb_encode(db, text, strlen(text), &doc, &size, NULL) == DB_OK);
    CHECK(db_jsonb_check(doc, size));
    db_jsonb_root(doc, size, &root);
    got = text_of(&root, &n);
    if (n != strlen(want) || memcmp(got, want, n)) {
        fprintf(stderr, "%s: %s, not %s\n", text, got, want);
        CHECK(0);
    }
    free(got);
    db_free(db, doc);
}

/* text in PostgreSQL's form. */
static void prints_as(db_t *db, const char *text, const char *want)
{
    unsigned char *doc;
    size_t size, n;
    db_jsonb_t root;
    char *got;
    CHECK(db_jsonb_encode(db, text, strlen(text), &doc, &size, NULL) == DB_OK);
    db_jsonb_root(doc, size, &root);
    got = text_in(&root, DB_JSONB_TEXT_SQL, &n);
    if (n != strlen(want) || memcmp(got, want, n)) {
        fprintf(stderr, "%s: %s, not %s\n", text, got, want);
        CHECK(0);
    }
    free(got);
    db_free(db, doc);
}

static void refused(db_t *db, const char *text, size_t at)
{
    unsigned char *doc;
    size_t size, error_at;
    CHECK(db_jsonb_encode(db, text, strlen(text), &doc, &size, &error_at) == DB_FORMAT);
    if (error_at != at) {
        fprintf(stderr, "%s: refused at %lu, not %lu\n", text, (unsigned long)error_at, (unsigned long)at);
        CHECK(0);
    }
}

/* Fixed cases: forms, duplicates, escapes, limits, large containers. */
static void fixed(db_t *db)
{
    buf_t b;
    unsigned char *doc;
    size_t size, i;
    db_jsonb_t root, v;
    encodes_as(db, " { \"b\" : 1 , \"a\" : [ true , false , null ] } ", "{\"b\":1,\"a\":[true,false,null]}");
    encodes_as(db, "{\"a\":1,\"b\":2,\"a\":3}", "{\"b\":2,\"a\":3}");
    encodes_as(db, "\"\\u00e9\\ud83d\\ude00\\/\\b\\f\\n\\r\\t\\u0001\\u001F\"",
               "\"\xc3\xa9\xf0\x9f\x98\x80/\\b\\f\\n\\r\\t\\u0001\\u001f\"");
    encodes_as(db, "-0.0e+00", "-0.0e+00");
    encodes_as(db, "[]", "[]");
    encodes_as(db, "{}", "{}");
    encodes_as(db, "\"\x7f\"", "\"\x7f\"");
    prints_as(db, "{\"b\":1,\"aa\":2,\"a\":3,\"b\":4}", "{\"a\": 3, \"b\": 4, \"aa\": 2}");
    prints_as(db, "[1e2,1.50,-0,0.000,1.5e-3,12E+1,-0.0,0.1e1,123.456e-2]",
              "[100, 1.50, 0, 0.000, 0.0015, 120, 0.0, 1, 1.23456]");
    prints_as(db, "[1e1001,-2E-1001]", "[1e1001, -2E-1001]");
    prints_as(db, "{\"a\":{\"y\":[],\"x\":{}}}", "{\"a\": {\"x\": {}, \"y\": []}}");
    refused(db, "", 0);
    refused(db, "[1,]", 3);
    refused(db, "{\"a\" 1}", 5);
    refused(db, "01", 1);
    refused(db, "1.", 0);
    refused(db, "\"\\ud800\"", 7);
    refused(db, "\"\\udc00\"", 7);
    refused(db, "\"\xc0\xaf\"", 1);
    refused(db, "\"\xed\xa0\x80\"", 1);
    refused(db, "\"a\nb\"", 2);
    refused(db, "[1] x", 4);
    refused(db, "tru", 0);
    /* 128 levels, not 129. */
    memset(&b, 0, sizeof(b));
    for (i = 0; i < 128; i++) adds(&b, "[");
    for (i = 0; i < 128; i++) adds(&b, "]");
    CHECK(db_jsonb_encode(db, b.data, b.size, &doc, &size, NULL) == DB_OK && db_jsonb_check(doc, size));
    db_free(db, doc);
    b.size = 0;
    for (i = 0; i < 129; i++) adds(&b, "[");
    for (i = 0; i < 129; i++) adds(&b, "]");
    CHECK(db_jsonb_encode(db, b.data, b.size, &doc, &size, NULL) == DB_FORMAT);
    /* Containers past 64 kB take the large form; their members are found. */
    b.size = 0;
    adds(&b, "{");
    for (i = 0; i < 9000; i++) {
        char member[64];
        sprintf(member, "%s\"key %05lu\":[%lu,\"v\"]", i ? "," : "", (unsigned long)(i * 7919 % 9000),
                (unsigned long)i);
        adds(&b, member);
    }
    adds(&b, "}");
    CHECK(db_jsonb_encode(db, b.data, b.size, &doc, &size, NULL) == DB_OK && db_jsonb_check(doc, size));
    CHECK(size > 65536 && doc[1] == 8);
    db_jsonb_root(doc, size, &root);
    CHECK(db_jsonb_count(&root) == 9000);
    for (i = 0; i < 9000; i += 97) {
        char key[16];
        db_text_t s;
        sprintf(key, "key %05lu", (unsigned long)(i * 7919 % 9000));
        CHECK(db_jsonb_member(&root, key, strlen(key), &v) && db_jsonb_element(&v, 0, &v));
        CHECK(db_jsonb_scalar(&v, &s) && (unsigned long)atol(s.data) == (unsigned long)i);
    }
    one_encoding(db, doc, size);
    /* The same container claiming the small form, or a small one the large: refused. */
    doc[1] = 6;
    CHECK(!db_jsonb_check(doc, size));
    db_free(db, doc);
    CHECK(db_jsonb_encode(db, "[1,2]", 5, &doc, &size, NULL) == DB_OK);
    CHECK(doc[1] == 5 && db_jsonb_check(doc, size));
    doc[0] = 2;
    CHECK(!db_jsonb_check(doc, size));
    db_free(db, doc);
    free(b.data);
}

/* A document of the model, written out at random and encoded. */
static unsigned char *encoded(db_t *db, const node_t *m, size_t *size)
{
    buf_t text;
    unsigned char *doc;
    memset(&text, 0, sizeof(text));
    input(&text, m);
    CHECK(db_jsonb_encode(db, text.data, text.size, &doc, size, NULL) == DB_OK);
    CHECK(db_jsonb_check(doc, *size));
    free(text.data);
    return doc;
}

static int sign(int c)
{
    return c < 0 ? -1 : c > 0;
}

int main(void)
{
    db_t *db;
    node_t *prior;
    unsigned char *prior_doc;
    size_t prior_size;
    unsigned long round, rounds, accepted_bytes, accepted_texts, documents, equal;
    const char *setting;
    rounds = (setting = getenv("DSADB_FUZZ_ROUNDS")) != NULL ? strtoul(setting, NULL, 10) : 3000;
    if ((setting = getenv("DSADB_FUZZ_SEED")) != NULL) state = strtoul(setting, NULL, 10) | 1UL;
    CHECK(db_open(NULL, &db) == DB_OK);
    fixed(db);
    accepted_bytes = accepted_texts = documents = equal = 0;
    prior = NULL;
    prior_doc = NULL;
    prior_size = 0;
    for (round = 0; round < rounds; round++) {
        node_t *m, *variant;
        buf_t text;
        unsigned char *doc, *other;
        size_t size, other_size;
        db_jsonb_t root, against;
        memset(&text, 0, sizeof(text));
        m = round % 50 == 0 ? generate(0, 2, 60) : generate(0, 6, 6);
        input(&text, m);
        CHECK(db_jsonb_encode(db, text.data, text.size, &doc, &size, NULL) == DB_OK);
        CHECK(db_jsonb_check(doc, size));
        db_jsonb_root(doc, size, &root);
        same_text(&root, m);
        same_sql_text(&root, m);
        navigate(&root, m);
        one_encoding(db, doc, size);
        /* The same values spelled and placed otherwise: equal, one hash. */
        variant = vary(m);
        other = encoded(db, variant, &other_size);
        db_jsonb_root(other, other_size, &against);
        CHECK(db_jsonb_compare(&root, &against) == 0 && db_jsonb_compare(&against, &root) == 0);
        CHECK(db_jsonb_hash(&root) == db_jsonb_hash(&against));
        db_free(db, other);
        release(variant);
        /* Against the document before: the model's order, either way. */
        if (prior) {
            int c;
            db_jsonb_root(prior_doc, prior_size, &against);
            c = sign(db_jsonb_compare(&root, &against));
            CHECK(c == model_top_compare(m, prior) && -c == sign(db_jsonb_compare(&against, &root)));
            if (!c) {
                CHECK(db_jsonb_hash(&root) == db_jsonb_hash(&against));
                equal++;
            }
            db_free(db, prior_doc);
            release(prior);
        }
        accepted_bytes += fuzz_bytes(db, doc, size);
        if (round % 3 == 0) accepted_texts += fuzz_text(db, text.data, text.size);
        free(text.data);
        prior = m;
        prior_doc = doc;
        prior_size = size;
        documents++;
    }
    if (prior) {
        db_free(db, prior_doc);
        release(prior);
    }
    CHECK(db_close(db) == DB_OK);
    printf("binary documents: %lu documents (%lu equal to the one before), %lu lookups, %lu changed encodings and "
           "%lu changed texts accepted as their one encoding\n", documents, equal, lookups, accepted_bytes,
           accepted_texts);
    return 0;
}
