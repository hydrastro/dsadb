#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <dsa/algorithms/hash.h>

/* Collections (SQL:2023 4.10): arrays and multisets of one element type.
 * A collection value owns its encoding in u.basic.text, like a string, so
 * rows, spill files, snapshots and the live log keep it as bytes:
 *
 *   u32 count, then for each element a byte, 0 for NULL, 1 for a value,
 *   2 for a fixed-width CHAR value, and the value:
 *     INTEGER, BOOLEAN              8 bytes, two's complement
 *     BIGINT, DECIMAL, intervals    negative, scale, 19 digit pairs
 *     DOUBLE                        8 bytes, IEEE 754 binary64
 *     DATE, TIME, TIMESTAMP         day, second, microsecond (u32 each)
 *     ... WITH TIME ZONE            the same, then the zone + 32768 (u16)
 *     TEXT, BINARY                  u32 length, then the bytes
 *
 * all little-endian. A multiset keeps its elements sorted, so equal
 * multisets list equal elements in the same order. Elements decode
 * without allocating (text borrows the encoding), so comparing and hashing
 * need no database. */

#define PAIRS (DB_PRECISION / 2)

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v & 255UL);
    p[1] = (unsigned char)((v >> 8) & 255UL);
    p[2] = (unsigned char)((v >> 16) & 255UL);
    p[3] = (unsigned char)((v >> 24) & 255UL);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

static int little_endian(void)
{
    unsigned int one;
    one = 1;
    return *(unsigned char *)&one == 1;
}

static void put_double(unsigned char *p, double v)
{
    unsigned char raw[8];
    int i;
    if (v == 0.0) v = 0.0;          /* -0 is 0. */
    memcpy(raw, &v, 8);
    for (i = 0; i < 8; i++) p[i] = raw[little_endian() ? i : 7 - i];
}

static double get_double(const unsigned char *p)
{
    unsigned char raw[8];
    double v;
    int i;
    for (i = 0; i < 8; i++) raw[little_endian() ? i : 7 - i] = p[i];
    memcpy(&v, raw, 8);
    return v;
}

/* A long as eight bytes, sign-extended where long is narrower. */
static void put_long(unsigned char *p, long v)
{
    unsigned long u;
    int i;
    u = (unsigned long)v;
    for (i = 0; i < 8; i++) {
        if (i < (int)sizeof(long)) {
            p[i] = (unsigned char)(u & 255UL);
            u >>= 4;
            u >>= 4;
        } else p[i] = (unsigned char)(v < 0 ? 255 : 0);
    }
}

static long get_long(const unsigned char *p)
{
    unsigned long u;
    int i, n;
    u = 0;
    n = (int)sizeof(long) < 8 ? (int)sizeof(long) : 8;
    for (i = n; i-- > 0;) {
        u <<= 4;
        u <<= 4;
        u |= p[i];
    }
    return (long)u;
}

/* Encoded size of a non-NULL element of type, after its presence byte. */
static size_t element_size(int type, const db_value_t *v)
{
    switch (type) {
    case DB_INTEGER: case DB_BOOLEAN: case DB_DOUBLE: return 8;
    case DB_BIGINT: case DB_DECIMAL: case DB_INTERVAL_YM: case DB_INTERVAL_DT: return 2 + PAIRS;
    case DB_DATE: case DB_TIME: case DB_TIMESTAMP: return 12;
    case DB_TIME_TZ: case DB_TIMESTAMP_TZ: return 14;
    case DB_TEXT: case DB_BINARY: case DB_JSONB: return 4 + v->u.basic.text.size;
    case DB_INTERVAL: return 24;
    default: return 0;
    }
}

static unsigned char *put_element(unsigned char *p, int type, const db_value_t *v)
{
    if (v->type == DB_NULL) { *p++ = 0; return p; }
    *p++ = (unsigned char)(type == DB_TEXT && v->u.basic.integer ? 2 : 1);
    switch (type) {
    case DB_INTEGER: case DB_BOOLEAN: put_long(p, v->u.basic.integer); return p + 8;
    case DB_DOUBLE: put_double(p, v->u.real); return p + 8;
    case DB_BIGINT: case DB_DECIMAL: case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        p[0] = v->u.num.negative;
        p[1] = v->u.num.scale;
        memcpy(p + 2, v->u.num.pair, PAIRS);
        return p + 2 + PAIRS;
    case DB_DATE: case DB_TIME: case DB_TIMESTAMP: case DB_TIME_TZ: case DB_TIMESTAMP_TZ:
        put32(p, (unsigned long)v->u.temporal.day);
        put32(p + 4, (unsigned long)v->u.temporal.second);
        put32(p + 8, (unsigned long)v->u.temporal.microsecond);
        if (!db_has_zone(type)) return p + 12;
        p[12] = (unsigned char)(((long)v->zone + 32768L) & 255L);
        p[13] = (unsigned char)((((long)v->zone + 32768L) >> 8) & 255L);
        return p + 14;
    case DB_TEXT: case DB_BINARY: case DB_JSONB:
        put32(p, (unsigned long)v->u.basic.text.size);
        if (v->u.basic.text.size) memcpy(p + 4, v->u.basic.text.data, v->u.basic.text.size);
        return p + 4 + v->u.basic.text.size;
    case DB_INTERVAL:
        /* PostgreSQL's interval: months, days, microseconds. */
        put_long(p, v->u.pgi.months);
        put_long(p + 8, v->u.pgi.days);
        put_long(p + 16, v->u.pgi.micros);
        return p + 24;
    default: return p;
    }
}

/* One element at *at (end bounds it): 1 and the value, 0 if malformed. */
static int get_element(const unsigned char **at, const unsigned char *end, int type, db_value_t *out)
{
    const unsigned char *p;
    unsigned long n;
    int tag, i;
    p = *at;
    db_value_clear(out);
    if (p >= end) return 0;
    tag = *p++;
    if (tag == 0) { *at = p; return 1; }
    if (tag > 2 || (tag == 2 && type != DB_TEXT) || type == DB_NULL) return 0;
    out->type = (db_type_t)type;
    switch (type) {
    case DB_INTEGER: case DB_BOOLEAN:
        if (end - p < 8) return 0;
        out->u.basic.integer = get_long(p);
        if (type == DB_BOOLEAN && (out->u.basic.integer < 0 || out->u.basic.integer > 1)) return 0;
        if (type == DB_INTEGER && (out->u.basic.integer > DB_INTEGER_MAX || out->u.basic.integer < DB_INTEGER_MIN))
            return 0;
        p += 8;
        break;
    case DB_DOUBLE:
        if (end - p < 8) return 0;
        out->u.real = get_double(p);
        if (out->u.real != out->u.real || out->u.real - out->u.real != 0.0) return 0;
        p += 8;
        break;
    case DB_BIGINT: case DB_DECIMAL: case DB_INTERVAL_YM: case DB_INTERVAL_DT: {
        int nonzero;
        if (end - p < 2 + PAIRS) return 0;
        out->u.num.negative = p[0];
        out->u.num.scale = p[1];
        memcpy(out->u.num.pair, p + 2, PAIRS);
        nonzero = 0;
        for (i = 0; i < PAIRS; i++) {
            if (out->u.num.pair[i] > 99) return 0;
            if (out->u.num.pair[i]) nonzero = 1;
        }
        if (out->u.num.negative > 1 || (out->u.num.negative && !nonzero) || out->u.num.scale > DB_PRECISION) return 0;
        p += 2 + PAIRS;
        break;
    }
    case DB_INTERVAL:
        if (end - p < 24) return 0;
        out->u.pgi.months = get_long(p);
        out->u.pgi.days = get_long(p + 8);
        out->u.pgi.micros = get_long(p + 16);
        if (out->u.pgi.months > DB_INTEGER_MAX || out->u.pgi.months < DB_INTEGER_MIN ||
            out->u.pgi.days > DB_INTEGER_MAX || out->u.pgi.days < DB_INTEGER_MIN)
            return 0;
        p += 24;
        break;
    case DB_DATE: case DB_TIME: case DB_TIMESTAMP: case DB_TIME_TZ: case DB_TIMESTAMP_TZ:
        if (end - p < (db_has_zone(type) ? 14 : 12)) return 0;
        n = get32(p);
        if (n > (unsigned long)DB_DAY_INFINITY && n != 0xFFFFFFFFUL) return 0;
        out->u.temporal.day = n == 0xFFFFFFFFUL ? DB_DAY_NEG_INFINITY : (long)n;
        n = get32(p + 4);
        if (n >= 86400UL) return 0;
        out->u.temporal.second = (long)n;
        n = get32(p + 8);
        if (n >= 1000000UL) return 0;
        out->u.temporal.microsecond = (long)n;
        p += 12;
        if (db_has_zone(type)) {
            long minutes;
            minutes = ((long)p[0] | ((long)p[1] << 8)) - 32768L;
            if (minutes < -DB_ZONE_LIMIT || minutes > DB_ZONE_LIMIT) return 0;
            out->zone = (short)minutes;
            p += 2;
        }
        break;
    case DB_TEXT: case DB_BINARY: case DB_JSONB:
        if (end - p < 4) return 0;
        n = get32(p);
        p += 4;
        if ((unsigned long)(end - p) < n) return 0;
        out->u.basic.text.data = n ? (const char *)p : "";
        out->u.basic.text.size = (size_t)n;
        out->u.basic.integer = tag == 2;
        p += n;
        break;
    default:
        return 0;
    }
    *at = p;
    return 1;
}

static int valid_header(const db_value_t *v, size_t *count)
{
    if (v->u.basic.text.size < 4) return 0;
    *count = (size_t)get32((const unsigned char *)v->u.basic.text.data);
    return *count <= (size_t)DB_MAX_CARDINALITY;
}

/* The element codec, for a record's fields (record.c): an element's
 * bytes after its tag, its tag and bytes written, and read back. */
size_t db_element_size(int type, const db_value_t *v)
{
    return element_size(type, v);
}

unsigned char *db_element_put(unsigned char *p, int type, const db_value_t *v)
{
    return put_element(p, type, v);
}

int db_element_get(const unsigned char **at, const unsigned char *end, int type, db_value_t *out)
{
    return get_element(at, end, type, out);
}

