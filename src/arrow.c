/* Results as Arrow (the C data interface and its stream): each chunk of
 * rows a struct array of the result's columns, in Arrow's own layouts, so
 * pyarrow, polars, pandas and DuckDB read them without converting a
 * value at a time.
 *
 *   INTEGER int32, BIGINT int64, BOOLEAN bool, DOUBLE float64,
 *   DECIMAL(p, s) decimal128(p, s), TEXT utf8, BINARY binary,
 *   DATE date32, TIME time64[us], TIMESTAMP timestamp[us],
 *   TIMESTAMP WITH TIME ZONE timestamp[us, UTC], INTERVAL DAY TO SECOND
 *   duration[us], INTERVAL YEAR TO MONTH month_day_nano (months only),
 *   PostgreSQL's INTERVAL month_day_nano, arrays and multisets
 *   list<element>, TIME WITH TIME ZONE utf8 (Arrow has no such type), a
 *   column of no known type null.
 *
 * The statement's vectors hold its numbers, datetimes and intervals as
 * the values themselves (DB_RAW_VALUES) and its DOUBLEs as reals while
 * the stream reads it, so they go into the arrays without text between;
 * a collection's elements come as their views.
 *
 * A chunk gathers the statement's batches until it holds chunk_rows rows
 * (65,536 by default) or its text passes 256 MiB. A decimal column whose
 * scale depends on its rows takes the largest scale of the first chunk;
 * a later value that would need more fails the stream (an array's
 * decimals too, at least at the scale its type declares). Arrow's buffers
 * are malloc'd and outlive the statement and the database; the stream
 * itself reads the statement, which must stay open until the stream is
 * released. */
#include "internal.h"
#include "db_arrow.h"

#ifdef DB_ARROW

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHUNK_ROWS 65536
#define CHUNK_TEXT (256UL << 20)
#define EPOCH_DAY 719162L          /* 1970-01-01, counted from 0001-01-01. */
#define MICROS_PER_DAY 86400000000L

enum {
    K_NULL, K_BOOL, K_INT32, K_INT64, K_DOUBLE, K_DECIMAL, K_DATE, K_TIME, K_TIMESTAMP, K_TIMESTAMP_UTC,
    K_DURATION, K_MONTHS, K_MONTH_DAY_NANO, K_UTF8, K_BINARY, K_LIST
};

typedef struct builder {
    int kind, type;                /* The Arrow layout; the column's db type. */
    int precision, scale;          /* K_DECIMAL. */
    int deferred;                  /* A decimal of rows' scales, as text until the first chunk ends. */
    size_t length, nulls;
    unsigned char *valid;          /* One bit per value, set when valid. */
    unsigned char *data;           /* Values, or the bytes of strings. */
    size_t size, capacity, valid_capacity;
    int *offsets;                  /* K_UTF8, K_BINARY, K_LIST: length + 1. */
    size_t offsets_capacity;
    struct builder *child;         /* K_LIST: the elements. */
} builder_t;

typedef struct stream_state {
    db_stmt_t *stmt;
    size_t width, chunk_rows;
    const db_batch_t *batch;       /* Remains valid until the next db_next. */
    size_t cursor;
    builder_t *columns;
    char **names;
    int typed;                     /* Kinds and decimal scales fixed. */
    int done;
    int pending;                   /* A chunk built for get_schema, not yet handed out. */
    int raw_before;                /* The statement's raw_doubles, given back at release. */
    struct ArrowArray chunk;
    char error[256];
} stream_state_t;

/* ---- building ----------------------------------------------------------- */

static int grow(void **p, size_t *capacity, size_t need, size_t unit)
{
    size_t n;
    void *q;
    if (need <= *capacity) return 1;
    n = *capacity ? *capacity : 64;
    while (n < need) {
        if (n > ((size_t)-1) / 2 / unit) return 0;
        n *= 2;
    }
    q = realloc(*p, n * unit);
    if (!q) return 0;
    *p = q;
    *capacity = n;
    return 1;
}

static void builder_free(builder_t *b)
{
    free(b->valid);
    free(b->data);
    free(b->offsets);
    if (b->child) {
        builder_free(b->child);
        free(b->child);
    }
    memset(b, 0, sizeof(*b));
}

/* The builder empty again, keeping its kind. */
static void builder_reset(builder_t *b)
{
    int kind, type, precision, scale;
    builder_t *child;
    kind = b->kind;
    type = b->type;
    precision = b->precision;
    scale = b->scale;
    child = b->child;
    b->child = NULL;
    builder_free(b);
    b->kind = kind;
    b->type = type;
    b->precision = precision;
    b->scale = scale;
    b->child = child;
    if (child) builder_reset(child);
}

static size_t width_of(int kind)
{
    switch (kind) {
    case K_INT32: case K_DATE: return 4;
    case K_INT64: case K_TIME: case K_TIMESTAMP: case K_TIMESTAMP_UTC: case K_DURATION: case K_DOUBLE: return 8;
    case K_MONTHS: case K_MONTH_DAY_NANO: case K_DECIMAL: return 16;
    default: return 0;
    }
}

