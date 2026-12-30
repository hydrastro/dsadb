/* An Arrow stream's rows into a table (db_arrow_import, db_arrow.h), read
 * through Arrow's C stream interface a struct array at a time.
 *
 * The import is an INSERT ... SELECT whose source is a derived table of
 * the fields' own SQL types, as COPY ... FROM's source is (copy.c):
 * db_arrow_read fills it copy_rows rows at a time, each Arrow value as the
 * SQL value of its field's type, and the INSERT converts them to the
 * table's columns, its checks, defaults, triggers and keys applying as to
 * any insert. DB_ARROW_CREATE makes the table of those types first. The
 * whole import is one transaction, or a savepoint inside one: it inserts
 * every row or none.
 *
 *   bool BOOLEAN; int8, uint8, int16 SMALLINT; uint16, int32 INTEGER;
 *   uint32, int64 BIGINT; uint64 DECIMAL(20, 0); float16, float32 and
 *   float64 DOUBLE PRECISION (finite values only); utf8, large_utf8 and
 *   utf8_view TEXT; binary, large_binary, binary_view and
 *   fixed_size_binary BLOB; decimal32, 64, 128 and 256 (p, s)
 *   DECIMAL(p, s), 38 digits at most; date32 and date64 DATE; time32 and
 *   time64 TIME; timestamp TIMESTAMP, WITH TIME ZONE when it names a zone
 *   (its offset when the zone is one, UTC otherwise); duration INTERVAL
 *   DAY TO SECOND; interval_months INTERVAL YEAR TO MONTH;
 *   interval_day_time and month_day_nano PostgreSQL's INTERVAL; list,
 *   large_list and fixed_size_list of any of these an ARRAY; null TEXT;
 *   a dictionary as its values. Nanoseconds are cut to microseconds.
 *   Structs, maps, unions, list views, run-end encoding and lists of
 *   lists are refused (0A000). */
#include "internal.h"
#include "db_arrow.h"

#ifdef DB_ARROW

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EPOCH_DAY 719162L          /* 1970-01-01, counted from 0001-01-01. */
#define LAST_DAY 3652058L          /* 9999-12-31. */
#define MICROS_PER_DAY 86400000000L
#define MONTH_LIMIT 999999999L     /* An interval's months stay within (interval.c). */

enum {
    I_NULL, I_BOOL, I_INT, I_UINT, I_FLOAT, I_STRING, I_VIEW, I_FIXED, I_DECIMAL, I_DATE32, I_DATE64,
    I_TIME, I_TIMESTAMP, I_DURATION, I_MONTHS, I_DAY_TIME, I_MONTH_DAY_NANO, I_LIST
};

typedef struct field {
    int kind;
    int width;                     /* Bytes of a value; I_LIST: a fixed size list's values (0: offsets). */
    int large;                     /* I_STRING, I_LIST: 64-bit offsets. */
    int binary;                    /* I_STRING, I_VIEW, I_FIXED: octets, not UTF-8. */
    int unit;                      /* I_TIME, I_TIMESTAMP, I_DURATION: 0 s, 1 ms, 2 us, 3 ns. */
    int scale, shift;              /* I_DECIMAL: its scale, and a negative scale's places. */
    int zone;                      /* I_TIMESTAMP: minutes east, when zoned. */
    int zoned;
    int index, index_signed;       /* A dictionary's indexes: their bytes (0: not a dictionary). */
    struct field *child;           /* I_LIST: its elements. */
    char type[64];                 /* Its SQL type. */
} field_t;

typedef struct import_state {
    db_t *db;
    struct ArrowArrayStream *stream;
    field_t *fields;
    char **names;
    size_t width;
    struct ArrowArray chunk;       /* The struct array being read; release NULL when none. */
    long row;                      /* Its next row. */
    unsigned long total;           /* Rows read, for messages. */
    int done;
} import_state_t;

static int little(void)
{
    unsigned int one;
    one = 1;
    return *(unsigned char *)&one == 1;
}

/* ---- types -------------------------------------------------------------- */

static int integer_format(const char *f, int *width, int *is_signed)
{
    static const char codes[] = "cCsSiIlL";
    const char *at;
    if (!f[0] || f[1] || !(at = strchr(codes, f[0]))) return 0;
    *width = 1 << ((at - codes) / 2);
    *is_signed = (at - codes) % 2 == 0;
    return 1;
}

static const char *integer_type(int width, int is_signed)
{
    if (width <= 2 && (is_signed || width == 1)) return "SMALLINT";
    if (width <= 4 && (is_signed || width == 2)) return "INTEGER";
    if (is_signed || width == 4) return "BIGINT";
    return "DECIMAL(20, 0)";
}

static int unit_of(char c)
{
    return c == 's' ? 0 : c == 'm' ? 1 : c == 'u' ? 2 : c == 'n' ? 3 : -1;
}

/* "UTC" and its names, or "+HH:MM": minutes east; 0 for any other zone,
 * whose instants are kept in UTC. */
static int zone_minutes(const char *z)
{
    if ((z[0] == '+' || z[0] == '-') && z[1] >= '0' && z[1] <= '9' && z[2] >= '0' && z[2] <= '9' && z[3] == ':' &&
        z[4] >= '0' && z[4] <= '5' && z[5] >= '0' && z[5] <= '9' && !z[6]) {
        int m;
        m = ((z[1] - '0') * 10 + (z[2] - '0')) * 60 + (z[4] - '0') * 10 + (z[5] - '0');
        if (m <= DB_ZONE_LIMIT) return z[0] == '-' ? -m : m;
    }
    return 0;
}