int db_collection_valid(int type, const char *data, size_t size)
{
    const unsigned char *at, *end;
    db_value_t element;
    size_t count, i;
    if (!db_is_collection(type) || size < 4) return 0;
    at = (const unsigned char *)data;
    end = at + size;
    count = (size_t)get32(at);
    if (count > (size_t)DB_MAX_CARDINALITY) return 0;
    at += 4;
    for (i = 0; i < count; i++)
        if (!get_element(&at, end, db_element_type(type), &element)) return 0;
    return at == end;
}

size_t db_collection_count(const db_value_t *v)
{
    size_t count;
    return v->type != DB_NULL && valid_header(v, &count) ? count : 0;
}

/* The elements of a collection, decoded into an array the caller frees;
 * text elements point into the collection. */
db_status_t db_collection_unpack(db_t *db, const db_value_t *c, db_value_t **out, size_t *count)
{
    const unsigned char *at, *end;
    db_value_t *elements;
    size_t n, i;
    *out = NULL;
    *count = 0;
    if (c->type == DB_NULL) return DB_OK;
    if (!db_is_collection(c->type) || !valid_header(c, &n))
        return db_fail(db, DB_CORRUPT, 0, "invalid collection value");
    elements = (db_value_t *)db_alloc(db, (n + 1) * sizeof(*elements));
    if (!elements) return db_alloc_error(db);
    at = (const unsigned char *)c->u.basic.text.data + 4;
    end = (const unsigned char *)c->u.basic.text.data + c->u.basic.text.size;
    for (i = 0; i < n; i++)
        if (!get_element(&at, end, db_element_type(c->type), &elements[i])) {
            db_free(db, elements);
            return db_fail(db, DB_CORRUPT, 0, "invalid collection value");
        }
    *out = elements;
    *count = n;
    return DB_OK;
}

static int compare_elements(const void *a, const void *b)
{
    return db_compare_values((const db_value_t *)a, (const db_value_t *)b);
}

static void reverse_values(db_value_t *v, size_t n)
{
    db_value_t swap;
    size_t i;
    for (i = 0; i < n / 2; i++) {
        swap = v[i];
        v[i] = v[n - 1 - i];
        v[n - 1 - i] = swap;
    }
}

/* Encode count elements (each NULL or of the element type) as a value of
 * type: in the statement's text arena, or owned (db_alloc) without one. A
 * multiset's elements are sorted first, in place. */
db_status_t db_collection_pack(db_t *db, db_stmt_t *arena, int type, db_value_t *elements, size_t count,
                               db_value_t *out)
{
    unsigned char *data, *p;
    size_t size, i, n;
    int element;
    element = db_element_type(type);
    db_value_clear(out);
    if (count > (size_t)DB_MAX_CARDINALITY)
        return db_fail(db, DB_RANGE, 0, "collection exceeds the maximum cardinality");
    if (db_is_multiset(type) && count > 1) qsort(elements, count, sizeof(*elements), compare_elements);
    size = 4;
    for (i = 0; i < count; i++) {
        if (elements[i].type != DB_NULL && (int)elements[i].type != element)
            return db_fail(db, DB_TYPE, 0, "collection element has the wrong type");
        n = elements[i].type == DB_NULL ? 0 : element_size(element, &elements[i]);
        if (n > DB_NONE / 2 - size) return db_fail(db, DB_LIMIT, 0, "collection value exceeds host range");
        size += 1 + n;
    }
    data = arena ? (unsigned char *)db_text_alloc(arena, size + 1) : (unsigned char *)db_alloc(db, size + 1);
    if (!data) return db_alloc_error(db);
    put32(data, (unsigned long)count);
    p = data + 4;
    for (i = 0; i < count; i++) p = put_element(p, element, &elements[i]);
    *p = 0;
    out->type = (db_type_t)type;
    out->u.basic.text.data = (const char *)data;
    out->u.basic.text.size = size;
    return DB_OK;
}

/* A total order: element by element, then the shorter first. NULL elements
 * sort first, as NULL values do. */
int db_collection_compare(const db_value_t *a, const db_value_t *b)
{
    const unsigned char *pa, *pb, *ea, *eb;
    db_value_t x, y;
    size_t na, nb, i;
    int c;
    if (!valid_header(a, &na) || !valid_header(b, &nb)) return 0;
    pa = (const unsigned char *)a->u.basic.text.data + 4;
    pb = (const unsigned char *)b->u.basic.text.data + 4;
    ea = (const unsigned char *)a->u.basic.text.data + a->u.basic.text.size;
    eb = (const unsigned char *)b->u.basic.text.data + b->u.basic.text.size;
    for (i = 0; i < na && i < nb; i++) {
        if (!get_element(&pa, ea, db_element_type(a->type), &x) ||
            !get_element(&pb, eb, db_element_type(b->type), &y)) return 0;
        c = db_compare_values(&x, &y);
        if (c) return c;
    }
    return (na > nb) - (na < nb);
}

/* Equal collections hash alike: elements as tuple cells hash. */
unsigned long db_collection_hash(const db_value_t *v)
{
    const unsigned char *p, *end;
    db_value_t x;
    size_t n, i;
    unsigned long hash;
    if (!valid_header(v, &n)) return 0;
    p = (const unsigned char *)v->u.basic.text.data + 4;
    end = (const unsigned char *)v->u.basic.text.data + v->u.basic.text.size;
    hash = (unsigned long)n;
    for (i = 0; i < n; i++) {
        if (!get_element(&p, end, db_element_type(v->type), &x)) break;
        hash = ds_hash_combine32(hash, db_tuple_hash(&x, 1));
    }
    return hash;
}

/* a = b (8.2): equal cardinality and pairwise equal elements; unknown if
 * some pair is unknown and none is unequal. Multisets compare their
 * sorted elements. */
/* Multisets (8.2): equal when some pairing of their elements pairs only
 * equal ones, unequal when every pairing pairs two unequal ones, else
 * unknown. Both are sorted, NULLs first: the most equal pairs are their
 * common non-NULL elements, and the others must pair with NULLs. */
static int multiset_equal3(const db_value_t *a, const db_value_t *b, size_t n)
{
    const unsigned char *pa, *pb, *ea, *eb;
    db_value_t x, y;
    size_t i, j, nulls_a, nulls_b, common;
    int cmp;
    pa = (const unsigned char *)a->u.basic.text.data + 4;
    pb = (const unsigned char *)b->u.basic.text.data + 4;
    ea = (const unsigned char *)a->u.basic.text.data + a->u.basic.text.size;
    eb = (const unsigned char *)b->u.basic.text.data + b->u.basic.text.size;
    nulls_a = nulls_b = common = 0;
    i = j = 0;
    db_value_clear(&x);
    db_value_clear(&y);
    if (n && !get_element(&pa, ea, db_element_type(a->type), &x)) return 0;
    if (n && !get_element(&pb, eb, db_element_type(b->type), &y)) return 0;
    while (i < n && x.type == DB_NULL) {
        nulls_a++;
        if (++i < n && !get_element(&pa, ea, db_element_type(a->type), &x)) return 0;
    }
    while (j < n && y.type == DB_NULL) {
        nulls_b++;
        if (++j < n && !get_element(&pb, eb, db_element_type(b->type), &y)) return 0;
    }
    while (i < n && j < n) {
        cmp = db_compare_values(&x, &y);
        if (cmp <= 0 && ++i < n && !get_element(&pa, ea, db_element_type(a->type), &x)) return 0;
        if (cmp >= 0 && ++j < n && !get_element(&pb, eb, db_element_type(b->type), &y)) return 0;
        if (!cmp) common++;
    }
    if (n - nulls_a - common > nulls_b) return 0;
    return nulls_a || nulls_b ? 2 : 1;
}

static int equal3(const db_value_t *a, const db_value_t *b)
{
    const unsigned char *pa, *pb, *ea, *eb;
    db_value_t x, y;
    size_t na, nb, i;
    int unknown;
    if (!valid_header(a, &na) || !valid_header(b, &nb)) return 0;
    if (na != nb) return 0;
    if (db_is_multiset(a->type) && db_is_multiset(b->type)) return multiset_equal3(a, b, na);
    pa = (const unsigned char *)a->u.basic.text.data + 4;
    pb = (const unsigned char *)b->u.basic.text.data + 4;
    ea = (const unsigned char *)a->u.basic.text.data + a->u.basic.text.size;
    eb = (const unsigned char *)b->u.basic.text.data + b->u.basic.text.size;
    unknown = 0;
    for (i = 0; i < na; i++) {
        if (!get_element(&pa, ea, db_element_type(a->type), &x) ||
            !get_element(&pb, eb, db_element_type(b->type), &y)) return 0;
        if (x.type == DB_NULL || y.type == DB_NULL) unknown = 1;
        else if (db_compare_values(&x, &y)) return 0;
    }
    return unknown ? 2 : 1;
}

db_status_t db_collection_equal(const db_value_t *a, const db_value_t *b, int negate, db_value_t *out)
{
    int r;
    db_value_clear(out);
    if (a->type == DB_NULL || b->type == DB_NULL) return DB_OK;
    r = equal3(a, b);
    if (r == 2) return DB_OK;
    out->type = DB_BOOLEAN;
    out->u.basic.integer = negate ? !r : r;
    return DB_OK;
}

/* ---- types --------------------------------------------------------- */

/* Unified element types of two collections of one kind: 0 if none. */
static int unify_collections(int a, int b, int *out)
{
    int ea, eb;
    if (a == DB_NULL || a == DB_UNKNOWN) { *out = b; return 1; }
    if (b == DB_NULL || b == DB_UNKNOWN) { *out = a; return 1; }
    if (!db_is_collection(a) || !db_is_collection(b) || db_is_array(a) != db_is_array(b)) return 0;
    ea = db_element_type(a);
    eb = db_element_type(b);
    if (!db_unify_types(&ea, eb) || ea == DB_UNKNOWN) return 0;
    *out = (db_is_array(a) ? DB_ARRAY : DB_MULTISET) + ea;
    return 1;
}

int db_collection_comparable(int a, int b)
{
    int ea, eb;
    if (!db_is_collection(a) || !db_is_collection(b) || db_is_array(a) != db_is_array(b)) return 0;
    ea = db_element_type(a);
    eb = db_element_type(b);
    return ea == DB_NULL || eb == DB_NULL || db_comparable_types(ea, eb);
}