/* Room for one more value; its validity bit set or cleared. */
static int next_slot(builder_t *b, int valid)
{
    size_t bytes;
    bytes = b->length / 8 + 1;
    if (!grow((void **)&b->valid, &b->valid_capacity, bytes, 1)) return 0;
    if (b->length % 8 == 0) b->valid[b->length / 8] = 0;
    if (valid) b->valid[b->length / 8] |= (unsigned char)(1 << (b->length % 8));
    else b->nulls++;
    if (b->kind == K_UTF8 || b->kind == K_BINARY || b->kind == K_LIST) {
        if (!grow((void **)&b->offsets, &b->offsets_capacity, b->length + 2, sizeof(int))) return 0;
        if (b->length == 0) b->offsets[0] = 0;
    }
    if (b->kind == K_BOOL) {
        if (!grow((void **)&b->data, &b->capacity, b->length / 8 + 1, 1)) return 0;
        if (b->length % 8 == 0) b->data[b->length / 8] = 0;
    } else if (width_of(b->kind)) {
        if (!grow((void **)&b->data, &b->capacity, (b->length + 1) * width_of(b->kind), 1)) return 0;
        memset(b->data + b->length * width_of(b->kind), 0, width_of(b->kind));
    }
    return 1;
}

/* ---- parsing views ------------------------------------------------------ */

static int digits(const char *s, size_t n, long *out)
{
    size_t i;
    *out = 0;
    if (!n) return 0;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        *out = *out * 10 + (s[i] - '0');
    }
    return 1;
}

/* Days from 0001-01-01 (day 0), proleptic Gregorian. */
static long ordinal(long y, long m, long d)
{
    static const int before[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    long days;
    int leap;
    leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    days = (y - 1) * 365 + (y - 1) / 4 - (y - 1) / 100 + (y - 1) / 400;
    return days + before[m - 1] + (m > 2 && leap) + d - 1;
}

/* "YYYY-MM-DD": days since 1970-01-01. */
static int view_date(const char *s, size_t n, long *out)
{
    long y, m, d;
    if (n != 10 || s[4] != '-' || s[7] != '-' || !digits(s, 4, &y) || !digits(s + 5, 2, &m) ||
        !digits(s + 8, 2, &d) || m < 1 || m > 12 || d < 1 || d > 31)
        return 0;
    *out = ordinal(y, m, d) - EPOCH_DAY;
    return 1;
}

/* "HH:MM:SS[.ffffff]": microseconds; *used the bytes read. */
static int view_time(const char *s, size_t n, long *out, size_t *used)
{
    long h, m, sec, fraction, scale;
    size_t i;
    if (n < 8 || s[2] != ':' || s[5] != ':' || !digits(s, 2, &h) || !digits(s + 3, 2, &m) ||
        !digits(s + 6, 2, &sec))
        return 0;
    fraction = 0;
    i = 8;
    if (i < n && s[i] == '.') {
        for (i++, scale = 100000; i < n && s[i] >= '0' && s[i] <= '9'; i++, scale /= 10)
            if (scale) fraction += (s[i] - '0') * scale;
    }
    *out = ((h * 60 + m) * 60 + sec) * 1000000L + fraction;
    *used = i;
    return 1;
}

/* "+HH:MM" or "-HH:MM": minutes east. */
static int view_zone(const char *s, size_t n, long *minutes)
{
    long h, m;
    if (n != 6 || (s[0] != '+' && s[0] != '-') || s[3] != ':' || !digits(s + 1, 2, &h) || !digits(s + 4, 2, &m))
        return 0;
    *minutes = (s[0] == '-' ? -1 : 1) * (h * 60 + m);
    return 1;
}

/* "YYYY-MM-DD HH:MM:SS[.ffffff][+HH:MM]": microseconds since the epoch,
 * in UTC when zoned. */
static int view_timestamp(const char *s, size_t n, int zoned, long *out)
{
    long day, micros, zone;
    size_t used;
    if (n < 19 || (s[10] != ' ' && s[10] != 'T') || !view_date(s, 10, &day) ||
        !view_time(s + 11, n - 11, &micros, &used))
        return 0;
    zone = 0;
    if (zoned && !view_zone(s + 11 + used, n - 11 - used, &zone)) return 0;
    if (!zoned && 11 + used != n) return 0;
    *out = day * MICROS_PER_DAY + micros - zone * 60000000L;
    return 1;
}

/* "[-]Y-M": months. */
static int view_months(const char *s, size_t n, long *out)
{
    size_t i;
    long y, m;
    int negative;
    negative = n && s[0] == '-';
    i = negative;
    for (y = 0; i < n && s[i] >= '0' && s[i] <= '9'; i++) y = y * 10 + (s[i] - '0');
    if (i >= n || s[i] != '-' || !digits(s + i + 1, n - i - 1, &m)) return 0;
    *out = (negative ? -1 : 1) * (y * 12 + m);
    return 1;
}

/* "[-][D ]HH:MM:SS[.ffffff]": microseconds. */
static int view_duration(const char *s, size_t n, long *out)
{
    size_t i, used;
    long days, micros;
    int negative;
    negative = n && s[0] == '-';
    i = negative;
    days = 0;
    if (memchr(s + i, ' ', n - i)) {
        for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
            if (days > 100000000L) return 0;
            days = days * 10 + (s[i] - '0');
        }
        if (i >= n || s[i] != ' ') return 0;
        i++;
    }
    if (!view_time(s + i, n - i, &micros, &used) || i + used != n) return 0;
    if (days > 100000000L) return 0;
    *out = (negative ? -1 : 1) * (days * MICROS_PER_DAY + micros);
    return 1;
}

/* A 128-bit two's-complement integer as four 32-bit words, low first. */
static void words_add_digit(unsigned long w[4], int digit)
{
    unsigned long carry;
    int i;
    carry = (unsigned long)digit;
    for (i = 0; i < 4; i++) {
        unsigned long lo, hi;
        lo = (w[i] & 0xFFFFUL) * 10 + carry;
        hi = (w[i] >> 16) * 10 + (lo >> 16);
        w[i] = ((hi & 0xFFFFUL) << 16) | (lo & 0xFFFFUL);
        carry = hi >> 16;
    }
}