static void free_field(field_t *f)
{
    if (f->child) {
        free_field(f->child);
        free(f->child);
        f->child = NULL;
    }
}

/* A field's kind and SQL type from its schema: 1, or 0 with why. */
static int read_format(const struct ArrowSchema *s, field_t *f, int depth, char *why)
{
    const struct ArrowSchema *values;
    const char *t;
    int width, is_signed;
    memset(f, 0, sizeof(*f));
    values = s;
    if (s->dictionary) {
        if (!s->format || !integer_format(s->format, &width, &is_signed)) {
            strcpy(why, "a dictionary whose indexes are not integers");
            return 0;
        }
        f->index = width;
        f->index_signed = is_signed;
        values = s->dictionary;
        if (values->dictionary) {
            strcpy(why, "a dictionary of dictionaries");
            return 0;
        }
    }
    t = values->format;
    if (!t) {
        strcpy(why, "a field without a format");
        return 0;
    }
    if (integer_format(t, &width, &is_signed)) {
        f->kind = is_signed ? I_INT : I_UINT;
        f->width = width;
        strcpy(f->type, integer_type(width, is_signed));
        return 1;
    }
    if (!strcmp(t, "n") || !strcmp(t, "b")) {
        f->kind = t[0] == 'n' ? I_NULL : I_BOOL;
        strcpy(f->type, t[0] == 'n' ? "TEXT" : "BOOLEAN");
        return 1;
    }
    if ((t[0] == 'e' || t[0] == 'f' || t[0] == 'g') && !t[1]) {
        f->kind = I_FLOAT;
        f->width = t[0] == 'e' ? 2 : t[0] == 'f' ? 4 : 8;
        strcpy(f->type, "DOUBLE PRECISION");
        return 1;
    }
    if ((t[0] == 'u' || t[0] == 'U' || t[0] == 'z' || t[0] == 'Z') && !t[1]) {
        f->kind = I_STRING;
        f->large = t[0] == 'U' || t[0] == 'Z';
        f->binary = t[0] == 'z' || t[0] == 'Z';
        strcpy(f->type, f->binary ? "BLOB" : "TEXT");
        return 1;
    }
    if (t[0] == 'v' && (t[1] == 'u' || t[1] == 'z') && !t[2]) {
        f->kind = I_VIEW;
        f->binary = t[1] == 'z';
        strcpy(f->type, f->binary ? "BLOB" : "TEXT");
        return 1;
    }
    if (t[0] == 'w' && t[1] == ':') {
        f->kind = I_FIXED;
        f->width = atoi(t + 2);
        f->binary = 1;
        strcpy(f->type, "BLOB");
        if (f->width < 0) {
            strcpy(why, "a fixed-size binary of negative size");
            return 0;
        }
        return 1;
    }
    if (t[0] == 'd' && t[1] == ':') {
        int precision, scale, bits, n, k;
        const char *comma;
        bits = 128;
        precision = atoi(t + 2);
        comma = strchr(t + 2, ',');
        if (!comma) {
            strcpy(why, "a decimal without a scale");
            return 0;
        }
        scale = atoi(comma + 1);
        comma = strchr(comma + 1, ',');
        if (comma) bits = atoi(comma + 1);
        if (bits != 32 && bits != 64 && bits != 128 && bits != 256) {
            strcpy(why, "a decimal of an unknown width");
            return 0;
        }
        f->kind = I_DECIMAL;
        f->width = bits / 8;
        /* A negative scale's places are zeros of the integer. */
        f->shift = scale < 0 ? -scale : 0;
        f->scale = scale < 0 ? 0 : scale;
        n = precision + f->shift;
        if (n < f->scale) n = f->scale;
        if (n > DB_PRECISION) n = DB_PRECISION;
        if (f->scale > DB_PRECISION || n < 1) {
            strcpy(why, "a decimal of more than 38 places");
            return 0;
        }
        k = sprintf(f->type, "DECIMAL(%d, %d)", n, f->scale);
        (void)k;
        return 1;
    }
    if (t[0] == 't' && t[1] == 'd' && (t[2] == 'D' || t[2] == 'm') && !t[3]) {
        f->kind = t[2] == 'D' ? I_DATE32 : I_DATE64;
        strcpy(f->type, "DATE");
        return 1;
    }
    if (t[0] == 't' && t[1] == 't' && unit_of(t[2]) >= 0 && !t[3]) {
        f->kind = I_TIME;
        f->unit = unit_of(t[2]);
        f->width = f->unit < 2 ? 4 : 8;
        strcpy(f->type, "TIME");
        return 1;
    }
    if (t[0] == 't' && t[1] == 's' && unit_of(t[2]) >= 0 && t[3] == ':') {
        f->kind = I_TIMESTAMP;
        f->unit = unit_of(t[2]);
        f->zoned = t[4] != '\0';
        f->zone = f->zoned ? zone_minutes(t + 4) : 0;
        strcpy(f->type, f->zoned ? "TIMESTAMP WITH TIME ZONE" : "TIMESTAMP");
        return 1;
    }
    if (t[0] == 't' && t[1] == 'D' && unit_of(t[2]) >= 0 && !t[3]) {
        f->kind = I_DURATION;
        f->unit = unit_of(t[2]);
        strcpy(f->type, "INTERVAL DAY TO SECOND");
        return 1;
    }
    if (t[0] == 't' && t[1] == 'i' && (t[2] == 'M' || t[2] == 'D' || t[2] == 'n') && !t[3]) {
        f->kind = t[2] == 'M' ? I_MONTHS : t[2] == 'D' ? I_DAY_TIME : I_MONTH_DAY_NANO;
        strcpy(f->type, t[2] == 'M' ? "INTERVAL YEAR TO MONTH" : "pg_catalog.interval");
        return 1;
    }
    if (t[0] == '+' && (((t[1] == 'l' || t[1] == 'L') && !t[2]) || (t[1] == 'w' && t[2] == ':'))) {
        if (depth) {
            strcpy(why, "a list of lists");
            return 0;
        }
        if (values->n_children != 1 || !values->children || !values->children[0]) {
            strcpy(why, "a list without its values");
            return 0;
        }
        f->kind = I_LIST;
        f->large = t[1] == 'L';
        if (t[1] == 'w') {
            f->width = atoi(t + 3);
            if (f->width < 0) {
                strcpy(why, "a fixed-size list of negative size");
                return 0;
            }
        }
        f->child = (field_t *)calloc(1, sizeof(*f->child));
        if (!f->child) {
            strcpy(why, "no memory");
            return 0;
        }
        if (!read_format(values->children[0], f->child, depth + 1, why)) return 0;
        if (f->child->kind == I_NULL) strcpy(f->child->type, "TEXT");
        sprintf(f->type, "%.50s ARRAY", f->child->type);
        return 1;
    }
    sprintf(why, "the Arrow type %.40s", t);
    return 0;
}