int db_collection_assignable(int source, int target)
{
    int es, et;
    /* A string '[1, 2, 3]' to an array of numbers: a vector (vector.c). */
    if (source == DB_TEXT && db_is_array(target) && db_is_numeric(db_element_type(target))) return 1;
    if (!db_is_collection(source) || !db_is_collection(target) || db_is_array(source) != db_is_array(target))
        return 0;
    es = db_element_type(source);
    et = db_element_type(target);
    return es == DB_NULL || db_can_assign_type(es, et);
}

static int known(int type)
{
    return type != DB_NULL && type != DB_UNKNOWN;
}

static int integral(int type)
{
    return type == DB_INTEGER || type == DB_BIGINT || !known(type);
}


/* OP_ELEMENT_AT over an int2vector column's text (plan.c's emit_node). */
static int vector_text_at(const db_instruction_t *ins)
{
    return ins->op == OP_ELEMENT_AT && ins->value.type == DB_INTEGER && ins->value.u.basic.integer == DB_VECTOR_TEXT_AT;
}

db_status_t db_collection_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    db_op_t op;
    size_t i;
    int type, a, b, element;
    op = ins->op;
    a = ins->index > 0 ? (int)args[0].u.basic.integer : DB_NULL;
    b = ins->index > 1 ? (int)args[1].u.basic.integer : DB_NULL;
    switch (op) {
    case OP_ARRAY: case OP_MULTISET:
        element = DB_NULL;
        for (i = 0; i < ins->index; i++) {
            type = (int)args[i].u.basic.integer;
            if (db_is_collection(type))
                return db_fail(s->db, DB_TYPE, ins->offset, "a collection's elements cannot be collections");
            if (type == DB_RECORD)
                return db_fail_state(s->db, "0A000", DB_UNSUPPORTED, ins->offset,
                                     "arrays of composite types are not supported");
            if (type == DB_UNKNOWN) continue;
            if (!db_unify_types(&element, type))
                return db_fail(s->db, DB_TYPE, ins->offset, "collection elements have different types");
        }
        if (element == DB_UNKNOWN || element == DB_PAIR) element = DB_NULL;
        *out = (op == OP_ARRAY ? DB_ARRAY : DB_MULTISET) + element;
        return DB_OK;
    case OP_ELEMENT_AT: case OP_ELEMENT_OR_NULL:
        if (a == DB_TEXT && op == OP_ELEMENT_AT) {
            /* PostgreSQL's name[i]: its character at i, from 0; an
             * int2vector's (pg_index.indkey): its i-th number, from 0. */
            if (!integral(b)) return db_fail(s->db, DB_TYPE, ins->offset, "a position is an integer");
            *out = vector_text_at(ins) ? DB_INTEGER : DB_TEXT;
            return DB_OK;
        }
        if (known(a) && !db_is_collection(a)) goto not_collection;
        if (op == OP_ELEMENT_AT && known(a) && !db_is_array(a))
            return db_fail(s->db, DB_TYPE, ins->offset, "only an array has element positions");
        if (!integral(b)) return db_fail(s->db, DB_TYPE, ins->offset, "an array position is an integer");
        *out = known(a) ? db_element_type(a) : DB_UNKNOWN;
        return DB_OK;
    case OP_CARDINALITY:
        if (known(a) && !db_is_collection(a)) goto not_collection;
        *out = DB_INTEGER;
        return DB_OK;
    case OP_MAX_CARDINALITY:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_MAX_CARDINALITY needs an array");
        *out = DB_INTEGER;
        return DB_OK;
    case OP_TRIM_ARRAY:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "TRIM_ARRAY needs an array");
        if (!integral(b)) return db_fail(s->db, DB_TYPE, ins->offset, "TRIM_ARRAY removes an integer number of elements");
        *out = a;
        return DB_OK;
    case OP_VECTOR_ARRAY:
        if (known(a) && a != DB_TEXT && !db_is_array(a))
            return db_fail(s->db, DB_TYPE, ins->offset, "an array or a catalog vector is required");
        *out = known(a) && a != DB_TEXT ? a : DB_ARRAY + DB_INTEGER;
        return DB_OK;
    case OP_STRING_TO_ARRAY:
        for (i = 0; i < ins->index; i++)
            if (known((int)args[i].u.basic.integer) && (int)args[i].u.basic.integer != DB_TEXT)
                return db_fail(s->db, DB_TYPE, ins->offset, "STRING_TO_ARRAY takes character strings");
        *out = DB_ARRAY + DB_TEXT;
        return DB_OK;
    case OP_ARRAY_TO_STRING:
        if (known(a) && !db_is_collection(a)) goto not_collection;
        for (i = 1; i < ins->index; i++)
            if (known((int)args[i].u.basic.integer) && (int)args[i].u.basic.integer != DB_TEXT)
                return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_TO_STRING takes character string separators");
        *out = DB_TEXT;
        return DB_OK;
    case OP_ARRAY_POSITION:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_POSITION needs an array");
        if (known(a) && known(b) && db_element_type(a) != DB_NULL && !db_comparable_types(b, db_element_type(a)))
            return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_POSITION compares values of different types");
        if (ins->index > 2 && !integral((int)args[2].u.basic.integer))
            return db_fail(s->db, DB_TYPE, ins->offset, "an array position is an integer");
        *out = DB_INTEGER;
        return DB_OK;
    case OP_ARRAY_REMOVE: case OP_ARRAY_REPLACE:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_REMOVE needs an array");
        if (known(a) && known(b) && db_element_type(a) != DB_NULL && !db_comparable_types(b, db_element_type(a)))
            return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_REMOVE compares values of different types");
        *out = known(a) ? a : DB_UNKNOWN;
        return DB_OK;
    case OP_ARRAY_ASSIGN:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "only an array element can be assigned");
        if (!integral(b)) return db_fail(s->db, DB_TYPE, ins->offset, "an array position is an integer");
        type = (int)args[2].u.basic.integer;
        if (known(a) && known(type) && db_element_type(a) != DB_NULL &&
            !db_can_assign_type(type, db_element_type(a)))
            return db_fail(s->db, DB_TYPE, ins->offset, "assigned element has the wrong type");
        *out = known(a) ? a : DB_UNKNOWN;
        return DB_OK;
    case OP_ARRAY_POSITIONS:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_POSITIONS needs an array");
        if (known(a) && known(b) && db_element_type(a) != DB_NULL && !db_comparable_types(b, db_element_type(a)))
            return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_POSITIONS compares values of different types");
        *out = DB_ARRAY + DB_INTEGER;
        return DB_OK;
    case OP_ARRAY_FILL:
        if (db_is_collection(a))
            return db_fail(s->db, DB_TYPE, ins->offset, "a collection's elements cannot be collections");
        for (i = 1; i < ins->index; i++) {
            type = (int)args[i].u.basic.integer;
            if (known(type) && type != DB_ARRAY + DB_INTEGER && type != DB_ARRAY + DB_BIGINT &&
                type != DB_ARRAY + DB_NULL)
                return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_FILL takes its dimensions as an integer array");
        }
        *out = DB_ARRAY + (known(a) ? a : DB_TEXT);
        return DB_OK;
    case OP_ARRAY_REVERSE: case OP_ARRAY_SORT:
        if (known(a) && !db_is_array(a))
            return db_fail(s->db, DB_TYPE, ins->offset, op == OP_ARRAY_SORT ? "ARRAY_SORT needs an array" :
                           "ARRAY_REVERSE needs an array");
        for (i = 1; i < ins->index; i++)
            if (known((int)args[i].u.basic.integer) && (int)args[i].u.basic.integer != DB_BOOLEAN)
                return db_fail(s->db, DB_TYPE, ins->offset, "ARRAY_SORT's descending and nulls_first are booleans");
        *out = known(a) ? a : DB_UNKNOWN;
        return DB_OK;
    case OP_ARRAY_SLICE:
        if (known(a) && !db_is_array(a)) return db_fail(s->db, DB_TYPE, ins->offset, "only an array has slices");
        for (i = 1; i < ins->index; i++)
            if (!integral((int)args[i].u.basic.integer))
                return db_fail(s->db, DB_TYPE, ins->offset, "an array position is an integer");
        *out = known(a) ? a : DB_UNKNOWN;
        return DB_OK;
    case OP_ARRAY_CONTAINS: case OP_ARRAY_CONTAINED: case OP_ARRAY_OVERLAP:
        if (op == OP_ARRAY_OVERLAP && (a == DB_TEXT || b == DB_TEXT) && !db_is_array(a) && !db_is_array(b)) {
            /* Network addresses' text (inet.c): either contains the other. */
            *out = DB_BOOLEAN;
            return DB_OK;
        }
        if ((known(a) && !db_is_array(a)) || (known(b) && !db_is_array(b)))
            return db_fail(s->db, DB_TYPE, ins->offset, op == OP_ARRAY_OVERLAP ? "&& needs arrays" :
                           "@> and <@ need arrays or documents");
        if (!unify_collections(a, b, &type))
            return db_fail(s->db, DB_TYPE, ins->offset, "arrays have different element types");
        *out = DB_BOOLEAN;
        return DB_OK;
    case OP_MULTISET_UNION: case OP_MULTISET_INTERSECT: case OP_MULTISET_EXCEPT: case OP_SUBMULTISET:
        if ((known(a) && !db_is_multiset(a)) || (known(b) && !db_is_multiset(b)))
            return db_fail(s->db, DB_TYPE, ins->offset, "multiset operations need multisets");
        if (!unify_collections(a, b, &type))
            return db_fail(s->db, DB_TYPE, ins->offset, "multisets have different element types");
        *out = op == OP_SUBMULTISET ? DB_BOOLEAN : known(type) ? type : DB_MULTISET;
        return DB_OK;
    case OP_MULTISET_SET: case OP_IS_A_SET: case OP_IS_EMPTY: case OP_MULTISET_ELEMENT:
        if (known(a) && !db_is_multiset(a))
            return db_fail(s->db, DB_TYPE, ins->offset, "this operation needs a multiset");
        *out = op == OP_MULTISET_SET ? (known(a) ? a : DB_MULTISET) :
               op == OP_MULTISET_ELEMENT ? (known(a) ? db_element_type(a) : DB_UNKNOWN) : DB_BOOLEAN;
        return DB_OK;
    case OP_MEMBER_OF:
        if (known(b) && !db_is_multiset(b)) return db_fail(s->db, DB_TYPE, ins->offset, "MEMBER OF needs a multiset");
        if (known(a) && known(b) && db_element_type(b) != DB_NULL &&
            !db_comparable_types(a, db_element_type(b)))
            return db_fail(s->db, DB_TYPE, ins->offset, "MEMBER OF compares values of different types");
        *out = DB_BOOLEAN;
        return DB_OK;
    default:
        break;
    }
    return db_fail(s->db, DB_ERROR, ins->offset, "invalid collection operation");