static void words_negate(unsigned long w[4])
{
    int i, carry;
    carry = 1;
    for (i = 0; i < 4; i++) {
        w[i] = ((~w[i]) + (unsigned long)carry) & 0xFFFFFFFFUL;
        carry = carry && w[i] == 0;
    }
}

static int host_little(void)
{
    unsigned int one;
    one = 1;
    return *(unsigned char *)&one == 1;
}

/* A decimal view as an integer of scale digits after the point, its
 * digits at most precision. */
static int view_decimal(const char *s, size_t n, int precision, int scale, unsigned char out[16])
{
    unsigned long w[4];
    size_t i;
    int negative, after, point, count, k;
    memset(w, 0, sizeof(w));
    negative = n && s[0] == '-';
    i = negative || (n && s[0] == '+');
    point = after = count = 0;
    for (; i < n; i++) {
        if (s[i] == '.' && !point) {
            point = 1;
            continue;
        }
        if (s[i] < '0' || s[i] > '9') return 0;
        if (point) {
            if (after == scale) {
                if (s[i] != '0') return -1;
                continue;
            }
            after++;
        }
        if (count || s[i] != '0') count++;
        words_add_digit(w, s[i] - '0');
    }
    for (; after < scale; after++) {
        if (count) count++;
        words_add_digit(w, 0);
    }
    if (count > precision) return -1;
    if (negative) words_negate(w);
    for (k = 0; k < 16; k++) out[k] = (unsigned char)((w[k / 4] >> (8 * (k % 4))) & 255);
    if (!host_little()) {
        /* Arrow's buffers are in the machine's order. */
        for (k = 0; k < 8; k++) {
            unsigned char t;
            t = out[k];
            out[k] = out[15 - k];
            out[15 - k] = t;
        }
    }
    return 1;
}

/* Digits after the point of a decimal view. */
static int view_scale(const char *s, size_t n)
{
    const char *dot;
    dot = (const char *)memchr(s, '.', n);
    return dot ? (int)(n - (size_t)(dot - s) - 1) : 0;
}

/* ---- values -------------------------------------------------------------- */

/* A number (an INTEGER, or digits in base 100 low first with a scale) as
 * an integer of scale digits after the point, in four 32-bit words: 1,
 * 0 when a place past scale is not zero, -1 for more than precision
 * digits. */
static int number_words(const db_value_t *v, int precision, int scale, unsigned long w[4])
{
    unsigned char d[DB_PRECISION + 20];
    int n, k, own, count, negative;
    memset(w, 0, 4 * sizeof(*w));
    if (v->type != DB_INTEGER && v->u.num.scale <= scale) {
        /* Most numbers fit a long: their pairs at once. */
        static const unsigned long tens[19] = {
            1UL, 10UL, 100UL, 1000UL, 10000UL, 100000UL, 1000000UL, 10000000UL, 100000000UL, 1000000000UL,
            10000000000UL, 100000000000UL, 1000000000000UL, 10000000000000UL, 100000000000000UL,
            1000000000000000UL, 10000000000000000UL, 100000000000000000UL, 1000000000000000000UL};
        unsigned long m;
        for (k = DB_PRECISION / 2 - 1; k >= 0 && !v->u.num.pair[k]; k--) {}
        if (2 * (k + 1) + scale - v->u.num.scale <= 18) {
            for (m = 0; k >= 0; k--) m = m * 100 + v->u.num.pair[k];
            m *= tens[scale - v->u.num.scale];
            if (precision < 19 && m >= tens[precision]) return -1;
            w[0] = m & 0xFFFFFFFFUL;
            w[1] = m >> 32;
            if (v->u.num.negative) words_negate(w);
            return 1;
        }
    }
    if (v->type == DB_INTEGER) {
        unsigned long m;
        negative = v->u.basic.integer < 0;
        m = negative ? 0UL - (unsigned long)v->u.basic.integer : (unsigned long)v->u.basic.integer;
        for (n = 0; m; m /= 10) d[n++] = (unsigned char)(m % 10);
        own = 0;
    } else {
        negative = v->u.num.negative;
        own = v->u.num.scale;
        for (n = 0; n < DB_PRECISION; n++)
            d[n] = (unsigned char)(n % 2 ? v->u.num.pair[n / 2] / 10 : v->u.num.pair[n / 2] % 10);
        while (n && !d[n - 1]) n--;
    }
    for (k = 0; k < own - scale && k < n; k++)
        if (d[k]) return 0;
    count = 0;
    for (k = n; k-- > (own > scale ? own - scale : 0);) {
        if (count || d[k]) count++;
        words_add_digit(w, d[k]);
    }
    for (k = own; k < scale; k++) {
        if (count) count++;
        words_add_digit(w, 0);
    }
    if (count > precision) return -1;
    if (negative) words_negate(w);
    return 1;
}

/* Four words as Arrow's 16 bytes, in the machine's order. */
static void words_out(const unsigned long w[4], unsigned char out[16])
{
    int k;
    for (k = 0; k < 16; k++) out[k] = (unsigned char)((w[k / 4] >> (8 * (k % 4))) & 255);
    if (!host_little())
        for (k = 0; k < 8; k++) {
            unsigned char t;
            t = out[k];
            out[k] = out[15 - k];
            out[15 - k] = t;
        }
}

