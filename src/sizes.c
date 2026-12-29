#include "internal.h"
#include "jsonb.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

/* PostgreSQL's sizes of values (pg_column_size) and its text of a byte
 * count (pg_size_pretty). A value's size is the bytes PostgreSQL would
 * give it: a fixed width, or a varlena's header and bytes, a 4-byte
 * header computed and a 1-byte one for at most 126 bytes stored in a
 * row; a NUMERIC's base-10000 digits; jsonb's and arrays' layouts with
 * their alignment. */

/* ---- numbers ------------------------------------------------------------- */

/* The digits of a decimal number written as [-]int[.frac][e[+-]exp]:
 * its base-10000 digit count, the weight of its first and its display
 * scale, as PostgreSQL's numeric keeps them. */
typedef struct numeric_shape {
    int digits, weight, scale;
} numeric_shape_t;

static void shape_of(const char *text, size_t n, numeric_shape_t *out)
{
    char d[256];
    size_t i, count, point, first, last;
    long exponent, start;
    int frac, sign;
    memset(out, 0, sizeof(*out));
    i = 0;
    if (i < n && (text[i] == '-' || text[i] == '+')) i++;
    count = 0;
    point = (size_t)-1;
    for (; i < n && ((text[i] >= '0' && text[i] <= '9') || text[i] == '.'); i++) {
        if (text[i] == '.') point = count;
        else if (count < sizeof(d)) d[count++] = text[i];
    }
    if (point == (size_t)-1) point = count;
    exponent = 0;
    if (i < n && (text[i] == 'e' || text[i] == 'E')) {
        sign = 1;
        i++;
        if (i < n && (text[i] == '-' || text[i] == '+')) sign = text[i++] == '-' ? -1 : 1;
        for (; i < n && text[i] >= '0' && text[i] <= '9' && exponent < 100000; i++)
            exponent = exponent * 10 + (text[i] - '0');
        exponent *= sign;
    }
    /* The digits d[0..count) with the point after `point` digits, moved
     * by the exponent: the scale is what lies after it. */
    frac = (int)((long)count - (long)point - exponent);
    out->scale = frac > 0 ? frac : 0;
    for (first = 0; first < count && d[first] == '0'; first++) {}
    if (first == count) return;
    for (last = count; last > first && d[last - 1] == '0'; last--) {}
    /* Place value of d[k]: 10^(point + exponent - 1 - k); a base-10000
     * digit covers four places, its weight floor(place / 4). */
    start = (long)point + exponent - 1 - (long)first;
    out->weight = (int)(start >= 0 ? start / 4 : -((-start + 3) / 4));
    {
        long end, low;
        end = (long)point + exponent - 1 - (long)(last - 1);
        low = end >= 0 ? end / 4 : -((-end + 3) / 4);
        out->digits = (int)((long)out->weight - low + 1);
    }
}

/* A NUMERIC's bytes after its varlena header: the short form's 2-byte
 * header where its scale and weight fit, else 4. */
static long numeric_bytes(const numeric_shape_t *shape)
{
    int brief;
    brief = shape->scale <= 63 && shape->weight >= -64 && shape->weight <= 63;
    return (brief ? 2 : 4) + 2L * shape->digits;
}

static long value_numeric(const db_value_t *v)
{
    char text[DB_PRECISION + 32];
    numeric_shape_t shape;
    if (v->type == DB_INTEGER) sprintf(text, "%ld", v->u.basic.integer);
    else db_format_number(v, text);
    shape_of(text, strlen(text), &shape);
    return numeric_bytes(&shape);
}

/* ---- jsonb ----------------------------------------------------------------- */

static long int_align(long at)
{
    return (at + 3) & ~3L;
}

/* PostgreSQL's jsonb layout of a container at `at` (bytes from the start
 * of the datum, whose 4-byte header counts): its 4-byte header, a 4-byte
 * entry per element (two per member), then keys, then values, numbers
 * and containers aligned to 4. Returns the end. */