not_collection:
    return db_fail(s->db, DB_TYPE, ins->offset, "an array or multiset is required");
}

/* a || b for arrays: the elements of a, then those of b. */
int db_collection_concat_type(int a, int b, int *out)
{
    if ((known(a) && !db_is_array(a)) || (known(b) && !db_is_array(b))) return 0;
    if (!unify_collections(a, b, out)) return 0;
    if (!known(*out)) *out = DB_ARRAY;
    return 1;
}

/* array || element (or element || array): an array of the element type
 * both have, as PostgreSQL resolves anyarray and anyelement. */
int db_collection_element_concat_type(int array, int element, int *out)
{
    int e;
    if (known(array) && !db_is_array(array)) return 0;
    if (db_is_collection(element) || element == DB_PAIR || element == DB_RECORD) return 0;
    e = known(array) ? db_element_type(array) : DB_NULL;
    if (e == DB_NULL || e == DB_UNKNOWN) e = element;
    else if (known(element) && (!db_unify_types(&e, element) || e == DB_UNKNOWN)) return 0;
    *out = known(e) ? DB_ARRAY + e : DB_ARRAY;
    return 1;
}

/* ---- values -------------------------------------------------------- */

/* An element converted to the element type of a collection, by CAST. */
static db_status_t convert(db_stmt_t *s, const db_instruction_t *ins, int element, db_value_t *v)
{
    db_instruction_t cast;
    db_value_t converted;
    db_status_t status;
    if (v->type == DB_NULL || (int)v->type == element) return DB_OK;
    if (element == DB_NULL) return db_fail(s->db, DB_TYPE, ins->offset, "collection element has no type");
    memset(&cast, 0, sizeof(cast));
    cast.op = OP_CAST;
    cast.index = 1;
    cast.offset = ins->offset;
    cast.value.type = (db_type_t)element;
    cast.value.u.cast.precision = element == DB_DECIMAL ? (unsigned char)DB_PRECISION : 6;
    cast.value.u.cast.scale = element == DB_DECIMAL ? (unsigned char)(v->type == DB_DECIMAL ? v->u.num.scale : 0) : 0;
    if (db_is_interval(element)) {
        cast.value.u.cast.precision = element == DB_INTERVAL_YM ? (unsigned char)DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH) :
                                      (unsigned char)DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
        cast.value.u.cast.scale = 6;
    }
    if (element == DB_INTERVAL) {
        cast.value.u.cast.precision = 0;
        cast.value.u.cast.scale = 6;
    }
    status = db_scalar(s, &cast, v, &converted);
    if (status != DB_OK) return status;
    *v = converted;
    return DB_OK;
}

static db_status_t build(db_stmt_t *s, const db_instruction_t *ins, int type, db_value_t *elements, size_t count,
                         db_value_t *out)
{
    size_t i;
    db_status_t status;
    for (i = 0; i < count; i++) {
        status = convert(s, ins, db_element_type(type), &elements[i]);
        if (status != DB_OK) return status;
    }
    status = db_collection_pack(s->db, s, type, elements, count, out);
    if (status != DB_OK) s->db->error.offset = ins->offset;
    return status;
}

static long integer_of(const db_value_t *v, int *ok);

/* Elements of any comparable types as a collection of type, converted as
 * CAST would; the encoding lives in the statement's text arena. */
db_status_t db_collection_build(db_stmt_t *s, size_t offset, int type, db_value_t *elements, size_t count,
                                db_value_t *out)
{
    db_instruction_t at;
    memset(&at, 0, sizeof(at));
    at.offset = offset;
    return build(s, &at, type, elements, count, out);
}

/* A position: an integer from 1 to the cardinality; 0 for anything else. */
static size_t position(const db_value_t *v, size_t count)
{
    long n;
    int ok;
    n = integer_of(v, &ok);
    return ok && n >= 1 && (unsigned long)n <= (unsigned long)count ? (size_t)n : 0;
}

static long integer_of(const db_value_t *v, int *ok)
{
    db_key_t key;
    long n;
    int i;
    *ok = 1;
    if (v->type == DB_INTEGER) return v->u.basic.integer;
    if (v->type == DB_BIGINT && db_primary_key(v, &key)) {
        for (i = 4; i < 8; i++) if (key.bytes[i] != (key.bytes[7] >= 128 ? 255 : 0)) { *ok = 0; return 0; }
        n = (long)(key.bytes[0] | ((unsigned long)key.bytes[1] << 8) | ((unsigned long)key.bytes[2] << 16) |
                   ((unsigned long)key.bytes[3] << 24));
        if (key.bytes[7] >= 128) n = (long)((unsigned long)n | ~0xFFFFFFFFUL);
        return n;
    }
    *ok = 0;
    return 0;
}

/* Multiset counts by sorted runs: the elements of a with multiplicity. */
static size_t run_length(const db_value_t *e, size_t i, size_t n)
{
    size_t j;
    for (j = i + 1; j < n && !db_compare_values(&e[i], &e[j]); j++) {}
    return j - i;
}

/* UNION, INTERSECT, EXCEPT of sorted multisets, ALL or DISTINCT, in the
 * arena (or owned without one). */
static db_status_t multiset_op(db_t *db, db_stmt_t *arena, db_op_t op, int all, int type, const db_value_t *a,
                               size_t na, const db_value_t *b, size_t nb, db_value_t *out)
{
    db_value_t *result;
    size_t i, j, k, ra, rb, take;
    int c;
    db_status_t status;
    result = (db_value_t *)db_alloc(db, (na + nb + 1) * sizeof(*result));
    if (!result) return db_alloc_error(db);
    i = j = k = 0;
    while (i < na || j < nb) {
        if (i == na) c = 1;
        else if (j == nb) c = -1;
        else c = db_compare_values(&a[i], &b[j]);
        ra = c <= 0 ? run_length(a, i, na) : 0;
        rb = c >= 0 ? run_length(b, j, nb) : 0;
        if (op == OP_MULTISET_UNION) take = all ? ra + rb : 1;
        else if (op == OP_MULTISET_INTERSECT) take = ra && rb ? (all ? (ra < rb ? ra : rb) : 1) : 0;
        else take = ra ? (all ? (ra > rb ? ra - rb : 0) : (rb ? 0 : 1)) : 0;
        while (take--) result[k++] = c <= 0 ? a[i] : b[j];
        i += ra;
        j += rb;
    }
    status = db_collection_pack(db, arena, type, result, k, out);
    db_free(db, result);
    return status;
}

/* INTERSECTION: the multiset a MULTISET INTERSECT ALL b, owned. */
db_status_t db_collection_intersect(db_t *db, int type, const db_value_t *a, const db_value_t *b, db_value_t *out)
{
    db_value_t *x, *y;
    size_t nx, ny;
    db_status_t status;
    status = db_collection_unpack(db, a, &x, &nx);
    if (status != DB_OK) return status;
    status = db_collection_unpack(db, b, &y, &ny);
    if (status == DB_OK) status = multiset_op(db, NULL, OP_MULTISET_INTERSECT, 1, type, x, nx, y, ny, out);
    db_free(db, x);
    db_free(db, y);
    return status;
}

/* Aggregation into a collection (ARRAY_AGG, COLLECT, FUSION): elements are
 * encoded as they come, so values of spilled records need not be kept. */
db_status_t db_collector_add(db_stmt_t *s, db_collector_t *c, int element, const db_value_t *value)
{
    db_instruction_t at;
    db_value_t v;
    unsigned char *grown;
    size_t need, capacity;
    db_status_t status;
    v = *value;
    memset(&at, 0, sizeof(at));
    status = convert(s, &at, element, &v);
    if (status != DB_OK) return status;
    if (c->count == (size_t)DB_MAX_CARDINALITY)
        return db_fail(s->db, DB_RANGE, 0, "collection exceeds the maximum cardinality");
    need = 1 + (v.type == DB_NULL ? 0 : element_size(element, &v));
    if (!c->capacity) c->size = 4;
    if (need > DB_NONE / 4 - c->size) return db_fail(s->db, DB_LIMIT, 0, "collection value exceeds host range");
    if (c->size + need + 1 > c->capacity) {
        capacity = c->capacity ? c->capacity : 64;
        while (capacity < c->size + need + 1) capacity *= 2;
        grown = (unsigned char *)db_alloc(s->db, capacity);
        if (!grown) return db_alloc_error(s->db);
        if (c->data) memcpy(grown, c->data, c->size);
        db_free(s->db, c->data);
        c->data = grown;
        c->capacity = capacity;
    }
    put_element(c->data + c->size, element, &v);
    c->size += need;
    c->count++;
    return DB_OK;
}

db_status_t db_collector_add_all(db_stmt_t *s, db_collector_t *c, const db_value_t *collection)
{
    db_value_t *elements;
    size_t count, i;
    db_status_t status;
    status = db_collection_unpack(s->db, collection, &elements, &count);
    for (i = 0; i < count && status == DB_OK; i++)
        status = db_collector_add(s, c, db_element_type(collection->type), &elements[i]);
    db_free(s->db, elements);
    return status;
}

/* The collected value of type, owned; a multiset sorted. */
db_status_t db_collector_finish(db_t *db, db_collector_t *c, int type, db_value_t *out)
{
    db_value_t raw, *elements;
    size_t count;
    db_status_t status;
    db_value_clear(out);
    if (!c->capacity) {
        c->data = (unsigned char *)db_alloc(db, 5);
        if (!c->data) return db_alloc_error(db);
        c->size = 4;
        c->capacity = 5;
    }
    put32(c->data, (unsigned long)c->count);
    c->data[c->size] = 0;
    db_value_clear(&raw);
    raw.type = (db_type_t)type;
    raw.u.basic.text.data = (const char *)c->data;
    raw.u.basic.text.size = c->size;
    if (db_is_multiset(type) && c->count > 1) {
        status = db_collection_unpack(db, &raw, &elements, &count);
        if (status == DB_OK) status = db_collection_pack(db, NULL, type, elements, count, out);
        db_free(db, elements);
        db_free(db, c->data);
    } else {
        *out = raw;
        status = DB_OK;
    }
    memset(c, 0, sizeof(*c));
    return status;
}

