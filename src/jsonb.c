/* Binary documents (jsonb.h).
 *
 * A document is its version byte (1) and a value; a value is a tag byte
 * and what follows it:
 *   0 null, 1 false, 2 true   nothing
 *   3 number                  a varint length, then its JSON spelling
 *   4 string                  a varint length, then its UTF-8 bytes
 *   5 array                   size, count and each element's offset, then
 *                             the elements
 *   6 object                  size, count, each member's offset in document
 *                             order and the members' indexes in key order,
 *                             then the members: a varint length and the
 *                             key's bytes, then its value
 *   7, 8                      a large array and object: as 5 and 6
 * The numbers of 5 and 6 take two bytes each, of 7 and 8 four, little-
 * endian, and a container is large only when it does not fit the small
 * form. size counts the bytes after the tag; an offset runs from the tag,
 * and each element begins where the one before it ends, the first after
 * the tables. Keys are distinct, ordered as PostgreSQL's jsonb orders them
 * (a shorter key first, keys of one length bytewise). A varint holds
 * seven bits a byte, least significant
 * first, in as few bytes as it can, and is below 2^32. Strings and keys
 * are UTF-8 (no surrogates, nothing past U+10FFFF, no longer form than
 * needed); numbers are JSON's grammar.
 *
 * Encoding parses the text into a tree of nodes (32 bytes each, in
 * chunks that are never copied), sizes each container once its children
 * are known (an object's keys sorted then, the earlier of equal keys
 * dropped), and writes the tree out. */
#include "jsonb.h"

#include <limits.h>
#include <string.h>

enum { T_NULL, T_FALSE, T_TRUE, T_NUMBER, T_STRING, T_ARRAY, T_OBJECT, T_ARRAY_LARGE, T_OBJECT_LARGE };
#define SMALL_LIMIT 65535UL
#define NONE ((size_t)-1)

/* ---- bytes ---------------------------------------------------------------- */