/* ---- values ------------------------------------------------------------- */

static int bit_at(const void *bits, long i)
{
    return (((const unsigned char *)bits)[i >> 3] >> (i & 7)) & 1;
}

static unsigned long unsigned_at(const unsigned char *p, int width)
{
    unsigned long v;
    int k;
    v = 0;
    if (little())
        for (k = width; k-- > 0;) v = v << 8 | p[k];
    else
        for (k = 0; k < width; k++) v = v << 8 | p[k];
    return v;
}

static long signed_at(const unsigned char *p, int width)
{
    unsigned long v;
    v = unsigned_at(p, width);
    if (width < 8 && ((v >> (8 * width - 1)) & 1)) v |= ~0UL << (8 * width);
    return (long)v;
}

static long floor_div(long a, long b)
{
    long q;
    q = a / b;
    if ((a % b) && ((a < 0) != (b < 0))) q--;
    return q;
}

static db_status_t value_error(db_t *db, const char *sqlstate, const char *text)
{
    return db_fail_state(db, sqlstate, DB_RANGE, 0, text);
}

/* A magnitude's digits as a number (base-100 pairs, low first). */
static void number_from(db_value_t *out, db_type_t type, unsigned long m, int negative, int scale)
{
    int i;
    db_value_clear(out);
    out->type = type;
    out->u.num.scale = (unsigned char)scale;
    for (i = 0; m; i++, m /= 100) out->u.num.pair[i] = (unsigned char)(m % 100);
    out->u.num.negative = (unsigned char)(negative && i);
}

/* A decimal's width bytes, two's complement in the machine's order, as a
 * number of scale places with shift zeros after its digits. */
static db_status_t decimal_value(db_t *db, const unsigned char *p, const field_t *f, db_value_t *out)
{
    unsigned long w[8], rem, cur, borrow;
    unsigned char digit[DB_PRECISION];
    int words, k, b, nd, negative, any;
    memset(w, 0, sizeof(w));
    words = f->width / 4;
    for (k = 0; k < words; k++) {
        for (b = 0; b < 4; b++)
            w[k] |= (unsigned long)p[little() ? 4 * k + b : f->width - 1 - (4 * k + b)] << (8 * b);
    }
    negative = (int)((w[words - 1] >> 31) & 1);
    if (negative) {
        /* The magnitude: the words negated. */
        borrow = 1;
        for (k = 0; k < words; k++) {
            w[k] = ((~w[k] & 0xFFFFFFFFUL) + borrow) & 0xFFFFFFFFUL;
            borrow = borrow && !w[k];
        }
    }
    for (nd = 0; nd < f->shift && nd < DB_PRECISION; nd++) digit[nd] = 0;
    for (;;) {
        any = 0;
        for (k = 0; k < words; k++) any |= w[k] != 0;
        if (!any) break;
        if (nd >= DB_PRECISION) return value_error(db, "22003", "numeric field overflow");
        for (rem = 0, k = words; k-- > 0;) {
            cur = (rem << 32) | w[k];
            w[k] = cur / 10;
            rem = cur % 10;
        }
        digit[nd++] = (unsigned char)rem;
    }
    if (nd <= f->shift) nd = 0;
    db_value_clear(out);
    out->type = DB_DECIMAL;
    out->u.num.scale = (unsigned char)f->scale;
    for (k = 0; k < nd; k++)
        out->u.num.pair[k / 2] = (unsigned char)(out->u.num.pair[k / 2] + digit[k] * (k % 2 ? 10 : 1));
    out->u.num.negative = (unsigned char)(negative && nd);
    return DB_OK;
}

