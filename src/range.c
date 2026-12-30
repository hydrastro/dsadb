/* PostgreSQL's built-in range types, kept as text in the form PostgreSQL's
 * output writes: int4range, int8range, numrange, daterange, tsrange and
 * tstzrange. A value reads as empty, or as two bounds, each a value of
 * the range's subtype or unbounded, and inclusive or not; the discrete
 * ranges (int4range, int8range, daterange) are canonical, [lower,upper).
 * Values compare and hash as ranges under a collation of their own
 * (string.c), and the operators and functions below read them. */
#include "internal.h"

#include <dsa/algorithms/hash.h>
#include <stdio.h>
#include <string.h>

typedef struct bound {
    int infinite;                  /* Unbounded on its side (then not inclusive). */
    int inclusive;
    db_value_t value;              /* Of the subtype. */
} bound_t;

typedef struct range {
    int kind;                      /* DB_PG_INT4RANGE ... */
    int empty;
    bound_t lower, upper;
} range_t;

static const char *const kind_names[] = {"int4range", "int8range", "numrange", "daterange", "tsrange",
                                         "tstzrange"};
static const char *const subtype_names[] = {"integer", "bigint", "numeric", "date",
                                            "timestamp without time zone", "timestamp with time zone"};

int db_range_subtype(int kind)
{
    switch (kind) {
    case DB_PG_INT4RANGE: return DB_INTEGER;
    case DB_PG_INT8RANGE: return DB_BIGINT;
    case DB_PG_NUMRANGE: return DB_DECIMAL;
    case DB_PG_DATERANGE: return DB_DATE;
    case DB_PG_TSRANGE: return DB_TIMESTAMP;
    default: return DB_TIMESTAMP_TZ;
    }
}

static int discrete(int kind)
{
    return kind == DB_PG_INT4RANGE || kind == DB_PG_INT8RANGE || kind == DB_PG_DATERANGE;
}

static db_status_t malformed(db_t *db, const db_text_t *in, size_t offset)
{
    char message[160];
    sprintf(message, "malformed range literal: \"%.*s\"", (int)(in->size <= 80 ? in->size : 80), in->data);
    return db_fail_state(db, "22P02", DB_TYPE, offset, message);
}