/* A number of scale digits after the point as a long. */
static int number_long(const db_value_t *v, int scale, long *out)
{
    unsigned long w[4];
    int negative;
    if (!scale && db_value_long(v, out)) return 1;
    if (number_words(v, 19, scale, w) != 1) return 0;
    negative = v->type == DB_INTEGER ? v->u.basic.integer < 0 : v->u.num.negative;
    if (negative) words_negate(w);
    if (w[2] || w[3] || w[1] > 0x7FFFFFFFUL) return 0;
    *out = (long)(w[0] | (w[1] << 32));
    if (negative) *out = -*out;
    return 1;
}

/* A value of the vector's own slot (DB_RAW_VALUES) as text. */
static size_t value_text(const db_value_t *v, char *out)
{
    if (db_is_temporal(v->type)) return db_format_temporal(v, out);
    if (db_is_any_interval(v->type)) return db_format_interval(v, out);
    if (v->type == DB_DOUBLE) return db_format_double(v->u.real, out);
    return db_format_number(v, out);
}

/* ---- appending values --------------------------------------------------- */

static int append(stream_state_t *x, builder_t *b, int valid, long integer, const db_text_t *text, const double *real);

static int put_bytes(builder_t *b, const char *data, size_t size)
{
    if (b->size + size > 0x7FFFFFFFUL) return 0;
    if (!grow((void **)&b->data, &b->capacity, b->size + size, 1)) return 0;
    if (size) memcpy(b->data + b->size, data, size);
    b->size += size;
    b->offsets[b->length + 1] = (int)b->size;
    return 1;
}

static int failure(stream_state_t *x, const char *message)
{
    size_t n;
    n = strlen(message);
    if (n >= sizeof(x->error)) n = sizeof(x->error) - 1;
    memcpy(x->error, message, n);
    x->error[n] = '\0';
    return 0;
}