/* Units of the field (0 s, 1 ms, 2 us, 3 ns) as microseconds; 0 past
 * limit (in microseconds). Nanoseconds go down, or toward zero. */
static int micros_of(long v, int unit, long limit, int toward_zero, long *out)
{
    static const long per[3] = {1000000L, 1000L, 1L};
    if (unit == 3) {
        *out = toward_zero ? v / 1000 : floor_div(v, 1000);
        return *out <= limit && *out >= -limit;
    }
    if (v > limit / per[unit] || v < -(limit / per[unit])) return 0;
    *out = v * per[unit];
    return 1;
}

static db_status_t timestamp_value(db_t *db, long micros, const field_t *f, db_value_t *out)
{
    long day, rest;
    day = floor_div(micros, MICROS_PER_DAY);
    rest = micros - day * MICROS_PER_DAY;
    day += EPOCH_DAY;
    if (day < 0 || day > LAST_DAY) return value_error(db, "22008", "timestamp out of range");
    db_value_clear(out);
    out->type = f->zoned ? DB_TIMESTAMP_TZ : DB_TIMESTAMP;
    out->u.temporal.day = day;
    out->u.temporal.second = rest / 1000000L;
    out->u.temporal.microsecond = rest % 1000000L;
    if (f->zoned) out->zone = (short)f->zone;
    return DB_OK;
}

/* Half precision as a double: 0 for an infinity or NaN. */
static int half_value(unsigned long h, double *out)
{
    int exponent;
    double m;
    exponent = (int)((h >> 10) & 31);
    if (exponent == 31) return 0;
    m = (double)(h & 1023);
    m = exponent ? (m + 1024.0) * (double)(1L << exponent) / 33554432.0 : m / 16777216.0;
    *out = h & 0x8000 ? -m : m;
    return 1;
}

static int finite(double d)
{
    return d - d == 0.0;
}

/* The bytes of a string, binary or view element. */
static int bytes_at(const struct ArrowArray *a, const field_t *f, long i, const char **data, size_t *size)
{
    if (f->kind == I_STRING) {
        long start, end;
        if (a->n_buffers < 3 || !a->buffers[1]) return 0;
        if (f->large) {
            start = signed_at((const unsigned char *)a->buffers[1] + 8 * i, 8);
            end = signed_at((const unsigned char *)a->buffers[1] + 8 * (i + 1), 8);
        } else {
            start = signed_at((const unsigned char *)a->buffers[1] + 4 * i, 4);
            end = signed_at((const unsigned char *)a->buffers[1] + 4 * (i + 1), 4);
        }
        if (start < 0 || end < start || (end > start && !a->buffers[2])) return 0;
        *data = end > start ? (const char *)a->buffers[2] + start : "";
        *size = (size_t)(end - start);
        return 1;
    }
    if (f->kind == I_FIXED) {
        if (a->n_buffers < 2 || (f->width && !a->buffers[1])) return 0;
        *data = f->width ? (const char *)a->buffers[1] + (size_t)f->width * (size_t)i : "";
        *size = (size_t)f->width;
        return 1;
    }
    {
        /* A view: its length, then its bytes inline (12 at most) or a
         * prefix, the variadic buffer's number and the offset in it. */
        const unsigned char *view;
        long length, buffer, offset;
        if (a->n_buffers < 3 || !a->buffers[1]) return 0;
        view = (const unsigned char *)a->buffers[1] + 16 * i;
        length = signed_at(view, 4);
        if (length < 0) return 0;
        if (length <= 12) {
            *data = (const char *)view + 4;
            *size = (size_t)length;
            return 1;
        }
        buffer = signed_at(view + 8, 4);
        offset = signed_at(view + 12, 4);
        if (buffer < 0 || offset < 0 || buffer >= a->n_buffers - 3 || !a->buffers[2 + buffer]) return 0;
        *data = (const char *)a->buffers[2 + buffer] + offset;
        *size = (size_t)length;
        return 1;
    }
}

static db_status_t malformed(db_t *db)
{
    return db_fail_state(db, "22000", DB_FORMAT, 0, "an Arrow array without the buffers its type needs");
}

/* Element i of array a (its offset applied by the caller), of field f, as
 * the SQL value of the field's type: borrowed text, which the caller
 * copies; a collection owned (*owned set). */
static db_status_t read_value(db_t *db, const struct ArrowArray *a, const field_t *f, const db_column_t *col, long i,
                              db_value_t *out, int *owned);