static unsigned long get_w(const unsigned char *p, size_t w)
{
    unsigned long v;
    v = (unsigned long)p[0] | (unsigned long)p[1] << 8;
    if (w == 4) v |= (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
    return v;
}

static unsigned char *put_w(unsigned char *p, unsigned long v, size_t w)
{
    p[0] = (unsigned char)(v & 255UL);
    p[1] = (unsigned char)(v >> 8 & 255UL);
    if (w == 4) {
        p[2] = (unsigned char)(v >> 16 & 255UL);
        p[3] = (unsigned char)(v >> 24 & 255UL);
    }
    return p + w;
}

/* A varint at p, before end: its value in *v and its length, or 0. */
static size_t get_varint(const unsigned char *p, const unsigned char *end, unsigned long *v)
{
    unsigned long x, b;
    size_t i;
    x = 0;
    for (i = 0; i < 5 && p + i < end; i++) {
        b = p[i];
        if (i == 4 && (b & 0xF0UL)) return 0;
        x |= (b & 127UL) << (7 * i);
        if (!(b & 128UL)) {
            if (i && !b) return 0;
            *v = x;
            return i + 1;
        }
    }
    return 0;
}

static size_t varint_size(unsigned long v)
{
    size_t n;
    for (n = 1; v >= 128UL; n++) v >>= 7;
    return n;
}

static unsigned char *put_varint(unsigned char *p, unsigned long v)
{
    while (v >= 128UL) {
        *p++ = (unsigned char)(v & 127UL) | 128;
        v >>= 7;
    }
    *p++ = (unsigned char)v;
    return p;
}

/* The length of the UTF-8 character at p (n bytes left), or 0. */
static size_t utf8_char(const unsigned char *p, size_t n)
{
    unsigned long c;
    if (p[0] < 0x80) return 1;
    if (p[0] < 0xC2) return 0;
    if (p[0] < 0xE0) return n >= 2 && (p[1] & 0xC0) == 0x80 ? 2 : 0;
    if (p[0] < 0xF0) {
        if (n < 3 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return 0;
        c = ((unsigned long)(p[0] & 15) << 12) | ((unsigned long)(p[1] & 63) << 6) | (p[2] & 63);
        return c >= 0x800UL && (c < 0xD800UL || c > 0xDFFFUL) ? 3 : 0;
    }
    if (p[0] > 0xF4 || n < 4 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return 0;
    c = ((unsigned long)(p[0] & 7) << 18) | ((unsigned long)(p[1] & 63) << 12) |
        ((unsigned long)(p[2] & 63) << 6) | (p[3] & 63);
    return c >= 0x10000UL && c <= 0x10FFFFUL ? 4 : 0;
}

static int utf8_ok(const unsigned char *p, size_t n)
{
    size_t k;
    while (n) {
        if (*p < 0x80) {
            p++;
            n--;
            continue;
        }
        k = utf8_char(p, n);
        if (!k) return 0;
        p += k;
        n -= k;
    }
    return 1;
}

static int digit(int c)
{
    return c >= '0' && c <= '9';
}

/* The length of the JSON number at s (n bytes), or 0. */
static size_t number_span(const char *s, size_t n)
{
    size_t i;
    i = 0;
    if (i < n && s[i] == '-') i++;
    if (i < n && s[i] == '0') i++;
    else if (i < n && digit(s[i])) {
        while (i < n && digit(s[i])) i++;
    } else return 0;
    if (i < n && s[i] == '.') {
        if (++i >= n || !digit(s[i])) return 0;
        while (i < n && digit(s[i])) i++;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        if (++i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (i >= n || !digit(s[i])) return 0;
        while (i < n && digit(s[i])) i++;
    }
    return i;
}

/* Two keys in key order: the shorter first, then bytewise. */
static int key_order(const unsigned char *a, size_t an, const unsigned char *b, size_t bn)
{
    if (an != bn) return an < bn ? -1 : 1;
    return memcmp(a, b, an);
}

/* ---- encoding ------------------------------------------------------------- */

/* The parse's sizes, positions and node numbers: 32 bits, as a document
 * is at most 4 GB (an unsigned int where it holds them). */
#if UINT_MAX >= 0xFFFFFFFFUL
typedef unsigned int jsize_t;
#else
typedef unsigned long jsize_t;
#endif
#define JNONE ((jsize_t)0xFFFFFFFFUL)
#define JLIMIT 0xFFFFFFFEUL

typedef struct jnode {
    unsigned char tag;
    unsigned char dropped;          /* A member a later one of its key replaced. */
    jsize_t size;                   /* Encoded bytes, tag included. */
    jsize_t next;                   /* The next sibling. */
    jsize_t key, key_length;        /* As a member: its key's bytes (arena). */
    union {
        /* A number's spelling (input) or a string's bytes (arena). */
        struct { jsize_t text, length; } scalar;
        /* The first child, the children kept, an object's key order (in
         * the pool). */
        struct { jsize_t first, count, order; } box;
    } u;
} jnode_t;

/* An object's member while its keys are sorted: its node and its place
 * among the members. */
typedef struct jpair {
    jsize_t node, at;
} jpair_t;

/* Nodes live in chunks of JCHUNK, so a long document's are never copied
 * as they grow (the first chunk grows to its size, a short document's
 * staying short). */
#define JCHUNK_BITS 10
#define JCHUNK ((jsize_t)1 << JCHUNK_BITS)
#define NODE(p, i) (&(p)->chunks[(i) >> JCHUNK_BITS][(i) & (JCHUNK - 1)])

typedef struct jparse {
    db_t *db;
    const unsigned char *s;
    size_t n, pos;
    jnode_t **chunks;
    size_t chunk_count, chunk_cap, first_cap;
    jsize_t used;
    unsigned char *arena;           /* Strings and keys decoded: no longer than their text. */
    size_t arena_used;
    jsize_t *pool, *kept;
    size_t pool_used, pool_cap, kept_cap;
    jpair_t *sort, *merge;
    size_t sort_cap, merge_cap;
    db_status_t status;
    size_t error_at;
} jparse_t;

static int fail(jparse_t *p, db_status_t status)
{
    if (p->status == DB_OK) {
        p->status = status;
        p->error_at = p->pos;
    }
    return 0;
}

static int grow(jparse_t *p, void **array, size_t *cap, size_t need, size_t width)
{
    size_t n;
    void *fresh;
    if (need <= *cap) return 1;
    n = *cap ? *cap : 16;
    while (n < need) {
        if (n > (size_t)-1 / 2 / width) return fail(p, DB_RANGE);
        n *= 2;
    }
    fresh = db_alloc(p->db, n * width);
    if (!fresh) return fail(p, DB_NOMEM);
    if (*array) {
        memcpy(fresh, *array, *cap * width);
        db_free(p->db, *array);
    }
    *array = fresh;
    *cap = n;
    return 1;
}

static jsize_t new_node(jparse_t *p, unsigned char tag)
{
    jnode_t *v;
    if (p->used >= JLIMIT) {
        (void)fail(p, DB_RANGE);
        return JNONE;
    }
    if (p->used < JCHUNK) {
        /* The first chunk: as long as the nodes yet. */
        if (!p->chunk_count) {
            if (!grow(p, (void **)&p->chunks, &p->chunk_cap, 1, sizeof(jnode_t *))) return JNONE;
            p->chunks[0] = NULL;
            p->chunk_count = 1;
        }
        if (!grow(p, (void **)&p->chunks[0], &p->first_cap, (size_t)p->used + 1, sizeof(jnode_t))) return JNONE;
    } else if (!(p->used & (JCHUNK - 1))) {
        if (!grow(p, (void **)&p->chunks, &p->chunk_cap, p->chunk_count + 1, sizeof(jnode_t *))) return JNONE;
        p->chunks[p->chunk_count] = (jnode_t *)db_alloc(p->db, (size_t)JCHUNK * sizeof(jnode_t));
        if (!p->chunks[p->chunk_count]) {
            (void)fail(p, DB_NOMEM);
            return JNONE;
        }
        p->chunk_count++;
    }
    v = NODE(p, p->used);
    memset(v, 0, sizeof(*v));
    v->tag = tag;
    v->next = JNONE;
    if (tag == T_ARRAY || tag == T_OBJECT) v->u.box.first = JNONE;
    return p->used++;
}

static void space(jparse_t *p)
{
    while (p->pos < p->n && (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' || p->s[p->pos] == '\n' ||
                             p->s[p->pos] == '\r'))
        p->pos++;
}

static int hex4(jparse_t *p, unsigned long *out)
{
    unsigned long v;
    int i, c;
    if (p->n - p->pos < 4) return 0;
    v = 0;
    for (i = 0; i < 4; i++) {
        c = p->s[p->pos++];
        if (c >= '0' && c <= '9') c -= '0';
        else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
        else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
        else return 0;
        v = v * 16UL + (unsigned long)c;
    }
    *out = v;
    return 1;
}

static void put_code(jparse_t *p, unsigned long c)
{
    unsigned char *o;
    o = p->arena + p->arena_used;
    if (c < 0x80UL) {
        o[0] = (unsigned char)c;
        p->arena_used += 1;
    } else if (c < 0x800UL) {
        o[0] = (unsigned char)(0xC0UL | c >> 6);
        o[1] = (unsigned char)(0x80UL | (c & 63UL));
        p->arena_used += 2;
    } else if (c < 0x10000UL) {
        o[0] = (unsigned char)(0xE0UL | c >> 12);
        o[1] = (unsigned char)(0x80UL | (c >> 6 & 63UL));
        o[2] = (unsigned char)(0x80UL | (c & 63UL));
        p->arena_used += 3;
    } else {
        o[0] = (unsigned char)(0xF0UL | c >> 18);
        o[1] = (unsigned char)(0x80UL | (c >> 12 & 63UL));
        o[2] = (unsigned char)(0x80UL | (c >> 6 & 63UL));
        o[3] = (unsigned char)(0x80UL | (c & 63UL));
        p->arena_used += 4;
    }
}

/* A string at pos, its bytes decoded into the arena. */
static int string(jparse_t *p, size_t *at, size_t *length)
{
    unsigned long c, low;
    size_t k;
    int e;
    p->pos++;
    *at = p->arena_used;
    for (;;) {
        if (p->pos >= p->n) return fail(p, DB_FORMAT);
        c = p->s[p->pos];
        if (c == '"') break;
        if (c < 32) return fail(p, DB_FORMAT);
        if (c != '\\') {
            /* A run of plain bytes at once. */
            k = p->pos;
            while (k < p->n && p->s[k] >= 32 && p->s[k] != '"' && p->s[k] != '\\') k++;
            if (!utf8_ok(p->s + p->pos, k - p->pos)) return fail(p, DB_FORMAT);
            memcpy(p->arena + p->arena_used, p->s + p->pos, k - p->pos);
            p->arena_used += k - p->pos;
            p->pos = k;
            continue;
        }
        if (++p->pos >= p->n) return fail(p, DB_FORMAT);
        e = p->s[p->pos++];
        switch (e) {
        case '"': case '\\': case '/': c = (unsigned long)e; break;
        case 'b': c = 8; break;
        case 'f': c = 12; break;
        case 'n': c = 10; break;
        case 'r': c = 13; break;
        case 't': c = 9; break;
        case 'u':
            if (!hex4(p, &c)) return fail(p, DB_FORMAT);
            if (c >= 0xD800UL && c <= 0xDBFFUL) {
                if (p->n - p->pos < 2 || p->s[p->pos] != '\\' || p->s[p->pos + 1] != 'u') return fail(p, DB_FORMAT);
                p->pos += 2;
                if (!hex4(p, &low) || low < 0xDC00UL || low > 0xDFFFUL) return fail(p, DB_FORMAT);
                c = 0x10000UL + (c - 0xD800UL) * 1024UL + (low - 0xDC00UL);
            } else if (c >= 0xDC00UL && c <= 0xDFFFUL) return fail(p, DB_FORMAT);
            break;
        default: return fail(p, DB_FORMAT);
        }
        put_code(p, c);
    }
    p->pos++;
    *length = p->arena_used - *at;
    if (*length > 0xFFFFFFFFUL) return fail(p, DB_RANGE);
    return 1;
}

static int value(jparse_t *p, jsize_t *out, int depth);

/* Stable merge sort of an object's members by key. */
static void sort_keys(jparse_t *p, jpair_t *a, jpair_t *t, size_t n)
{
    size_t width, lo, mid, hi, i, j, k;
    for (width = 1; width < n; width *= 2) {
        for (lo = 0; lo < n; lo += 2 * width) {
            mid = lo + width < n ? lo + width : n;
            hi = lo + 2 * width < n ? lo + 2 * width : n;
            i = lo;
            j = mid;
            k = lo;
            while (i < mid && j < hi) {
                const jnode_t *x, *y;
                x = NODE(p, a[i].node);
                y = NODE(p, a[j].node);
                if (key_order(p->arena + y->key, y->key_length, p->arena + x->key, x->key_length) < 0) t[k++] = a[j++];
                else t[k++] = a[i++];
            }
            while (i < mid) t[k++] = a[i++];
            while (j < hi) t[k++] = a[j++];
        }
        memcpy(a, t, n * sizeof(jpair_t));
    }
}

/* A container's size, once its children are: an object's keys sorted, the
 * earlier of equal keys dropped, and the pool given each kept member's
 * place among the kept ones, in key order. */
static int close_box(jparse_t *p, jsize_t at)
{
    jnode_t *box;
    size_t i, n, kept, content, w, small, large;
    jsize_t c;
    int object;
    box = NODE(p, at);
    object = box->tag == T_OBJECT;
    n = 0;
    for (c = box->u.box.first; c != JNONE; c = NODE(p, c)->next) n++;
    kept = n;
    if (object && n) {
        if (!grow(p, (void **)&p->sort, &p->sort_cap, n, sizeof(jpair_t)) ||
            !grow(p, (void **)&p->merge, &p->merge_cap, n, sizeof(jpair_t)) ||
            !grow(p, (void **)&p->kept, &p->kept_cap, n, sizeof(jsize_t)))
            return 0;
        i = 0;
        for (c = box->u.box.first; c != JNONE; c = NODE(p, c)->next) {
            p->sort[i].node = c;
            p->sort[i].at = (jsize_t)i;
            i++;
        }
        sort_keys(p, p->sort, p->merge, n);
        for (i = 0; i + 1 < n; i++) {
            const jnode_t *x, *y;
            x = NODE(p, p->sort[i].node);
            y = NODE(p, p->sort[i + 1].node);
            if (!key_order(p->arena + x->key, x->key_length, p->arena + y->key, y->key_length)) {
                NODE(p, p->sort[i].node)->dropped = 1;
                kept--;
            }
        }
        /* Each member's place among the kept ones, in document order. */
        i = 0;
        n = 0;
        for (c = box->u.box.first; c != JNONE; c = NODE(p, c)->next)
            p->kept[n++] = NODE(p, c)->dropped ? JNONE : (jsize_t)i++;
        if (p->pool_used > JLIMIT - kept) return fail(p, DB_RANGE);
        if (!grow(p, (void **)&p->pool, &p->pool_cap, p->pool_used + kept, sizeof(jsize_t))) return 0;
        box = NODE(p, at);
        box->u.box.order = (jsize_t)p->pool_used;
        for (i = 0; i < n; i++)
            if (!NODE(p, p->sort[i].node)->dropped) p->pool[p->pool_used++] = p->kept[p->sort[i].at];
    }
    content = 0;
    for (c = box->u.box.first; c != JNONE; c = NODE(p, c)->next) {
        const jnode_t *v;
        v = NODE(p, c);
        if (v->dropped) continue;
        if (object) content += varint_size((unsigned long)v->key_length) + v->key_length;
        content += v->size;
        if (content > 0xFFFFFFFFUL) return fail(p, DB_RANGE);
    }
    box->u.box.count = (jsize_t)kept;
    w = object ? 2 : 1;
    small = 4 + 2 * w * kept + content;
    if (kept <= SMALL_LIMIT && small <= SMALL_LIMIT) {
        box->size = (jsize_t)(1 + small);
        return 1;
    }
    large = 8 + 4 * w * kept + content;
    if (large > JLIMIT - 1 || large < content) return fail(p, DB_RANGE);
    box->tag = (unsigned char)(object ? T_OBJECT_LARGE : T_ARRAY_LARGE);
    box->size = (jsize_t)(1 + large);
    return 1;
}

/* A child after last (JNONE for the first). */
static void add_child(jparse_t *p, jsize_t box, jsize_t *last, jsize_t child)
{
    if (*last == JNONE) NODE(p, box)->u.box.first = child;
    else NODE(p, *last)->next = child;
    *last = child;
}

static int container(jparse_t *p, jsize_t *out, int depth)
{
    size_t key, key_length;
    jsize_t at, child, last;
    int object;
    object = p->s[p->pos] == '{';
    if (depth >= DB_JSONB_MAX_DEPTH) return fail(p, DB_FORMAT);
    at = new_node(p, (unsigned char)(object ? T_OBJECT : T_ARRAY));
    if (at == JNONE) return 0;
    last = JNONE;
    p->pos++;
    space(p);
    if (p->pos < p->n && p->s[p->pos] == (object ? '}' : ']')) p->pos++;
    else {
        for (;;) {
            key = key_length = 0;
            if (object) {
                if (p->pos >= p->n || p->s[p->pos] != '"') return fail(p, DB_FORMAT);
                if (!string(p, &key, &key_length)) return 0;
                space(p);
                if (p->pos >= p->n || p->s[p->pos] != ':') return fail(p, DB_FORMAT);
                p->pos++;
                space(p);
            }
            if (!value(p, &child, depth + 1)) return 0;
            NODE(p, child)->key = (jsize_t)key;
            NODE(p, child)->key_length = (jsize_t)key_length;
            add_child(p, at, &last, child);
            space(p);
            if (p->pos < p->n && p->s[p->pos] == ',') {
                p->pos++;
                space(p);
                continue;
            }
            if (p->pos < p->n && p->s[p->pos] == (object ? '}' : ']')) {
                p->pos++;
                break;
            }
            return fail(p, DB_FORMAT);
        }
    }
    *out = at;
    return close_box(p, at);
}

static int word(jparse_t *p, const char *w, unsigned char tag, jsize_t *out)
{
    size_t n;
    n = strlen(w);
    if (p->n - p->pos < n || memcmp(p->s + p->pos, w, n)) return fail(p, DB_FORMAT);
    p->pos += n;
    *out = new_node(p, tag);
    if (*out == JNONE) return 0;
    NODE(p, *out)->size = 1;
    return 1;
}

static int value(jparse_t *p, jsize_t *out, int depth)
{
    size_t at, length;
    jnode_t *v;
    int c;
    if (p->pos >= p->n) return fail(p, DB_FORMAT);
    c = p->s[p->pos];
    if (c == '{' || c == '[') return container(p, out, depth);
    if (c == 't') return word(p, "true", T_TRUE, out);
    if (c == 'f') return word(p, "false", T_FALSE, out);
    if (c == 'n') return word(p, "null", T_NULL, out);
    if (c == '"') {
        if (!string(p, &at, &length)) return 0;
        *out = new_node(p, T_STRING);
    } else {
        at = p->pos;
        length = number_span((const char *)p->s + p->pos, p->n - p->pos);
        if (!length) return fail(p, DB_FORMAT);
        if (length > 0xFFFFFFFFUL) return fail(p, DB_RANGE);
        p->pos += length;
        *out = new_node(p, T_NUMBER);
    }
    if (*out == JNONE) return 0;
    if (1 + varint_size((unsigned long)length) + length > JLIMIT) return fail(p, DB_RANGE);
    v = NODE(p, *out);
    v->u.scalar.text = (jsize_t)at;
    v->u.scalar.length = (jsize_t)length;
    v->size = (jsize_t)(1 + varint_size((unsigned long)length) + length);
    return 1;
}

static unsigned char *write_value(const jparse_t *p, const jnode_t *v, unsigned char *o)
{
    unsigned char *start, *offsets, *order;
    size_t w, i, at;
    jsize_t c;
    int object;
    *o = v->tag;
    if (v->tag <= T_TRUE) return o + 1;
    if (v->tag == T_NUMBER || v->tag == T_STRING) {
        o = put_varint(o + 1, (unsigned long)v->u.scalar.length);
        memcpy(o, (v->tag == T_NUMBER ? p->s : p->arena) + v->u.scalar.text, v->u.scalar.length);
        return o + v->u.scalar.length;
    }
    start = o;
    object = v->tag == T_OBJECT || v->tag == T_OBJECT_LARGE;
    w = v->tag >= T_ARRAY_LARGE ? 4 : 2;
    o = put_w(o + 1, (unsigned long)(v->size - 1), w);
    o = put_w(o, (unsigned long)v->u.box.count, w);
    offsets = o;
    order = offsets + w * v->u.box.count;
    o = object ? order + w * v->u.box.count : order;
    if (object)
        for (i = 0; i < v->u.box.count; i++)
            put_w(order + w * i, (unsigned long)p->pool[v->u.box.order + i], w);
    i = 0;
    for (c = v->u.box.first; c != JNONE; c = NODE(p, c)->next) {
        const jnode_t *m;
        m = NODE(p, c);
        if (m->dropped) continue;
        at = (size_t)(o - start);
        put_w(offsets + w * i++, (unsigned long)at, w);
        if (object) {
            o = put_varint(o, (unsigned long)m->key_length);
            memcpy(o, p->arena + m->key, m->key_length);
            o += m->key_length;
        }
        o = write_value(p, m, o);
    }
    return o;
}

db_status_t db_jsonb_encode(db_t *db, const char *text, size_t n, unsigned char **out, size_t *size,
                            size_t *error_at)
{
    jparse_t p;
    jsize_t root;
    unsigned char *doc;
    size_t i;
    *out = NULL;
    *size = 0;
    if (error_at) *error_at = 0;
    if (n > JLIMIT) return db_fail(db, DB_RANGE, 0, "a document is limited to 4 GB");
    memset(&p, 0, sizeof(p));
    p.db = db;
    p.s = (const unsigned char *)text;
    p.n = n;
    p.status = DB_OK;
    p.arena = (unsigned char *)db_alloc(db, n ? n : 1);
    if (!p.arena) return db_alloc_error(db);
    space(&p);
    if (value(&p, &root, 0)) {
        space(&p);
        if (p.pos != p.n) (void)fail(&p, DB_FORMAT);
    }
    doc = NULL;
    if (p.status == DB_OK) {
        doc = (unsigned char *)db_alloc(db, 1 + (size_t)NODE(&p, root)->size);
        if (!doc) p.status = DB_NOMEM;
        else {
            doc[0] = DB_JSONB_VERSION;
            (void)write_value(&p, NODE(&p, root), doc + 1);
            *out = doc;
            *size = 1 + (size_t)NODE(&p, root)->size;
        }
    }
    db_free(db, p.arena);
    for (i = 0; i < p.chunk_count; i++) db_free(db, p.chunks[i]);
    db_free(db, p.chunks);
    db_free(db, p.pool);
    db_free(db, p.kept);
    db_free(db, p.sort);
    db_free(db, p.merge);
    if (p.status == DB_OK) return DB_OK;
    if (error_at) *error_at = p.error_at;
    if (p.status == DB_NOMEM) return db_alloc_error(db);
    if (p.status == DB_RANGE) return db_fail(db, DB_RANGE, 0, "a document is limited to 4 GB");
    return db_fail_state(db, "22032", DB_FORMAT, 0, "invalid JSON text");
}

/* ---- checking ------------------------------------------------------------- */

static const unsigned char *check_value(const unsigned char *p, const unsigned char *end, int depth);

/* A member's key at q, before end: its bytes, and the value after it. */
static const unsigned char *check_key(const unsigned char *q, const unsigned char *end, const unsigned char **key,
                                      unsigned long *length)
{
    size_t k;
    k = get_varint(q, end, length);
    if (!k || *length > (unsigned long)(end - q - (long)k)) return NULL;
    *key = q + k;
    if (!utf8_ok(*key, (size_t)*length)) return NULL;
    return *key + *length;
}

static const unsigned char *check_box(const unsigned char *p, const unsigned char *end, int depth)
{
    const unsigned char *q, *box_end, *key, *prior;
    unsigned long size, count, at, i, idx, length, prior_length, header, content;
    size_t w, tables;
    int object, large;
    if (depth >= DB_JSONB_MAX_DEPTH) return NULL;
    large = *p >= T_ARRAY_LARGE;
    object = *p == T_OBJECT || *p == T_OBJECT_LARGE;
    w = large ? 4 : 2;
    if ((size_t)(end - p) < 1 + 2 * w) return NULL;
    size = get_w(p + 1, w);
    count = get_w(p + 1 + w, w);
    if (size > (unsigned long)(end - p - 1) || size < 2 * w) return NULL;
    box_end = p + 1 + size;
    tables = (object ? 2 : 1) * w;
    if (count > (size - 2 * w) / tables) return NULL;
    header = 1 + 2 * w + tables * count;
    at = header;
    for (i = 0; i < count; i++) {
        if (get_w(p + 1 + 2 * w + w * i, w) != at) return NULL;
        q = p + at;
        if (object && !(q = check_key(q, box_end, &key, &length))) return NULL;
        q = check_value(q, box_end, depth + 1);
        if (!q) return NULL;
        at = (unsigned long)(q - p);
    }
    if (p + at != box_end) return NULL;
    /* One form: small whenever it fits. */
    content = size - 2 * w - tables * count;
    if (large && count <= SMALL_LIMIT && 4 + (object ? 4 : 2) * count + content <= SMALL_LIMIT) return NULL;
    if (object) {
        prior = NULL;
        prior_length = 0;
        for (i = 0; i < count; i++) {
            idx = get_w(p + 1 + 2 * w + w * count + w * i, w);
            key = NULL;
            length = 0;
            if (idx >= count || !check_key(p + get_w(p + 1 + 2 * w + w * idx, w), box_end, &key, &length))
                return NULL;
            if (prior && key_order(prior, (size_t)prior_length, key, (size_t)length) >= 0) return NULL;
            prior = key;
            prior_length = length;
        }
    }
    return box_end;
}

static const unsigned char *check_value(const unsigned char *p, const unsigned char *end, int depth)
{
    unsigned long length;
    size_t k;
    if (p >= end) return NULL;
    switch (*p) {
    case T_NULL: case T_FALSE: case T_TRUE:
        return p + 1;
    case T_NUMBER: case T_STRING:
        k = get_varint(p + 1, end, &length);
        if (!k || length > (unsigned long)(end - p - 1 - (long)k)) return NULL;
        if (*p == T_NUMBER ? !length || number_span((const char *)p + 1 + k, (size_t)length) != (size_t)length :
            !utf8_ok(p + 1 + k, (size_t)length))
            return NULL;
        return p + 1 + k + length;
    case T_ARRAY: case T_OBJECT: case T_ARRAY_LARGE: case T_OBJECT_LARGE:
        return check_box(p, end, depth);
    default:
        return NULL;
    }
}

int db_jsonb_check(const unsigned char *doc, size_t size)
{
    if (!doc || size < 2 || doc[0] != DB_JSONB_VERSION) return 0;
    return check_value(doc + 1, doc + size, 0) == doc + size;
}

/* ---- reading -------------------------------------------------------------- */

static size_t value_size(const unsigned char *p)
{
    unsigned long length;
    size_t k;
    switch (*p) {
    case T_NULL: case T_FALSE: case T_TRUE: return 1;
    case T_NUMBER: case T_STRING:
        k = get_varint(p + 1, p + 6, &length);
        return 1 + k + (size_t)length;
    case T_ARRAY: case T_OBJECT: return 1 + (size_t)get_w(p + 1, 2);
    default: return 1 + (size_t)get_w(p + 1, 4);
    }
}

void db_jsonb_root(const unsigned char *doc, size_t size, db_jsonb_t *out)
{
    out->at = doc + 1;
    out->size = size - 1;
}

db_jsonb_kind_t db_jsonb_kind(const db_jsonb_t *v)
{
    switch (*v->at) {
    case T_NULL: return DB_JSONB_NULL;
    case T_FALSE: return DB_JSONB_FALSE;
    case T_TRUE: return DB_JSONB_TRUE;
    case T_NUMBER: return DB_JSONB_NUMBER;
    case T_STRING: return DB_JSONB_STRING;
    case T_ARRAY: case T_ARRAY_LARGE: return DB_JSONB_ARRAY;
    default: return DB_JSONB_OBJECT;
    }
}

static size_t width_of(const db_jsonb_t *v)
{
    return *v->at >= T_ARRAY_LARGE ? 4 : 2;
}

size_t db_jsonb_count(const db_jsonb_t *v)
{
    if (*v->at < T_ARRAY) return 0;
    return (size_t)get_w(v->at + 1 + width_of(v), width_of(v));
}

/* Container v's item i (in document order): where it begins. */
static const unsigned char *item(const db_jsonb_t *v, size_t i)
{
    size_t w;
    w = width_of(v);
    return v->at + get_w(v->at + 1 + 2 * w + w * i, w);
}

int db_jsonb_element(const db_jsonb_t *array, size_t i, db_jsonb_t *out)
{
    if (db_jsonb_kind(array) != DB_JSONB_ARRAY || i >= db_jsonb_count(array)) return 0;
    out->at = item(array, i);
    out->size = value_size(out->at);
    return 1;
}

/* The member at q: its key and value. */
static void member(const unsigned char *q, db_text_t *key, db_jsonb_t *value)
{
    unsigned long length;
    size_t k;
    k = get_varint(q, q + 5, &length);
    key->data = (const char *)q + k;
    key->size = (size_t)length;
    value->at = q + k + length;
    value->size = value_size(value->at);
}

int db_jsonb_member_at(const db_jsonb_t *object, size_t i, db_text_t *key, db_jsonb_t *value)
{
    if (db_jsonb_kind(object) != DB_JSONB_OBJECT || i >= db_jsonb_count(object)) return 0;
    member(item(object, i), key, value);
    return 1;
}

/* Object v's member i in key order. */
static void sorted_member(const db_jsonb_t *v, size_t i, db_text_t *key, db_jsonb_t *value)
{
    size_t w, count;
    w = width_of(v);
    count = db_jsonb_count(v);
    member(item(v, (size_t)get_w(v->at + 1 + 2 * w + w * count + w * i, w)), key, value);
}

int db_jsonb_member_sorted(const db_jsonb_t *object, size_t i, db_text_t *key, db_jsonb_t *value)
{
    if (db_jsonb_kind(object) != DB_JSONB_OBJECT || i >= db_jsonb_count(object)) return 0;
    sorted_member(object, i, key, value);
    return 1;
}

int db_jsonb_member(const db_jsonb_t *object, const char *key, size_t n, db_jsonb_t *out)
{
    size_t lo, hi, mid;
    db_text_t k;
    db_jsonb_t v;
    int c;
    if (db_jsonb_kind(object) != DB_JSONB_OBJECT) return 0;
    lo = 0;
    hi = db_jsonb_count(object);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        sorted_member(object, mid, &k, &v);
        c = key_order((const unsigned char *)k.data, k.size, (const unsigned char *)key, n);
        if (!c) {
            *out = v;
            return 1;
        }
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

int db_jsonb_scalar(const db_jsonb_t *v, db_text_t *out)
{
    unsigned long length;
    size_t k;
    if (*v->at != T_NUMBER && *v->at != T_STRING) return 0;
    k = get_varint(v->at + 1, v->at + 6, &length);
    out->data = (const char *)v->at + 1 + k;
    out->size = (size_t)length;
    return 1;
}

/* ---- numbers ------------------------------------------------------------ */

/* A number's value from its spelling: sign 0.d1d2... x 10^exponent, its
 * significant digits (no leading or trailing zeros; none for zero) read
 * in place, and PostgreSQL's numeric scale for it (the digits after the
 * spelling's point less its exponent, not below 0). */
typedef struct jnum {
    const char *s;                  /* The mantissa's first digit. */
    size_t point;                   /* Where its point is, or NONE. */
    size_t first, count;            /* The significant digits, among the mantissa's. */
    long exponent, scale;
    int negative;                   /* And not zero. */
} jnum_t;

/* Mantissa digit k (the point skipped). */
static int mantissa_digit(const jnum_t *n, size_t k)
{
    return n->s[n->point != NONE && k >= n->point ? k + 1 : k] - '0';
}

static int number_digit(const jnum_t *n, size_t i)
{
    return mantissa_digit(n, n->first + i);
}

/* Exponents are held to a hundred million either way. */
#define EXPONENT_LIMIT 100000000L

static void parse_number(const char *t, size_t len, jnum_t *n)
{
    size_t i, whole, fraction, total, lead, trail;
    long e;
    int negative_exponent;
    i = 0;
    n->negative = len && t[0] == '-';
    if (n->negative) i++;
    n->s = t + i;
    whole = 0;
    while (i < len && digit(t[i])) {
        i++;
        whole++;
    }
    n->point = NONE;
    fraction = 0;
    if (i < len && t[i] == '.') {
        n->point = whole;
        i++;
        while (i < len && digit(t[i])) {
            i++;
            fraction++;
        }
    }
    e = 0;
    if (i < len && (t[i] == 'e' || t[i] == 'E')) {
        i++;
        negative_exponent = i < len && t[i] == '-';
        if (i < len && (t[i] == '-' || t[i] == '+')) i++;
        for (; i < len; i++)
            if (e < EXPONENT_LIMIT) e = e * 10 + (t[i] - '0');
        if (e > EXPONENT_LIMIT) e = EXPONENT_LIMIT;
        if (negative_exponent) e = -e;
    }
    total = whole + fraction;
    lead = 0;
    while (lead < total && !mantissa_digit(n, lead)) lead++;
    n->scale = (long)fraction - e;
    if (n->scale < 0) n->scale = 0;
    if (lead == total) {
        n->first = n->count = 0;
        n->exponent = 0;
        n->negative = 0;
        return;
    }
    trail = total;
    while (!mantissa_digit(n, trail - 1)) trail--;
    n->first = lead;
    n->count = trail - lead;
    n->exponent = (long)whole - (long)lead + e;
}

static int sign_of(const jnum_t *n)
{
    return !n->count ? 0 : n->negative ? -1 : 1;
}

static int number_order(const jnum_t *a, const jnum_t *b)
{
    size_t i;
    int sa, sb, c, da, db;
    sa = sign_of(a);
    sb = sign_of(b);
    if (sa != sb) return sa < sb ? -1 : 1;
    if (!sa) return 0;
    c = 0;
    if (a->exponent != b->exponent) c = a->exponent < b->exponent ? -1 : 1;
    else {
        for (i = 0; i < a->count && i < b->count && !c; i++) {
            da = number_digit(a, i);
            db = number_digit(b, i);
            if (da != db) c = da < db ? -1 : 1;
        }
        if (!c && a->count != b->count) c = a->count < b->count ? -1 : 1;
    }
    return sa < 0 ? -c : c;
}

/* ---- text ----------------------------------------------------------------- */

typedef struct emit {
    char *out;
    size_t room, length;
    int form;
} emit_t;

static void put(emit_t *e, const char *s, size_t n)
{
    if (e->length < e->room) memcpy(e->out + e->length, s, n < e->room - e->length ? n : e->room - e->length);
    e->length += n;
}

/* A number as PostgreSQL's numeric prints it: no exponent, as many
 * digits after the point as its scale, no negative zero. A number whose
 * expansion would pass a thousand digits keeps its spelling. */
static void plain_number(emit_t *e, const db_text_t *spelling)
{
    jnum_t n;
    long i;
    char d;
    parse_number(spelling->data, spelling->size, &n);
    if (n.exponent > 1000 || n.exponent < -1000 || n.scale > 1000) {
        put(e, spelling->data, spelling->size);
        return;
    }
    if (n.negative) put(e, "-", 1);
    if (!n.count || n.exponent <= 0) put(e, "0", 1);
    for (i = 0; n.count && i < n.exponent; i++) {
        d = (char)('0' + ((size_t)i < n.count ? number_digit(&n, (size_t)i) : 0));
        put(e, &d, 1);
    }
    if (n.scale > 0) put(e, ".", 1);
    for (i = 0; i < n.scale; i++) {
        long at;
        at = n.exponent + i;
        d = (char)('0' + (n.count && at >= 0 && (size_t)at < n.count ? number_digit(&n, (size_t)at) : 0));
        put(e, &d, 1);
    }
}

static void quoted(emit_t *e, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    char esc[6];
    size_t i, run;
    put(e, "\"", 1);
    run = 0;
    for (i = 0; i < n; i++) {
        unsigned char c;
        c = (unsigned char)s[i];
        if (c >= 32 && c != '"' && c != '\\') continue;
        put(e, s + run, i - run);
        run = i + 1;
        esc[0] = '\\';
        switch (c) {
        case '"': put(e, "\\\"", 2); break;
        case '\\': put(e, "\\\\", 2); break;
        case 8: put(e, "\\b", 2); break;
        case 12: put(e, "\\f", 2); break;
        case 10: put(e, "\\n", 2); break;
        case 13: put(e, "\\r", 2); break;
        case 9: put(e, "\\t", 2); break;
        default:
            esc[1] = 'u';
            esc[2] = esc[3] = '0';
            esc[4] = hex[c >> 4];
            esc[5] = hex[c & 15];
            put(e, esc, 6);
        }
    }
    put(e, s + run, n - run);
    put(e, "\"", 1);
}

static void text_of(emit_t *e, const db_jsonb_t *v)
{
    db_text_t s;
    db_jsonb_t item_value;
    size_t i, count;
    int sql;
    sql = e->form == DB_JSONB_TEXT_SQL;
    switch (db_jsonb_kind(v)) {
    case DB_JSONB_NULL: put(e, "null", 4); return;
    case DB_JSONB_FALSE: put(e, "false", 5); return;
    case DB_JSONB_TRUE: put(e, "true", 4); return;
    case DB_JSONB_NUMBER:
        (void)db_jsonb_scalar(v, &s);
        if (sql) plain_number(e, &s);
        else put(e, s.data, s.size);
        return;
    case DB_JSONB_STRING:
        (void)db_jsonb_scalar(v, &s);
        quoted(e, s.data, s.size);
        return;
    case DB_JSONB_ARRAY:
        count = db_jsonb_count(v);
        put(e, "[", 1);
        for (i = 0; i < count; i++) {
            if (i) put(e, sql ? ", " : ",", sql ? 2 : 1);
            (void)db_jsonb_element(v, i, &item_value);
            text_of(e, &item_value);
        }
        put(e, "]", 1);
        return;
    default:
        count = db_jsonb_count(v);
        put(e, "{", 1);
        for (i = 0; i < count; i++) {
            if (i) put(e, sql ? ", " : ",", sql ? 2 : 1);
            if (sql) sorted_member(v, i, &s, &item_value);
            else (void)db_jsonb_member_at(v, i, &s, &item_value);
            quoted(e, s.data, s.size);
            put(e, sql ? ": " : ":", sql ? 2 : 1);
            text_of(e, &item_value);
        }
        put(e, "}", 1);
    }
}

size_t db_jsonb_text(const db_jsonb_t *v, int form, char *out, size_t room)
{
    emit_t e;
    e.out = out;
    e.room = out ? room : 0;
    e.length = 0;
    e.form = form;
    text_of(&e, v);
    return e.length;
}

/* ---- order and hashing ----------------------------------------------------- */

/* PostgreSQL's jsonb order: null, strings, numbers, Booleans, arrays,
 * objects. */
static int rank(const db_jsonb_t *v)
{
    switch (db_jsonb_kind(v)) {
    case DB_JSONB_NULL: return 0;
    case DB_JSONB_STRING: return 1;
    case DB_JSONB_NUMBER: return 2;
    case DB_JSONB_FALSE: case DB_JSONB_TRUE: return 3;
    case DB_JSONB_ARRAY: return 4;
    default: return 5;
    }
}

static int bytes_order(const db_text_t *a, const db_text_t *b)
{
    int c;
    c = memcmp(a->data, b->data, a->size < b->size ? a->size : b->size);
    if (c) return c < 0 ? -1 : 1;
    return a->size < b->size ? -1 : a->size > b->size;
}

static int compare_values(const db_jsonb_t *a, const db_jsonb_t *b)
{
    db_text_t x, y;
    db_jsonb_t u, v;
    jnum_t m, n;
    size_t i, count;
    int ra, rb, c;
    ra = rank(a);
    rb = rank(b);
    if (ra != rb) return ra < rb ? -1 : 1;
    switch (db_jsonb_kind(a)) {
    case DB_JSONB_NULL: return 0;
    case DB_JSONB_FALSE: case DB_JSONB_TRUE:
        return *a->at == *b->at ? 0 : *a->at == T_FALSE ? -1 : 1;
    case DB_JSONB_STRING:
        (void)db_jsonb_scalar(a, &x);
        (void)db_jsonb_scalar(b, &y);
        return bytes_order(&x, &y);
    case DB_JSONB_NUMBER:
        (void)db_jsonb_scalar(a, &x);
        (void)db_jsonb_scalar(b, &y);
        parse_number(x.data, x.size, &m);
        parse_number(y.data, y.size, &n);
        return number_order(&m, &n);
    default:
        break;
    }
    count = db_jsonb_count(a);
    if (count != db_jsonb_count(b)) return count < db_jsonb_count(b) ? -1 : 1;
    for (i = 0; i < count; i++) {
        if (db_jsonb_kind(a) == DB_JSONB_ARRAY) {
            (void)db_jsonb_element(a, i, &u);
            (void)db_jsonb_element(b, i, &v);
        } else {
            sorted_member(a, i, &x, &u);
            sorted_member(b, i, &y, &v);
            c = bytes_order(&x, &y);
            if (c) return c;
        }
        c = compare_values(&u, &v);
        if (c) return c;
    }
    return 0;
}

static int empty_array(const db_jsonb_t *v)
{
    return db_jsonb_kind(v) == DB_JSONB_ARRAY && !db_jsonb_count(v);
}

static int scalar(const db_jsonb_t *v)
{
    return db_jsonb_kind(v) != DB_JSONB_ARRAY && db_jsonb_kind(v) != DB_JSONB_OBJECT;
}

int db_jsonb_compare(const db_jsonb_t *a, const db_jsonb_t *b)
{
    /* PostgreSQL keeps a document's scalar as an array of one, and so an
     * empty array sorts below every scalar there: at the top alone. */
    if (empty_array(a) && scalar(b)) return -1;
    if (empty_array(b) && scalar(a)) return 1;
    return compare_values(a, b);
}

static unsigned long mix(unsigned long h, const void *p, size_t n)
{
    const unsigned char *b;
    size_t i;
    b = (const unsigned char *)p;
    for (i = 0; i < n; i++) h = ((h ^ b[i]) * 16777619UL) & 0xFFFFFFFFUL;
    return h;
}

static unsigned long mix_number(unsigned long h, unsigned long v)
{
    unsigned char b[4];
    b[0] = (unsigned char)(v & 255UL);
    b[1] = (unsigned char)(v >> 8 & 255UL);
    b[2] = (unsigned char)(v >> 16 & 255UL);
    b[3] = (unsigned char)(v >> 24 & 255UL);
    return mix(h, b, 4);
}

static unsigned long hash_value(unsigned long h, const db_jsonb_t *v)
{
    db_text_t s;
    db_jsonb_t u;
    jnum_t n;
    size_t i, count;
    unsigned char tag;
    tag = (unsigned char)db_jsonb_kind(v);
    h = mix(h, &tag, 1);
    switch (db_jsonb_kind(v)) {
    case DB_JSONB_NULL: case DB_JSONB_FALSE: case DB_JSONB_TRUE:
        return h;
    case DB_JSONB_STRING:
        (void)db_jsonb_scalar(v, &s);
        return mix(mix_number(h, (unsigned long)s.size), s.data, s.size);
    case DB_JSONB_NUMBER:
        /* Its value, not its spelling: 1.0 and 1e0 alike. */
        (void)db_jsonb_scalar(v, &s);
        parse_number(s.data, s.size, &n);
        h = mix_number(h, (unsigned long)(sign_of(&n) + 1));
        h = mix_number(h, (unsigned long)n.exponent);
        for (i = 0; i < n.count; i++) {
            unsigned char d;
            d = (unsigned char)number_digit(&n, i);
            h = mix(h, &d, 1);
        }
        return h;
    default:
        break;
    }
    count = db_jsonb_count(v);
    h = mix_number(h, (unsigned long)count);
    for (i = 0; i < count; i++) {
        if (db_jsonb_kind(v) == DB_JSONB_ARRAY) (void)db_jsonb_element(v, i, &u);
        else {
            sorted_member(v, i, &s, &u);
            h = mix(mix_number(h, (unsigned long)s.size), s.data, s.size);
        }
        h = hash_value(h, &u);
    }
    return h;
}

unsigned long db_jsonb_hash(const db_jsonb_t *v)
{
    return hash_value(2166136261UL, v);
}

/* ---- containment ------------------------------------------------------------- */

static int composite(const db_jsonb_t *v)
{
    return db_jsonb_kind(v) == DB_JSONB_ARRAY || db_jsonb_kind(v) == DB_JSONB_OBJECT;
}

/* PostgreSQL's @>: an object's members (each value contained in the one
 * of its key, scalars equal, containers of the same kind), an array's
 * elements (each in some element), scalars equal; at the top an array
 * contains a scalar it holds. */
static int contains(const db_jsonb_t *a, const db_jsonb_t *b, int top)
{
    db_jsonb_t x, y;
    db_text_t key;
    size_t i, j, n, m;
    if (!composite(b)) {
        if (!composite(a)) return db_jsonb_compare(a, b) == 0 && rank(a) == rank(b);
        if (!top || db_jsonb_kind(a) != DB_JSONB_ARRAY) return 0;
        n = db_jsonb_count(a);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_element(a, i, &x);
            if (!composite(&x) && db_jsonb_compare(&x, b) == 0) return 1;
        }
        return 0;
    }
    if (db_jsonb_kind(a) != db_jsonb_kind(b)) return 0;
    n = db_jsonb_count(a);
    m = db_jsonb_count(b);
    if (db_jsonb_kind(b) == DB_JSONB_OBJECT) {
        if (m > n) return 0;
        for (j = 0; j < m; j++) {
            sorted_member(b, j, &key, &y);
            if (!db_jsonb_member(a, key.data, key.size, &x)) return 0;
            if (composite(&y) ? db_jsonb_kind(&x) != db_jsonb_kind(&y) || !contains(&x, &y, 0) :
                composite(&x) || db_jsonb_compare(&x, &y) != 0)
                return 0;
        }
        return 1;
    }
    for (j = 0; j < m; j++) {
        int found;
        (void)db_jsonb_element(b, j, &y);
        found = 0;
        for (i = 0; i < n && !found; i++) {
            (void)db_jsonb_element(a, i, &x);
            if (composite(&y)) found = db_jsonb_kind(&x) == db_jsonb_kind(&y) && contains(&x, &y, 0);
            else found = !composite(&x) && db_jsonb_compare(&x, &y) == 0;
        }
        if (!found) return 0;
    }
    return 1;
}

int db_jsonb_contains(const db_jsonb_t *a, const db_jsonb_t *b)
{
    return contains(a, b, 1);
}

/* ---- values ---------------------------------------------------------------- */

db_status_t db_jsonb_value(db_t *db, const char *text, size_t n, size_t offset, db_value_t *out)
{
    unsigned char *doc;
    size_t size;
    db_status_t status;
    db_value_clear(out);
    status = db_jsonb_encode(db, text, n, &doc, &size, NULL);
    if (status == DB_FORMAT) return db_fail_state(db, "22P02", DB_TYPE, offset, "invalid input syntax for type json");
    if (status != DB_OK) return status;
    out->type = DB_JSONB;
    out->u.basic.text.data = (const char *)doc;
    out->u.basic.text.size = size;
    return DB_OK;
}

void db_jsonb_of(const db_value_t *v, db_jsonb_t *out)
{
    db_jsonb_root((const unsigned char *)v->u.basic.text.data, v->u.basic.text.size, out);
}

size_t db_jsonb_value_text(const db_value_t *v, int form, char *out, size_t room)
{
    db_jsonb_t root;
    db_jsonb_of(v, &root);
    return db_jsonb_text(&root, form, out, room);
}

size_t db_jsonb_view_text(const db_text_t *view, char *out, size_t room)
{
    db_jsonb_t root;
    if (!view || !db_jsonb_check((const unsigned char *)view->data, view->size)) return 0;
    db_jsonb_root((const unsigned char *)view->data, view->size, &root);
    return db_jsonb_text(&root, DB_JSONB_TEXT_SQL, out, room);
}