static int append(stream_state_t *x, builder_t *b, int valid, long integer, const db_text_t *text, const double *real)
{
    unsigned char *slot;
    long v;
    db_value_t cell;
    const db_value_t *raw;
    char shown[DB_VALUE_TEXT];
    db_text_t view;
    if (!next_slot(b, valid)) return failure(x, "out of memory");
    slot = width_of(b->kind) ? b->data + b->length * width_of(b->kind) : NULL;
    if (!valid) {
        if (b->offsets) b->offsets[b->length + 1] = b->kind == K_LIST ? b->offsets[b->length] : (int)b->size;
        b->length++;
        return 1;
    }
    raw = NULL;
    if (text && text->size == DB_RAW_CELL) {
        /* The value itself (DB_RAW_VALUES). */
        memcpy(&cell, text->data, sizeof(cell));
        raw = &cell;
        if (b->kind == K_UTF8 || b->kind == K_BINARY) {
            /* A TIME WITH TIME ZONE, or a decimal until its scale is known. */
            view.size = value_text(raw, shown);
            view.data = shown;
            text = &view;
            raw = NULL;
        }
    }
    switch (b->kind) {
    case K_NULL:
        b->nulls++;
        break;
    case K_BOOL:
        if (integer) b->data[b->length / 8] |= (unsigned char)(1 << (b->length % 8));
        break;
    case K_INT32: {
        int i;
        i = (int)integer;
        memcpy(slot, &i, 4);
        break;
    }
    case K_INT64: {
        char buffer[48];
        size_t n;
        char *end;
        if (raw) {
            if (!number_long(raw, 0, &v)) return failure(x, "a BIGINT that is not a 64-bit integer");
            memcpy(slot, &v, 8);
            break;
        }
        n = text->size < sizeof(buffer) - 1 ? text->size : sizeof(buffer) - 1;
        memcpy(buffer, text->data, n);
        buffer[n] = '\0';
        errno = 0;
        v = strtol(buffer, &end, 10);
        if (errno || *end) return failure(x, "a BIGINT that is not a 64-bit integer");
        memcpy(slot, &v, 8);
        break;
    }
    case K_DOUBLE: {
        double d;
        if (real) d = *real;
        else if (raw) d = db_to_double(raw);
        else {
            char buffer[64];
            size_t n;
            n = text->size < sizeof(buffer) - 1 ? text->size : sizeof(buffer) - 1;
            memcpy(buffer, text->data, n);
            buffer[n] = '\0';
            d = strtod(buffer, NULL);
        }
        memcpy(slot, &d, 8);
        break;
    }
    case K_DECIMAL: {
        int r;
        if (raw) {
            unsigned long w[4];
            r = number_words(raw, b->precision, b->scale, w);
            if (r) words_out(w, slot);
            else r = -1;
        } else r = view_decimal(text->data, text->size, b->precision, b->scale, slot);
        if (r < 0) return failure(x, "a decimal with more digits than the first chunk's; CAST the column");
        if (!r) return failure(x, "an unreadable decimal");
        break;
    }
    case K_DATE: {
        int i;
        /* Infinity and -infinity as DuckDB's dates keep them. */
        if (raw && db_infinite(raw)) v = raw->u.temporal.day < 0 ? -2147483647L : 2147483647L;
        else if (raw) v = raw->u.temporal.day - EPOCH_DAY;
        else if (!view_date(text->data, text->size, &v)) return failure(x, "an unreadable date");
        i = (int)v;
        memcpy(slot, &i, 4);
        break;
    }
    case K_TIME: {
        size_t used;
        if (raw) v = raw->u.temporal.second * 1000000L + raw->u.temporal.microsecond;
        else if (!view_time(text->data, text->size, &v, &used) || used != text->size)
            return failure(x, "an unreadable time");
        memcpy(slot, &v, 8);
        break;
    }
    case K_TIMESTAMP: case K_TIMESTAMP_UTC:
        /* A zoned value's own instant is in UTC; infinity is the
         * greatest count and -infinity its negation, as in DuckDB. */
        if (raw && db_infinite(raw)) v = raw->u.temporal.day < 0 ? -LONG_MAX : LONG_MAX;
        else if (raw)
            v = (raw->u.temporal.day - EPOCH_DAY) * MICROS_PER_DAY + raw->u.temporal.second * 1000000L +
                raw->u.temporal.microsecond;
        else if (!view_timestamp(text->data, text->size, b->kind == K_TIMESTAMP_UTC, &v))
            return failure(x, "an unreadable timestamp");
        memcpy(slot, &v, 8);
        break;
    case K_DURATION:
        /* Seconds, as a number: microseconds. */
        if (raw) {
            if (!number_long(raw, 6, &v)) return failure(x, "an interval past Arrow's microseconds");
        } else if (!view_duration(text->data, text->size, &v)) return failure(x, "an unreadable interval");
        memcpy(slot, &v, 8);
        break;
    case K_MONTHS: {
        int months;
        if (raw) {
            if (!number_long(raw, 0, &v) || v > 0x7FFFFFFFL || v < -0x7FFFFFFFL)
                return failure(x, "an interval past Arrow's months");
        } else if (!view_months(text->data, text->size, &v)) return failure(x, "an unreadable interval");
        months = (int)v;
        memcpy(slot, &months, 4);    /* Then days and nanoseconds, zero. */
        break;
    }
    case K_MONTH_DAY_NANO: {
        int part;
        if (!raw) {
            /* An element's view. */
            if (db_pgi_parse(x->stmt->db, text->data, text->size, 0, 6, 0, &cell) != DB_OK)
                return failure(x, "an unreadable interval");
            raw = &cell;
        }
        if (raw->u.pgi.months > 0x7FFFFFFFL || raw->u.pgi.months < -0x7FFFFFFFL ||
            raw->u.pgi.days > 0x7FFFFFFFL || raw->u.pgi.days < -0x7FFFFFFFL ||
            raw->u.pgi.micros > LONG_MAX / 1000 || raw->u.pgi.micros < -(LONG_MAX / 1000))
            return failure(x, "an interval past Arrow's month_day_nano");
        part = (int)raw->u.pgi.months;
        memcpy(slot, &part, 4);
        part = (int)raw->u.pgi.days;
        memcpy(slot + 4, &part, 4);
        v = raw->u.pgi.micros * 1000;
        memcpy(slot + 8, &v, 8);
        break;
    }
    case K_UTF8: case K_BINARY:
        if (b->type == DB_JSONB || b->type == DB_RECORD) {
            /* A document as its JSON text, a composite value as its text. */
            size_t n;
            char *json;
            int put;
            n = b->type == DB_RECORD ? db_record_pg_text(text, NULL, 0) : db_jsonb_view_text(text, NULL, 0);
            json = (char *)malloc(n + 1);
            if (!json) return failure(x, "no memory");
            if (b->type == DB_RECORD) (void)db_record_pg_text(text, json, n);
            else (void)db_jsonb_view_text(text, json, n);
            put = put_bytes(b, json, n);
            free(json);
            if (!put) return failure(x, "a chunk's text passed 2 GiB, or no memory");
            break;
        }
        if (!put_bytes(b, text->data, text->size)) return failure(x, "a chunk's text passed 2 GiB, or no memory");
        break;
    case K_LIST: {
        size_t offset;
        int element_valid;
        long element;
        db_text_t element_text;
        char buffer[DB_ELEMENT_BUFFER];
        offset = 0;
        while (db_collection_next(text, (db_type_t)db_element_type(b->type), &offset, &element_valid, &element,
                                  &element_text, buffer)) {
            if (!append(x, b->child, element_valid, element, &element_text, NULL)) return 0;
            if (b->child->length > 0x7FFFFFFFUL) return failure(x, "a chunk's elements passed 2^31");
        }
        b->offsets[b->length + 1] = (int)b->child->length;
        break;
    }
    }
    b->length++;
    return 1;
}

/* ---- kinds and formats -------------------------------------------------- */

static int kind_of(int type)
{
    if (db_is_collection(type)) return K_LIST;
    switch (type) {
    case DB_BOOLEAN: return K_BOOL;
    case DB_INTEGER: return K_INT32;
    case DB_BIGINT: return K_INT64;
    case DB_DOUBLE: return K_DOUBLE;
    case DB_DECIMAL: return K_DECIMAL;
    case DB_DATE: return K_DATE;
    case DB_TIME: return K_TIME;
    case DB_TIMESTAMP: return K_TIMESTAMP;
    case DB_TIMESTAMP_TZ: return K_TIMESTAMP_UTC;
    case DB_INTERVAL_DT: return K_DURATION;
    case DB_INTERVAL_YM: return K_MONTHS;
    case DB_INTERVAL: return K_MONTH_DAY_NANO;
    case DB_TEXT: case DB_TIME_TZ: case DB_JSONB: case DB_RECORD: return K_UTF8;
    case DB_BINARY: return K_BINARY;
    default: return K_NULL;
    }
}

static int setup(builder_t *b, int type, int precision, int scale)
{
    memset(b, 0, sizeof(*b));
    b->type = type;
    b->kind = kind_of(type);
    b->precision = precision > 0 && precision <= 38 ? precision : 38;
    b->scale = scale;
    if (b->kind == K_LIST) {
        b->child = (builder_t *)malloc(sizeof(builder_t));
        if (!b->child) return 0;
        /* Decimals as text until the first chunk shows their scale. */
        if (!setup(b->child, db_element_type(type), precision, scale)) return 0;
        if (b->child->kind == K_DECIMAL) b->child->deferred = precision > 0 ? 2 : 1;
        if (b->child->kind == K_LIST || b->child->kind == K_DECIMAL) b->child->kind = K_UTF8;
    }
    return 1;
}