static db_status_t list_value(db_t *db, const struct ArrowArray *a, const field_t *f, const db_column_t *col, long i,
                              db_value_t *out)
{
    const struct ArrowArray *values;
    db_column_t element;
    db_value_t *items;
    long start, end, k;
    size_t count, limit;
    db_status_t status;
    int owned;
    if (a->n_children != 1 || !a->children || !a->children[0]) return malformed(db);
    values = a->children[0];
    if (f->width) {
        start = i * f->width;
        end = start + f->width;
    } else {
        if (a->n_buffers < 2 || !a->buffers[1]) return malformed(db);
        start = signed_at((const unsigned char *)a->buffers[1] + (f->large ? 8 : 4) * i, f->large ? 8 : 4);
        end = signed_at((const unsigned char *)a->buffers[1] + (f->large ? 8 : 4) * (i + 1), f->large ? 8 : 4);
    }
    if (start < 0 || end < start || end > values->length) return malformed(db);
    limit = col->cardinality ? (size_t)col->cardinality : (size_t)DB_MAX_CARDINALITY;
    if ((unsigned long)(end - start) > (unsigned long)limit)
        return db_fail(db, DB_CONSTRAINT, 0, "array data, right truncation");
    count = (size_t)(end - start);
    items = (db_value_t *)db_calloc(db, count ? count : 1, sizeof(*items));
    if (!items) return db_alloc_error(db);
    element = *col;
    element.type = (db_type_t)db_element_type(col->type);
    element.not_null = element.primary = element.has_default = element.clock_default = 0;
    element.domain = NULL;
    element.cardinality = 0;
    status = DB_OK;
    for (k = 0; k < (long)count && status == DB_OK; k++) {
        db_value_t v;
        owned = 0;
        status = read_value(db, values, f->child, &element, values->offset + start + k, &v, &owned);
        if (status == DB_OK) status = db_copy_cell(db, &element, &v, &items[k]);
    }
    if (status == DB_OK) status = db_collection_pack(db, NULL, col->type, items, count, out);
    for (k = 0; k < (long)count; k++) db_value_release(db, &items[k]);
    db_free(db, items);
    return status;
}

static db_status_t read_value(db_t *db, const struct ArrowArray *a, const field_t *f, const db_column_t *col, long i,
                              db_value_t *out, int *owned)
{
    const unsigned char *data;
    long v, micros;
    db_value_clear(out);
    if (f->kind == I_NULL) return DB_OK;
    if (a->null_count != 0 && a->n_buffers > 0 && a->buffers[0] && !bit_at(a->buffers[0], i)) return DB_OK;
    if (f->index) {
        /* A dictionary's index, then its value. */
        const struct ArrowArray *d;
        field_t values;
        if (a->n_buffers < 2 || !a->buffers[1] || !a->dictionary) return malformed(db);
        v = f->index_signed ? signed_at((const unsigned char *)a->buffers[1] + (size_t)f->index * (size_t)i, f->index)
                            : (long)unsigned_at((const unsigned char *)a->buffers[1] + (size_t)f->index * (size_t)i,
                                                f->index);
        d = a->dictionary;
        if (v < 0 || v >= d->length)
            return db_fail_state(db, "22000", DB_FORMAT, 0, "an Arrow dictionary index past its values");
        values = *f;
        values.index = 0;
        return read_value(db, d, &values, col, d->offset + v, out, owned);
    }
    if (f->kind == I_LIST) {
        *owned = 1;
        return list_value(db, a, f, col, i, out);
    }
    if (f->kind == I_STRING || f->kind == I_VIEW || f->kind == I_FIXED) {
        const char *bytes;
        size_t size, n;
        if (!bytes_at(a, f, i, &bytes, &size)) return malformed(db);
        out->type = f->binary ? DB_BINARY : DB_TEXT;
        out->u.basic.text.data = bytes;
        out->u.basic.text.size = size;
        if (!f->binary && !db_utf8_length(&out->u.basic.text, &n))
            return db_fail_state(db, "22021", DB_TYPE, 0, "invalid byte sequence for encoding UTF8");
        return DB_OK;
    }
    if (a->n_buffers < 2 || !a->buffers[1]) return malformed(db);
    data = (const unsigned char *)a->buffers[1];
    switch (f->kind) {
    case I_BOOL:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = bit_at(data, i);
        return DB_OK;
    case I_INT: case I_UINT:
        if (f->kind == I_INT) v = signed_at(data + (size_t)f->width * (size_t)i, f->width);
        else {
            unsigned long u;
            u = unsigned_at(data + (size_t)f->width * (size_t)i, f->width);
            if (f->width == 8) {
                number_from(out, DB_DECIMAL, u, 0, 0);
                return DB_OK;
            }
            v = (long)u;
        }
        if (f->width < 4 || (f->width == 4 && f->kind == I_INT)) {
            out->type = DB_INTEGER;
            out->u.basic.integer = v;
        } else number_from(out, DB_BIGINT, v < 0 ? 0UL - (unsigned long)v : (unsigned long)v, v < 0, 0);
        return DB_OK;
    case I_FLOAT: {
        double d;
        int ok;
        ok = 1;
        d = 0.0;
        if (f->width == 8) memcpy(&d, data + 8 * i, 8);
        else if (f->width == 4) {
            float x;
            memcpy(&x, data + 4 * i, 4);
            d = x;
        } else ok = half_value(unsigned_at(data + 2 * i, 2), &d);
        if (!ok || !finite(d))
            return value_error(db, "22003", "a DOUBLE PRECISION value is finite: not NaN nor infinite");
        out->type = DB_DOUBLE;
        out->u.real = d;
        return DB_OK;
    }
    case I_DECIMAL:
        return decimal_value(db, data + (size_t)f->width * (size_t)i, f, out);
    case I_DATE32: case I_DATE64:
        v = f->kind == I_DATE32 ? signed_at(data + 4 * i, 4) : floor_div(signed_at(data + 8 * i, 8), 86400000L);
        if (f->kind == I_DATE32 && (v >= 2147483647L || v <= -2147483647L)) {
            /* DuckDB's infinity and -infinity. */
            db_value_clear(out);
            out->type = DB_DATE;
            out->u.temporal.day = v > 0 ? DB_DAY_INFINITY : DB_DAY_NEG_INFINITY;
            return DB_OK;
        }
        if (v < -EPOCH_DAY || v > LAST_DAY - EPOCH_DAY) return value_error(db, "22008", "date out of range");
        out->type = DB_DATE;
        out->u.temporal.day = v + EPOCH_DAY;
        return DB_OK;
    case I_TIME:
        v = signed_at(data + (size_t)f->width * (size_t)i, f->width);
        if (!micros_of(v, f->unit, MICROS_PER_DAY, 0, &micros) || micros < 0 || micros >= MICROS_PER_DAY)
            return value_error(db, "22008", "time out of range");
        out->type = DB_TIME;
        out->u.temporal.second = micros / 1000000L;
        out->u.temporal.microsecond = micros % 1000000L;
        return DB_OK;
    case I_TIMESTAMP:
        v = signed_at(data + 8 * i, 8);
        if (v == LONG_MAX || v <= -LONG_MAX) {
            db_value_clear(out);
            out->type = f->zoned ? DB_TIMESTAMP_TZ : DB_TIMESTAMP;
            out->u.temporal.day = v > 0 ? DB_DAY_INFINITY : DB_DAY_NEG_INFINITY;
            return DB_OK;
        }
        if (!micros_of(signed_at(data + 8 * i, 8), f->unit, (LAST_DAY + 1) * MICROS_PER_DAY, 0, &micros))
            return value_error(db, "22008", "timestamp out of range");
        return timestamp_value(db, micros, f, out);
    case I_DURATION:
        /* Any 64-bit count of microseconds is within an interval's seconds. */
        if (!micros_of(signed_at(data + 8 * i, 8), f->unit, LONG_MAX, 1, &micros))
            return value_error(db, "22015", "interval field overflow");
        number_from(out, DB_INTERVAL_DT, micros < 0 ? 0UL - (unsigned long)micros : (unsigned long)micros,
                    micros < 0, 6);
        return DB_OK;
    case I_MONTHS:
        v = signed_at(data + 4 * i, 4);
        if (v > MONTH_LIMIT || v < -MONTH_LIMIT) return value_error(db, "22015", "interval field overflow");
        number_from(out, DB_INTERVAL_YM, v < 0 ? 0UL - (unsigned long)v : (unsigned long)v, v < 0, 0);
        return DB_OK;
    case I_DAY_TIME:
        out->type = DB_INTERVAL;
        out->u.pgi.days = signed_at(data + 8 * i, 4);
        out->u.pgi.micros = signed_at(data + 8 * i + 4, 4) * 1000L;
        return DB_OK;
    case I_MONTH_DAY_NANO:
        out->type = DB_INTERVAL;
        out->u.pgi.months = signed_at(data + 16 * i, 4);
        out->u.pgi.days = signed_at(data + 16 * i + 4, 4);
        out->u.pgi.micros = signed_at(data + 16 * i + 8, 8) / 1000;
        return DB_OK;
    }
    return malformed(db);
}