static int space(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

/* A bound's text as the subtype's input reads it, with PostgreSQL's
 * errors. */
static db_status_t bound_value(db_t *db, int kind, const char *s, size_t n, size_t offset, db_value_t *out)
{
    int type;
    char message[200];
    db_status_t status;
    db_column_t target;
    db_value_t parsed;
    const char *t;
    size_t m;
    type = db_range_subtype(kind);
    db_value_clear(out);
    /* The subtypes' inputs take spaces around a value. */
    t = s;
    m = n;
    while (m && space((unsigned char)*t)) { t++; m--; }
    while (m && space((unsigned char)t[m - 1])) m--;
    if (type == DB_DATE || type == DB_TIMESTAMP || type == DB_TIMESTAMP_TZ) {
        status = db_parse_temporal(db, t, m, (db_type_t)type, offset, out);
        if (status == DB_OK && type == DB_TIMESTAMP_TZ) {
            /* Written in the session's time zone, as PostgreSQL shows it. */
            db_value_t shifted;
            status = db_zone_shift(db, out, db_session_minutes_at(db, out), offset, &shifted);
            if (status == DB_OK) *out = shifted;
        }
        if (status == DB_OK || status == DB_NOMEM || status == DB_UNSUPPORTED) return status;
        db_clear_error(db);
        sprintf(message, "invalid input syntax for type %s: \"%.*s\"", type == DB_DATE ? "date" :
                type == DB_TIMESTAMP ? "timestamp" : "timestamp with time zone", (int)(n <= 80 ? n : 80), s);
        return db_fail_state(db, "22007", DB_TYPE, offset, message);
    }
    status = m ? db_parse_exact(db, t, m, 0, DB_DECIMAL, type == DB_DECIMAL, offset, &parsed) : DB_TYPE;
    if (status == DB_OK && type != DB_DECIMAL && parsed.type == DB_DECIMAL && parsed.u.num.scale) status = DB_TYPE;
    if (status == DB_OK) {
        memset(&target, 0, sizeof(target));
        target.type = (db_type_t)type;
        status = db_numeric_assign(db, &target, &parsed, out);
        if (status == DB_RANGE && type != DB_DECIMAL) {
            db_clear_error(db);
            sprintf(message, "value \"%.*s\" is out of range for type %s", (int)(n <= 80 ? n : 80), s,
                    type == DB_BIGINT ? "bigint" : "integer");
            return db_fail_state(db, "22003", DB_RANGE, offset, message);
        }
        return status;
    }
    if (status == DB_NOMEM) return status;
    db_clear_error(db);
    sprintf(message, "invalid input syntax for type %s: \"%.*s\"", type == DB_DECIMAL ? "numeric" :
            type == DB_BIGINT ? "bigint" : "integer", (int)(n <= 80 ? n : 80), s);
    return db_fail_state(db, "22P02", DB_TYPE, offset, message);
}

/* One bound's text at *at: up to , or the closing bracket, its quotes
 * ("" a quote inside them) and backslashes taken out. *infinite when it
 * is nothing at all. */
static int bound_text(const db_text_t *in, size_t *at, int last, char *out, size_t room, size_t *n,
                      int *infinite)
{
    size_t i;
    int quoted, any;
    i = *at;
    quoted = any = 0;
    *n = 0;
    for (;;) {
        char c;
        if (i >= in->size) return 0;
        c = in->data[i];
        if (!quoted && (last ? c == ']' || c == ')' : c == ',')) break;
        if (!quoted && !last && (c == ']' || c == ')')) return 0;
        any = 1;
        if (c == '\\') {
            if (++i >= in->size) return 0;
            c = in->data[i];
        } else if (c == '"') {
            if (quoted && i + 1 < in->size && in->data[i + 1] == '"') i++;
            else {
                quoted = !quoted;
                i++;
                continue;
            }
        }
        if (*n + 1 >= room) return 0;
        out[(*n)++] = c;
        i++;
    }
    out[*n] = '\0';
    *infinite = !any;
    *at = i;
    return 1;
}


/* Whether the n characters at s are word, in any case. */
static int word_at(const char *s, const char *word, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if ((s[i] >= 'A' && s[i] <= 'Z' ? s[i] + 32 : s[i]) != word[i]) return 0;
    return 1;
}

static int compare_values(const range_t *r, const db_value_t *a, const db_value_t *b)
{
    (void)r;
    return db_compare_values(a, b);
}

/* PostgreSQL's order of bounds: a value's inclusive bound is the value,
 * an exclusive lower one just above it, an exclusive upper one just
 * below it; unbounded below or above all values. */
static int compare_bounds(const range_t *r, const bound_t *a, int a_upper, const bound_t *b, int b_upper)
{
    int cmp, x, y;
    if (a->infinite || b->infinite) {
        x = a->infinite ? (a_upper ? 1 : -1) : 0;
        y = b->infinite ? (b_upper ? 1 : -1) : 0;
        return (x > y) - (x < y);
    }
    cmp = compare_values(r, &a->value, &b->value);
    if (cmp) return cmp;
    x = a->inclusive ? 0 : a_upper ? -1 : 1;
    y = b->inclusive ? 0 : b_upper ? -1 : 1;
    return (x > y) - (x < y);
}

/* The next value of a discrete subtype (22003 past its range). */
static db_status_t successor(db_t *db, int kind, db_value_t *v, size_t offset)
{
    if (kind == DB_PG_INT4RANGE) {
        if (v->u.basic.integer >= DB_INTEGER_MAX) return db_fail(db, DB_RANGE, offset, "integer out of range");
        v->u.basic.integer++;
        return DB_OK;
    }
    if (kind == DB_PG_INT8RANGE) {
        db_value_t one, sum;
        db_column_t target;
        db_status_t status;
        db_value_clear(&one);
        one.type = DB_INTEGER;
        one.u.basic.integer = 1;
        status = db_numeric_op(db, OP_ADD, v, &one, offset, &sum);
        if (status != DB_OK) return status;
        memset(&target, 0, sizeof(target));
        target.type = DB_BIGINT;
        status = db_numeric_assign(db, &target, &sum, v);
        if (status == DB_RANGE) {
            db_clear_error(db);
            return db_fail(db, DB_RANGE, offset, "bigint out of range");
        }
        return status;
    }
    v->u.temporal.day++;
    return DB_OK;
}

/* Bounds made a range as PostgreSQL makes one: lower above upper fails
 * (22000), equal bounds not both inclusive are empty, and a discrete
 * range's take [lower,upper). */
static db_status_t settle(db_t *db, range_t *r, size_t offset)
{
    db_status_t status;
    if (r->empty) return DB_OK;
    if (r->lower.infinite) r->lower.inclusive = 0;
    if (r->upper.infinite) r->upper.inclusive = 0;
    if (!r->lower.infinite && !r->upper.infinite) {
        int cmp;
        cmp = compare_values(r, &r->lower.value, &r->upper.value);
        if (cmp > 0)
            return db_fail_state(db, "22000", DB_RANGE, offset,
                                 "range lower bound must be less than or equal to range upper bound");
        if (cmp == 0 && !(r->lower.inclusive && r->upper.inclusive)) {
            r->empty = 1;
            return DB_OK;
        }
    }
    if (!discrete(r->kind)) return DB_OK;
    if (!r->lower.infinite && !r->lower.inclusive) {
        status = successor(db, r->kind, &r->lower.value, offset);
        if (status != DB_OK) return status;
        r->lower.inclusive = 1;
    }
    if (!r->upper.infinite && r->upper.inclusive) {
        status = successor(db, r->kind, &r->upper.value, offset);
        if (status != DB_OK) return status;
        r->upper.inclusive = 0;
    }
    if (!r->lower.infinite && !r->upper.infinite && compare_values(r, &r->lower.value, &r->upper.value) >= 0)
        r->empty = 1;
    return DB_OK;
}

/* A range's text read (22P02 when malformed, the subtype's errors for
 * its bounds). */
static db_status_t parse(db_t *db, int kind, const db_text_t *in, size_t offset, range_t *r)
{
    char text[DB_PG_TEXT];
    size_t i, n;
    int infinite;
    db_status_t status;
    memset(r, 0, sizeof(*r));
    r->kind = kind;
    i = 0;
    while (i < in->size && space((unsigned char)in->data[i])) i++;
    if (in->size - i >= 5 && word_at(in->data + i, "empty", 5)) {
        for (i += 5; i < in->size && space((unsigned char)in->data[i]); i++) {}
        if (i != in->size) return malformed(db, in, offset);
        r->empty = 1;
        return DB_OK;
    }
    if (i >= in->size || (in->data[i] != '[' && in->data[i] != '(')) return malformed(db, in, offset);
    r->lower.inclusive = in->data[i++] == '[';
    if (!bound_text(in, &i, 0, text, sizeof(text), &n, &infinite)) return malformed(db, in, offset);
    r->lower.infinite = infinite;
    if (!infinite) {
        status = bound_value(db, kind, text, n, offset, &r->lower.value);
        if (status != DB_OK) return status;
    }
    i++;
    if (!bound_text(in, &i, 1, text, sizeof(text), &n, &infinite)) return malformed(db, in, offset);
    r->upper.infinite = infinite;
    if (!infinite) {
        status = bound_value(db, kind, text, n, offset, &r->upper.value);
        if (status != DB_OK) return status;
    }
    r->upper.inclusive = in->data[i++] == ']';
    while (i < in->size && space((unsigned char)in->data[i])) i++;
    if (i != in->size) return malformed(db, in, offset);
    return settle(db, r, offset);
}

/* A bound value's text: the subtype's output, a time zone's offset as
 * PostgreSQL writes it (+01, +05:30). */
static size_t value_text(db_t *db, const db_value_t *v, char *out)
{
    size_t n;
    if (!db_is_temporal(v->type)) return db_format_number(v, out);
    n = db_format_temporal(v, out);
    if (v->type == DB_TIMESTAMP_TZ && n >= 6 && out[n - 3] == ':' && out[n - 2] == '0' && out[n - 1] == '0') {
        n -= 3;
        out[n] = '\0';
    }
    (void)db;
    return n;
}

/* A bound's text in the output, quoted where PostgreSQL quotes it (empty,
 * or with spaces, quotes, backslashes, commas, brackets or parentheses). */
static size_t put_bound(db_t *db, const bound_t *b, char *out)
{
    char text[DB_PG_TEXT];
    size_t n, i, k;
    int quote;
    if (b->infinite) return 0;
    n = value_text(db, &b->value, text);
    quote = !n;
    for (i = 0; i < n && !quote; i++)
        quote = space((unsigned char)text[i]) || strchr("\"\\()[],", text[i]) != NULL;
    if (!quote) {
        memcpy(out, text, n);
        return n;
    }
    k = 0;
    out[k++] = '"';
    for (i = 0; i < n; i++) {
        if (text[i] == '"' || text[i] == '\\') out[k++] = text[i];
        out[k++] = text[i];
    }
    out[k++] = '"';
    return k;
}

/* A range's text, as PostgreSQL's output writes it, into out (room for
 * DB_PG_TEXT bytes); its size. */
static size_t format(db_t *db, const range_t *r, char *out)
{
    size_t n;
    if (r->empty) {
        strcpy(out, "empty");
        return 5;
    }
    n = 0;
    out[n++] = r->lower.inclusive ? '[' : '(';
    n += put_bound(db, &r->lower, out + n);
    out[n++] = ',';
    n += put_bound(db, &r->upper, out + n);
    out[n++] = r->upper.inclusive ? ']' : ')';
    out[n] = '\0';
    return n;
}

db_status_t db_range_normal(db_t *db, int kind, const db_text_t *in, size_t offset, char out[DB_PG_TEXT],
                            size_t *size)
{
    range_t r;
    db_status_t status;
    status = parse(db, kind, in, offset, &r);
    if (status != DB_OK) return status;
    *size = format(db, &r, out);
    return DB_OK;
}

/* ---- comparing and hashing stored ranges ---------------------------- */

/* A range's text in its normal form, as format writes it, read without a
 * database: its bounds' texts (quotes taken off) and flags. Ranges
 * compare and hash from it (string.c's collation has no database at
 * hand). */
typedef struct view {
    int empty;
    int inclusive[2], infinite[2];
    const char *text[2];
    size_t size[2];
} view_t;

static int view_of(const db_value_t *v, view_t *w)
{
    const char *s;
    size_t n, i, k, start;
    memset(w, 0, sizeof(*w));
    if (v->type != DB_TEXT) return 0;
    s = v->u.basic.text.data;
    n = v->u.basic.text.size;
    if (n == 5 && !memcmp(s, "empty", 5)) {
        w->empty = 1;
        return 1;
    }
    if (n < 3 || (s[0] != '[' && s[0] != '(') || (s[n - 1] != ']' && s[n - 1] != ')')) return 0;
    w->inclusive[0] = s[0] == '[';
    w->inclusive[1] = s[n - 1] == ']';
    i = 1;
    for (k = 0; k < 2; k++) {
        if (i < n && s[i] == '"') {
            start = ++i;
            while (i < n && s[i] != '"') i++;
            if (i >= n) return 0;
            w->text[k] = s + start;
            w->size[k] = i - start;
            i++;
        } else {
            start = i;
            while (i < n - 1 && s[i] != ',') i++;
            w->text[k] = s + start;
            w->size[k] = i - start;
            w->infinite[k] = i == start;
        }
        if (k == 0) {
            if (i >= n || s[i] != ',') return 0;
            i++;
        }
    }
    return i == n - 1;
}

/* Two decimal numbers' texts compared by value: a sign, digits, a point
 * and more digits. */
static int compare_decimal(const char *a, size_t an, const char *b, size_t bn)
{
    int na, nb, sign, cmp;
    size_t ia, ib, pa, pb, i, la, lb;
    na = an && a[0] == '-';
    nb = bn && b[0] == '-';
    ia = na;
    ib = nb;
    while (ia < an && a[ia] == '0') ia++;
    while (ib < bn && b[ib] == '0') ib++;
    for (pa = ia; pa < an && a[pa] != '.'; pa++) {}
    for (pb = ib; pb < bn && b[pb] != '.'; pb++) {}
    /* Zero has no sign. */
    for (i = ia; i < an && (a[i] == '0' || a[i] == '.'); i++) {}
    if (i == an) na = 0;
    for (i = ib; i < bn && (b[i] == '0' || b[i] == '.'); i++) {}
    if (i == bn) nb = 0;
    if (na != nb) return na ? -1 : 1;
    sign = na ? -1 : 1;
    if (pa - ia != pb - ib) return pa - ia > pb - ib ? sign : -sign;
    cmp = memcmp(a + ia, b + ib, pa - ia);
    if (cmp) return cmp > 0 ? sign : -sign;
    la = pa < an ? an - pa - 1 : 0;
    lb = pb < bn ? bn - pb - 1 : 0;
    for (i = 0; i < la || i < lb; i++) {
        char x, y;
        x = i < la ? a[pa + 1 + i] : '0';
        y = i < lb ? b[pb + 1 + i] : '0';
        if (x != y) return x > y ? sign : -sign;
    }
    return 0;
}

/* Days from 1970-01-01 of a proleptic Gregorian date. */
static long civil_days(long y, long m, long d)
{
    long era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static long digits_at(const char *s, size_t n, size_t *i, size_t count)
{
    long v;
    size_t k;
    v = 0;
    for (k = 0; k < count && *i < n && s[*i] >= '0' && s[*i] <= '9'; k++) v = v * 10 + (s[(*i)++] - '0');
    return v;
}

/* A timestamptz's written text (YYYY-MM-DD HH:MM:SS[.ffffff]+HH[:MM]) as
 * its instant: seconds and microseconds at UTC. */
static void instant(const char *s, size_t n, double *seconds, long *micros)
{
    size_t i;
    long y, mo, d, h, mi, sec, frac, digits, zone;
    int east;
    i = 0;
    y = digits_at(s, n, &i, 6);
    i++;
    mo = digits_at(s, n, &i, 2);
    i++;
    d = digits_at(s, n, &i, 2);
    i++;
    h = digits_at(s, n, &i, 2);
    i++;
    mi = digits_at(s, n, &i, 2);
    i++;
    sec = digits_at(s, n, &i, 2);
    frac = 0;
    if (i < n && s[i] == '.') {
        i++;
        for (digits = 0; i < n && s[i] >= '0' && s[i] <= '9'; digits++, i++)
            if (digits < 6) frac = frac * 10 + (s[i] - '0');
        for (; digits < 6; digits++) frac *= 10;
    }
    east = 1;
    zone = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        east = s[i++] == '+';
        zone = digits_at(s, n, &i, 2) * 60;
        if (i < n && s[i] == ':') {
            i++;
            zone += digits_at(s, n, &i, 2);
        }
    }
    *seconds = (double)civil_days(y, mo, d) * 86400.0 + (double)(h * 3600 + mi * 60 + sec) -
               (double)((east ? 1 : -1) * zone * 60);
    *micros = frac;
}

/* Two finite bounds' texts in the order of the kind's values. */
static int compare_text(int kind, const char *a, size_t an, const char *b, size_t bn)
{
    int cmp;
    if (kind == DB_PG_INT4RANGE || kind == DB_PG_INT8RANGE || kind == DB_PG_NUMRANGE)
        return compare_decimal(a, an, b, bn);
    if (kind == DB_PG_TSTZRANGE) {
        double x, y;
        long mx, my;
        instant(a, an, &x, &mx);
        instant(b, bn, &y, &my);
        if (x != y) return x < y ? -1 : 1;
        return (mx > my) - (mx < my);
    }
    /* Dates and timestamps: their ISO texts' order. */
    cmp = memcmp(a, b, an < bn ? an : bn);
    if (cmp) return cmp < 0 ? -1 : 1;
    return (an > bn) - (an < bn);
}

static int compare_view_bounds(int kind, const view_t *a, int ka, const view_t *b, int kb)
{
    int cmp, x, y;
    if (a->infinite[ka] || b->infinite[kb]) {
        x = a->infinite[ka] ? (ka ? 1 : -1) : 0;
        y = b->infinite[kb] ? (kb ? 1 : -1) : 0;
        return (x > y) - (x < y);
    }
    cmp = compare_text(kind, a->text[ka], a->size[ka], b->text[kb], b->size[kb]);
    if (cmp) return cmp;
    x = a->inclusive[ka] ? 0 : ka ? -1 : 1;
    y = b->inclusive[kb] ? 0 : kb ? -1 : 1;
    return (x > y) - (x < y);
}

int db_range_relation(int kind, int op, const db_value_t *a, const db_value_t *b)
{
    view_t x, y;
    if (!db_pg_range(kind) || !view_of(a, &x) || !view_of(b, &y) || x.empty || y.empty) return 0;
    if (op == DB_EXCLUDE_OVERLAP)
        return compare_view_bounds(kind, &x, 0, &y, 1) <= 0 && compare_view_bounds(kind, &y, 0, &x, 1) <= 0;
    /* -|-: one's upper bound and the other's lower bound at one value,
     * one of them inclusive. */
    if (!x.infinite[1] && !y.infinite[0] && x.inclusive[1] != y.inclusive[0] &&
        !compare_text(kind, x.text[1], x.size[1], y.text[0], y.size[0]))
        return 1;
    return !y.infinite[1] && !x.infinite[0] && y.inclusive[1] != x.inclusive[0] &&
           !compare_text(kind, y.text[1], y.size[1], x.text[0], x.size[0]);
}

int db_range_compare(int kind, const db_value_t *a, const db_value_t *b)
{
    view_t x, y;
    int cmp;
    if (!view_of(a, &x) || !view_of(b, &y)) return db_compare_values(a, b);
    if (x.empty || y.empty) return (!x.empty) - (!y.empty);
    cmp = compare_view_bounds(kind, &x, 0, &y, 0);
    return cmp ? cmp : compare_view_bounds(kind, &x, 1, &y, 1);
}

unsigned long db_range_hash(int kind, const db_value_t *v)
{
    view_t w;
    size_t k, n, used;
    double seconds;
    long micros;
    char key[DB_PG_TEXT + 64];
    if (!view_of(v, &w) || w.empty || (kind != DB_PG_NUMRANGE && kind != DB_PG_TSTZRANGE))
        return ds_hash_fnv1a32(v->u.basic.text.data, v->u.basic.text.size);
    /* Equal ranges' one text: numbers without trailing zeros (so a
     * number's normal text keeps its own hash), instants for times. */
    used = 0;
    key[used++] = w.inclusive[0] ? '[' : '(';
    for (k = 0; k < 2; k++) {
        if (k) key[used++] = ',';
        if (w.infinite[k]) continue;
        if (kind == DB_PG_TSTZRANGE) {
            instant(w.text[k], w.size[k], &seconds, &micros);
            sprintf(key + used, "%.0f.%06ld", seconds, micros);
            used += strlen(key + used);
            continue;
        }
        n = w.size[k];
        if (n > DB_PG_TEXT) n = DB_PG_TEXT;
        if (memchr(w.text[k], '.', n)) {
            while (n && w.text[k][n - 1] == '0') n--;
            if (n && w.text[k][n - 1] == '.') n--;
        }
        if (n == 2 && !memcmp(w.text[k], "-0", 2)) key[used++] = '0';
        else {
            memcpy(key + used, w.text[k], n);
            used += n;
        }
    }
    key[used++] = w.inclusive[1] ? ']' : ')';
    return ds_hash_fnv1a32(key, used);
}

/* ---- operators and functions ------------------------------------------ */

static db_status_t text_result(db_stmt_t *s, const range_t *r, db_value_t *out)
{
    char text[DB_PG_TEXT], *copy;
    size_t n;
    n = format(s->db, r, text);
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, text, n + 1);
    db_value_clear(out);
    out->type = DB_TEXT;
    out->zone = (short)(DB_COLLATE_TAG | db_range_collation(r->kind));
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

static void truth(int b, db_value_t *out)
{
    db_value_clear(out);
    out->type = DB_BOOLEAN;
    out->u.basic.integer = b != 0;
}

static int contains(const range_t *a, const range_t *b)
{
    if (b->empty) return 1;
    if (a->empty) return 0;
    return compare_bounds(a, &a->lower, 0, &b->lower, 0) <= 0 &&
           compare_bounds(a, &a->upper, 1, &b->upper, 1) >= 0;
}

static int overlaps(const range_t *a, const range_t *b)
{
    if (a->empty || b->empty) return 0;
    return compare_bounds(a, &a->lower, 0, &b->upper, 1) <= 0 &&
           compare_bounds(a, &b->lower, 0, &a->upper, 1) <= 0;
}

/* a's upper bound and b's lower one meet with no value between them: the
 * same value, one bound inclusive and the other not. */
static int touches(const range_t *r, const bound_t *upper, const bound_t *lower)
{
    if (upper->infinite || lower->infinite) return 0;
    return compare_values(r, &upper->value, &lower->value) == 0 && upper->inclusive != lower->inclusive;
}

static int adjacent(const range_t *a, const range_t *b)
{
    if (a->empty || b->empty) return 0;
    return touches(a, &a->upper, &b->lower) || touches(a, &b->upper, &a->lower);
}

/* A bound on the other side of the same value: an upper bound from a
 * lower one, inclusive where it was not. */
static bound_t flipped(const bound_t *b)
{
    bound_t f;
    f = *b;
    f.inclusive = !b->inclusive;
    return f;
}

/* The range's element value from an argument: its subtype's, a quoted
 * string read as one. */
static db_status_t element(db_stmt_t *s, int kind, const db_value_t *v, size_t offset, db_value_t *out)
{
    int type;
    type = db_range_subtype(kind);
    if (v->type == DB_TEXT)
        return bound_value(s->db, kind, v->u.basic.text.data, v->u.basic.text.size, offset, out);
    if (db_is_numeric(type) && db_is_numeric(v->type)) {
        db_column_t target;
        memset(&target, 0, sizeof(target));
        target.type = (db_type_t)type;
        return db_numeric_assign(s->db, &target, v, out);
    }
    if (db_is_temporal(type) && db_is_temporal(v->type)) {
        db_value_t shifted;
        db_status_t status;
        status = db_zone_as(s->db, v, type, offset, &shifted);
        if (status != DB_OK) return status;
        if (type == DB_DATE && shifted.type != DB_DATE) {
            shifted.type = DB_DATE;
            shifted.u.temporal.second = shifted.u.temporal.microsecond = 0;
        }
        if (type != DB_DATE && shifted.type == DB_DATE) shifted.type = (db_type_t)type;
        if (type == DB_TIMESTAMP_TZ) {
            status = db_zone_shift(s->db, &shifted, db_session_minutes_at(s->db, &shifted), offset, out);
            return status;
        }
        *out = shifted;
        return DB_OK;
    }
    return db_fail_state(s->db, "42883", DB_TYPE, offset, "operator does not exist for these types");
}

/* int4range(lower, upper[, bounds]) and its kin: NULL for an unbounded
 * side, bounds '[)' when not given. */
static db_status_t construct(db_stmt_t *s, int kind, const db_instruction_t *ins, const db_value_t *args,
                             db_value_t *out)
{
    range_t r;
    db_status_t status;
    memset(&r, 0, sizeof(r));
    r.kind = kind;
    r.lower.inclusive = 1;
    if (ins->index == 3) {
        const db_text_t *flags;
        if (args[2].type == DB_NULL)
            return db_fail_state(s->db, "22004", DB_CONSTRAINT, ins->offset,
                                 "range constructor flags argument must not be null");
        flags = &args[2].u.basic.text;
        if (args[2].type != DB_TEXT || flags->size != 2 || (flags->data[0] != '[' && flags->data[0] != '(') ||
            (flags->data[1] != ']' && flags->data[1] != ')'))
            return db_fail_state(s->db, "42601", DB_SYNTAX, ins->offset, "invalid range bound flags");
        r.lower.inclusive = flags->data[0] == '[';
        r.upper.inclusive = flags->data[1] == ']';
    }
    r.lower.infinite = args[0].type == DB_NULL;
    r.upper.infinite = args[1].type == DB_NULL;
    if (!r.lower.infinite) {
        status = element(s, kind, &args[0], ins->offset, &r.lower.value);
        if (status != DB_OK) return status;
    }
    if (!r.upper.infinite) {
        status = element(s, kind, &args[1], ins->offset, &r.upper.value);
        if (status != DB_OK) return status;
    }
    status = settle(s->db, &r, ins->offset);
    if (status != DB_OK) return status;
    return text_result(s, &r, out);
}

static db_status_t operand(db_stmt_t *s, int kind, const db_value_t *v, size_t offset, range_t *r)
{
    if (v->type != DB_TEXT)
        return db_fail_state(s->db, "42883", DB_TYPE, offset, "operator does not exist for these types");
    return parse(s->db, kind, &v->u.basic.text, offset, r);
}

/* The kind of range a value is, from its collation tag (a range column's
 * or a range function's), or 0. */
static int tagged_kind(const db_value_t *v)
{
    int tag;
    tag = db_collation_tag(v) & 0x7F;
    return tag > DB_COLLATE_RANGE && tag <= DB_COLLATE_RANGE + 6 ? DB_PG_INT4RANGE + tag - DB_COLLATE_RANGE - 1 : 0;
}

/* A bound as a value of the subtype: NULL for an unbounded one. */
static void bound_result(const bound_t *b, int empty, db_value_t *out)
{
    db_value_clear(out);
    if (empty || b->infinite) return;
    *out = b->value;
}

db_status_t db_range_function(db_stmt_t *s, int code, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out)
{
    range_t a, b, c;
    db_value_t v;
    size_t i;
    int kind, lo, hi;
    db_status_t status;
    db_value_clear(out);
    if (code >= CONTRIB_INT4RANGE && code <= CONTRIB_TSTZRANGE)
        return construct(s, DB_PG_INT4RANGE + (code - CONTRIB_INT4RANGE), ins, args, out);
    for (i = 0; i < ins->index; i++)
        if (args[i].type == DB_NULL) return DB_OK;
    /* The kind db_check_program found, else the operands' tags. */
    kind = ins->value.zone;
    for (i = 0; (kind < DB_PG_INT4RANGE || kind > DB_PG_TSTZRANGE) && i < ins->index; i++) kind = tagged_kind(&args[i]);
    if (kind < DB_PG_INT4RANGE || kind > DB_PG_TSTZRANGE)
        return db_fail_state(s->db, "42883", DB_TYPE, ins->offset, "operator does not exist for these types");
    if (code == CONTRIB_RANGE_CONTAINS_ELEM || code == CONTRIB_ELEM_CONTAINED) {
        const db_value_t *r, *e;
        r = code == CONTRIB_RANGE_CONTAINS_ELEM ? &args[0] : &args[1];
        e = code == CONTRIB_RANGE_CONTAINS_ELEM ? &args[1] : &args[0];
        status = operand(s, kind, r, ins->offset, &a);
        if (status == DB_OK) status = element(s, kind, e, ins->offset, &v);
        if (status != DB_OK) return status;
        if (a.empty) {
            truth(0, out);
            return DB_OK;
        }
        memset(&b, 0, sizeof(b));
        b.kind = kind;
        b.lower.value = b.upper.value = v;
        b.lower.inclusive = b.upper.inclusive = 1;
        truth(contains(&a, &b), out);
        return DB_OK;
    }
    status = operand(s, kind, &args[0], ins->offset, &a);
    if (status != DB_OK) return status;
    switch (code) {
    case CONTRIB_RANGE_LOWER: bound_result(&a.lower, a.empty, out); return DB_OK;
    case CONTRIB_RANGE_UPPER: bound_result(&a.upper, a.empty, out); return DB_OK;
    case CONTRIB_RANGE_ISEMPTY: truth(a.empty, out); return DB_OK;
    case CONTRIB_RANGE_LOWER_INC: truth(!a.empty && a.lower.inclusive, out); return DB_OK;
    case CONTRIB_RANGE_UPPER_INC: truth(!a.empty && a.upper.inclusive, out); return DB_OK;
    case CONTRIB_RANGE_LOWER_INF: truth(!a.empty && a.lower.infinite, out); return DB_OK;
    case CONTRIB_RANGE_UPPER_INF: truth(!a.empty && a.upper.infinite, out); return DB_OK;
    default: break;
    }
    status = operand(s, kind, &args[1], ins->offset, &b);
    if (status != DB_OK) return status;
    switch (code) {
    case CONTRIB_RANGE_CONTAINS: truth(contains(&a, &b), out); return DB_OK;
    case CONTRIB_RANGE_CONTAINED: truth(contains(&b, &a), out); return DB_OK;
    case CONTRIB_RANGE_OVERLAPS: truth(overlaps(&a, &b), out); return DB_OK;
    case CONTRIB_RANGE_BEFORE:
        truth(!a.empty && !b.empty && compare_bounds(&a, &a.upper, 1, &b.lower, 0) < 0, out);
        return DB_OK;
    case CONTRIB_RANGE_AFTER:
        truth(!a.empty && !b.empty && compare_bounds(&a, &a.lower, 0, &b.upper, 1) > 0, out);
        return DB_OK;
    case CONTRIB_RANGE_OVERLEFT:
        truth(!a.empty && !b.empty && compare_bounds(&a, &a.upper, 1, &b.upper, 1) <= 0, out);
        return DB_OK;
    case CONTRIB_RANGE_OVERRIGHT:
        truth(!a.empty && !b.empty && compare_bounds(&a, &a.lower, 0, &b.lower, 0) >= 0, out);
        return DB_OK;
    case CONTRIB_RANGE_ADJACENT: truth(adjacent(&a, &b), out); return DB_OK;
    case CONTRIB_RANGE_UNION: case CONTRIB_RANGE_MERGE:
        if (a.empty) return text_result(s, &b, out);
        if (b.empty) return text_result(s, &a, out);
        if (code == CONTRIB_RANGE_UNION && !overlaps(&a, &b) && !adjacent(&a, &b))
            return db_fail_state(s->db, "22000", DB_RANGE, ins->offset,
                                 "result of range union would not be contiguous");
        c = a;
        if (compare_bounds(&a, &b.lower, 0, &a.lower, 0) < 0) c.lower = b.lower;
        if (compare_bounds(&a, &b.upper, 1, &a.upper, 1) > 0) c.upper = b.upper;
        return text_result(s, &c, out);
    case CONTRIB_RANGE_INTERSECT:
        if (!overlaps(&a, &b)) {
            memset(&c, 0, sizeof(c));
            c.kind = kind;
            c.empty = 1;
            return text_result(s, &c, out);
        }
        c = a;
        if (compare_bounds(&a, &b.lower, 0, &a.lower, 0) > 0) c.lower = b.lower;
        if (compare_bounds(&a, &b.upper, 1, &a.upper, 1) < 0) c.upper = b.upper;
        return text_result(s, &c, out);
    case CONTRIB_RANGE_MINUS:
        if (a.empty || b.empty || !overlaps(&a, &b)) return text_result(s, &a, out);
        lo = compare_bounds(&a, &b.lower, 0, &a.lower, 0) > 0;   /* b starts inside a */
        hi = compare_bounds(&a, &b.upper, 1, &a.upper, 1) < 0;   /* b ends inside a */
        if (lo && hi)
            return db_fail_state(s->db, "22000", DB_RANGE, ins->offset,
                                 "result of range difference would not be contiguous");
        c = a;
        if (!lo && !hi) {
            c.empty = 1;
            return text_result(s, &c, out);
        }
        if (lo) c.upper = flipped(&b.lower);
        else c.lower = flipped(&b.upper);
        status = settle(s->db, &c, ins->offset);
        if (status != DB_OK) return status;
        return text_result(s, &c, out);
    default:
        return db_fail(s->db, DB_ERROR, ins->offset, "unknown range function");
    }
}

const char *db_range_kind_name(int kind)
{
    return kind >= DB_PG_INT4RANGE && kind <= DB_PG_TSTZRANGE ? kind_names[kind - DB_PG_INT4RANGE] : "anyrange";
}

const char *db_range_subtype_name(int kind)
{
    return kind >= DB_PG_INT4RANGE && kind <= DB_PG_TSTZRANGE ? subtype_names[kind - DB_PG_INT4RANGE] : "unknown";
}