static const char *format_of(const builder_t *b, char *buffer)
{
    switch (b->kind) {
    case K_BOOL: return "b";
    case K_INT32: return "i";
    case K_INT64: return "l";
    case K_DOUBLE: return "g";
    case K_DECIMAL:
        sprintf(buffer, "d:%d,%d", b->precision, b->scale);
        return buffer;
    case K_DATE: return "tdD";
    case K_TIME: return "ttu";
    case K_TIMESTAMP: return "tsu:";
    case K_TIMESTAMP_UTC: return "tsu:UTC";
    case K_DURATION: return "tDu";
    case K_MONTHS: case K_MONTH_DAY_NANO: return "tin";
    case K_UTF8: return "u";
    case K_BINARY: return "z";
    case K_LIST: return "+l";
    default: return "n";
    }
}

/* ---- schemas ------------------------------------------------------------ */

typedef struct schema_holder {
    char *format, *name;
    struct ArrowSchema **children;
    long count;
} schema_holder_t;

static void schema_release(struct ArrowSchema *s)
{
    schema_holder_t *h;
    long i;
    if (!s->release) return;
    h = (schema_holder_t *)s->private_data;
    for (i = 0; h && i < h->count; i++) {
        if (h->children[i]->release) h->children[i]->release(h->children[i]);
        free(h->children[i]);
    }
    if (h) {
        free(h->children);
        free(h->format);
        free(h->name);
        free(h);
    }
    s->release = NULL;
}

static char *copy_text(const char *s)
{
    char *c;
    c = (char *)malloc(strlen(s) + 1);
    if (c) strcpy(c, s);
    return c;
}

static int schema_make(struct ArrowSchema *s, const char *format, const char *name, long children)
{
    schema_holder_t *h;
    memset(s, 0, sizeof(*s));
    h = (schema_holder_t *)calloc(1, sizeof(*h));
    if (!h) return 0;
    s->private_data = h;
    s->release = schema_release;
    h->format = copy_text(format);
    h->name = copy_text(name ? name : "");
    if (children) h->children = (struct ArrowSchema **)calloc((size_t)children, sizeof(*h->children));
    if (!h->format || !h->name || (children && !h->children)) return 0;
    s->format = h->format;
    s->name = h->name;
    s->flags = ARROW_FLAG_NULLABLE;
    s->children = h->children;
    return 1;
}

static int schema_child(struct ArrowSchema *parent, long i, const builder_t *b, const char *name)
{
    schema_holder_t *h;
    struct ArrowSchema *c;
    char buffer[32];
    h = (schema_holder_t *)parent->private_data;
    c = (struct ArrowSchema *)calloc(1, sizeof(*c));
    if (!c) return 0;
    h->children[i] = c;
    h->count = i + 1;
    parent->n_children = i + 1;
    if (!schema_make(c, format_of(b, buffer), name, b->kind == K_LIST)) return 0;
    if (b->kind == K_LIST) return schema_child(c, 0, b->child, "item");
    return 1;
}

/* ---- arrays ------------------------------------------------------------- */

typedef struct array_holder {
    const void *buffers[3];
    void *owned[3];
    struct ArrowArray **children;
    long count;
} array_holder_t;

static void array_release(struct ArrowArray *a)
{
    array_holder_t *h;
    long i;
    if (!a->release) return;
    h = (array_holder_t *)a->private_data;
    if (h) {
        for (i = 0; i < h->count; i++) {
            if (h->children[i]->release) h->children[i]->release(h->children[i]);
            free(h->children[i]);
        }
        free(h->children);
        for (i = 0; i < 3; i++) free(h->owned[i]);
        free(h);
    }
    a->release = NULL;
}

/* The builder's values as an array, its buffers handed over (the builder
 * keeps its kind, empty). */
static int array_make(struct ArrowArray *a, builder_t *b)
{
    array_holder_t *h;
    memset(a, 0, sizeof(*a));
    h = (array_holder_t *)calloc(1, sizeof(*h));
    if (!h) return 0;
    a->private_data = h;
    a->release = array_release;
    a->buffers = h->buffers;
    a->length = (long)b->length;
    a->null_count = (long)b->nulls;
    if (b->kind == K_NULL) {
        a->n_buffers = 0;
        a->null_count = (long)b->length;
        free(b->valid);
        b->valid = NULL;
        return 1;
    }
    /* Validity, only when a value is NULL. */
    if (b->nulls) {
        h->owned[0] = b->valid;
        h->buffers[0] = b->valid;
    } else free(b->valid);
    b->valid = NULL;
    b->valid_capacity = 0;
    if (b->kind == K_UTF8 || b->kind == K_BINARY || b->kind == K_LIST) {
        if (!b->offsets) {
            b->offsets = (int *)calloc(1, sizeof(int));
            if (!b->offsets) return 0;
        }
        h->owned[1] = b->offsets;
        h->buffers[1] = b->offsets;
        b->offsets = NULL;
        b->offsets_capacity = 0;
        if (b->kind == K_LIST) {
            a->n_buffers = 2;
            h->children = (struct ArrowArray **)calloc(1, sizeof(*h->children));
            if (!h->children) return 0;
            h->children[0] = (struct ArrowArray *)calloc(1, sizeof(struct ArrowArray));
            if (!h->children[0]) return 0;
            h->count = 1;
            a->n_children = 1;
            a->children = h->children;
            return array_make(h->children[0], b->child);
        }
        a->n_buffers = 3;
    } else a->n_buffers = 2;
    if (!b->data) {
        b->data = (unsigned char *)calloc(1, 16);
        if (!b->data) return 0;
    }
    h->owned[a->n_buffers - 1] = b->data;
    h->buffers[a->n_buffers - 1] = b->data;
    b->data = NULL;
    b->size = b->capacity = 0;
    b->length = b->nulls = 0;
    return 1;
}