static long container_end(const db_jsonb_t *c, long at, int depth)
{
    db_jsonb_t x;
    db_text_t key, text;
    numeric_shape_t shape;
    size_t i, n;
    int object, kind;
    object = db_jsonb_kind(c) == DB_JSONB_OBJECT;
    n = db_jsonb_count(c);
    at += 4 + 4L * (long)n * (object ? 2 : 1);
    if (object)
        for (i = 0; i < n; i++)
            if (db_jsonb_member_sorted(c, i, &key, &x)) at += (long)key.size;
    for (i = 0; i < n; i++) {
        if (object ? !db_jsonb_member_sorted(c, i, &key, &x) : !db_jsonb_element(c, i, &x)) continue;
        kind = db_jsonb_kind(&x);
        if (kind == DB_JSONB_STRING && db_jsonb_scalar(&x, &text)) at += (long)text.size;
        else if (kind == DB_JSONB_NUMBER && db_jsonb_scalar(&x, &text)) {
            shape_of(text.data, text.size, &shape);
            at = int_align(at) + 4 + numeric_bytes(&shape);
        } else if ((kind == DB_JSONB_ARRAY || kind == DB_JSONB_OBJECT) && depth < DB_JSONB_MAX_DEPTH)
            at = container_end(&x, int_align(at), depth + 1);
    }
    return at;
}

/* A document's bytes after its varlena header: a scalar is kept as a
 * one-element array (PostgreSQL's raw scalar). */
static long jsonb_bytes(const db_value_t *v)
{
    db_jsonb_t root;
    db_text_t text;
    numeric_shape_t shape;
    long at;
    int kind;
    db_jsonb_of(v, &root);
    kind = db_jsonb_kind(&root);
    if (kind == DB_JSONB_ARRAY || kind == DB_JSONB_OBJECT) return container_end(&root, 4, 0) - 4;
    at = 4 + 4 + 4;
    if (kind == DB_JSONB_STRING && db_jsonb_scalar(&root, &text)) at += (long)text.size;
    else if (kind == DB_JSONB_NUMBER && db_jsonb_scalar(&root, &text)) {
        shape_of(text.data, text.size, &shape);
        at = int_align(at) + 4 + numeric_bytes(&shape);
    }
    return at - 4;
}

/* ---- values -------------------------------------------------------------- */

/* A varlena of n bytes: a 1-byte header for at most 126 stored ones. */
static long varlena(long n, int stored)
{
    return stored && n <= 126 ? 1 + n : 4 + n;
}

/* A fixed-width type's width and alignment, or 0 for a varlena. */
static int fixed_width(int type, int *align)
{
    *align = 4;
    switch (type) {
    case DB_INTEGER: case DB_DATE: return 4;
    case DB_BOOLEAN: *align = 1; return 1;
    case DB_BIGINT: case DB_DOUBLE: case DB_TIME: case DB_TIMESTAMP: case DB_TIMESTAMP_TZ: *align = 8; return 8;
    case DB_TIME_TZ: *align = 8; return 12;
    case DB_INTERVAL: case DB_INTERVAL_YM: case DB_INTERVAL_DT: *align = 8; return 16;
    default: return 0;
    }
}

static long element_bytes(const db_value_t *v);

/* PostgreSQL's one-dimensional array: header, dimension, a NULL bitmap
 * when one is NULL (the elements then 8-aligned), each element padded to
 * its type's alignment. */
static long array_bytes(db_t *db, const db_value_t *v)
{
    db_value_t *elements;
    size_t count, i, nulls;
    long at, width;
    int align, element;
    if (db_collection_unpack(db, v, &elements, &count) != DB_OK) return (long)v->u.basic.text.size;
    if (!count) {
        db_free(db, elements);
        return 12;
    }
    element = db_element_type((int)v->type);
    for (i = nulls = 0; i < count; i++) nulls += elements[i].type == DB_NULL;
    at = 16 + 8;
    if (nulls) at = (at + (long)(count + 7) / 8 + 7) & ~7L;
    width = fixed_width(element, &align);
    if (width && align == 8) at = (at + 7) & ~7L;
    for (i = 0; i < count; i++) {
        if (elements[i].type == DB_NULL) continue;
        at += width ? width : element_bytes(&elements[i]);
        at = (at + align - 1) & ~(long)(align - 1);
    }
    db_free(db, elements);
    return at - 4;
}