/* STRING_TO_ARRAY (text, separator [, null text]): the pieces between
 * separators; a NULL separator splits into characters and an empty one
 * keeps the text whole; pieces equal to the null text are NULL. */
static db_status_t string_to_array(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                   db_value_t *out)
{
    const char *text, *sep;
    size_t size, n, i, count, start, width;
    db_value_t *parts;
    db_status_t status;
    int pass;
    if (args[0].type == DB_NULL) return DB_OK;
    text = args[0].u.basic.text.data;
    size = args[0].u.basic.text.size;
    sep = args[1].type == DB_NULL ? NULL : args[1].u.basic.text.data;
    n = args[1].type == DB_NULL ? 0 : args[1].u.basic.text.size;
    parts = NULL;
    count = 0;
    for (pass = 0; pass < 2; pass++) {
        count = 0;
        if (size) {
            start = 0;
            for (i = 0; i <= size; ) {
                if (!sep) {
                    /* One UTF-8 character. */
                    if (i == size) break;
                    width = 1;
                    while (i + width < size && ((unsigned char)text[i + width] & 0xC0) == 0x80) width++;
                    if (parts) {
                        db_value_clear(&parts[count]);
                        parts[count].type = DB_TEXT;
                        parts[count].u.basic.text.data = text + i;
                        parts[count].u.basic.text.size = width;
                    }
                    count++;
                    i += width;
                    continue;
                }
                if (i < size && n && i + n <= size && !memcmp(text + i, sep, n)) {
                    if (parts) {
                        db_value_clear(&parts[count]);
                        parts[count].type = DB_TEXT;
                        parts[count].u.basic.text.data = text + start;
                        parts[count].u.basic.text.size = i - start;
                    }
                    count++;
                    i += n;
                    start = i;
                    continue;
                }
                if (i == size) {
                    if (parts) {
                        db_value_clear(&parts[count]);
                        parts[count].type = DB_TEXT;
                        parts[count].u.basic.text.data = text + start;
                        parts[count].u.basic.text.size = size - start;
                    }
                    count++;
                    break;
                }
                i++;
            }
        }
        if (pass) break;
        parts = (db_value_t *)db_alloc(s->db, (count + 1) * sizeof(*parts));
        if (!parts) return db_alloc_error(s->db);
    }
    if (ins->index > 2 && args[2].type != DB_NULL)
        for (i = 0; i < count; i++)
            if (parts[i].u.basic.text.size == args[2].u.basic.text.size &&
                !memcmp(parts[i].u.basic.text.data, args[2].u.basic.text.data, args[2].u.basic.text.size))
                db_value_clear(&parts[i]);
    status = db_collection_pack(s->db, s, DB_ARRAY + DB_TEXT, parts, count, out);
    db_free(s->db, parts);
    if (status != DB_OK) s->db->error.offset = ins->offset;
    return status;
}

/* A catalog vector's text ("2 1", int2vector's and oidvector's form) as an
 * INTEGER ARRAY; an array as it is. */