/* ---- reading ------------------------------------------------------------ */

static db_status_t stream_error(import_state_t *im, int code)
{
    char message[256];
    const char *e;
    e = im->stream->get_last_error ? im->stream->get_last_error(im->stream) : NULL;
    sprintf(message, "the Arrow stream failed: %.200s", e ? e : code == ENOMEM ? "no memory" : "an error");
    return db_fail_state(im->db, "58030", DB_IO, 0, message);
}

static db_status_t locate(import_state_t *im, db_status_t status, size_t column)
{
    char message[sizeof(im->db->error.message)];
    if (status == DB_NOMEM || status == DB_CANCELLED) return status;
    sprintf(message, "Arrow row %lu, column %.40s: %.120s", im->total + 1, im->names[column], im->db->error.message);
    db_error_retext(im->db, message);
    return status;
}

/* The next struct array with rows, or none: 1, 0 at the end. */
static int next_chunk(import_state_t *im, db_status_t *status)
{
    int code;
    for (;;) {
        if (im->chunk.release) im->chunk.release(&im->chunk);
        memset(&im->chunk, 0, sizeof(im->chunk));
        im->row = 0;
        if (im->done) return 0;
        code = im->stream->get_next(im->stream, &im->chunk);
        if (code) {
            memset(&im->chunk, 0, sizeof(im->chunk));
            *status = stream_error(im, code);
            return 0;
        }
        if (!im->chunk.release) {
            im->done = 1;
            return 0;
        }
        if ((size_t)im->chunk.n_children != im->width || (im->width && !im->chunk.children)) {
            *status = db_fail_state(im->db, "22000", DB_FORMAT, 0, "an Arrow chunk of another width than its schema");
            return 0;
        }
        if (im->chunk.length > 0) return 1;
    }
}