/* ---- the stream --------------------------------------------------------- */

static int fail_status(stream_state_t *x)
{
    const db_error_t *e;
    e = db_last_error(x->stmt->db);
    if (!x->error[0]) failure(x, e && e->message[0] ? e->message : "the statement failed");
    return EIO;
}

/* Kinds from the statement, decimal scales from it or the first batch. */
static int types_from(stream_state_t *x, const db_batch_t *batch)
{
    size_t i, r;
    for (i = 0; i < x->width; i++) {
        db_type_t type;
        int precision, scale, fixed;
        type = db_column_type(x->stmt, i);
        if (batch && batch->columns[i].type != DB_NULL) type = batch->columns[i].type;
        precision = 38;
        scale = 0;
        fixed = 0;
        if (db_base_type(type) == DB_DECIMAL) fixed = db_result_decimal(x->stmt, i, &precision, &scale);
        /* An array's decimals of no one scale go as text. */
        if (db_is_collection(type) && !fixed) precision = 0;
        if (!setup(&x->columns[i], type, precision, scale)) return failure(x, "out of memory");
        if (type == DB_DECIMAL && !fixed) {
            /* Text until the first chunk shows the largest scale. */
            x->columns[i].kind = K_UTF8;
            x->columns[i].deferred = 1;
            x->columns[i].precision = 38;
        }
    }
    (void)r;
    x->typed = 1;
    return 1;
}

/* The first chunk's decimals kept as text, at the largest scale they
 * show, from now on. */
static int settle_decimals(stream_state_t *x, builder_t *b)
{
    builder_t d;
    size_t r;
    int scale, precision, digits;
    /* deferred 2: an array's, at least at the scale and precision its
     * type gives (an array constructor's elements keep their own). */
    scale = b->deferred == 2 ? b->scale : 0;
    digits = 0;
    for (r = 0; r < b->length; r++)
        if (b->valid[r / 8] & (1 << (r % 8))) {
            const char *s;
            size_t n, i;
            int k, d;
            s = (const char *)b->data + b->offsets[r];
            n = (size_t)(b->offsets[r + 1] - b->offsets[r]);
            k = view_scale(s, n);
            for (d = 0, i = 0; i < n; i++) d += s[i] >= '0' && s[i] <= '9';
            if (k > scale) scale = k;
            if (d - k > digits) digits = d - k;
        }
    if (scale > 38) return failure(x, "a decimal of more than 38 places");
    precision = 38;
    if (b->deferred == 2) {
        precision = digits + scale > b->precision ? digits + scale : b->precision;
        if (precision > 38) precision = 38;
    }
    if (!setup(&d, DB_DECIMAL, precision, scale)) return failure(x, "out of memory");
    for (r = 0; r < b->length; r++) {
        db_text_t t;
        int valid;
        valid = (b->valid[r / 8] & (1 << (r % 8))) != 0;
        t.data = b->data ? (const char *)b->data + b->offsets[r] : "";
        t.size = (size_t)(b->offsets[r + 1] - b->offsets[r]);
        if (!append(x, &d, valid, 0, &t, NULL)) {
            builder_free(&d);
            return 0;
        }
    }
    builder_free(b);
    *b = d;
    return 1;
}

static int settle(stream_state_t *x)
{
    size_t i;
    for (i = 0; i < x->width; i++) {
        builder_t *b;
        b = &x->columns[i];
        if (b->deferred && !settle_decimals(x, b)) return 0;
        if (b->kind == K_LIST && b->child && b->child->deferred && !settle_decimals(x, b->child)) return 0;
    }
    return 1;
}