static db_status_t vector_array(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                db_value_t *out)
{
    const char *t;
    size_t size, i, count, digits;
    unsigned long v;
    db_value_t *parts;
    db_status_t status;
    int negative;
    if (args[0].type == DB_NULL) return DB_OK;
    if (args[0].type != DB_TEXT) {
        /* Borrowed, as an element is: the statement keeps its bytes. */
        *out = args[0];
        return DB_OK;
    }
    t = args[0].u.basic.text.data;
    size = args[0].u.basic.text.size;
    parts = (db_value_t *)db_alloc(s->db, (size / 2 + 2) * sizeof(*parts));
    if (!parts) return db_alloc_error(s->db);
    count = 0;
    for (i = 0; i < size;) {
        while (i < size && t[i] == ' ') i++;
        if (i == size) break;
        negative = t[i] == '-';
        if (negative) i++;
        for (v = 0, digits = 0; i < size && t[i] >= '0' && t[i] <= '9' && v <= 214748364UL; i++, digits++)
            v = v * 10 + (unsigned long)(t[i] - '0');
        if (!digits || v > 2147483647UL || (i < size && t[i] != ' ')) {
            db_free(s->db, parts);
            return db_fail_state(s->db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for a catalog vector");
        }
        db_value_clear(&parts[count]);
        parts[count].type = DB_INTEGER;
        parts[count].u.basic.integer = negative ? -(long)v : (long)v;
        count++;
    }
    status = db_collection_pack(s->db, s, DB_ARRAY + DB_INTEGER, parts, count, out);
    db_free(s->db, parts);
    if (status != DB_OK) s->db->error.offset = ins->offset;
    return status;
}

/* ARRAY_TO_STRING (array, separator [, null text]): the elements as text
 * between separators; NULL elements are left out, or the null text. */
static db_status_t array_to_string(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                   db_value_t *out)
{
    db_value_t *elements;
    size_t count, i, used;
    char buffer[DB_VALUE_TEXT], *data;
    db_text_t piece;
    db_status_t status;
    int pass, joined;
    if (args[0].type == DB_NULL || args[1].type == DB_NULL) return DB_OK;
    status = db_collection_unpack(s->db, &args[0], &elements, &count);
    if (status != DB_OK) return status;
    data = NULL;
    used = 0;
    for (pass = 0; pass < 2; pass++) {
        used = 0;
        joined = 0;
        for (i = 0; i < count; i++) {
            if (elements[i].type == DB_NULL) {
                if (ins->index < 3 || args[2].type == DB_NULL) continue;
                piece = args[2].u.basic.text;
            } else piece = db_text_form(&elements[i], buffer);
            if (joined) {
                if (data) memcpy(data + used, args[1].u.basic.text.data, args[1].u.basic.text.size);
                used += args[1].u.basic.text.size;
            }
            if (data && piece.size) memcpy(data + used, piece.data, piece.size);
            used += piece.size;
            joined = 1;
        }
        if (pass) break;
        data = (char *)db_text_alloc(s, used + 1);
        if (!data) { db_free(s->db, elements); return db_alloc_error(s->db); }
    }
    data[used] = '\0';
    db_free(s->db, elements);
    out->type = DB_TEXT;
    out->u.basic.text.data = data;
    out->u.basic.text.size = used;
    return DB_OK;
}

/* ARRAY_REMOVE (array, value) and ARRAY_REPLACE (array, value, new): the
 * elements NOT DISTINCT FROM value left out, or replaced by new. */
static db_status_t array_remove(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *a, with;
    size_t na, i, k;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    status = db_collection_unpack(s->db, &args[0], &a, &na);
    if (status != DB_OK) return status;
    db_value_clear(&with);
    if (ins->op == OP_ARRAY_REPLACE) {
        with = args[2];
        status = convert(s, ins, db_element_type(args[0].type), &with);
    }
    for (i = k = 0; status == DB_OK && i < na; i++) {
        int same;
        same = a[i].type == DB_NULL ? args[1].type == DB_NULL :
               args[1].type != DB_NULL && !db_compare_values(&a[i], &args[1]);
        if (!same) a[k++] = a[i];
        else if (ins->op == OP_ARRAY_REPLACE) a[k++] = with;
    }
    if (status == DB_OK) status = db_collection_pack(s->db, s, args[0].type, a, k, out);
    db_free(s->db, a);
    return status;
}

/* ARRAY_POSITION (array, value [, start]): the first position from start
 * whose element IS NOT DISTINCT FROM value; NULL when there is none. */
static db_status_t array_position(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                  db_value_t *out)
{
    db_value_t *elements;
    size_t count, i, first;
    long start;
    int ok;
    db_status_t status;
    if (args[0].type == DB_NULL || (ins->index > 2 && args[2].type == DB_NULL)) return DB_OK;
    first = 0;
    if (ins->index > 2) {
        start = integer_of(&args[2], &ok);
        if (!ok) return db_fail(s->db, DB_RANGE, ins->offset, "array position out of range");
        first = start > 1 ? (size_t)(start - 1) : 0;
    }
    status = db_collection_unpack(s->db, &args[0], &elements, &count);
    if (status != DB_OK) return status;
    for (i = first; i < count; i++) {
        if (args[1].type == DB_NULL ? elements[i].type == DB_NULL :
            elements[i].type != DB_NULL && !db_compare_values(&elements[i], &args[1])) {
            out->type = DB_INTEGER;
            out->u.basic.integer = (long)(i + 1);
            break;
        }
    }
    db_free(s->db, elements);
    return DB_OK;
}

/* ARRAY_POSITIONS (a, x): the positions of the elements not distinct
 * from x, in order (NULL finds the NULLs); NULL for a NULL array. */
static db_status_t array_positions(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                   db_value_t *out)
{
    db_value_t *elements;
    size_t count, i, n;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    status = db_collection_unpack(s->db, &args[0], &elements, &count);
    if (status != DB_OK) return status;
    for (i = n = 0; i < count; i++)
        if (args[1].type == DB_NULL ? elements[i].type == DB_NULL :
            elements[i].type != DB_NULL && !db_compare_values(&elements[i], &args[1])) {
            db_value_clear(&elements[n]);
            elements[n].type = DB_INTEGER;
            elements[n++].u.basic.integer = (long)(i + 1);
        }
    status = db_collection_pack(s->db, s, ins->result_type, elements, n, out);
    db_free(s->db, elements);
    return status;
}

/* ARRAY_FILL (v, ARRAY[n] [, ARRAY[1]]): n copies of v. Arrays have one
 * dimension, from 1. */
static db_status_t array_fill(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *dims, *elements;
    size_t count, i, n;
    long length;
    int ok;
    db_status_t status;
    if (args[1].type == DB_NULL || (ins->index > 2 && args[2].type == DB_NULL))
        return db_fail_state(s->db, "22004", DB_RANGE, ins->offset,
                             "dimension array or low bound array cannot be null");
    n = 0;
    for (i = 1; i < ins->index; i++) {
        status = db_collection_unpack(s->db, &args[i], &dims, &count);
        if (status != DB_OK) return status;
        length = count == 1 && dims[0].type != DB_NULL ? integer_of(&dims[0], &ok) : 0;
        ok = count == 1 && dims[0].type != DB_NULL && ok;
        db_free(s->db, dims);
        if (!ok) return db_fail_state(s->db, "2202E", DB_RANGE, ins->offset, "arrays here have one dimension");
        if (i == 2 && length != 1)
            return db_fail_state(s->db, "0A000", DB_UNSUPPORTED, ins->offset, "arrays here start at 1");
        if (i == 1) n = length > 0 ? (size_t)length : 0;
    }
    if (n > (size_t)DB_MAX_CARDINALITY) return db_fail(s->db, DB_RANGE, ins->offset, "array data, right truncation");
    elements = (db_value_t *)db_alloc(s->db, (n + 1) * sizeof(*elements));
    if (!elements) return db_alloc_error(s->db);
    for (i = 0; i < n; i++) elements[i] = args[0];
    status = build(s, ins, ins->result_type, elements, n, out);
    db_free(s->db, elements);
    return status;
}

/* ARRAY_REVERSE (a), and ARRAY_SORT (a [, descending [, nulls_first]]):
 * the elements ascending, or descending, the NULLs last unless nulls_first
 * (which defaults to descending). */
static db_status_t array_order(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *elements, swap;
    size_t count, i, nulls;
    int descending, first;
    db_status_t status;
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    status = db_collection_unpack(s->db, &args[0], &elements, &count);
    if (status != DB_OK) return status;
    descending = ins->index > 1 && args[1].u.basic.integer;
    first = ins->index > 2 ? args[2].u.basic.integer != 0 : descending;
    if (ins->op == OP_ARRAY_SORT) {
        /* The NULLs to the front, the rest sorted after them. */
        for (i = nulls = 0; i < count; i++)
            if (elements[i].type == DB_NULL) {
                swap = elements[nulls];
                elements[nulls++] = elements[i];
                elements[i] = swap;
            }
        qsort(elements + nulls, count - nulls, sizeof(*elements), compare_elements);
        /* Descending reverses the sorted part; NULLs move to the end
         * unless they go first. */
        if (descending) reverse_values(elements + nulls, count - nulls);
        if (!first && nulls) {
            reverse_values(elements, nulls);
            reverse_values(elements + nulls, count - nulls);
            reverse_values(elements, count);
        }
    } else reverse_values(elements, count);
    status = db_collection_pack(s->db, s, args[0].type, elements, count, out);
    db_free(s->db, elements);
    return status;
}

/* a @> b: every element of b equals one of a (a NULL one equals none, an
 * empty b is in any a); a <@ b, the other way; a && b: some non-NULL
 * element in both. PostgreSQL's, the arrays as sets of their elements. */
static db_status_t array_sets(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *a, *b, *x, *y;
    size_t na, nb, nx, ny, i, j;
    db_status_t status;
    status = db_collection_unpack(s->db, &args[0], &a, &na);
    if (status != DB_OK) return status;
    status = db_collection_unpack(s->db, &args[1], &b, &nb);
    if (status != DB_OK) {
        db_free(s->db, a);
        return status;
    }
    out->type = DB_BOOLEAN;
    if (ins->op == OP_ARRAY_OVERLAP) {
        out->u.basic.integer = 0;
        for (i = 0; i < na && !out->u.basic.integer; i++) {
            if (a[i].type == DB_NULL) continue;
            for (j = 0; j < nb; j++)
                if (b[j].type != DB_NULL && !db_compare_values(&a[i], &b[j])) {
                    out->u.basic.integer = 1;
                    break;
                }
        }
    } else {
        /* x holds y: each of y in x. */
        x = ins->op == OP_ARRAY_CONTAINS ? a : b;
        nx = ins->op == OP_ARRAY_CONTAINS ? na : nb;
        y = ins->op == OP_ARRAY_CONTAINS ? b : a;
        ny = ins->op == OP_ARRAY_CONTAINS ? nb : na;
        out->u.basic.integer = 1;
        for (j = 0; j < ny && out->u.basic.integer; j++) {
            out->u.basic.integer = 0;
            if (y[j].type == DB_NULL) break;
            for (i = 0; i < nx; i++)
                if (x[i].type != DB_NULL && !db_compare_values(&x[i], &y[j])) {
                    out->u.basic.integer = 1;
                    break;
                }
        }
    }
    db_free(s->db, a);
    db_free(s->db, b);
    return DB_OK;
}

db_status_t db_collection_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                   db_value_t *out)
{
    db_t *db;
    db_value_t *a, *b, *elements;
    size_t na, nb, i, k;
    long n;
    int ok, type;
    db_status_t status;
    db = s->db;
    db_value_clear(out);
    type = ins->result_type;
    if (ins->op == OP_STRING_TO_ARRAY) return string_to_array(s, ins, args, out);
    if (ins->op == OP_VECTOR_ARRAY) return vector_array(s, ins, args, out);
    if (ins->op == OP_ARRAY_TO_STRING) return array_to_string(s, ins, args, out);
    if (ins->op == OP_ARRAY_POSITION) return array_position(s, ins, args, out);
    if (ins->op == OP_ARRAY_REMOVE || ins->op == OP_ARRAY_REPLACE) return array_remove(s, ins, args, out);
    if (ins->op == OP_ARRAY || ins->op == OP_MULTISET) {
        elements = (db_value_t *)db_alloc(db, (ins->index + 1) * sizeof(*elements));
        if (!elements) return db_alloc_error(db);
        memcpy(elements, args, ins->index * sizeof(*elements));
        status = build(s, ins, type, elements, ins->index, out);
        db_free(db, elements);
        return status;
    }
    if (ins->op == OP_MEMBER_OF) {
        if (args[1].type == DB_NULL) return DB_OK;
        status = db_collection_unpack(db, &args[1], &b, &nb);
        if (status != DB_OK) return status;
        /* 8.17: true if equal to some element, unknown if not but the
         * value or some element is NULL, false otherwise (empty: false). */
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 0;
        ok = 0;
        for (i = 0; i < nb; i++) {
            if (args[0].type == DB_NULL || b[i].type == DB_NULL) ok = 1;
            else if (!db_compare_values(&args[0], &b[i])) { out->u.basic.integer = 1; break; }
        }
        if (!out->u.basic.integer && ok) out->type = DB_NULL;
        db_free(db, b);
        return DB_OK;
    }
    if (ins->op == OP_ARRAY_CONTAINS || ins->op == OP_ARRAY_CONTAINED || ins->op == OP_ARRAY_OVERLAP) {
        if (args[0].type == DB_NULL || args[1].type == DB_NULL) return DB_OK;
        if (ins->op == OP_ARRAY_OVERLAP && args[0].type == DB_TEXT && args[1].type == DB_TEXT)
            return db_inet_compare_op(s->db, DB_INET_OVERLAP, &args[0], &args[1], ins->offset, out);
        return array_sets(s, ins, args, out);
    }
    if (ins->op == OP_ARRAY_POSITIONS) return array_positions(s, ins, args, out);
    if (ins->op == OP_ARRAY_FILL) return array_fill(s, ins, args, out);
    if (ins->op == OP_ARRAY_REVERSE || ins->op == OP_ARRAY_SORT) return array_order(s, ins, args, out);
    if (ins->op == OP_MAX_CARDINALITY) {
        /* The declared type's maximum, whatever the value. */
        out->type = DB_INTEGER;
        out->u.basic.integer = ins->value.u.basic.integer ? ins->value.u.basic.integer : DB_MAX_CARDINALITY;
        return DB_OK;
    }
    for (i = 0; i < ins->index && i < 2; i++) if (args[i].type == DB_NULL) {
        /* An element of a NULL array, or at a NULL position, cannot be
         * assigned (14.15); anything else of NULL is NULL. */
        if (ins->op == OP_ARRAY_ASSIGN)
            return db_fail(db, DB_RANGE, ins->offset, "null value in array target");
        return DB_OK;
    }
    if (ins->op == OP_CARDINALITY) {
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)db_collection_count(&args[0]);
        return DB_OK;
    }
    if (ins->op == OP_ELEMENT_AT && args[0].type == DB_TEXT && vector_text_at(ins)) {
        /* An int2vector's number at a position from 0; past its end, NULL. */
        long at, v;
        const char *t;
        size_t size, i;
        int negative, digits;
        at = integer_of(&args[1], &ok);
        db_value_clear(out);
        t = args[0].u.basic.text.data;
        size = args[0].u.basic.text.size;
        for (i = 0; ok && at >= 0 && i < size; at--) {
            while (i < size && t[i] == ' ') i++;
            if (i == size) break;
            negative = t[i] == '-';
            if (negative) i++;
            for (v = 0, digits = 0; i < size && t[i] >= '0' && t[i] <= '9' && digits < 10; i++, digits++)
                v = v * 10 + (t[i] - '0');
            if (!digits || (i < size && t[i] != ' '))
                return db_fail_state(db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type int2vector");
            if (!at) {
                out->type = DB_INTEGER;
                out->u.basic.integer = negative ? -v : v;
                break;
            }
        }
        return DB_OK;
    }
    if (ins->op == OP_ELEMENT_AT && args[0].type == DB_TEXT) {
        /* A name's character at a position from 0; past its end, ''. */
        long at;
        const char *t;
        size_t size, i;
        at = integer_of(&args[1], &ok);
        t = args[0].u.basic.text.data;
        size = args[0].u.basic.text.size;
        out->type = DB_TEXT;
        out->u.basic.text.data = t;
        out->u.basic.text.size = 0;
        for (i = 0; ok && at >= 0 && i < size; i++) {
            size_t width;
            width = 1;
            while (i + width < size && ((unsigned char)t[i + width] & 0xC0) == 0x80) width++;
            if (!at--) {
                out->u.basic.text.data = t + i;
                out->u.basic.text.size = width;
                break;
            }
            i += width - 1;
        }
        return DB_OK;
    }
    a = b = NULL;
    na = nb = 0;
    status = args[0].type == DB_NULL ? DB_OK : db_collection_unpack(db, &args[0], &a, &na);
    if (status == DB_OK && ins->index > 1 && db_is_collection(args[1].type))
        status = db_collection_unpack(db, &args[1], &b, &nb);
    if (status != DB_OK) { db_free(db, a); return status; }
    switch (ins->op) {
    case OP_ELEMENT_AT: case OP_ELEMENT_OR_NULL:
        k = position(&args[1], na);
        if (!k && ins->op == OP_ELEMENT_AT) {
            status = db_fail(db, DB_RANGE, ins->offset, "array element error: position out of range");
            break;
        }
        if (k) {
            *out = a[k - 1];
            /* The element borrows the collection's bytes, which the
             * statement keeps for the expression's lifetime. */
        }
        break;
    case OP_ARRAY_SLICE: {
        /* The elements from lo (1 when left out) to hi (the last), those
         * outside the array left out: an empty array when none is in. */
        long lo, hi;
        size_t at;
        lo = 1;
        hi = (long)na;
        ok = 1;
        at = 1;
        if (ins->value.u.basic.integer & 1) lo = integer_of(&args[at++], &ok);
        if (ok && (ins->value.u.basic.integer & 2)) {
            if (args[at].type == DB_NULL) break;
            hi = integer_of(&args[at], &ok);
        }
        if (!ok) {
            status = db_fail(db, DB_RANGE, ins->offset, "array element error: position out of range");
            break;
        }
        if (lo < 1) lo = 1;
        if (hi > (long)na) hi = (long)na;
        status = db_collection_pack(db, s, args[0].type, lo <= hi ? a + (lo - 1) : a,
                                    lo <= hi ? (size_t)(hi - lo + 1) : 0, out);
        break;
    }
    case OP_TRIM_ARRAY:
        n = integer_of(&args[1], &ok);
        /* A negative count is past any cardinality, as unsigned. */
        if (!ok || (unsigned long)n > (unsigned long)na) {
            status = db_fail(db, DB_RANGE, ins->offset, "array element error: TRIM_ARRAY removes more elements than there are");
            break;
        }
        status = db_collection_pack(db, s, args[0].type, a, na - (size_t)n, out);
        break;
    case OP_ARRAY_ASSIGN: {
        /* An element past the end extends the array with NULLs (14.15). */
        db_value_t *grown, value;
        size_t target;
        long limit;
        limit = ins->value.u.basic.integer ? ins->value.u.basic.integer : DB_MAX_CARDINALITY;
        n = integer_of(&args[1], &ok);
        if (!ok || n < 1 || n > limit) {
            status = db_fail(db, DB_RANGE, ins->offset, "array element error: position out of range");
            break;
        }
        target = (size_t)n;
        grown = (db_value_t *)db_alloc(db, ((target > na ? target : na) + 1) * sizeof(*grown));
        if (!grown) { status = db_alloc_error(db); break; }
        if (na) memcpy(grown, a, na * sizeof(*grown));
        for (i = na; i < target; i++) db_value_clear(&grown[i]);
        value = args[2];
        type = (int)args[0].type;
        status = convert(s, ins, db_element_type(type), &value);
        if (status == DB_OK) {
            grown[target - 1] = value;
            status = db_collection_pack(db, s, type, grown, target > na ? target : na, out);
        }
        db_free(db, grown);
        break;
    }
    case OP_MULTISET_UNION: case OP_MULTISET_INTERSECT: case OP_MULTISET_EXCEPT:
        status = multiset_op(db, s, ins->op, ins->value.u.basic.integer != 0, type, a, na, b, nb, out);
        break;
    case OP_MULTISET_SET: {
        size_t j;
        for (i = j = 0; i < na; i += run_length(a, i, na)) a[j++] = a[i];
        status = db_collection_pack(db, s, args[0].type, a, j, out);
        break;
    }
    case OP_MULTISET_ELEMENT:
        if (na != 1) {
            status = db_fail(db, DB_RANGE, ins->offset, "cardinality violation: ELEMENT needs exactly one element");
            break;
        }
        *out = a[0];
        break;
    case OP_IS_A_SET:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        for (i = 0; i + 1 < na; i++) if (!db_compare_values(&a[i], &a[i + 1])) out->u.basic.integer = 0;
        break;
    case OP_IS_EMPTY:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = na == 0;
        break;
    case OP_SUBMULTISET: {
        /* Every element of a, counted, is in b at least as often. */
        size_t j, ra, rb;
        int c;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        for (i = j = 0; i < na; i += ra) {
            ra = run_length(a, i, na);
            if (a[i].type == DB_NULL) { out->type = DB_NULL; continue; }
            while (j < nb && (c = db_compare_values(&b[j], &a[i])) < 0) j += run_length(b, j, nb);
            rb = j < nb && !db_compare_values(&b[j], &a[i]) ? run_length(b, j, nb) : 0;
            if (rb < ra) { out->type = DB_BOOLEAN; out->u.basic.integer = 0; break; }
        }
        if (out->type == DB_NULL) out->u.basic.integer = 0;
        break;
    }
    default:
        status = db_fail(db, DB_ERROR, ins->offset, "invalid collection operation");
        break;
    }
    db_free(db, a);
    db_free(db, b);
    return status;
}