db_status_t db_arrow_read(db_stmt_t *s, db_derived_t *d)
{
    db_t *db;
    db_copy_t *c;
    db_table_t *t;
    import_state_t *im;
    db_row_slot_t slot;
    size_t width, i, rows;
    db_status_t status;
    int full;
    db = s->db;
    c = d->file;
    t = d->table;
    t->rows_in_blocks = 0;
    im = (import_state_t *)c->reader;
    width = ds_vec_size(&t->columns);
    rows = 0;
    full = 0;
    status = DB_OK;
    slot.stored = NULL;
    if (!im || width != im->width) status = db_fail(db, DB_STATE, 0, "the Arrow import lost its stream");
    while (status == DB_OK) {
        const struct ArrowArray *a;
        long at;
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        if (c->piece_rows && rows == c->piece_rows) {
            full = 1;
            break;
        }
        if ((!im->chunk.release || im->row >= im->chunk.length) && !next_chunk(im, &status)) break;
        if (t->last_id == DB_ROW_ID_MAX) { status = db_fail(db, DB_LIMIT, 0, "too many rows to import"); break; }
        slot.stored = (db_value_t *)db_calloc(db, width ? width : 1, sizeof(*slot.stored));
        if (!slot.stored) { status = db_alloc_error(db); break; }
        a = &im->chunk;
        at = a->offset + im->row;
        /* A null row of the struct array is null in every column. */
        if (!(a->null_count != 0 && a->n_buffers > 0 && a->buffers[0] && !bit_at(a->buffers[0], at)))
            for (i = 0; i < width && status == DB_OK; i++) {
                const struct ArrowArray *child;
                const db_column_t *col;
                db_value_t v;
                int owned;
                child = a->children[i];
                col = (const db_column_t *)ds_vec_at(&t->columns, i);
                owned = 0;
                if (!child || child->length < a->offset + a->length) status = malformed(db);
                else status = read_value(db, child, &im->fields[i], col, child->offset + at, &v, &owned);
                if (status == DB_OK) status = db_copy_cell(db, col, &v, &slot.stored[i]);
                if (owned) db_value_release(db, &v);
                if (status != DB_OK) status = locate(im, status, i);
            }
        if (status != DB_OK) break;
        slot.id = ++t->last_id;
        if (ds_vec_push(&t->rows, &slot) != DS_OK) { status = db_alloc_error(db); break; }
        slot.stored = NULL;
        im->row++;
        im->total++;
        rows++;
    }
    if (slot.stored) db_row_destroy(db, slot.stored, width);
    if (status != DB_OK || !full) db_arrow_close(db, c);
    else c->more = 1;
    if (status != DB_OK) return status;
    d->ready = 1;
    return DB_OK;
}

void db_arrow_close(db_t *db, db_copy_t *c)
{
    import_state_t *im;
    (void)db;
    c->more = 0;
    im = (import_state_t *)c->reader;
    if (!im) return;
    if (im->chunk.release) im->chunk.release(&im->chunk);
    memset(&im->chunk, 0, sizeof(im->chunk));
    im->done = 1;
}

/* ---- the import --------------------------------------------------------- */

/* A table's name as SQL names it: identifiers and quoted identifiers
 * joined by dots, nothing else. */
static int sql_name(const char *s)
{
    int parts;
    parts = 0;
    for (;;) {
        if (*s == '"') {
            for (s++; *s && !(s[0] == '"' && s[1] != '"'); s += s[0] == '"' ? 2 : 1) {}
            if (*s != '"') return 0;
            s++;
        } else {
            if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_' || (unsigned char)*s >= 128))
                return 0;
            while ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_' ||
                   *s == '$' || (unsigned char)*s >= 128)
                s++;
        }
        parts++;
        if (!*s) return parts <= 3;
        if (*s != '.') return 0;
        s++;
    }
}

static db_status_t run(db_t *db, const char *sql)
{
    return db_sql_run(db, sql, 0, NULL, NULL);
}

/* The statements that make the table and fill it: CREATE TABLE when
 * asked, then the INSERT whose source declares the fields' types. */
static db_status_t statements(db_t *db, const char *table, import_state_t *im, int create, db_sql_text_t *made,
                              db_sql_text_t *insert)
{
    size_t i;
    memset(made, 0, sizeof(*made));
    memset(insert, 0, sizeof(*insert));
    made->db = insert->db = db;
    if (create) {
        db_sql_put(made, "CREATE TABLE ");
        db_sql_put(made, table);
        db_sql_put(made, " (");
        for (i = 0; i < im->width; i++) {
            if (i) db_sql_put(made, ", ");
            db_sql_quoted(made, im->names[i], '"');
            db_sql_put(made, " ");
            db_sql_put(made, im->fields[i].type);
        }
        db_sql_put(made, ")");
    }
    db_sql_put(insert, "INSERT INTO ");
    db_sql_put(insert, table);
    db_sql_put(insert, " (");
    for (i = 0; i < im->width; i++) {
        if (i) db_sql_put(insert, ", ");
        db_sql_quoted(insert, im->names[i], '"');
    }
    /* As COPY, the stream's values for identity columns too. */
    db_sql_put(insert, ") OVERRIDING SYSTEM VALUE SELECT * FROM (SELECT ");
    for (i = 0; i < im->width; i++) {
        if (i) db_sql_put(insert, ", ");
        db_sql_put(insert, "CAST(NULL AS ");
        db_sql_put(insert, im->fields[i].type);
        db_sql_put(insert, ") AS ");
        db_sql_quoted(insert, im->names[i], '"');
    }
    /* OFFSET 0: a derived table the stream fills (plan.c, merge_view). */
    db_sql_put(insert, " WHERE FALSE OFFSET 0) AS \"dsadb arrow\"");
    if (made->failed || insert->failed) return db_alloc_error(db);
    return DB_OK;
}