/* A varlena element of an array: its 4-byte header and bytes. */
static long element_bytes(const db_value_t *v)
{
    if (v->type == DB_DECIMAL) return 4 + value_numeric(v);
    if (v->type == DB_JSONB) return 4 + jsonb_bytes(v);
    return 4 + (long)v->u.basic.text.size;
}

db_status_t db_pg_column_size(db_stmt_t *s, const db_value_t *v, int stored, db_value_t *out)
{
    long size;
    int align, width;
    db_value_clear(out);
    if (v->type == DB_NULL) return DB_OK;
    width = fixed_width((int)v->type, &align);
    if (width) size = width;
    else if (v->type == DB_DECIMAL) size = varlena(value_numeric(v), stored);
    else if (v->type == DB_JSONB) size = varlena(jsonb_bytes(v), stored);
    else if (db_is_collection(v->type)) size = varlena(array_bytes(s->db, v), stored);
    else size = varlena((long)v->u.basic.text.size, stored);
    out->type = DB_INTEGER;
    out->u.basic.integer = size;
    return DB_OK;
}

/* ---- pg_size_pretty ------------------------------------------------------ */

/* The count in bytes below 10240 of them, else in the largest of kB, MB,
 * GB, TB and PB that keeps it below 10240 of it, rounded half away from
 * zero: kept in half units (twice the count) until written. */
static void pretty_long(long size, char *out)
{
    static const char *const units[] = {"kB", "MB", "GB", "TB", "PB"};
    long half;
    unsigned long magnitude;
    int k;
    magnitude = size < 0 ? 0UL - (unsigned long)size : (unsigned long)size;
    if (magnitude < 10240UL) {
        sprintf(out, "%ld bytes", size);
        return;
    }
    for (k = 0; k < 5; k++) {
        /* size / 2^(10(k+1) - 1): the count in half units of unit k. */
        half = size / (long)(1UL << (10 * (k + 1) - 1));
        if (k == 4 || (half < 0 ? -half : half) < 20479) break;
    }
    sprintf(out, "%ld %s", (half + (half < 0 ? -1 : 1)) / 2, units[k]);
}

static double toward_zero(double x)
{
    return x < 0 ? ceil(x) : floor(x);
}

/* A NUMERIC's: its text below 10240 bytes, else as pretty_long, from
 * its double (the units keep at most a few significant digits). */
static void pretty_numeric(const db_value_t *v, char *out)
{
    static const char *const units[] = {"kB", "MB", "GB", "TB", "PB"};
    char text[DB_PRECISION + 8];
    double size, half;
    int k;
    db_format_number(v, text);
    size = db_to_double(v);
    if ((size < 0 ? -size : size) < 10240.0) {
        sprintf(out, "%s bytes", text);
        return;
    }
    half = 0;
    for (k = 0; k < 5; k++) {
        half = toward_zero(size / (double)(1UL << (10 * (k + 1) - 1)));
        if (k == 4 || (half < 0 ? -half : half) < 20479.0) break;
    }
    sprintf(out, "%.0f %s", toward_zero((half + (half < 0 ? -1.0 : 1.0)) / 2.0), units[k]);
}

db_status_t db_pg_size_pretty(db_stmt_t *s, const db_value_t *v, db_value_t *out)
{
    char text[DB_PRECISION + 32];
    long size;
    char *copy;
    size_t n;
    db_value_clear(out);
    if (v->type == DB_NULL) return DB_OK;
    if (v->type == DB_INTEGER) pretty_long(v->u.basic.integer, text);
    else if (v->type == DB_BIGINT && db_bigint_text_long(v, text, &size)) pretty_long(size, text);
    else pretty_numeric(v, text);
    n = strlen(text);
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, text, n + 1);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}