/* a || b, arrays. */
db_status_t db_collection_concat(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *a, *b, *all;
    size_t na, nb;
    db_status_t status;
    db_value_clear(out);
    if (ins->value.u.basic.integer == DB_PIPE_APPEND || ins->value.u.basic.integer == DB_PIPE_PREPEND) {
        /* array_append and array_prepend: the element at an end, a NULL
         * array read as an empty one. */
        const db_value_t *array, *element;
        int append;
        append = ins->value.u.basic.integer == DB_PIPE_APPEND;
        array = &args[append ? 0 : 1];
        element = &args[append ? 1 : 0];
        a = NULL;
        na = 0;
        if (array->type != DB_NULL) {
            status = db_collection_unpack(s->db, array, &a, &na);
            if (status != DB_OK) return status;
        }
        all = (db_value_t *)db_alloc(s->db, (na + 2) * sizeof(*all));
        if (!all) status = db_alloc_error(s->db);
        else {
            if (na) memcpy(all + (append ? 0 : 1), a, na * sizeof(*all));
            all[append ? na : 0] = *element;
            status = build(s, ins, ins->result_type, all, na + 1, out);
        }
        db_free(s->db, all);
        db_free(s->db, a);
        return status;
    }
    /* A NULL array makes NULL (6.37), but for PostgreSQL's array_cat,
     * array_append and array_prepend (value.zone 1), where it is none. */
    if ((args[0].type == DB_NULL || args[1].type == DB_NULL) &&
        (ins->value.zone != 1 || (args[0].type == DB_NULL && args[1].type == DB_NULL)))
        return DB_OK;
    a = b = NULL;
    na = nb = 0;
    status = args[0].type == DB_NULL ? DB_OK : db_collection_unpack(s->db, &args[0], &a, &na);
    if (status != DB_OK) return status;
    status = args[1].type == DB_NULL ? DB_OK : db_collection_unpack(s->db, &args[1], &b, &nb);
    if (status != DB_OK) { db_free(s->db, a); return status; }
    all = (db_value_t *)db_alloc(s->db, (na + nb + 1) * sizeof(*all));
    if (!all) status = db_alloc_error(s->db);
    else {
        if (na) memcpy(all, a, na * sizeof(*all));
        if (nb) memcpy(all + na, b, nb * sizeof(*all));
        status = build(s, ins, ins->result_type, all, na + nb, out);
    }
    db_free(s->db, all);
    db_free(s->db, a);
    db_free(s->db, b);
    return status;
}

/* CAST(collection AS type): each element as CAST would convert it, within
 * the maximum cardinality (6.13: more elements are 2202F). */
db_status_t db_collection_cast(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *source, db_value_t *out)
{
    db_instruction_t cast;
    db_value_t *elements;
    size_t count, i, limit;
    int target;
    db_status_t status;
    db_value_clear(out);
    if (source->type == DB_NULL) return DB_OK;
    target = ins->value.type;
    if (source->type == DB_TEXT) {
        /* PostgreSQL's '{a,b}'::text[]: the array literal read. */
        db_column_t column;
        memset(&column, 0, sizeof(column));
        column.type = (db_type_t)target;
        column.char_limit = ins->value.u.cast.char_limit;
        column.fixed_char = ins->value.u.cast.fixed_char;
        column.precision = ins->value.u.cast.precision;
        column.scale = ins->value.u.cast.scale;
        column.smallint = ins->value.u.cast.smallint;
        column.pg_type = ins->value.u.cast.pg_type;
        column.cardinality = ins->value.u.cast.cardinality;
        status = db_collection_literal(s, &column, source->u.basic.text.data, source->u.basic.text.size, out);
        if (status != DB_OK) s->db->error.offset = ins->offset;
        return status;
    }
    if (!db_is_collection(source->type) || db_is_array(source->type) != db_is_array(target))
        return db_fail(s->db, DB_TYPE, ins->offset, "a collection casts only to a collection of its kind");
    status = db_collection_unpack(s->db, source, &elements, &count);
    if (status != DB_OK) return status;
    cast = *ins;
    cast.value.type = (db_type_t)db_element_type(target);
    for (i = 0; i < count && status == DB_OK; i++) {
        db_value_t converted;
        if (elements[i].type == DB_NULL) continue;
        status = db_scalar(s, &cast, &elements[i], &converted);
        if (status == DB_OK) elements[i] = converted;
    }
    limit = ins->value.u.cast.cardinality ? (size_t)ins->value.u.cast.cardinality : (size_t)DB_MAX_CARDINALITY;
    if (status == DB_OK && count > limit)
        status = db_fail(s->db, DB_RANGE, ins->offset, db_is_array(target) ? "array data, right truncation" :
                         "multiset exceeds its maximum cardinality");
    if (status == DB_OK) status = db_collection_pack(s->db, s, target, elements, count, out);
    db_free(s->db, elements);
    return status;
}

/* Store assignment (9.2) into a collection column: each element as it would
 * be stored in a column of the element type, then the maximum cardinality,
 * which an array may not exceed (2202F). The result is owned. */