/* The schema's fields and their names. */
static db_status_t fields_of(db_t *db, struct ArrowSchema *schema, import_state_t *im)
{
    char why[160], message[256];
    size_t i;
    if (!schema->format || strcmp(schema->format, "+s"))
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "an Arrow stream to import is of struct arrays");
    if (schema->n_children < 1 || !schema->children)
        return db_fail_state(db, "22000", DB_FORMAT, 0, "an Arrow stream without fields");
    if ((unsigned long)schema->n_children > (unsigned long)DB_MAX_COLUMNS)
        return db_fail(db, DB_LIMIT, 0, "an Arrow stream of more fields than a table has columns");
    im->width = (size_t)schema->n_children;
    im->fields = (field_t *)calloc(im->width, sizeof(*im->fields));
    im->names = (char **)calloc(im->width, sizeof(*im->names));
    if (!im->fields || !im->names) return db_alloc_error(db);
    for (i = 0; i < im->width; i++) {
        const struct ArrowSchema *child;
        const char *name;
        child = schema->children[i];
        if (!child) return db_fail_state(db, "22000", DB_FORMAT, 0, "an Arrow schema without a field");
        name = child->name && child->name[0] ? child->name : NULL;
        im->names[i] = (char *)malloc(name ? strlen(name) + 1 : 32);
        if (!im->names[i]) return db_alloc_error(db);
        if (name) strcpy(im->names[i], name);
        else sprintf(im->names[i], "column%lu", (unsigned long)i + 1);
        why[0] = '\0';
        if (!read_format(child, &im->fields[i], 0, why)) {
            sprintf(message, "Arrow field %.40s: %.160s is not supported", im->names[i], why);
            return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, message);
        }
    }
    return DB_OK;
}

static void state_free(import_state_t *im)
{
    size_t i;
    if (im->chunk.release) im->chunk.release(&im->chunk);
    for (i = 0; im->fields && i < im->width; i++) free_field(&im->fields[i]);
    for (i = 0; im->names && i < im->width; i++) free(im->names[i]);
    free(im->fields);
    free(im->names);
}

db_status_t db_arrow_import(db_t *db, const char *table, struct ArrowArrayStream *stream, int flags, size_t *rows)
{
    import_state_t im;
    struct ArrowSchema schema;
    db_sql_text_t made, insert;
    db_stmt_t *s;
    db_copy_t c;
    db_error_t saved;
    db_status_t status, undone;
    int code, implicit;
    if (rows) *rows = 0;
    if (!db) return DB_ERROR;
    if (!stream || !stream->release) return db_fail(db, DB_ERROR, 0, "no Arrow stream to import");
    memset(&im, 0, sizeof(im));
    memset(&made, 0, sizeof(made));
    memset(&insert, 0, sizeof(insert));
    im.db = db;
    im.stream = stream;
    status = DB_OK;
    if (!table || !sql_name(table))
        status = db_fail_state(db, "42602", DB_SYNTAX, 0, "an invalid table name to import into");
    memset(&schema, 0, sizeof(schema));
    if (status == DB_OK) {
        code = stream->get_schema(stream, &schema);
        if (code) {
            memset(&schema, 0, sizeof(schema));
            status = stream_error(&im, code);
        }
    }
    if (status == DB_OK) status = fields_of(db, &schema, &im);
    if (schema.release) schema.release(&schema);
    if (status == DB_OK) status = statements(db, table, &im, (flags & DB_ARROW_CREATE) != 0, &made, &insert);
    implicit = !db_in_transaction(db);
    if (status == DB_OK) status = run(db, implicit ? "BEGIN" : "SAVEPOINT \"dsadb arrow\"");
    if (status != DB_OK) goto done;
    if (made.data) status = run(db, made.data);
    s = NULL;
    if (status == DB_OK) status = db_prepare(db, insert.data, &s);
    if (status == DB_OK && (!s->insert_source || !s->insert_source->left_derived))
        status = db_fail(db, DB_STATE, 0, "the Arrow import could not make its source");
    if (status == DB_OK) {
        memset(&c, 0, sizeof(c));
        c.format = DB_COPY_ARROW;
        c.reader = &im;
        s->insert_source->left_derived->file = &c;
        status = db_execute(s);
        if (status == DB_OK && rows) *rows = db_changes(s);
        db_arrow_close(db, &c);
        s->insert_source->left_derived->file = NULL;
    }
    db_finalize(s);
    if (status == DB_OK) {
        status = run(db, implicit ? "COMMIT" : "RELEASE SAVEPOINT \"dsadb arrow\"");
        if (status == DB_OK) goto done;
    }
    /* Nothing of it stays: the error is the import's, not the undoing's. */
    saved = db->error;
    undone = run(db, implicit ? "ROLLBACK" : "ROLLBACK TO SAVEPOINT \"dsadb arrow\"");
    if (undone == DB_OK && !implicit) (void)run(db, "RELEASE SAVEPOINT \"dsadb arrow\"");
    db->error = saved;
    if (rows) *rows = 0;
done:
    db_free(db, made.data);
    db_free(db, insert.data);
    state_free(&im);
    if (stream->release) stream->release(stream);
    return status;
}

#else

db_status_t db_arrow_read(db_stmt_t *s, db_derived_t *d)
{
    (void)d;
    return db_fail(s->db, DB_UNSUPPORTED, 0, "Arrow needs a 64-bit long");
}

void db_arrow_close(db_t *db, db_copy_t *c)
{
    (void)db;
    c->more = 0;
}

#endif