/* One chunk: batches until chunk_rows rows or the text limit. */
static int build_chunk(stream_state_t *x, struct ArrowArray *out, int *empty)
{
    const db_batch_t *batch;
    db_status_t status;
    size_t rows, i, r, text, take;
    array_holder_t *h;
    rows = text = 0;
    *empty = 0;
    while (!x->done && rows < x->chunk_rows && text < CHUNK_TEXT) {
        /* A caller can request a smaller chunk than the SQL batch.
         * Drain that batch before fetching again, including after a
         * schema request has prefetched the first chunk. */
        if (!x->batch || x->cursor == x->batch->row_count) {
            status = db_next(x->stmt, &batch);
            if (status == DB_DONE) {
                x->done = 1;
                x->batch = NULL;
                break;
            }
            if (status != DB_ROW) return fail_status(x);
            if (batch->column_count != x->width) return failure(x, "a batch of another width"), EIO;
            if (!x->typed && !types_from(x, batch)) return EIO;
            x->batch = batch;
            x->cursor = 0;
        }
        batch = x->batch;
        take = batch->row_count - x->cursor;
        if (take > x->chunk_rows - rows) take = x->chunk_rows - rows;
        for (i = 0; i < x->width; i++) {
            const db_vector_t *v;
            v = &batch->columns[i];
            for (r = x->cursor; r < x->cursor + take; r++) {
                if (!append(x, &x->columns[i], v->valid[r] != 0, v->integers ? v->integers[r] : 0,
                            v->texts ? &v->texts[r] : NULL, v->reals ? &v->reals[r] : NULL))
                    return EIO;
            }
        }
        rows += take;
        x->cursor += take;
        for (i = 0, text = 0; i < x->width; i++)
            text += x->columns[i].size + (x->columns[i].child ? x->columns[i].child->size : 0);
    }
    if (!x->typed && !types_from(x, NULL)) return EIO;
    if (!settle(x)) return EIO;
    if (!rows) {
        *empty = 1;
        return 0;
    }
    memset(out, 0, sizeof(*out));
    h = (array_holder_t *)calloc(1, sizeof(*h));
    if (!h) return failure(x, "out of memory"), ENOMEM;
    out->private_data = h;
    out->release = array_release;
    out->buffers = h->buffers;
    out->length = (long)rows;
    out->n_buffers = 1;
    h->children = (struct ArrowArray **)calloc(x->width ? x->width : 1, sizeof(*h->children));
    if (!h->children) {
        array_release(out);
        return failure(x, "out of memory"), ENOMEM;
    }
    out->children = h->children;
    for (i = 0; i < x->width; i++) {
        h->children[i] = (struct ArrowArray *)calloc(1, sizeof(struct ArrowArray));
        if (!h->children[i]) break;
        h->count = (long)i + 1;
        out->n_children = (long)i + 1;
        if (!array_make(h->children[i], &x->columns[i])) break;
        builder_reset(&x->columns[i]);
    }
    if (i < x->width) {
        array_release(out);
        return failure(x, "out of memory"), ENOMEM;
    }
    return 0;
}

static int get_schema(struct ArrowArrayStream *s, struct ArrowSchema *out)
{
    stream_state_t *x;
    size_t i;
    x = (stream_state_t *)s->private_data;
    memset(out, 0, sizeof(*out));
    if (x->error[0]) return EIO;
    if (!x->typed && !x->pending && !x->done) {
        int empty, rc;
        rc = build_chunk(x, &x->chunk, &empty);
        if (rc) return rc;
        x->pending = !empty;
    }
    if (!x->typed && !types_from(x, NULL)) return EIO;
    if (!schema_make(out, "+s", "", (long)x->width)) {
        if (out->release) out->release(out);
        return failure(x, "out of memory"), ENOMEM;
    }
    out->flags = 0;
    for (i = 0; i < x->width; i++)
        if (!schema_child(out, (long)i, &x->columns[i], x->names[i])) {
            out->release(out);
            return failure(x, "out of memory"), ENOMEM;
        }
    return 0;
}

static int get_next(struct ArrowArrayStream *s, struct ArrowArray *out)
{
    stream_state_t *x;
    int empty, rc;
    x = (stream_state_t *)s->private_data;
    memset(out, 0, sizeof(*out));
    if (x->error[0]) return EIO;
    if (x->pending) {
        *out = x->chunk;
        memset(&x->chunk, 0, sizeof(x->chunk));
        x->pending = 0;
        return 0;
    }
    rc = build_chunk(x, out, &empty);
    if (rc) return rc;
    if (empty) {
        memset(out, 0, sizeof(*out));
        out->release = NULL;
    }
    return 0;
}

static const char *get_last_error(struct ArrowArrayStream *s)
{
    stream_state_t *x;
    x = (stream_state_t *)s->private_data;
    return x->error[0] ? x->error : NULL;
}

static void release(struct ArrowArrayStream *s)
{
    stream_state_t *x;
    size_t i;
    if (!s->release) return;
    x = (stream_state_t *)s->private_data;
    if (x) {
        (void)db_raw_bits(x->stmt, x->raw_before);
        if (x->pending && x->chunk.release) x->chunk.release(&x->chunk);
        for (i = 0; i < x->width; i++) {
            if (x->columns) builder_free(&x->columns[i]);
            if (x->names) free(x->names[i]);
        }
        free(x->columns);
        free(x->names);
        free(x);
    }
    s->release = NULL;
}

db_status_t db_arrow_stream(db_stmt_t *stmt, size_t chunk_rows, struct ArrowArrayStream *out)
{
    stream_state_t *x;
    size_t i;
    if (!stmt || !out) return DB_ERROR;
    memset(out, 0, sizeof(*out));
    x = (stream_state_t *)calloc(1, sizeof(*x));
    if (!x) return db_alloc_error(stmt->db);
    x->stmt = stmt;
    x->width = db_column_count(stmt);
    x->chunk_rows = chunk_rows ? chunk_rows : CHUNK_ROWS;
    x->columns = (builder_t *)calloc(x->width ? x->width : 1, sizeof(builder_t));
    x->names = (char **)calloc(x->width ? x->width : 1, sizeof(char *));
    for (i = 0; x->columns && x->names && i < x->width; i++)
        if (!(x->names[i] = copy_text(db_column_name(stmt, i) ? db_column_name(stmt, i) : ""))) break;
    out->private_data = x;
    out->get_schema = get_schema;
    out->get_next = get_next;
    out->get_last_error = get_last_error;
    out->release = release;
    x->raw_before = stmt->raw_doubles;
    if (!x->columns || !x->names || i < x->width) {
        release(out);
        return db_alloc_error(stmt->db);
    }
    /* Values, not their text, until the stream is released. */
    if (db_raw_bits(stmt, DB_RAW_REALS | DB_RAW_VALUES) != DB_OK) {
        release(out);
        return db_alloc_error(stmt->db);
    }
    return DB_OK;
}

#endif