db_status_t db_collection_assign(db_t *db, const db_column_t *column, const db_value_t *source, db_value_t *target)
{
    db_column_t element;
    db_value_t *elements, *stored, parsed;
    size_t count, i, limit;
    db_status_t status;
    db_value_clear(target);
    if (source->type == DB_NULL) return DB_OK;
    if (!db_collection_assignable(source->type, column->type))
        return db_fail(db, DB_TYPE, 0, "assigned value has wrong type");
    db_value_clear(&parsed);
    if (source->type == DB_TEXT) {
        status = db_vector_text(db, source, column->type, &parsed);
        if (status != DB_OK) return status;
        source = &parsed;
    }
    status = db_collection_unpack(db, source, &elements, &count);
    if (status != DB_OK) {
        if (parsed.type != DB_NULL) db_free(db, (void *)parsed.u.basic.text.data);
        return status;
    }
    if (parsed.type != DB_NULL) {
        /* The elements are DOUBLEs, not borrowing the parsed text. */
        db_free(db, (void *)parsed.u.basic.text.data);
    }
    limit = column->cardinality ? (size_t)column->cardinality : (size_t)DB_MAX_CARDINALITY;
    if (count > limit) {
        db_free(db, elements);
        return db_fail(db, DB_CONSTRAINT, 0, db_is_array(column->type) ? "array data, right truncation" :
                       "multiset exceeds its maximum cardinality");
    }
    element = *column;
    element.type = (db_type_t)db_element_type(column->type);
    element.not_null = element.primary = element.has_default = element.clock_default = 0;
    element.domain = NULL;
    stored = (db_value_t *)db_calloc(db, count + 1, sizeof(*stored));
    if (!stored) { db_free(db, elements); return db_alloc_error(db); }
    status = DB_OK;
    for (i = 0; i < count && status == DB_OK; i++) {
        if (element.type == DB_DECIMAL && !column->precision) {
            /* No declared precision (a collection an expression made, as a
             * derived table's column): each decimal keeps its own scale. */
            element.precision = DB_PRECISION;
            element.scale = (unsigned char)(elements[i].type == DB_DECIMAL ? elements[i].u.num.scale : 0);
        }
        status = db_copy_cell(db, &element, &elements[i], &stored[i]);
    }
    if (status == DB_OK) status = db_collection_pack(db, NULL, column->type, stored, count, target);
    for (i = 0; i < count; i++) db_value_release(db, &stored[i]);
    db_free(db, stored);
    db_free(db, elements);
    return status;
}

/* ---- the public view ----------------------------------------------- */

/* A collection as PostgreSQL's array text {...} (db_alloc'd): numbers
 * and Booleans (t, f) as they are, anything else in double quotes with "
 * and \ escaped; NULL unquoted. */
db_status_t db_collection_text(db_t *db, int type, const db_text_t *view, char **out, size_t *size)
{
    db_text_t text;
    db_type_t element;
    size_t offset, n, capacity, i;
    char buffer[DB_ELEMENT_BUFFER], number[32], *buf, *bigger;
    long integer;
    int valid, first, quote;
    element = (db_type_t)db_element_type(type);
    capacity = 64;
    buf = (char *)db_alloc(db, capacity);
    if (!buf) return db_alloc_error(db);
    n = 0;
    buf[n++] = '{';
    offset = 0;
    first = 1;
    while (db_collection_next(view, element, &offset, &valid, &integer, &text, buffer)) {
        const char *piece;
        size_t length;
        if (!valid) { piece = "NULL"; length = 4; quote = 0; }
        else if (element == DB_INTEGER || element == DB_BOOLEAN) {
            if (element == DB_BOOLEAN) { piece = integer ? "t" : "f"; length = 1; }
            else { sprintf(number, "%ld", integer); piece = number; length = strlen(number); }
            quote = 0;
        } else {
            piece = text.data;
            length = text.size;
            quote = element == DB_TEXT || element == DB_BINARY || element == DB_DATE || element == DB_TIME ||
                    element == DB_TIMESTAMP || element == DB_TIME_TZ || element == DB_TIMESTAMP_TZ ||
                    db_is_any_interval(element);
        }
        if (n + 2 * length + 8 > capacity) {
            while (n + 2 * length + 8 > capacity) capacity *= 2;
            bigger = (char *)db_alloc(db, capacity);
            if (!bigger) { db_free(db, buf); return db_alloc_error(db); }
            memcpy(bigger, buf, n);
            db_free(db, buf);
            buf = bigger;
        }
        if (!first) buf[n++] = ',';
        first = 0;
        if (quote) buf[n++] = '"';
        for (i = 0; i < length; i++) {
            if (quote && (piece[i] == '"' || piece[i] == '\\')) buf[n++] = '\\';
            buf[n++] = piece[i];
        }
        if (quote) buf[n++] = '"';
    }
    buf[n++] = '}';
    *out = buf;
    *size = n;
    return DB_OK;
}

/* ---- PostgreSQL's array text ---------------------------------------------- */

typedef struct pg_writer {
    char *out;
    size_t room, n;
} pg_writer_t;

static void pg_put(pg_writer_t *w, const char *s, size_t n)
{
    if (w->out && w->n < w->room) memcpy(w->out + w->n, s, n < w->room - w->n ? n : w->room - w->n);
    w->n += n;
}

/* An element is quoted when it is empty, NULL's spelling, or holds a
 * quote, a backslash, a brace, a comma or white space (array_out's). */
static int pg_needs_quotes(const char *s, size_t n)
{
    size_t i;
    if (!n || (n == 4 && (s[0] == 'N' || s[0] == 'n') && (s[1] == 'U' || s[1] == 'u') &&
               (s[2] == 'L' || s[2] == 'l') && (s[3] == 'L' || s[3] == 'l')))
        return 1;
    for (i = 0; i < n; i++)
        if (s[i] == '"' || s[i] == '\\' || s[i] == '{' || s[i] == '}' || s[i] == ',' || s[i] == ' ' ||
            s[i] == '\t' || s[i] == '\n' || s[i] == '\r' || s[i] == '\v' || s[i] == '\f')
            return 1;
    return 0;
}

static void pg_element(pg_writer_t *w, const char *s, size_t n)
{
    size_t i, from;
    if (!pg_needs_quotes(s, n)) {
        pg_put(w, s, n);
        return;
    }
    pg_put(w, "\"", 1);
    for (i = from = 0; i < n; i++)
        if (s[i] == '"' || s[i] == '\\') {
            pg_put(w, s + from, i - from);
            pg_put(w, "\\", 1);
            from = i;
        }
    pg_put(w, s + from, n - from);
    pg_put(w, "\"", 1);
}

static void pg_array(pg_writer_t *w, int type, const db_text_t *view)
{
    static const char hex[] = "0123456789abcdef";
    int element, valid, first;
    size_t offset;
    long integer;
    db_text_t text;
    char scratch[DB_ELEMENT_BUFFER];
    element = type >= DB_MULTISET ? type - DB_MULTISET : type - DB_ARRAY;
    pg_put(w, "{", 1);
    offset = 0;
    first = 1;
    while (db_collection_next(view, (db_type_t)element, &offset, &valid, &integer, &text, scratch)) {
        char number[32], interval[DB_INTERVAL_TEXT];
        if (!first) pg_put(w, ",", 1);
        first = 0;
        if (!valid) {
            pg_put(w, "NULL", 4);
            continue;
        }
        if (element >= DB_ARRAY) {
            pg_array(w, element, &text);
            continue;
        }
        switch (element) {
        case DB_INTEGER:
            sprintf(number, "%ld", integer);
            pg_put(w, number, strlen(number));
            break;
        case DB_BOOLEAN:
            pg_put(w, integer ? "t" : "f", 1);
            break;
        case DB_BINARY: {
            /* \x and hex digits; the backslash quotes it. */
            size_t i;
            pg_put(w, "\"\\\\x", 4);
            for (i = 0; i < text.size; i++) {
                pg_put(w, &hex[((const unsigned char *)text.data)[i] >> 4], 1);
                pg_put(w, &hex[((const unsigned char *)text.data)[i] & 15], 1);
            }
            pg_put(w, "\"", 1);
            break;
        }
        case DB_INTERVAL_YM: case DB_INTERVAL_DT:
            pg_element(w, interval, db_interval_pg_text(element, text.data, text.size, interval));
            break;
        case DB_JSONB: {
            size_t n;
            char *json;
            n = db_jsonb_view_text(&text, NULL, 0);
            json = (char *)malloc(n + 1);
            if (!json) {
                pg_put(w, "NULL", 4);
                break;
            }
            (void)db_jsonb_view_text(&text, json, n + 1);
            pg_element(w, json, n);
            free(json);
            break;
        }
        case DB_TIMESTAMP_TZ: case DB_TIME_TZ:
            /* +HH:00 as PostgreSQL writes it, +HH. */
            if (text.size >= 6 && (text.data[text.size - 6] == '+' || text.data[text.size - 6] == '-') &&
                text.data[text.size - 3] == ':' && text.data[text.size - 2] == '0' && text.data[text.size - 1] == '0')
                text.size -= 3;
            pg_element(w, text.data, text.size);
            break;
        default:
            pg_element(w, text.data, text.size);
        }
    }
    pg_put(w, "}", 1);
}

size_t db_array_pg_text(int type, const db_text_t *view, char *out, size_t room)
{
    pg_writer_t w;
    w.out = out;
    w.room = room;
    w.n = 0;
    pg_array(&w, type, view);
    return w.n;
}

size_t db_collection_size(const db_text_t *view)
{
    if (!view || view->size < 4) return 0;
    return (size_t)get32((const unsigned char *)view->data);
}

int db_collection_next(const db_text_t *view, db_type_t element_type, size_t *offset, int *valid,
                       long *integer, db_text_t *text, char buffer[DB_ELEMENT_BUFFER])
{
    const unsigned char *at, *end;
    db_value_t v;
    *valid = 0;
    *integer = 0;
    text->data = NULL;
    text->size = 0;
    if (!view || view->size < 4) return 0;
    if (*offset == 0) *offset = 4;
    if (*offset >= view->size) return 0;
    at = (const unsigned char *)view->data + *offset;
    end = (const unsigned char *)view->data + view->size;
    if (!get_element(&at, end, (int)element_type, &v)) return 0;
    *offset = (size_t)(at - (const unsigned char *)view->data);
    if (v.type == DB_NULL) return 1;
    *valid = 1;
    if (v.type == DB_INTEGER || v.type == DB_BOOLEAN) *integer = v.u.basic.integer;
    else if (db_is_string(v.type) || v.type == DB_JSONB) *text = v.u.basic.text;
    else {
        text->data = buffer;
        text->size = db_is_any_interval(v.type) ? db_format_interval(&v, buffer) :
                     db_is_temporal(v.type) ? db_format_temporal(&v, buffer) :
                     v.type == DB_DOUBLE ? db_format_double(v.u.real, buffer) : db_format_number(&v, buffer);
        buffer[text->size] = '\0';
    }
    return 1;
}
