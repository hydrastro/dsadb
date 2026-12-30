#include "internal.h"
#include <dsa/algorithms/hash.h>
#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

/* Arithmetic scratch uses decimal digits, least significant first. Division
 * may append two operand scales to a coefficient before long division. */
typedef struct magnitude {
    unsigned char d[3 * DB_PRECISION + 2];
    int n;
} magnitude_t;

static void trim(magnitude_t *a)
{
    while (a->n && !a->d[a->n-1]) a->n--;
}

static void shift(magnitude_t *a, int places)
{
    if (!a->n || !places) return;
    if (places < 0) {
        places = -places;
        if (places >= a->n) { a->n = 0; return; }
        a->n -= places;
        memmove(a->d, a->d + places, (size_t)a->n);
    } else {
        memmove(a->d + places, a->d, (size_t)a->n);
        memset(a->d, 0, (size_t)places);
        a->n += places;
    }
}

static int compare(const magnitude_t *a, const magnitude_t *b)
{
    int i;
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    for (i = a->n; i-- > 0;)
        if (a->d[i] != b->d[i]) return a->d[i] < b->d[i] ? -1 : 1;
    return 0;
}

static void add(magnitude_t *a, const magnitude_t *b)
{
    int i, carry, v;
    carry = 0;
    for (i = 0; i < b->n || carry; i++) {
        v = carry + (i < b->n ? b->d[i] : 0);
        if (i < a->n) v += a->d[i];
        else a->n++;
        a->d[i] = (unsigned char)(v % 10);
        carry = v / 10;
    }
}

static void increment(magnitude_t *a)
{
    int i;
    for (i = 0; i < a->n && a->d[i] == 9; i++) a->d[i] = 0;
    if (i == a->n) { a->d[i] = 1; a->n++; }
    else a->d[i]++;
}

/* Requires a >= b. */
static void subtract(magnitude_t *a, const magnitude_t *b)
{
    int i, borrow, v;
    borrow = 0;
    for (i = 0; i < b->n || borrow; i++) {
        v = a->d[i] - (i < b->n ? b->d[i] : 0) - borrow;
        borrow = v < 0;
        a->d[i] = (unsigned char)(v + (borrow ? 10 : 0));
    }
    trim(a);
}

static void multiply(const magnitude_t *a, const magnitude_t *b, magnitude_t *r)
{
    int i, j, carry, v;
    memset(r, 0, sizeof(*r));
    r->n = a->n + b->n;
    for (i = 0; i < a->n; i++) {
        carry = 0;
        for (j = 0; j < b->n || carry; j++) {
            v = r->d[i+j] + carry + a->d[i] * (j < b->n ? b->d[j] : 0);
            r->d[i+j] = (unsigned char)(v % 10);
            carry = v / 10;
        }
    }
    trim(r);
}

static void divide(const magnitude_t *a, const magnitude_t *b, magnitude_t *q, magnitude_t *rem)
{
    int i;
    rem->n = 0;
    q->n = a->n;
    for (i = a->n; i-- > 0;) {
        shift(rem, 1);
        rem->d[0] = a->d[i];
        if (!rem->n && a->d[i]) rem->n = 1;
        q->d[i] = 0;
        while (compare(rem, b) >= 0) { subtract(rem, b); q->d[i]++; }
    }
    trim(q);
}

/* a times a small number k (k < 100), in place. */
static void times_small(magnitude_t *a, unsigned k)
{
    unsigned v, carry;
    int i;
    carry = 0;
    for (i = 0; i < a->n; i++) {
        v = a->d[i] * k + carry;
        a->d[i] = (unsigned char)(v % 10);
        carry = v / 10;
    }
    while (carry) {
        a->d[a->n++] = (unsigned char)(carry % 10);
        carry /= 10;
    }
    trim(a);
}

/* A machine word's digits. */
static void from_word(magnitude_t *a, unsigned long v)
{
    a->n = 0;
    for (; v; v /= 10) a->d[a->n++] = (unsigned char)(v % 10);
}

int (db_is_wide)(int type) { return type == DB_BIGINT || type == DB_DECIMAL; }
int (db_is_numeric)(int type) { return type == DB_INTEGER || db_is_wide(type) || type == DB_DOUBLE; }

/* The highest nonzero base-100 pair of a packed number, -1 for zero: most
 * values are small, and their high pairs are zero a word at a time. */
static int top_pair(const db_value_t *v)
{
    unsigned long word;
    int i;
    i = DB_PRECISION / 2 - 1;
    while (i + 1 >= (int)sizeof(word)) {
        memcpy(&word, v->u.num.pair + i + 1 - sizeof(word), sizeof(word));
        if (word) break;
        i -= (int)sizeof(word);
    }
    while (i >= 0 && !v->u.num.pair[i]) i--;
    return i;
}

static void unpack(const db_value_t *v, magnitude_t *a, int *negative, int *scale)
{
    unsigned long n;
    int i, top;
    if (v->type == DB_INTEGER) {
        *negative = v->u.basic.integer < 0;
        n = (unsigned long)v->u.basic.integer;
        if (*negative) n = 0UL - n;
        a->n = *scale = 0;
        while (n) { a->d[a->n++] = (unsigned char)(n % 10); n /= 10; }
    } else {
        *negative = v->u.num.negative; *scale = v->u.num.scale;
        /* The pairs up to the highest nonzero one; the digits above it
         * zero, as unpacking all of them left them. */
        top = top_pair(v);
        for (i = 0; i <= top; i++) {
            a->d[2*i] = (unsigned char)(v->u.num.pair[i] % 10);
            a->d[2*i+1] = (unsigned char)(v->u.num.pair[i] / 10);
        }
        memset(a->d + 2 * (top + 1), 0, (size_t)(DB_PRECISION - 2 * (top + 1)));
        a->n = 2 * (top + 1);
        trim(a);
    }
}

/* A BIGINT below 10^18 (its scale 0) as a long of 64 bits and as the
 * text db_format_number writes (NUL after it): the text's length, 0 for
 * the others. */
size_t db_bigint_text_long(const db_value_t *v, char *out, long *n)
{
    char digits[24], *at;
    unsigned long u;
    size_t len;
    int i;
    if (sizeof(unsigned long) < 8 || v->type != DB_BIGINT || v->u.num.scale) return 0;
    i = top_pair(v);
    if (i >= 9) return 0;
    for (u = 0; i >= 0; i--) u = u * 100UL + v->u.num.pair[i];
    *n = v->u.num.negative ? -(long)u : (long)u;
    at = digits + sizeof(digits);
    do {
        *--at = (char)('0' + u % 10UL);
        u /= 10UL;
    } while (u);
    if (v->u.num.negative && *n) *--at = '-';
    len = (size_t)(digits + sizeof(digits) - at);
    memcpy(out, at, len);
    out[len] = '\0';
    return len;
}

/* A BIGINT copied as it is where it is below 10^18 (its scale 0): the
 * value an assignment's unpacking and packing again would give. 0 for
 * the others. */
int db_bigint_copy(const db_value_t *v, db_value_t *out)
{
    int top;
    if (v->type != DB_BIGINT || v->u.num.scale) return 0;
    top = top_pair(v);
    if (top >= 9) return 0;
    db_value_clear(out);
    out->type = DB_BIGINT;
    memcpy(out->u.num.pair, v->u.num.pair, (size_t)(top + 1));
    out->u.num.negative = (unsigned char)(v->u.num.negative && top >= 0);
    return 1;
}

/* A value (its digits and scale) as PostgreSQL's base 10000 digits see
 * it: the weight of its first nonzero digit, and that digit (0 and 0
 * for zero). */
static void base10000(const magnitude_t *a, int scale, int *weight, int *first)
{
    int e, w, i, at, v;
    if (!a->n) {
        *weight = *first = 0;
        return;
    }
    e = a->n - 1 - scale;
    w = e >= 0 ? e / 4 : -((3 - e) / 4);
    for (i = 3, v = 0; i >= 0; i--) {
        at = 4 * w + i + scale;
        v = v * 10 + (at >= 0 && at < a->n ? a->d[at] : 0);
    }
    *weight = w;
    *first = v;
}

/* A quotient's scale as PostgreSQL chooses it (select_div_scale): enough
 * for 16 significant digits, no less than either operand's scale, and
 * here no more than a decimal holds. */
static int division_scale(const magnitude_t *a, int sa, const magnitude_t *b, int sb)
{
    int w1, w2, f1, f2, q, scale;
    base10000(a, sa, &w1, &f1);
    base10000(b, sb, &w2, &f2);
    q = w1 - w2;
    if (f1 <= f2) q--;
    scale = 16 - q * 4;
    if (scale < sa) scale = sa;
    if (scale < sb) scale = sb;
    if (scale < 0) scale = 0;
    return scale > DB_PRECISION ? DB_PRECISION : scale;
}

static void pack(db_value_t *v, db_type_t type, const magnitude_t *a, int negative, int scale)
{
    int i;
    db_value_clear(v);
    v->type = type;
    v->u.num.negative = (unsigned char)(a->n && negative);
    v->u.num.scale = (unsigned char)scale;
    for (i = 0; i < a->n; i++)
        v->u.num.pair[i/2] += (unsigned char)(a->d[i] * (i % 2 ? 10 : 1));
}

static int fits_bigint(const magnitude_t *a, int neg)
{
    const char *limit;
    int i, cmp;
    if (a->n != 19) return a->n < 19;
    limit = neg ? "9223372036854775808" : "9223372036854775807";
    for (i = 0; i < 19; i++) {
        cmp = a->d[18-i] - (limit[i]-'0');
        if (cmp) return cmp < 0;
    }
    return 1;
}

/* A DOUBLE is never narrowed implicitly: unification ranks it highest. */
void db_widen(db_value_t *v, int type)
{
    magnitude_t a;
    int neg, scale;
    double real;
    if (type == DB_TIMESTAMP && v->type == DB_DATE) { v->type = DB_TIMESTAMP; return; }
    if (v->type == DB_NULL || (int)v->type == type || v->type == DB_DOUBLE) return;
    if (type == DB_DOUBLE) {
        if (!db_is_numeric(v->type)) return;
        real = db_to_double(v);
        db_value_clear(v);
        v->type = DB_DOUBLE;
        v->u.real = real;
        return;
    }
    if (!db_is_wide(type)) return;
    unpack(v, &a, &neg, &scale);
    pack(v, (db_type_t)type, &a, neg, scale);
}

/* The C library formats and parses with the current locale's decimal point.
 * SQL text always uses a full stop. */
static char decimal_point(void)
{
    const struct lconv *conv;
    conv = localeconv();
    return conv && conv->decimal_point && conv->decimal_point[0] ? conv->decimal_point[0] : '.';
}

static double parse_real(char *text)
{
    char point, *p;
    point = decimal_point();
    if (point != '.')
        for (p = text; *p; p++) if (*p == '.') *p = point;
    return strtod(text, NULL);
}

static int finite_real(double value)
{
    return value - value == 0.0;
}

double db_to_double(const db_value_t *v)
{
    char buf[DB_NUMBER_BUFFER];
    if (v->type == DB_DOUBLE) return v->u.real;
    if (v->type == DB_INTEGER) return (double)v->u.basic.integer;
    db_format_number(v, buf);
    return parse_real(buf);
}

/* digits[0..n) times 10^exponent as a double. */
static double digits_real(int negative, const char *digits, int n, int exponent)
{
    char text[40];
    int at;
    at = 0;
    if (negative) text[at++] = '-';
    text[at++] = digits[0];
    text[at++] = '.';
    memcpy(text + at, digits + 1, (size_t)(n - 1));
    at += n - 1;
    sprintf(text + at, "e%d", exponent);
    return parse_real(text);
}

/* The fewest significant digits that read back as the value, laid out as
 * PostgreSQL's float8 output and %g at fifteen digits are: an exponent
 * below -4 or from 15 up written as one, other values plainly. Up to
 * fifteen digits the correctly rounded ones are the shortest, the first
 * of them that reads back with its zeros dropped. At sixteen they can
 * miss where a power of two's gap below is half the one above, and the
 * decimal a last digit away reads back instead. */
size_t db_format_double(double value, char *out)
{
    char text[40], digits[20], *e;
    int precision, n, i, exponent, negative, len, way;
    if (!out) return 0;
    if (value == 0.0) {
        strcpy(out, "0");
        return 1;
    }
    negative = value < 0;
    /* A subnormal holds fewer digits: from one up the first that reads back. */
    for (precision = (negative ? -value : value) < DBL_MIN ? 1 : 15;; precision++) {
        sprintf(text, "%.*e", precision - 1, negative ? -value : value);
        n = precision;
        digits[0] = text[0];
        memcpy(digits + 1, text + 2, (size_t)(n - 1));
        e = strchr(text, 'e');
        exponent = e ? atoi(e + 1) : 0;
        if (precision == 17 || digits_real(negative, digits, n, exponent) == value) break;
        if (precision < 16) continue;
        for (way = 1; way >= -1; way -= 2) {
            char next[20];
            int moved;
            memcpy(next, digits, (size_t)n);
            moved = exponent;
            for (i = n - 1; i >= 0 && next[i] == (way > 0 ? '9' : '0'); i--) next[i] = way > 0 ? '0' : '9';
            if (i >= 0) next[i] = (char)(next[i] + way);
            if (i < 0 || next[0] == '0') {
                /* 9.99... up to 10, or 1.00... down below 1. */
                memset(next, way > 0 ? '0' : '9', (size_t)n);
                if (way > 0) next[0] = '1';
                moved += way;
            }
            if (digits_real(negative, next, n, moved) == value) {
                memcpy(digits, next, (size_t)n);
                exponent = moved;
                break;
            }
        }
        if (way >= -1) break;
    }
    while (n > 1 && digits[n - 1] == '0') n--;
    len = 0;
    if (negative) out[len++] = '-';
    if (exponent < -4 || exponent >= 15) {
        out[len++] = digits[0];
        if (n > 1) {
            out[len++] = '.';
            memcpy(out + len, digits + 1, (size_t)(n - 1));
            len += n - 1;
        }
        sprintf(out + len, "e%c%02d", exponent < 0 ? '-' : '+', exponent < 0 ? -exponent : exponent);
        return strlen(out);
    }
    if (exponent < 0) {
        out[len++] = '0';
        out[len++] = '.';
        for (i = 1; i < -exponent; i++) out[len++] = '0';
        memcpy(out + len, digits, (size_t)n);
        len += n;
    } else
        for (i = 0; i <= exponent || i < n; i++) {
            if (i == exponent + 1) out[len++] = '.';
            out[len++] = i < n ? digits[i] : '0';
        }
    out[len] = '\0';
    return (size_t)len;
}

db_status_t db_double_value(db_t *db, double value, size_t offset, db_value_t *out)
{
    if (!finite_real(value)) return db_fail(db, DB_RANGE, offset, "value out of range: overflow");
    db_value_clear(out);
    out->type = DB_DOUBLE;
    out->u.real = value == 0.0 ? 0.0 : value;
    return DB_OK;
}

/* Base-ten text with an optional fraction and exponent. No hex, NaN or infinity. */
db_status_t db_parse_double(db_t *db, const char *text, size_t size, size_t offset, db_value_t *out)
{
    char buffer[400];
    size_t i, begin, end, digits;
    begin = 0;
    end = size;
    while (begin < end && text[begin] == ' ') begin++;
    while (end > begin && text[end - 1] == ' ') end--;
    i = begin;
    if (i < end && (text[i] == '+' || text[i] == '-')) i++;
    digits = 0;
    while (i < end && text[i] >= '0' && text[i] <= '9') { i++; digits++; }
    if (i < end && text[i] == '.') {
        i++;
        while (i < end && text[i] >= '0' && text[i] <= '9') { i++; digits++; }
    }
    if (digits && i < end && (text[i] == 'e' || text[i] == 'E')) {
        size_t exponent;
        i++;
        if (i < end && (text[i] == '+' || text[i] == '-')) i++;
        exponent = 0;
        while (i < end && text[i] >= '0' && text[i] <= '9') { i++; exponent++; }
        if (!exponent) digits = 0;
    }
    if (!digits || i != end) return db_fail(db, DB_TYPE, offset, "invalid DOUBLE PRECISION text");
    if (end - begin >= sizeof(buffer))
        return db_fail(db, DB_LIMIT, offset, "DOUBLE PRECISION text too long");
    memcpy(buffer, text + begin, end - begin);
    buffer[end - begin] = '\0';
    return db_double_value(db, parse_real(buffer), offset, out);
}

/* A digit of base (2, 8, 10 or 16), or -1. */
static int base_digit(int c, int base)
{
    int v;
    v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    return v < base ? v : -1;
}

/* An underscore between two digits of base at str[i] (SQL:2023 T662,
 * PostgreSQL 16's input), which reads as nothing. */
static int digit_break(const char *str, size_t size, size_t i, int base)
{
    return str[i] == '_' && i > 0 && i + 1 < size && base_digit((unsigned char)str[i + 1], base) >= 0 &&
           (base_digit((unsigned char)str[i - 1], base) >= 0 ||
            (base != 10 && i >= 2 && str[i - 2] == '0'));
}

db_status_t db_parse_number(db_t *db, const char *str, size_t size, int negative,
                            db_type_t type, size_t offset, db_value_t *out)
{
    return db_parse_exact(db, str, size, negative, type, type == DB_DECIMAL, offset, out);
}

db_status_t db_parse_exact(db_t *db, const char *str, size_t size, int negative, db_type_t type, int exponents,
                           size_t offset, db_value_t *out)
{
    magnitude_t a, d;
    size_t i;
    int point, digits, scale, digit, base;
    long exponent;
    i = 0; a.n = point = digits = scale = 0;
    if (size && (str[0] == '-' || str[0] == '+')) { negative ^= str[0] == '-'; i++; }
    base = 10;
    if (i + 2 < size && str[i] == '0') {
        /* 0x, 0o and 0b integers (SQL:2023 T661, PostgreSQL 16). */
        base = str[i + 1] == 'x' || str[i + 1] == 'X' ? 16 : str[i + 1] == 'o' || str[i + 1] == 'O' ? 8 :
               str[i + 1] == 'b' || str[i + 1] == 'B' ? 2 : 10;
        if (base != 10) i += 2;
    }
    if (base != 10) {
        for (; i < size; i++) {
            if (digit_break(str, size, i, base)) continue;
            digit = base_digit((unsigned char)str[i], base);
            if (digit < 0) break;
            digits = 1;
            times_small(&a, (unsigned)base);
            from_word(&d, (unsigned long)digit);
            add(&a, &d);
            if (a.n > DB_PRECISION) goto range;
        }
    } else {
        for (; i < size; i++) {
            if (str[i] == '.' && type == DB_DECIMAL && !point) { point = 1; continue; }
            if (digits && digit_break(str, size, i, 10)) continue;
            if (str[i] < '0' || str[i] > '9') break;
            digits = 1; digit = str[i]-'0';
            if (point && ++scale > DB_PRECISION) goto range;
            if (a.n == DB_PRECISION) goto range;
            shift(&a, 1);
            if (!a.n && digit) a.n = 1;
            a.d[0] = (unsigned char)digit;
        }
        if (digits && i + 1 < size && (str[i] == 'e' || str[i] == 'E') && exponents) {
            /* PostgreSQL's numeric input: an exponent, which moves the scale. */
            int minus, any;
            i++;
            minus = str[i] == '-';
            if (str[i] == '-' || str[i] == '+') i++;
            for (exponent = 0, any = 0; i < size; i++) {
                if (any && digit_break(str, size, i, 10)) continue;
                if (str[i] < '0' || str[i] > '9') break;
                any = 1;
                if (exponent < 1000) exponent = exponent * 10 + (str[i] - '0');
            }
            if (!any) digits = 0;
            if (minus) exponent = -exponent;
            if (scale - exponent < 0) {
                if (a.n && a.n + exponent - scale > DB_PRECISION) goto range;
                shift(&a, (int)(exponent - scale));
                scale = 0;
            } else if (scale - exponent > DB_PRECISION) {
                /* Digits past a decimal's 38 places round away. */
                int drop, up;
                drop = (int)(scale - exponent) - DB_PRECISION;
                up = drop <= a.n && a.d[drop - 1] >= 5;
                shift(&a, -drop);
                if (up) increment(&a);
                scale = DB_PRECISION;
            } else scale -= (int)exponent;
        }
    }
    if (!digits || i != size) return db_fail(db, DB_TYPE, offset, "invalid exact numeric literal");
    if (type == DB_BIGINT && !fits_bigint(&a, negative)) goto range;
    pack(out, type, &a, negative, scale);
    return DB_OK;
range:
    return db_fail(db, DB_RANGE, offset, "numeric literal exceeds precision or range");
}

size_t db_format_number(const db_value_t *v, char *out)
{
    magnitude_t a;
    int negative, scale, i;
    size_t n;
    unpack(v, &a, &negative, &scale);
    n = 0;
    if (negative) out[n++] = '-';
    if (a.n <= scale) out[n++] = '0';
    for (i = a.n; i-- > scale;) out[n++] = (char)('0' + a.d[i]);
    if (scale) out[n++] = '.';
    for (i = scale; i-- > 0;) out[n++] = (char)('0' + (i < a.n ? a.d[i] : 0));
    out[n] = '\0';
    return n;
}

static int align_scales(magnitude_t *a, int sa, magnitude_t *b, int sb)
{
    if (sa < sb) { shift(a, sb-sa); return sb; }
    shift(b, sa-sb); return sa;
}

/* An exact value's magnitude as a word, when it is at most a tenth of the
 * largest word, with its sign and scale as unpack reads them: 0 for a
 * larger one, or with words of fewer than 64 bits. */
static int small_magnitude(const db_value_t *v, unsigned long *m, int *negative, int *scale)
{
    unsigned long n;
    int i;
    if (sizeof(unsigned long) < 8) return 0;
    if (v->type == DB_INTEGER) {
        *negative = v->u.basic.integer < 0;
        n = (unsigned long)v->u.basic.integer;
        *m = *negative ? 0UL - n : n;
        *scale = 0;
        return *m <= ULONG_MAX / 10UL;
    }
    i = top_pair(v);
    /* Up to nine pairs: below 10^18. */
    if (i >= 9) return 0;
    for (n = 0; i >= 0; i--) n = n * 100UL + v->u.num.pair[i];
    *m = n;
    *negative = v->u.num.negative;
    *scale = v->u.num.scale;
    return 1;
}

int db_numeric_compare(const db_value_t *x, const db_value_t *y)
{
    magnitude_t a,b;
    int na,nb,sa,sb,cmp;
    unsigned long p, q;
    if ((x->type == DB_INTEGER || x->type == DB_BIGINT || x->type == DB_DECIMAL) &&
        (y->type == DB_INTEGER || y->type == DB_BIGINT || y->type == DB_DECIMAL) &&
        small_magnitude(x, &p, &na, &sa) && small_magnitude(y, &q, &nb, &sb)) {
        if (na != nb) return na ? -1 : 1;
        /* The smaller scale's magnitude times ten until the scales meet,
         * or until it is the larger: both stay below the largest word. */
        while (sa < sb && p <= q) { p *= 10UL; sa++; }
        while (sb < sa && q <= p) { q *= 10UL; sb++; }
        cmp = (p > q) - (p < q);
        return na ? -cmp : cmp;
    }
    unpack(x,&a,&na,&sa); unpack(y,&b,&nb,&sb);
    if (na != nb) return na ? -1 : 1;
    align_scales(&a,sa,&b,sb);
    cmp = compare(&a,&b);
    return na ? -cmp : cmp;
}

static unsigned long magnitude_hash(magnitude_t *a, int neg, int scale)
{
    int drop;
    unsigned long h;
    for (drop = 0; drop < scale && drop < a->n && !a->d[drop]; drop++) {}
    if (!a->n) return 0;
    h = ds_hash_fnv1a32(a->d + drop, (size_t)(a->n-drop));
    return ds_hash_combine32(h, (unsigned long)((scale-drop)*2+neg));
}

/* Comparisons with a DOUBLE compare doubles (db_value_compare converts
 * both sides), so a DOUBLE hashes as the double it is: an integral one
 * within a long as the INTEGER would, any other by its bits. An exact
 * value that is not integral hashes as the double it converts to. */
static unsigned long double_hash(double value)
{
    if (value == 0.0) return 0;
    if (floor(value) == value && value >= (double)LONG_MIN && value < -(double)LONG_MIN)
        return DB_LONG_HASH((long)value);
    return ds_hash_combine32(ds_hash_fnv1a32(&value, sizeof(value)), (unsigned long)DB_DOUBLE);
}

/* Powers of ten a double holds exactly. */
static const double exact_tens[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18,
    1e19, 1e20, 1e21, 1e22
};

/* The double an exact value converts to, as db_to_double gives it: from
 * its digits when there are at most 15 of them and its scale is at most
 * 22, since one division of two exact doubles rounds correctly. */
static double digits_double(const db_value_t *v, const magnitude_t *a, int negative, int scale)
{
    double x;
    int top;
    for (top = a->n; top > 0 && !a->d[top - 1]; top--) {}
    if (top > 15 || scale < 0 || scale > 22) return db_to_double(v);
    for (x = 0.0; top-- > 0;) x = x * 10.0 + (double)a->d[top];
    x /= exact_tens[scale];
    return negative ? -x : x;
}

/* PostgreSQL's scale(v) (its decimal places), min_scale(v) (the fewest
 * that keep its value) and trim_scale(v) (v with those). */
db_status_t db_scale_function(db_op_t op, const db_value_t *v, db_value_t *out)
{
    magnitude_t a;
    int neg, scale, k;
    unpack(v, &a, &neg, &scale);
    for (k = 0; k < scale && (k >= a.n || !a.d[k]); k++) {}
    db_value_clear(out);
    if (op == OP_TRIM_SCALE) {
        shift(&a, -k);
        trim(&a);
        pack(out, DB_DECIMAL, &a, neg && a.n, scale - k);
        return DB_OK;
    }
    out->type = DB_INTEGER;
    out->u.basic.integer = op == OP_SCALE ? scale : scale - k;
    return DB_OK;
}

unsigned long db_numeric_hash(const db_value_t *v)
{
    magnitude_t a;
    int neg, scale, i;
    unsigned long n;
    if (v->type == DB_INTEGER) return DB_LONG_HASH(v->u.basic.integer);
    if (v->type == DB_DOUBLE) return double_hash(v->u.real);
    if (!v->u.num.scale) {
        /* An integer of at most 20 digits: its value from the pairs, as
         * below, without unpacking every digit. */
        n = 0;
        for (i = DB_PRECISION / 2 - 1; i >= 10 && !v->u.num.pair[i]; i--) {}
        /* Under 18 * 10^18 when the top pair is under 18: within 64 bits. */
        if (i < 10 && (sizeof(unsigned long) >= 8 ? v->u.num.pair[9] < 18 : !v->u.num.pair[9] && !v->u.num.pair[8] &&
                                                                         !v->u.num.pair[7] && !v->u.num.pair[6] &&
                                                                         !v->u.num.pair[5] && v->u.num.pair[4] < 42)) {
            for (i = 9; i >= 0; i--) n = n * 100UL + v->u.num.pair[i];
            {
                if (!v->u.num.negative && n <= (unsigned long)LONG_MAX) return DB_LONG_HASH((long)n);
                if (v->u.num.negative && n && n - 1 <= (unsigned long)LONG_MAX) return DB_LONG_HASH(-(long)(n - 1) - 1);
                if (v->u.num.negative && !n) return DB_LONG_HASH(0L);
            }
        }
    }
    unpack(v,&a,&neg,&scale);
    /* An integral value within a long hashes as the INTEGER would. */
    for (i = 0; i < scale && i < a.n && !a.d[i]; i++) {}
    if (i == scale || i >= a.n) {
        n = 0;
        for (i = a.n; i-- > scale;) {
            if (n > (ULONG_MAX - a.d[i]) / 10) break;
            n = n * 10 + a.d[i];
        }
        if (i < scale || a.n <= scale) {
            if (!neg && n <= (unsigned long)LONG_MAX) return DB_LONG_HASH((long)n);
            if (neg && n && n - 1 <= (unsigned long)LONG_MAX) return DB_LONG_HASH(-(long)(n - 1) - 1);
            if (neg && !n) return DB_LONG_HASH(0L);
        }
    }
    /* Intervals meet only intervals: their digits. */
    if (db_is_interval(v->type)) return magnitude_hash(&a, neg, scale);
    return double_hash(digits_double(v, &a, neg, scale));
}

/* A value past c's range: PostgreSQL's words for its integer types. */
static db_status_t assign_range(db_t *db, const db_column_t *c)
{
    if (c->type == DB_BIGINT) return db_fail(db, DB_RANGE, 0, "bigint out of range");
    if (c->type == DB_INTEGER)
        return db_fail(db, DB_RANGE, 0, c->smallint ? "smallint out of range" : "integer out of range");
    return db_fail(db, DB_RANGE, 0, "numeric assignment outside column range");
}

/* Exact targets round a DOUBLE half away from zero, like ROUND. */
static db_status_t assign_double(db_t *db, const db_column_t *c, const db_value_t *v, db_value_t *out)
{
    char text[128];
    db_value_t exact;
    db_status_t status;
    double value;
    int places;
    value = v->u.real;
    places = c->type == DB_DECIMAL ? c->scale : 0;
    if (fabs(value) >= 1e38) return assign_range(db, c);
    if (c->type == DB_DECIMAL && !c->precision) {
        /* Unconstrained: fifteen significant digits, as PostgreSQL turns
         * a double into numeric. */
        int exponent, digits;
        char *e, *end;
        sprintf(text, "%.14e", fabs(value));
        e = strchr(text, 'e');
        if (!e) return db_fail(db, DB_RANGE, 0, "numeric assignment outside column range");
        exponent = atoi(e + 1);
        for (end = e; end > text && end[-1] == '0'; end--) {}
        if (end > text && end[-1] == '.') end--;
        digits = (int)(end - text) - (end - text > 1 ? 1 : 0);
        places = digits - 1 - exponent;
        if (places < 0) places = 0;
        digits = exponent > 0 ? exponent + 1 : 1;
        if (places + digits > DB_PRECISION) places = DB_PRECISION - digits;
        if (places < 0) places = 0;
        sprintf(text, "%.*f", places, value);
        if (decimal_point() != '.') {
            char *p;
            for (p = text; *p; p++) if (*p == decimal_point()) *p = '.';
        }
        status = db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, 0, &exact);
        if (status != DB_OK) return status;
        return db_numeric_assign(db, c, &exact, out);
    }
    /* Two guard digits, within the 38 digits an exact value can hold. */
    sprintf(text, "%.0f", fabs(value));
    places += 2;
    if ((int)strlen(text) + places > DB_PRECISION) places = DB_PRECISION - (int)strlen(text);
    if (places < 0) places = 0;
    sprintf(text, "%.*f", places, value);
    if (decimal_point() != '.') {
        char *p;
        for (p = text; *p; p++) if (*p == decimal_point()) *p = '.';
    }
    status = db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, 0, &exact);
    if (status != DB_OK) return status;
    if (c->type != DB_DECIMAL) {
        status = db_round_number(db, OP_ROUND, &exact, 0, 0, &exact);
        if (status != DB_OK) return status;
    }
    return db_numeric_assign(db, c, &exact, out);
}

db_status_t db_numeric_assign(db_t *db, const db_column_t *c,
                              const db_value_t *v, db_value_t *out)
{
    magnitude_t a;
    int neg, scale, drop, round, i;
    unsigned long n, limit;
    if (c->type == DB_DOUBLE) return db_double_value(db, db_to_double(v), 0, out);
    if (v->type == DB_DOUBLE) return assign_double(db, c, v, out);
    unpack(v,&a,&neg,&scale);
    if (c->type == DB_DECIMAL && !c->precision) {
        /* Unconstrained: the value as it is, within 38 digits. */
        trim(&a);
        if (a.n > DB_PRECISION) goto range;
        pack(out, DB_DECIMAL, &a, neg, scale);
        return DB_OK;
    }
    drop = scale - (c->type == DB_DECIMAL ? c->scale : 0);
    /* Fractions round half away from zero, for integer targets as well
     * (SQL:2023 lets an implementation round or truncate). */
    if (drop > 0) {
        round = drop <= a.n && a.d[drop-1] >= 5;
        shift(&a,-drop);
        if (round) increment(&a);
    } else shift(&a,-drop);
    if (c->type == DB_DECIMAL) {
        if (a.n > c->precision) goto range;
        pack(out,DB_DECIMAL,&a,neg,c->scale);
    } else if (c->type == DB_BIGINT) {
        if (!fits_bigint(&a,neg)) goto range;
        pack(out,DB_BIGINT,&a,neg,0);
    } else {
        limit = (c->smallint ? 32767UL : 2147483647UL) + (unsigned long)neg;
        n = 0;
        for (i = a.n; i-- > 0;) {
            if (n > (limit-a.d[i])/10UL) goto range;
            n = n*10UL + a.d[i];
        }
        db_value_clear(out); out->type = DB_INTEGER;
        out->u.basic.integer = neg && n ? -(long)(n-1)-1 : (long)n;
    }
    return DB_OK;
range:
    return assign_range(db, c);
}

/* r with its sign and scale, as pack packs its digits. */
static void pack_word(db_value_t *v, db_type_t type, unsigned long r, int negative, int scale)
{
    int i;
    db_value_clear(v);
    v->type = type;
    v->u.num.negative = (unsigned char)(r && negative);
    v->u.num.scale = (unsigned char)scale;
    for (i = 0; r; i++) {
        v->u.num.pair[i] = (unsigned char)(r % 100UL);
        r /= 100UL;
    }
}

/* x op y for a sum, difference or product of exact values that are words
 * (small_magnitude), when the result is one too: 1 with it in out, as the
 * digits would give it; 0 for the digits to compute. */
static int word_op(db_op_t op, const db_value_t *x, const db_value_t *y, db_type_t type, db_value_t *out)
{
    unsigned long p, q, r;
    int na, nb, sa, sb, neg, scale;
    if ((x->type != DB_INTEGER && !db_is_wide(x->type)) || (y->type != DB_INTEGER && !db_is_wide(y->type)) ||
        !small_magnitude(x, &p, &na, &sa) || !small_magnitude(y, &q, &nb, &sb))
        return 0;
    if (op == OP_MUL) {
        if (q && p > ULONG_MAX / q) return 0;
        r = p * q;
        scale = sa + sb;
        neg = na != nb;
    } else {
        /* The smaller scale's magnitude times ten until they meet; both
         * stay below a tenth of the largest word, so their sum fits. */
        for (; sa < sb; sa++) {
            if (p > ULONG_MAX / 100UL) return 0;
            p *= 10UL;
        }
        for (; sb < sa; sb++) {
            if (q > ULONG_MAX / 100UL) return 0;
            q *= 10UL;
        }
        scale = sa;
        if (op == OP_SUB) nb = !nb;
        if (na == nb) {
            r = p + q;
            neg = na;
        } else if (p >= q) {
            r = p - q;
            neg = na;
        } else {
            r = q - p;
            neg = nb;
        }
    }
    if (scale > DB_PRECISION) return 0;
    /* BIGINT's range, as fits_bigint holds it. */
    if (type == DB_BIGINT && r > (neg ? (unsigned long)LONG_MAX + 1UL : (unsigned long)LONG_MAX)) return 0;
    pack_word(out, type, r, neg, scale);
    return 1;
}

db_status_t db_numeric_op(db_t *db, db_op_t op, const db_value_t *x,
                          const db_value_t *y, size_t offset, db_value_t *out)
{
    magnitude_t a,b,r,rem;
    int na,nb,sa,sb,scale,neg,cmp;
    db_type_t type;
    type = x->type == DB_DECIMAL || y->type == DB_DECIMAL ? DB_DECIMAL : DB_BIGINT;
    if ((op == OP_ADD || op == OP_SUB || op == OP_MUL) && word_op(op, x, y, type, out)) return DB_OK;
    unpack(x,&a,&na,&sa); unpack(y,&b,&nb,&sb);
    neg = na;
    if (op == OP_POS || op == OP_NEG) {
        r = a; scale = sa; neg = op == OP_NEG ? !na : na;
    } else if (op == OP_MUL) {
        multiply(&a,&b,&r); scale = sa+sb; neg = na != nb;
    } else if (op == OP_DIV || op == OP_REM) {
        if (!b.n) return db_fail(db,DB_RANGE,offset,"division by zero");
        if (op == OP_DIV && type == DB_DECIMAL) {
            int drop;
            /* PostgreSQL's scale, its last digit rounded half away from
             * zero; digits past what a decimal holds rounded off. */
            scale = division_scale(&a, sa, &b, sb);
            if (scale + sb - sa < 0) {
                shift(&a, scale + sb - sa);
                trim(&a);
            } else shift(&a, scale+sb-sa);
            divide(&a,&b,&r,&rem);
            drop = r.n > DB_PRECISION ? r.n - DB_PRECISION : 0;
            if (drop > scale) drop = scale;
            if (drop) {
                int up;
                up = r.d[drop-1] >= 5;
                shift(&r, -drop);
                scale -= drop;
                if (up) increment(&r);
            } else {
                add(&rem,&rem);
                if (compare(&rem,&b) >= 0) increment(&r);
            }
        } else {
            scale = align_scales(&a,sa,&b,sb);
            divide(&a,&b,&r,&rem);
            if (op == OP_REM) r = rem;
        }
        if (op == OP_DIV) neg = na != nb;
    } else {
        scale = align_scales(&a,sa,&b,sb);
        if (op == OP_SUB) nb = !nb;
        if (na == nb) { r = a; add(&r,&b); }
        else {
            cmp = compare(&a,&b);
            if (cmp >= 0) { r = a; subtract(&r,&b); }
            else { r = b; subtract(&r,&a); neg = nb; }
        }
    }
    /* Preserve exact arithmetic when a wide intermediate has removable zeros. */
    while (scale && (r.n > DB_PRECISION || scale > DB_PRECISION) && (!r.n || !r.d[0])) {
        shift(&r,-1); scale--;
    }
    if (type == DB_BIGINT && (r.n > DB_PRECISION || !fits_bigint(&r,neg)))
        return db_fail(db,DB_RANGE,offset,"bigint out of range");
    if (r.n > DB_PRECISION || scale > DB_PRECISION)
        return db_fail(db,DB_RANGE,offset,"numeric arithmetic overflow");
    pack(out,type,&r,neg,scale);
    return DB_OK;
}

/* POWER of exact numbers as PostgreSQL's numeric gives it. A working
 * number m * 10^-s keeps WORK significant digits, half of what a product
 * of two of them needs, and notes when a nonzero digit was dropped. */
#define WORK ((3 * DB_PRECISION + 2) / 2 - 2)

typedef struct wide {
    magnitude_t m;
    long s;
    int negative, inexact;
} wide_t;


static void w_trim(wide_t *w)
{
    int drop, i;
    trim(&w->m);
    if (!w->m.n) {
        w->s = 0;
        w->negative = 0;
        return;
    }
    drop = w->m.n > WORK ? w->m.n - WORK : 0;
    for (i = 0; i < drop; i++)
        if (w->m.d[i]) w->inexact = 1;
    while (!w->m.d[drop]) drop++;
    if (drop) {
        shift(&w->m, -drop);
        w->s -= drop;
    }
}

static void w_set(wide_t *w, unsigned long v, int negative)
{
    from_word(&w->m, v);
    w->s = 0;
    w->negative = negative;
    w->inexact = 0;
    w_trim(w);
}

static void w_from(wide_t *w, const magnitude_t *a, int scale, int negative)
{
    w->m = *a;
    w->s = scale;
    w->negative = negative;
    w->inexact = 0;
    w_trim(w);
}

/* The power of ten just above w's leading digit. */
static long w_top(const wide_t *w)
{
    return (long)w->m.n - w->s;
}

/* Its leading fifteen digits as a double, scaled by an exact power of
 * ten where one is (|k| up to 22), so a short value converts exactly. */
static double w_double(const wide_t *w)
{
    double v;
    long k;
    int i, from;
    v = 0;
    from = w->m.n > 15 ? w->m.n - 15 : 0;
    for (i = w->m.n; i-- > from;) v = v * 10 + w->m.d[i];
    k = from - w->s;
    if (k < 0) v /= pow(10.0, (double)-k);
    else if (k) v *= pow(10.0, (double)k);
    return w->negative ? -v : v;
}

static void w_mul(const wide_t *a, const wide_t *b, wide_t *r)
{
    wide_t t;
    multiply(&a->m, &b->m, &t.m);
    t.s = a->s + b->s;
    t.negative = a->negative != b->negative;
    t.inexact = a->inexact || b->inexact;
    w_trim(&t);
    *r = t;
}

/* w at scale s, the digits below 10^-s dropped. */
static void w_align(wide_t *w, long s)
{
    long drop, i;
    if (w->s < s) shift(&w->m, (int)(s - w->s));
    else if (w->s > s) {
        drop = w->s - s;
        for (i = 0; i < drop && i < w->m.n; i++)
            if (w->m.d[i]) w->inexact = 1;
        if (drop >= w->m.n) w->m.n = 0;
        else shift(&w->m, -(int)drop);
    }
    w->s = s;
}

/* a + b, signed: at the finer scale, unless that needs more than a few
 * digits past WORK below the larger one's leading digit. */
static void w_add(const wide_t *a, const wide_t *b, wide_t *r)
{
    wide_t x, y;
    long s, top;
    int inexact;
    if (!a->m.n || !b->m.n) {
        inexact = a->inexact || b->inexact;
        *r = a->m.n ? *a : *b;
        r->inexact = inexact;
        return;
    }
    x = *a;
    y = *b;
    top = w_top(&x) > w_top(&y) ? w_top(&x) : w_top(&y);
    s = x.s > y.s ? x.s : y.s;
    if (top + s > WORK + 4) s = WORK + 4 - top;
    w_align(&x, s);
    w_align(&y, s);
    inexact = x.inexact || y.inexact;
    if (x.negative == y.negative) add(&x.m, &y.m);
    else if (compare(&x.m, &y.m) >= 0) subtract(&x.m, &y.m);
    else {
        subtract(&y.m, &x.m);
        x = y;
    }
    x.inexact = inexact;
    w_trim(&x);
    *r = x;
}

/* w rounded half away from zero to `places` decimals. */
static void w_round(wide_t *w, long places)
{
    long drop;
    int up;
    drop = w->s - places;
    if (drop <= 0 || !w->m.n) return;
    up = drop <= w->m.n && w->m.d[drop - 1] >= 5;
    if (drop >= w->m.n) w->m.n = 0;
    else shift(&w->m, -(int)drop);
    w->s = places;
    if (up) increment(&w->m);
    w_trim(w);
}

/* |base|^e by squaring. */
static void w_power(const wide_t *base, unsigned long e, wide_t *out)
{
    wide_t acc, b;
    w_set(&acc, 1, 0);
    b = *base;
    while (e) {
        if (e & 1) w_mul(&acc, &b, &acc);
        e >>= 1;
        if (e) w_mul(&b, &b, &b);
    }
    *out = acc;
}

/* log10 |a| as PostgreSQL's numeric power estimates it for the result's
 * scale: from up to four leading base-10000 digits, those at and below
 * the one holding the leading decimal digit, down to the last nonzero. */
static double leading_log10(const magnitude_t *a, int scale)
{
    double lead;
    int top, low, wt, wl, g, i, at, v;
    top = a->n - 1 - scale;
    for (low = 0; low < a->n && !a->d[low]; low++) {}
    low -= scale;
    wt = top >= 0 ? top / 4 : -((3 - top) / 4);
    wl = low >= 0 ? low / 4 : -((3 - low) / 4);
    if (wl < wt - 3) wl = wt - 3;
    lead = 0;
    for (g = wt; g >= wl; g--) {
        for (i = 3, v = 0; i >= 0; i--) {
            at = 4 * g + i + scale;
            v = v * 10 + (at >= 0 && at < a->n ? a->d[at] : 0);
        }
        lead = lead * 10000.0 + v;
    }
    return log10(lead) + 4.0 * wl;
}

/* PostgreSQL's result scale: 16 significant digits at least by the
 * estimated weight, no fewer places than either operand has, at most
 * 1000. */
static int power_scale(double weight, int sa, int sb)
{
    int scale;
    if (weight > 1000) weight = 1000;
    if (weight < -1000) weight = -1000;
    scale = 16 - (int)weight;
    if (scale < sa) scale = sa;
    if (scale < sb) scale = sb;
    if (scale < 0) scale = 0;
    return scale > 1000 ? 1000 : scale;
}

/* r rounded half away from zero to `scale` places, fewer where the 38
 * digits a DECIMAL holds need it; past them in the integer part it fails. */
static db_status_t w_result(db_t *db, const wide_t *r, int scale, size_t offset, db_value_t *out)
{
    magnitude_t m;
    long top, drop;
    int places, up;
    top = r->m.n ? w_top(r) : 0;
    if (top > DB_PRECISION) return db_fail(db, DB_RANGE, offset, "numeric arithmetic overflow");
    places = scale < DB_PRECISION ? scale : DB_PRECISION;
    if (top > 0 && top + places > DB_PRECISION) places = DB_PRECISION - (int)top;
    for (;;) {
        m = r->m;
        drop = r->s - places;
        if (drop > 0) {
            up = drop <= m.n && m.d[drop - 1] >= 5;
            if (drop >= m.n) m.n = 0;
            else shift(&m, -(int)drop);
            if (up) increment(&m);
        } else if (drop < 0) shift(&m, (int)-drop);
        if (m.n <= DB_PRECISION) break;
        if (!places) return db_fail(db, DB_RANGE, offset, "numeric arithmetic overflow");
        places--;
    }
    pack(out, DB_DECIMAL, &m, r->negative, places);
    return DB_OK;
}

/* The places w_result rounds r to for `scale`. */
static int w_places(const wide_t *r, int scale)
{
    long top;
    int places;
    top = r->m.n ? w_top(r) : 0;
    places = scale < DB_PRECISION ? scale : DB_PRECISION;
    if (top > 0 && top + places > DB_PRECISION) places = DB_PRECISION - (int)top;
    return places;
}

/* The transcendental functions of DECIMALs run on base-10000 limbs, least
 * significant first, a value being the sum of d[i] 10000^(i + e). A call
 * keeps the limbs its result's digits need and some guard digits, at most
 * DF_KEEP, so the column sums of a product fit 32 bits. */
#define DF_LIMBS 34
#define DF_KEEP 14

typedef struct dfloat {
    unsigned short d[DF_LIMBS];
    int n;
    long e;
    int negative;
} dfloat_t;

static void df_norm(dfloat_t *x, int keep)
{
    int drop;
    while (x->n && !x->d[x->n - 1]) x->n--;
    if (!x->n) {
        x->e = 0;
        x->negative = 0;
        return;
    }
    drop = x->n > keep ? x->n - keep : 0;
    while (!x->d[drop]) drop++;
    if (drop) {
        memmove(x->d, x->d + drop, (size_t)(x->n - drop) * sizeof(x->d[0]));
        x->n -= drop;
        x->e += drop;
    }
}

static void df_set(dfloat_t *x, unsigned long v, int negative)
{
    for (x->n = 0; v; v /= 10000UL) x->d[x->n++] = (unsigned short)(v % 10000UL);
    x->e = 0;
    x->negative = negative;
    df_norm(x, DF_LIMBS);
}

/* a * 10^-scale, scale from 0 up. */
static void df_from(dfloat_t *x, const magnitude_t *a, int scale, int negative)
{
    unsigned v;
    int pad, i, j, at;
    pad = (4 - scale % 4) % 4;
    x->n = (a->n + pad + 3) / 4;
    for (i = 0; i < x->n; i++) {
        for (v = 0, j = 3; j >= 0; j--) {
            at = 4 * i + j - pad;
            v = v * 10 + (at >= 0 && at < a->n ? a->d[at] : 0);
        }
        x->d[i] = (unsigned short)v;
    }
    x->e = -(long)((scale + pad) / 4);
    x->negative = negative;
    df_norm(x, DF_LIMBS);
}

/* Its leading limbs as a double. */
static double df_double(const dfloat_t *x)
{
    double v;
    int i, from;
    from = x->n > 4 ? x->n - 4 : 0;
    for (v = 0, i = x->n; i-- > from;) v = v * 10000.0 + x->d[i];
    v *= pow(10000.0, (double)(x->e + from));
    return x->negative ? -v : v;
}

/* About fifteen digits of v, a start for Newton's steps. */
static void df_from_double(dfloat_t *x, double v)
{
    double w;
    long k;
    x->negative = v < 0;
    if (v < 0) v = -v;
    x->n = 0;
    x->e = 0;
    if (!(v > 0.0) || !finite_real(v)) return;
    for (k = 0; v >= 1e15; k++) v /= 10000.0;
    for (; v < 1e11; k--) v *= 10000.0;
    for (w = floor(v); w >= 1.0; w = floor(w / 10000.0)) x->d[x->n++] = (unsigned short)fmod(w, 10000.0);
    x->e = k;
    df_norm(x, DF_LIMBS);
}

/* The product to `keep` limbs: only the columns from two below the kept
 * ones, the rest carrying less than a unit into the lowest computed. */
static void df_mul(const dfloat_t *a, const dfloat_t *b, dfloat_t *r, int keep)
{
    unsigned long acc[DF_LIMBS], carry, ai;
    dfloat_t t;
    int i, j, n, low, from;
    if (!a->n || !b->n) {
        r->n = 0;
        r->e = 0;
        r->negative = 0;
        return;
    }
    n = a->n + b->n;
    low = n - keep - 2 > 0 ? n - keep - 2 : 0;
    for (i = low; i < n; i++) acc[i] = 0;
    for (i = 0; i < a->n; i++)
        if ((ai = a->d[i]) != 0)
            for (j = (from = low - i) > 0 ? from : 0; j < b->n; j++) acc[i + j] += ai * b->d[j];
    for (carry = 0, i = low; i < n; i++) {
        carry += acc[i];
        t.d[i - low] = (unsigned short)(carry % 10000UL);
        carry /= 10000UL;
    }
    t.n = n - low;
    t.e = a->e + b->e + low;
    t.negative = a->negative != b->negative;
    df_norm(&t, keep);
    *r = t;
}

/* x times a small k (below 400000). */
static void df_mul_small(dfloat_t *x, unsigned long k)
{
    unsigned long carry;
    int i;
    for (carry = 0, i = 0; i < x->n; i++) {
        carry += x->d[i] * k;
        x->d[i] = (unsigned short)(carry % 10000UL);
        carry /= 10000UL;
    }
    for (; carry; carry /= 10000UL) x->d[x->n++] = (unsigned short)(carry % 10000UL);
    df_norm(x, DF_LIMBS);
}

/* ln 10 and ln 2 to 68 places, in limbs from the lowest. */
static const unsigned short df_ln10[18] = {
    6757, 9009, 3327, 7603, 7729, 8628, 148, 6011, 4207, 8436, 4546, 7991, 8401, 456, 2994, 8509, 3025, 2
};
static const unsigned short df_ln2[17] = {
    9339, 94, 680, 5412, 2552, 4360, 13, 755, 6568, 5817, 1214, 7232, 941, 9453, 559, 4718, 6931
};

/* |ln(j / 16)| for j from 11 to 23 to 68 places (the sign: j below 16
 * is negative), in limbs from the lowest. */
static const unsigned short df_lnj[13][17] = {
    { 4300, 3288, 4152, 4126, 6038, 3503, 9368, 4802, 6972, 6757, 9078, 6984, 9360, 4106, 9441, 9344, 3746 },
    { 4929, 6853, 6665, 5650, 7610, 897, 971, 5035, 7431, 9382, 59, 9219, 2743, 7809, 2451, 8207, 2876 },
    { 1011, 5273, 3674, 6, 8139, 2680, 3259, 4967, 7667, 6738, 442, 5441, 161, 2445, 4778, 3936, 2076 },
    { 4260, 8785, 2649, 7390, 9045, 3498, 1567, 5894, 9974, 3134, 6209, 6343, 2314, 5226, 2624, 3139, 1335 },
    { 6190, 8128, 5377, 4283, 7538, 5349, 862, 1289, 2928, 8399, 9156, 2923, 7167, 5711, 1137, 3852, 645 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 872, 6999, 4517, 7081, 7237, 5144, 247, 2862, 263, 4042, 1320, 606, 4258, 4348, 1816, 2462, 606 },
    { 9481, 6387, 7348, 4110, 7331, 2564, 8071, 684, 1705, 7052, 1094, 8794, 5453, 3834, 5656, 8303, 1177 },
    { 3572, 1984, 5240, 205, 1078, 3858, 7872, 9353, 7264, 5514, 9460, 98, 2234, 6592, 6926, 5025, 1718 },
    { 8739, 8724, 1287, 1367, 72, 5548, 108, 3746, 4503, 983, 903, 6295, 5576, 2097, 1314, 4355, 2231 },
    { 150, 4456, 1364, 2371, 5896, 9963, 7474, 9825, 9161, 3299, 4945, 1669, 5883, 6417, 5483, 3371, 2719 },
    { 5039, 6806, 6527, 1285, 6514, 856, 645, 5952, 9595, 9059, 2135, 247, 1581, 5346, 1118, 5373, 3184 },
    { 942, 3395, 5915, 2551, 4147, 7399, 7977, 1403, 9846, 7748, 3459, 7824, 5313, 3684, 3689, 549, 3629 }
};

/* One of them, times a small k, to `keep` limbs. */
static void df_constant(dfloat_t *x, int ten, unsigned long k, int keep)
{
    x->n = ten ? 18 : 17;
    memcpy(x->d, ten ? df_ln10 : df_ln2, (size_t)x->n * sizeof(x->d[0]));
    x->e = -17;
    x->negative = 0;
    df_norm(x, keep + 1);
    df_mul_small(x, k);
    df_norm(x, keep);
}

/* x / k for a small k (below 400000), to `keep` limbs. */
static void df_div_small(dfloat_t *x, unsigned long k, int keep)
{
    unsigned long rem;
    int i, grow;
    if (!x->n) return;
    grow = keep + 1 - x->n;
    if (grow > 0) {
        memmove(x->d + grow, x->d, (size_t)x->n * sizeof(x->d[0]));
        memset(x->d, 0, (size_t)grow * sizeof(x->d[0]));
        x->n += grow;
        x->e -= grow;
    }
    for (rem = 0, i = x->n; i-- > 0;) {
        rem = rem * 10000UL + x->d[i];
        x->d[i] = (unsigned short)(rem / k);
        rem %= k;
    }
    df_norm(x, keep);
}

/* a + b, signed: at the finer limb, unless that is more than keep + 2
 * limbs below the larger one's top. */
static void df_add(const dfloat_t *a, const dfloat_t *b, dfloat_t *r, int keep)
{
    long x[DF_LIMBS + 1], y[DF_LIMBS + 1], top, low, pos, v, carry;
    dfloat_t t;
    int i, width, cmp;
    if (!a->n || !b->n) {
        *r = a->n ? *a : *b;
        df_norm(r, keep);
        return;
    }
    top = a->e + a->n > b->e + b->n ? a->e + a->n : b->e + b->n;
    low = a->e < b->e ? a->e : b->e;
    if (top - low > keep + 2) low = top - (keep + 2);
    width = (int)(top - low);
    for (i = 0; i <= width; i++) x[i] = y[i] = 0;
    for (i = 0; i < a->n; i++)
        if ((pos = a->e + i - low) >= 0) x[pos] = a->d[i];
    for (i = 0; i < b->n; i++)
        if ((pos = b->e + i - low) >= 0) y[pos] = b->d[i];
    t.negative = a->negative;
    if (a->negative == b->negative) {
        for (carry = 0, i = 0; i <= width; i++) {
            v = x[i] + y[i] + carry;
            carry = v >= 10000L;
            t.d[i] = (unsigned short)(carry ? v - 10000L : v);
        }
    } else {
        for (cmp = 0, i = width; i-- > 0 && !cmp;) cmp = x[i] < y[i] ? -1 : x[i] > y[i];
        if (cmp < 0) {
            for (i = 0; i < width; i++) {
                v = x[i];
                x[i] = y[i];
                y[i] = v;
            }
            t.negative = b->negative;
        }
        for (carry = 0, i = 0; i <= width; i++) {
            v = x[i] - y[i] - carry;
            carry = v < 0;
            t.d[i] = (unsigned short)(carry ? v + 10000L : v);
        }
    }
    t.n = width + 1;
    t.e = low;
    df_norm(&t, keep);
    *r = t;
}

/* a / b: 1 / b from a double, each Newton step y (2 - b y) doubling its
 * digits. */
static void df_div(const dfloat_t *a, const dfloat_t *b, dfloat_t *r, int keep)
{
    dfloat_t y, t, two;
    int digits;
    df_from_double(&y, 1.0 / df_double(b));
    df_set(&two, 2, 0);
    for (digits = 15; digits < 4 * keep + 4; digits *= 2) {
        df_mul(b, &y, &t, keep + 1);
        t.negative = !t.negative;
        df_add(&two, &t, &t, keep + 1);
        df_mul(&y, &t, &y, keep + 1);
    }
    df_mul(a, &y, r, keep);
}

/* sqrt x, x > 0: 1 / sqrt x from a double, each step y (3 - x y^2) / 2
 * doubling its digits, then x y. */
static void df_sqrt(const dfloat_t *x, dfloat_t *r, int keep)
{
    dfloat_t y, t, three;
    int digits;
    df_from_double(&y, 1.0 / sqrt(df_double(x)));
    df_set(&three, 3, 0);
    for (digits = 15; digits < 4 * keep - 4; digits *= 2) {
        df_mul(&y, &y, &t, keep + 1);
        df_mul(x, &t, &t, keep + 1);
        t.negative = !t.negative;
        df_add(&three, &t, &t, keep + 1);
        df_mul(&y, &t, &y, keep + 1);
        df_div_small(&y, 2UL, keep + 1);
    }
    df_mul(x, &y, r, keep);
}

static const unsigned long df_tens[4] = { 1UL, 10UL, 100UL, 1000UL };

/* ln x, x > 0. Beyond a factor of the square root of 2 from 1, x = r 2^k
 * 10^t with r that near 1 (times 5^k, a shift of decimal digits); then
 * ln u = 2 atanh z for z = (u - 1) / (u + 1), a series of odd powers. */
static void df_ln(const dfloat_t *x, dfloat_t *out, int keep)
{
    dfloat_t r, one, num, den, z, z2, term, part, sum, c, cut;
    double v;
    long ten, s, q;
    unsigned top;
    int k, i, j, width;
    r = *x;
    r.negative = 0;
    k = 0;
    ten = 0;
    v = df_double(&r);
    if (v < 0.70710678118654752 || v > 1.4142135623730950) {
        top = r.d[r.n - 1];
        ten = 4 * (r.e + r.n - 1) + (top >= 1000 ? 3 : top >= 100 ? 2 : top >= 10 ? 1 : 0);
        v /= pow(10.0, (double)ten);
        k = v < 1.4142135623730950 ? 0 : v < 2.8284271247461901 ? 1 : v < 5.6568542494923802 ? 2 : 3;
        s = ten + k;
        q = s >= 0 ? (s + 3) / 4 : -((-s) / 4);
        df_mul_small(&r, (k == 0 ? 1UL : k == 1 ? 5UL : k == 2 ? 25UL : 125UL) * df_tens[4 * q - s]);
        r.e -= q;
        df_norm(&r, keep + 1);
    }
    /* u = r j / 16 within 0.045 of 1, so the series gains 3.3 digits a
     * term, and ln r = ln u - ln(j / 16). */
    j = (int)floor(16.0 / df_double(&r) + 0.5);
    if (j < 11) j = 11;
    if (j > 23) j = 23;
    if (j != 16) {
        df_mul_small(&r, (unsigned long)j * 625UL);
        r.e -= 1;
        df_norm(&r, keep + 1);
    }
    df_set(&one, 1UL, 1);
    df_add(&r, &one, &num, keep + 1);
    one.negative = 0;
    df_add(&r, &one, &den, keep + 1);
    df_div(&num, &den, &z, keep + 1);
    df_mul(&z, &z, &z2, keep + 1);
    sum = term = z;
    for (i = 3; term.n; i += 2) {
        /* A term needs the limbs from its top to the sum's last. */
        width = keep + 2 - (int)(sum.e + sum.n - term.e - term.n);
        if (width < 2) width = 2;
        cut = z2;
        df_norm(&cut, width);
        df_mul(&term, &cut, &term, width);
        part = term;
        df_div_small(&part, (unsigned long)i, width);
        if (!part.n || part.e + part.n < sum.e + sum.n - keep - 2) break;
        df_add(&sum, &part, &sum, keep + 1);
    }
    df_add(&sum, &sum, &sum, keep + 1);
    if (k) {
        df_constant(&c, 0, (unsigned long)k, keep + 2);
        df_add(&sum, &c, &sum, keep + 1);
    }
    if (ten) {
        df_constant(&c, 1, (unsigned long)(ten < 0 ? -ten : ten), keep + 2);
        c.negative = ten < 0;
        df_add(&sum, &c, &sum, keep + 1);
    }
    if (j != 16) {
        c.n = 17;
        memcpy(c.d, df_lnj[j - 11], sizeof(df_lnj[0]));
        c.e = -17;
        c.negative = j > 16;
        df_norm(&c, keep + 2);
        df_add(&sum, &c, &sum, keep + 1);
    }
    df_norm(&sum, keep);
    *out = sum;
}

/* e^v, |v| up to a few thousand: v = n ln 10 + t, e^t from its series at
 * t / 1024, squared ten times, then n decimal digits up. */
static void df_exp(const dfloat_t *v, dfloat_t *out, int keep)
{
    dfloat_t t, c, term, sum, cut;
    long n, q;
    int i, width;
    df_set(&sum, 1UL, 0);
    if (!v->n) {
        *out = sum;
        return;
    }
    n = (long)floor(df_double(v) / 2.302585092994046 + 0.5);
    t = *v;
    df_norm(&t, keep + 1);
    if (n) {
        df_constant(&c, 1, (unsigned long)(n < 0 ? -n : n), keep + 2);
        c.negative = n > 0;
        df_add(&t, &c, &t, keep + 1);
    }
    /* t / 1024 = t 5^10 / 10^10. */
    df_mul_small(&t, 3125UL);
    df_mul_small(&t, 3125UL);
    df_mul_small(&t, 100UL);
    if (t.n) t.e -= 3;
    df_norm(&t, keep + 1);
    for (term = sum, i = 1; t.n; i++) {
        width = keep + 2 - (int)(sum.e + sum.n - term.e - term.n);
        if (width < 2) width = 2;
        cut = t;
        df_norm(&cut, width);
        df_mul(&term, &cut, &term, width);
        df_div_small(&term, (unsigned long)i, width);
        if (!term.n || term.e + term.n < sum.e + sum.n - keep - 2) break;
        df_add(&sum, &term, &sum, keep + 1);
    }
    for (i = 0; i < 10; i++) df_mul(&sum, &sum, &sum, keep + 1);
    q = n >= 0 ? n / 4 : -((-n + 3) / 4);
    df_mul_small(&sum, df_tens[n - 4 * q]);
    sum.e += q;
    df_norm(&sum, keep);
    *out = sum;
}

/* x as decimal digits, to round as a DECIMAL. */
static void df_wide(const dfloat_t *x, wide_t *w)
{
    unsigned v;
    int i, j;
    for (i = 0; i < x->n; i++)
        for (v = x->d[i], j = 0; j < 4; j++, v /= 10) w->m.d[4 * i + j] = (unsigned char)(v % 10);
    w->m.n = 4 * x->n;
    w->s = -4L * x->e;
    w->negative = x->negative;
    w->inexact = 1;
    trim(&w->m);
}

/* The limbs for a result of `scale` places whose leading digit is about
 * 10^weight, with ten guard digits. */
static int df_keep(double weight, int scale)
{
    int digits;
    digits = scale + 1 + (weight > -2000 && weight < 2000 ? (int)floor(weight) : 0);
    if (digits > DB_PRECISION) digits = DB_PRECISION;
    if (digits < 1) digits = 1;
    digits = (digits + 10 + 3) / 4 + 1;
    return digits > DF_KEEP ? DF_KEEP : digits;
}

/* The decimal weight of ln x PostgreSQL estimates for its scales: for x
 * from 0.9 to 1.1 that of x - 1 (0 for 1), else (int) log10 |ln x|. */
static int ln_weight(const magnitude_t *a, int scale)
{
    wide_t x, t;
    int near;
    w_from(&x, a, scale, 0);
    w_set(&t, 9, 1);
    t.s = 1;
    w_add(&x, &t, &t);
    near = !t.negative;
    w_set(&t, 11, 1);
    t.s = 1;
    w_add(&x, &t, &t);
    if (near && (t.negative || !t.m.n)) {
        w_set(&t, 1, 1);
        w_add(&x, &t, &t);
        return t.m.n ? (int)(w_top(&t) - 1) : 0;
    }
    return (int)log10(fabs(log(w_double(&x))));
}

/* a^e exactly, or 0 when it passes what a magnitude holds. */
static int exact_power(const magnitude_t *a, unsigned long e, magnitude_t *out)
{
    magnitude_t acc, b, t;
    int room;
    room = (int)sizeof(acc.d) - 2;
    from_word(&acc, 1UL);
    b = *a;
    while (e) {
        if (e & 1) {
            if (acc.n + b.n > room) return 0;
            multiply(&acc, &b, &t);
            acc = t;
        }
        e >>= 1;
        if (e) {
            if (2 * b.n > room) return 0;
            multiply(&b, &b, &t);
            b = t;
        }
    }
    *out = acc;
    return 1;
}

/* Where x^y lies from t, all exact and positive (y as its digits, sy of
 * them places, negative ny): -1 below, 0 at it, 1 above, by the integers
 * x^p and t^q for y = p / q; 2 when they are too long to compare. */
static int power_side(const magnitude_t *x, int sx, const magnitude_t *y, int sy, int ny,
                      const magnitude_t *t, int st)
{
    magnitude_t xp, tq, left, right;
    unsigned long p, q, a, b, g;
    int i, room;
    room = (int)sizeof(left.d) - 2;
    if (y->n > 9 || sy > 9) return 2;
    for (p = 0, i = y->n; i-- > 0;) p = p * 10 + y->d[i];
    for (q = 1, i = 0; i < sy; i++) q *= 10;
    for (a = p, b = q; b;) {
        g = a % b;
        a = b;
        b = g;
    }
    p /= a;
    q /= a;
    if (q > 64 || !exact_power(x, p, &xp) || !exact_power(t, q, &tq)) return 2;
    if (!ny) {
        /* x^p 10^(st q) against t^q 10^(sx p). */
        a = (unsigned long)st * q;
        b = (unsigned long)sx * p;
        g = a < b ? a : b;
        if (xp.n + (long)(a - g) > room || tq.n + (long)(b - g) > room) return 2;
        left = xp;
        right = tq;
        shift(&left, (int)(a - g));
        shift(&right, (int)(b - g));
        i = compare(&left, &right);
        return i < 0 ? -1 : i > 0;
    }
    /* 1 against t^q x^p, that is 10^(sx p + st q) against their product. */
    if (xp.n + tq.n > room) return 2;
    multiply(&xp, &tq, &left);
    a = (unsigned long)sx * p + (unsigned long)st * q;
    if ((long)a + 1 > room) return 2;
    from_word(&right, 1UL);
    shift(&right, (int)a);
    i = compare(&right, &left);
    return i < 0 ? -1 : i > 0;
}

/* Near a midpoint of the last place the rounding takes, an exact power
 * can sit right on it (812.25 ^ 3.5, 2 ^ -23): x^p against the
 * midpoint's q-th power settles the side, and t becomes the midpoint or
 * a hair below it. */
static void settle_midpoint(wide_t *t, int scale, const magnitude_t *x, int sx, const magnitude_t *y, int sy,
                            int ny)
{
    magnitude_t mid;
    long places, drop, i;
    int digit, side;
    places = w_places(t, scale);
    drop = t->s - places;
    if (drop < 2 || drop > t->m.n) return;
    digit = t->m.d[drop - 1];
    if (digit != 4 && digit != 5) return;
    for (i = drop - 1; i-- > 0 && i >= drop - 8;)
        if (t->m.d[i] != (digit == 4 ? 9 : 0)) return;
    mid = t->m;
    shift(&mid, -(int)drop);
    shift(&mid, 1);
    if (!mid.n) mid.n = 1;
    mid.d[0] = 5;
    side = power_side(x, sx, y, sy, ny, &mid, (int)places + 1);
    if (side == 2) return;
    if (side < 0) {
        shift(&mid, 1);
        mid.d[1] = 4;
        mid.d[0] = 9;
    }
    w_from(t, &mid, (int)places + 1 + (side < 0), 0);
}

/* A working number as limbs. */
static void df_from_wide(dfloat_t *x, const wide_t *w)
{
    magnitude_t m;
    m = w->m;
    if (w->s < 0) {
        shift(&m, (int)-w->s);
        df_from(x, &m, 0, w->negative);
    } else df_from(x, &m, (int)w->s, w->negative);
}

db_status_t db_numeric_power(db_t *db, const db_value_t *x, const db_value_t *y, size_t offset,
                             db_value_t *out)
{
    magnitude_t a, b;
    wide_t base, power, l, t;
    dfloat_t dx, dy, dl, dr;
    double big, weight, rough;
    long places, i;
    int na, nb, sa, sb, integral, odd, small, scale, keep;
    unpack(x, &a, &na, &sa);
    unpack(y, &b, &nb, &sb);
    trim(&a);
    trim(&b);
    integral = 1;
    for (i = 0; i < sb && i < b.n; i++)
        if (b.d[i]) integral = 0;
    big = 0;
    for (i = b.n; i-- > sb;) big = big * 10 + b.d[i];
    odd = integral && b.n > sb && b.d[sb] % 2;
    /* PostgreSQL squares its way to an integral power that fits 32 bits;
     * any other is exp(y ln x). */
    small = integral && big <= (nb ? 2147483648.0 : 2147483647.0);
    if (!a.n) {
        if (nb && b.n) return db_fail(db, DB_RANGE, offset, "zero raised to a negative power is undefined");
        w_set(&power, b.n ? 0UL : 1UL, 0);
        return w_result(db, &power, small ? power_scale(0, sa, sb) : 16, offset, out);
    }
    if (na && !integral)
        return db_fail(db, DB_RANGE, offset, "a negative number raised to a non-integer power yields a complex result");
    if (small) {
        weight = leading_log10(&a, sa) * (nb ? -big : big);
        if (weight > DB_PRECISION + 1) return db_fail(db, DB_RANGE, offset, "numeric arithmetic overflow");
        scale = power_scale(weight, sa, sb);
        if (weight < -(DB_PRECISION + 2)) w_set(&power, 0, 0);
        else {
            w_from(&base, &a, sa, 0);
            w_power(&base, (unsigned long)big, &power);
            if (nb) {
                df_from_wide(&dx, &power);
                df_set(&dy, 1UL, 0);
                df_div(&dy, &dx, &dr, df_keep(weight, scale));
                df_wide(&dr, &power);
                settle_midpoint(&power, scale, &a, sa, &b, sb, nb);
            }
        }
        power.negative = na && odd && power.m.n;
        return w_result(db, &power, scale, offset, out);
    }
    df_from(&dx, &a, sa, 0);
    df_from(&dy, &b, sb, nb);
    rough = df_double(&dy) * log10(df_double(&dx));
    if (rough > DB_PRECISION + 2) return db_fail(db, DB_RANGE, offset, "numeric arithmetic overflow");
    if (rough < -(DB_PRECISION + 4)) {
        w_set(&power, 0, 0);
        return w_result(db, &power, DB_PRECISION, offset, out);
    }
    keep = df_keep(rough, power_scale(rough, sa, sb)) + 1;
    if (keep > DF_KEEP) keep = DF_KEEP;
    df_ln(&dx, &dl, keep);
    /* The scale comes from a run at about eight digits: ln x rounded to
     * 8 - w places, w the decimal weight of ln x, times y rounded alike,
     * times log10 e. */
    df_wide(&dl, &l);
    places = 8 - ln_weight(&a, sa);
    t = l;
    w_round(&t, places);
    w_from(&power, &b, sb, nb);
    w_mul(&t, &power, &t);
    w_round(&t, places);
    weight = w_double(&t) * 0.434294481903252;
    if (weight > DB_PRECISION + 1) return db_fail(db, DB_RANGE, offset, "numeric arithmetic overflow");
    scale = power_scale(weight, sa, sb);
    if (weight < -(DB_PRECISION + 2)) {
        w_set(&t, 0, 0);
        return w_result(db, &t, scale, offset, out);
    }
    if (df_keep(weight, scale) >= keep && keep < DF_KEEP) {
        keep = df_keep(weight, scale) + 1;
        if (keep > DF_KEEP) keep = DF_KEEP;
        df_ln(&dx, &dl, keep);
    }
    df_mul(&dl, &dy, &dr, keep);
    df_exp(&dr, &dr, keep);
    df_wide(&dr, &t);
    settle_midpoint(&t, scale, &a, sa, &b, sb, nb);
    t.negative = na && odd && t.m.n;
    return w_result(db, &t, scale, offset, out);
}

/* PostgreSQL's numeric sqrt, exp, ln, log10 and log(b, x), each rounded
 * half away from zero to the scale PostgreSQL picks for it: 16
 * significant digits at least by the weight it estimates, and no fewer
 * places than an argument has. */
db_status_t db_numeric_math(db_t *db, db_op_t op, const db_value_t *args, int count, size_t offset,
                            db_value_t *out)
{
    magnitude_t a, b;
    dfloat_t x, base, r, c;
    wide_t w;
    double weight;
    int na, sa, nb, sb, scale, w4, first, wx, wb;
    unpack(&args[count - 1], &a, &na, &sa);
    trim(&a);
    nb = sb = 0;
    if (op == OP_SQRT) {
        if (na && a.n) return db_fail(db, DB_RANGE, offset, "cannot take square root of a negative number");
        /* Half the argument's weight in base 10000, in decimal digits. */
        base10000(&a, sa, &w4, &first);
        scale = power_scale(2.0 * w4 + 1, sa, 0);
        w_set(&w, 0UL, 0);
        if (a.n) {
            df_from(&x, &a, sa, 0);
            weight = log10(df_double(&x)) / 2;
            df_sqrt(&x, &r, df_keep(weight, scale));
            df_wide(&r, &w);
        }
        return w_result(db, &w, scale, offset, out);
    }
    if (op == OP_EXP) {
        df_from(&x, &a, sa, na);
        weight = df_double(&x) * 0.434294481903252;
        if (weight > DB_PRECISION + 1) return db_fail(db, DB_RANGE, offset, "numeric arithmetic overflow");
        scale = power_scale(weight, sa, 0);
        w_set(&w, 0UL, 0);
        if (weight >= -(DB_PRECISION + 2)) {
            df_exp(&x, &r, df_keep(weight, scale));
            df_wide(&r, &w);
        }
        return w_result(db, &w, scale, offset, out);
    }
    /* Logarithms: of a base first, as PostgreSQL takes them. */
    wb = 0;
    if (count == 2) {
        unpack(&args[0], &b, &nb, &sb);
        trim(&b);
        if (!b.n) return db_fail(db, DB_RANGE, offset, "cannot take logarithm of zero");
        if (nb) return db_fail(db, DB_RANGE, offset, "cannot take logarithm of a negative number");
        wb = ln_weight(&b, sb);
    }
    if (!a.n) return db_fail(db, DB_RANGE, offset, "cannot take logarithm of zero");
    if (na) return db_fail(db, DB_RANGE, offset, "cannot take logarithm of a negative number");
    wx = ln_weight(&a, sa);
    scale = power_scale(op == OP_LN ? wx : wx - wb, sa, sb);
    df_from(&x, &a, sa, 0);
    weight = log(df_double(&x));
    if (op != OP_LN) {
        if (count == 2) {
            df_from(&base, &b, sb, 0);
            weight /= log(df_double(&base));
        } else weight /= 2.302585092994046;
    }
    weight = weight != 0.0 && finite_real(weight) ? log10(fabs(weight)) : 0.0;
    df_ln(&x, &r, df_keep(weight, scale) + 1);
    if (op != OP_LN) {
        if (count == 2) {
            df_ln(&base, &c, df_keep(weight, scale) + 1);
            if (!c.n) return db_fail(db, DB_RANGE, offset, "division by zero");
        } else df_constant(&c, 1, 1UL, df_keep(weight, scale) + 2);
        if (r.n) df_div(&r, &c, &r, df_keep(weight, scale));
    }
    df_wide(&r, &w);
    return w_result(db, &w, scale, offset, out);
}

/* Positive places retain at most the input scale. Negative places round
 * integral digits and preserve the input's SQL numeric type. */
static db_status_t round_double(db_t *db, db_op_t op, double value, long places,
                                size_t offset, db_value_t *out)
{
    double factor, scaled;
    if (places > 308) places = 308;
    if (places < -308) places = -308;
    factor = pow(10.0, (double)(places < 0 ? -places : places));
    scaled = places < 0 ? value / factor : value * factor;
    if (!finite_real(scaled)) return db_double_value(db, value, offset, out);
    if (op == OP_FLOOR) scaled = floor(scaled);
    else if (op == OP_CEIL) scaled = ceil(scaled);
    else if (op == OP_TRUNC) scaled = scaled < 0 ? ceil(scaled) : floor(scaled);
    else {
        /* The fraction apart, exactly: 0.49999999999999994 stays below a half. */
        double whole;
        whole = floor(fabs(scaled));
        if (fabs(scaled) - whole >= 0.5) whole += 1.0;
        scaled = scaled < 0 ? -whole : whole;
    }
    return db_double_value(db, places < 0 ? scaled * factor : scaled / factor, offset, out);
}

/* ROUND of a DOUBLE without places: to the nearest integer, a tie to the
 * even one, as PostgreSQL's (the C library's rint) rounds. */
db_status_t db_round_even(db_t *db, double value, size_t offset, db_value_t *out)
{
    double whole, rest;
    whole = floor(value);
    rest = value - whole;
    if (rest > 0.5 || (rest == 0.5 && fmod(whole, 2.0) != 0.0)) whole += 1.0;
    return db_double_value(db, whole, offset, out);
}

/* ROUND and TRUNC with places of an exact number, as PostgreSQL's numeric
 * gives them: a DECIMAL with that many places (none for fewer than none),
 * within the 38 digits a DECIMAL holds. */
db_status_t db_round_places(db_t *db, db_op_t op, const db_value_t *value, long places, size_t offset,
                            db_value_t *out)
{
    magnitude_t a;
    db_value_t exact;
    db_status_t status;
    int negative, scale, want;
    exact = *value;
    db_widen(&exact, DB_DECIMAL);
    status = db_round_number(db, op, &exact, places, offset, out);
    if (status != DB_OK) return status;
    want = places > DB_PRECISION ? DB_PRECISION : places > 0 ? (int)places : 0;
    unpack(out, &a, &negative, &scale);
    if (a.n + want - scale > DB_PRECISION) want = DB_PRECISION - a.n + scale;
    if (want <= scale) return DB_OK;
    shift(&a, want - scale);
    pack(out, DB_DECIMAL, &a, negative, want);
    return DB_OK;
}

db_status_t db_round_number(db_t *db, db_op_t op, const db_value_t *value,
                            long places, size_t offset, db_value_t *out)
{
    magnitude_t a;
    db_column_t target;
    db_value_t exact;
    int negative, scale, remove, i, adjust, discarded;
    if (value->type == DB_DOUBLE) return round_double(db, op, value->u.real, places, offset, out);
    unpack(value, &a, &negative, &scale);
    if (places >= scale) { *out = *value; return DB_OK; }
    if (places < -DB_PRECISION) {
        a.n = 0;
        places = 0;
    }
    remove = scale - (int)places;
    discarded = 0;
    for (i = 0; i < remove && i < a.n; i++)
        if (a.d[i]) discarded = 1;
    adjust = (op == OP_FLOOR && negative && discarded) ||
             (op == OP_CEIL && !negative && discarded) ||
             (op == OP_ROUND && remove && remove <= a.n && a.d[remove-1] >= 5);
    shift(&a, -remove);
    if (adjust) increment(&a);
    if (places < 0) shift(&a, -(int)places);
    if (a.n > DB_PRECISION)
        return db_fail(db, DB_RANGE, offset, "rounded value exceeds decimal precision");
    pack(&exact, DB_DECIMAL, &a, negative, places > 0 ? (int)places : 0);
    if (value->type == DB_DECIMAL) { *out = exact; return DB_OK; }
    memset(&target, 0, sizeof(target));
    target.type = value->type;
    return db_numeric_assign(db, &target, &exact, out);
}

#if LONG_MAX > 2147483647L
static int value_word(const db_value_t *v, unsigned long *m, int *negative, int *scale);
static void words_add(unsigned long *w, int count, unsigned long v);
static void long_words(magnitude_t *a, const unsigned long *w, int count);
#endif
static void signed_add(magnitude_t *a, int *na, const magnitude_t *b, int nb);

/* AVG's sum: its digits', and its words' at their scale. */
static void average_sum(const db_average_t *avg, magnitude_t *sum, int *negative, int *scale)
{
    sum->n = avg->length;
    memcpy(sum->d, avg->digits, (size_t)sum->n);
    *negative = avg->negative;
    *scale = avg->scale;
#if LONG_MAX > 2147483647L
    if (avg->sum_words == 1) {
        magnitude_t words, minus;
        int words_negative;
        long_words(&words, avg->sum_plus, 2);
        long_words(&minus, avg->sum_minus, 2);
        words_negative = 0;
        signed_add(&words, &words_negative, &minus, 1);
        *scale = align_scales(sum, *scale, &words, avg->sum_scale);
        signed_add(sum, negative, &words, words_negative);
    }
#endif
}

/* The words' sum goes on in the digits; the words start over. */
static void average_flush(db_average_t *avg)
{
    magnitude_t sum;
    int negative, scale;
    if (avg->sum_words != 1) return;
    average_sum(avg, &sum, &negative, &scale);
    avg->length = sum.n;
    memcpy(avg->digits, sum.d, (size_t)sum.n);
    avg->negative = sum.n ? negative : 0;
    avg->scale = scale;
    avg->sum_words = 0;
    avg->sum_plus[0] = avg->sum_plus[1] = avg->sum_minus[0] = avg->sum_minus[1] = 0;
}

db_status_t db_average_add(db_t *db, db_average_t *avg, const db_value_t *value, int distinct)
{
    magnitude_t sum, term;
    int negative, scale, common;
    if (avg->count == DB_INTEGER_MAX)
        return db_fail(db, DB_RANGE, 0, "AVG input count exceeds INTEGER range");
    if (value->type == DB_DOUBLE) {
        avg->approximate = 1;
        avg->real += value->u.real;
        if (!finite_real(avg->real)) return db_fail(db, DB_RANGE, 0, "DOUBLE PRECISION AVG overflow");
        avg->count++;
        return DB_OK;
    }
#if LONG_MAX > 2147483647L
    /* While the values fit words at one scale: their sum there. */
    if (!distinct && avg->sum_words != 2) {
        unsigned long m;
        if (value_word(value, &m, &negative, &scale) && (!avg->sum_words || scale == avg->sum_scale)) {
            words_add(negative ? avg->sum_minus : avg->sum_plus, 2, m);
            avg->sum_words = 1;
            avg->sum_scale = scale;
            avg->count++;
            return DB_OK;
        }
        average_flush(avg);
    }
#endif
    sum.n = avg->length;
    memcpy(sum.d, avg->digits, (size_t)sum.n);
    unpack(value, &term, &negative, &scale);
    /* Equal DISTINCT values may carry different scales. Use their shortest
     * exact representation whichever representative the sorter retains. */
    if (distinct) {
        while (scale && (!term.n || !term.d[0])) {
            shift(&term, -1);
            scale--;
        }
    }
    common = align_scales(&sum, avg->scale, &term, scale);
    if (avg->negative == negative) add(&sum, &term);
    else if (compare(&sum, &term) >= 0) subtract(&sum, &term);
    else {
        subtract(&term, &sum);
        sum = term;
        avg->negative = negative;
    }
    avg->scale = common;
    avg->length = sum.n;
    if (!sum.n) avg->negative = 0;
    memcpy(avg->digits, sum.d, (size_t)sum.n);
    avg->count++;
    return DB_OK;
}

/* Words of 32 bits each, the most significant first, as digits. */
static void from_words(magnitude_t *a, const unsigned long *w, int count)
{
    magnitude_t base, part, next;
    int i;
    from_word(&base, 65536UL);
    multiply(&base, &base, &part);
    base = part;
    a->n = 0;
    for (i = 0; i < count; i++) {
        multiply(a, &base, &next);
        from_word(&part, w[i] & 0xFFFFFFFFUL);
        add(&next, &part);
        *a = next;
    }
}

/* a's floor(sqrt(a)), a digit at a time as by hand: each brings down a
 * pair of a's digits and takes the largest d with (20 root + d) d at most
 * what remains. */
static void square_root(const magnitude_t *a, magnitude_t *root)
{
    magnitude_t rem, base, trial, digit;
    int i, d;
    root->n = 0;
    rem.n = 0;
    for (i = (a->n + 1) / 2; i-- > 0;) {
        if (rem.n) {
            memmove(rem.d + 2, rem.d, (size_t)rem.n);
            rem.n += 2;
        } else rem.n = 2;
        rem.d[0] = a->d[2 * i];
        rem.d[1] = (unsigned char)(2 * i + 1 < a->n ? a->d[2 * i + 1] : 0);
        trim(&rem);
        base = *root;
        times_small(&base, 20);
        for (d = 9; d > 0; d--) {
            trial = base;
            from_word(&digit, (unsigned long)d);
            add(&trial, &digit);
            times_small(&trial, (unsigned)d);
            if (compare(&trial, &rem) <= 0) break;
        }
        if (d) subtract(&rem, &trial);
        if (root->n) shift(root, 1);
        else if (d) root->n = 1;
        if (root->n) root->d[0] = (unsigned char)d;
    }
}

/* a += b, both signed, at one scale. */
static void signed_add(magnitude_t *a, int *na, const magnitude_t *b, int nb)
{
    magnitude_t t;
    if (*na == nb) add(a, b);
    else if (compare(a, b) >= 0) subtract(a, b);
    else {
        t = *b;
        subtract(&t, a);
        *a = t;
        *na = nb;
    }
    if (!a->n) *na = 0;
}

/* Adds a square at its scale to the squares' sum. */
static db_status_t squares_add(db_t *db, db_average_t *avg, magnitude_t *square, int scale)
{
    magnitude_t sum;
    int common;
    sum.n = avg->squares_length;
    memcpy(sum.d, avg->squares, (size_t)sum.n);
    common = scale > avg->squares_scale ? scale : avg->squares_scale;
    if ((common > avg->squares_scale && sum.n + common - avg->squares_scale > (int)sizeof(avg->squares)) ||
        square->n + common - scale > (int)sizeof(avg->squares))
        return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
    align_scales(&sum, avg->squares_scale, square, scale);
    add(&sum, square);
    if (sum.n > (int)sizeof(avg->squares)) return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
    avg->squares_scale = common;
    avg->squares_length = sum.n;
    memcpy(avg->squares, sum.d, (size_t)sum.n);
    return DB_OK;
}

#if LONG_MAX > 2147483647L
/* An exact value's digits as a word below 10^18, its sign and scale: 0
 * when they do not fit. */
static int value_word(const db_value_t *v, unsigned long *m, int *negative, int *scale)
{
    int i, top;
    if (v->type == DB_INTEGER) {
        *negative = v->u.basic.integer < 0;
        *m = *negative ? 0UL - (unsigned long)v->u.basic.integer : (unsigned long)v->u.basic.integer;
        *scale = 0;
        return 1;
    }
    top = top_pair(v);
    if (top > 8) return 0;
    for (*m = 0, i = top; i >= 0; i--) *m = *m * 100 + v->u.num.pair[i];
    *negative = v->u.num.negative && *m;
    *scale = v->u.num.scale;
    return 1;
}

/* w += v over words of 64 bits, the least significant first. */
static void words_add(unsigned long *w, int count, unsigned long v)
{
    int i;
    w[0] += v;
    if (w[0] >= v) return;
    for (i = 1; i < count && !++w[i]; i++) {}
}

/* Words of 64 bits, the least significant first, as digits. */
static void long_words(magnitude_t *a, const unsigned long *w, int count)
{
    unsigned long halves[6];
    int i;
    for (i = 0; i < count; i++) {
        halves[i * 2] = w[count - 1 - i] >> 32;
        halves[i * 2 + 1] = w[count - 1 - i] & 0xFFFFFFFFUL;
    }
    from_words(a, halves, 2 * count);
}

/* The words' Σx (signed), at their scale, and Σx², at twice it. */
static void word_sums(const db_average_t *avg, magnitude_t *sum, int *negative, magnitude_t *squares)
{
    magnitude_t minus;
    long_words(sum, avg->word_plus, 2);
    long_words(&minus, avg->word_minus, 2);
    *negative = 0;
    signed_add(sum, negative, &minus, 1);
    long_words(squares, avg->word_squares, 3);
}

/* The words' sums go on in digits, once a value does not fit them. */
static db_status_t words_flush(db_t *db, db_average_t *avg)
{
    magnitude_t sum, square;
    int negative;
    db_value_t total;
    db_status_t status;
    if (avg->words != 1) return DB_OK;
    avg->words = 2;
    word_sums(avg, &sum, &negative, &square);
    if (sum.n > DB_PRECISION) return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
    /* Added as db_average_add adds a value, uncounted. */
    pack(&total, DB_DECIMAL, &sum, negative, avg->word_scale);
    avg->count--;
    status = db_average_add(db, avg, &total, 0);
    if (status != DB_OK) return status;
    return squares_add(db, avg, &square, 2 * avg->word_scale);
}
#endif

db_status_t db_variance_add(db_t *db, db_average_t *avg, const db_value_t *value)
{
    magnitude_t x, square;
    int negative, scale;
    db_status_t status;
    if (avg->count == DB_INTEGER_MAX)
        return db_fail(db, DB_RANGE, 0, "aggregate input count exceeds INTEGER range");
    if (value->type == DB_DOUBLE) {
        /* Welford's update keeps the running mean and squared deviations
         * stable. */
        double v, delta;
        v = value->u.real;
        avg->approximate = 1;
        avg->count++;
        delta = v - avg->mean;
        avg->mean += delta / (double)avg->count;
        avg->m2 += delta * (v - avg->mean);
        if (!finite_real(avg->m2)) return db_fail(db, DB_RANGE, 0, "variance overflow");
        return DB_OK;
    }
    /* Its sum goes to the digits, through its own words first. */
    avg->sum_words = 2;
#if LONG_MAX > 2147483647L
    if (avg->words != 2) {
        /* While the values fit words at one scale: their sums there. */
        unsigned long m, high, low, a1, a0, middle;
        if (value_word(value, &m, &negative, &scale) && (!avg->words || scale == avg->word_scale)) {
            words_add(negative ? avg->word_minus : avg->word_plus, 2, m);
            if (!(m >> 32)) words_add(avg->word_squares, 3, m * m);
            else {
                /* m² in two words: m = a1 2^32 + a0. */
                a1 = m >> 32;
                a0 = m & 0xFFFFFFFFUL;
                middle = 2 * a1 * a0;
                low = a0 * a0;
                high = a1 * a1 + (middle >> 32);
                low += middle << 32;
                if (low < (middle << 32)) high++;
                words_add(avg->word_squares, 3, low);
                words_add(avg->word_squares + 1, 2, high);
            }
            avg->words = 1;
            avg->word_scale = scale;
            avg->count++;
            return DB_OK;
        }
        status = words_flush(db, avg);
        if (status != DB_OK) return status;
        avg->words = 2;
    }
#endif
    status = db_average_add(db, avg, value, 0);
    if (status != DB_OK) return status;
    unpack(value, &x, &negative, &scale);
    multiply(&x, &x, &square);
    return squares_add(db, avg, &square, 2 * scale);
}

/* Welford's update for two variables: the co-moment uses the old X
 * deviation and the new Y mean. */
db_status_t db_covariance_add(db_t *db, db_average_t *avg, const db_value_t *value)
{
    double x, y, dx, dy;
    if (avg->count == DB_INTEGER_MAX)
        return db_fail(db, DB_RANGE, 0, "aggregate input count exceeds INTEGER range");
    y = value->u.pair.y;
    x = value->u.pair.x;
    avg->count++;
    dx = x - avg->mean_x;
    avg->mean_x += dx / (double)avg->count;
    dy = y - avg->mean;
    avg->mean += dy / (double)avg->count;
    avg->m2_x += dx * (x - avg->mean_x);
    avg->m2 += dy * (y - avg->mean);
    avg->c_xy += dx * (y - avg->mean);
    if (!finite_real(avg->m2) || !finite_real(avg->m2_x) || !finite_real(avg->c_xy))
        return db_fail(db, DB_RANGE, 0, "covariance overflow");
    return DB_OK;
}

static void pair_result(db_aggregate_kind_t kind, const db_average_t *avg, db_value_t *out)
{
    double n, r;
    db_value_clear(out);
    if (kind == AGG_REGR_COUNT) {
        /* A BIGINT, as PostgreSQL's. */
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)avg->count;
        db_widen(out, DB_BIGINT);
        return;
    }
    if (!avg->count || (kind == AGG_COVAR_SAMP && avg->count < 2)) return;
    n = (double)avg->count;
    switch (kind) {
    case AGG_COVAR_POP: r = avg->c_xy / n; break;
    case AGG_COVAR_SAMP: r = avg->c_xy / (n - 1); break;
    case AGG_CORR:
        if (avg->m2_x <= 0 || avg->m2 <= 0) return;
        r = avg->c_xy / sqrt(avg->m2_x * avg->m2);
        if (r > 1) r = 1;
        if (r < -1) r = -1;
        break;
    case AGG_REGR_SLOPE:
        if (avg->m2_x <= 0) return;
        r = avg->c_xy / avg->m2_x;
        break;
    case AGG_REGR_INTERCEPT:
        if (avg->m2_x <= 0) return;
        r = avg->mean - avg->c_xy / avg->m2_x * avg->mean_x;
        break;
    case AGG_REGR_R2:
        if (avg->m2_x <= 0) return;
        r = avg->m2 <= 0 ? 1 : avg->c_xy * avg->c_xy / (avg->m2_x * avg->m2);
        if (r > 1) r = 1;
        break;
    case AGG_REGR_AVGX: r = avg->mean_x; break;
    case AGG_REGR_AVGY: r = avg->mean; break;
    case AGG_REGR_SXX: r = avg->m2_x < 0 ? 0 : avg->m2_x; break;
    case AGG_REGR_SYY: r = avg->m2 < 0 ? 0 : avg->m2; break;
    default: r = avg->c_xy; break;
    }
    if (!finite_real(r)) return;
    out->type = DB_DOUBLE;
    out->u.real = r;
}

/* num, at scale ns, over den, rounded half away from zero at scale. */
static db_status_t rounded_quotient(db_t *db, const magnitude_t *num, int ns, const magnitude_t *den, int scale,
                                    magnitude_t *q)
{
    magnitude_t a, b, rem;
    a = *num;
    b = *den;
    if (a.n + (scale > ns ? scale - ns : 0) > (int)sizeof(a.d) - 2 ||
        b.n + (ns > scale ? ns - scale : 0) > (int)sizeof(b.d) - 2)
        return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
    if (scale >= ns) shift(&a, scale - ns);
    else shift(&b, ns - scale);
    divide(&a, &b, q, &rem);
    add(&rem, &rem);
    if (compare(&rem, &b) >= 0) increment(q);
    return DB_OK;
}

/* VAR and STDDEV of exact values, a DECIMAL, as PostgreSQL's numeric
 * aggregates compute them: (n Σx² - (Σx)²) over n (n - 1), or over n² for
 * the population, at the scale its division picks, rounded; the standard
 * deviation the square root of that, at that scale. A scale too large for
 * the digits a decimal holds is cut, rounding once. */
static db_status_t exact_variance(db_t *db, db_aggregate_kind_t kind, const db_average_t *avg, db_value_t *out)
{
    magnitude_t s1, s2, count, a, b, den, q, m, root;
    int negative, scale1, scale2, target, scale, digit, places;
    unsigned long n;
    n = avg->count;
#if LONG_MAX > 2147483647L
    if (avg->words == 1) {
        word_sums(avg, &s1, &negative, &s2);
        scale1 = avg->word_scale;
        scale2 = 2 * scale1;
    } else
#endif
    {
        s1.n = avg->length;
        memcpy(s1.d, avg->digits, (size_t)s1.n);
        scale1 = avg->scale;
        s2.n = avg->squares_length;
        memcpy(s2.d, avg->squares, (size_t)s2.n);
        scale2 = avg->squares_scale;
    }
    from_word(&count, n);
    multiply(&count, &s2, &a);
    multiply(&s1, &s1, &b);
    target = 2 * scale1 > scale2 ? 2 * scale1 : scale2;
    if (a.n + target - scale2 > (int)sizeof(a.d) - 2 || b.n + target - 2 * scale1 > (int)sizeof(b.d) - 2)
        return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
    shift(&a, target - scale2);
    shift(&b, target - 2 * scale1);
    db_value_clear(out);
    if (compare(&a, &b) <= 0) {
        /* No spread (or rounding's below none): 0. */
        out->type = DB_DECIMAL;
        return DB_OK;
    }
    subtract(&a, &b);
    from_word(&den, kind == AGG_VAR_SAMP || kind == AGG_STDDEV_SAMP ? n * (n - 1) : n * n);
    scale = division_scale(&a, target, &den, 0);
    if (rounded_quotient(db, &a, target, &den, scale, &q) != DB_OK) return DB_RANGE;
    if (kind == AGG_VAR_POP || kind == AGG_VAR_SAMP) {
        while (q.n > DB_PRECISION) {
            if (!scale) return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
            scale = q.n - DB_PRECISION > scale ? 0 : scale - (q.n - DB_PRECISION);
            if (rounded_quotient(db, &a, target, &den, scale, &q) != DB_OK) return DB_RANGE;
        }
        pack(out, DB_DECIMAL, &q, 0, scale);
        return DB_OK;
    }
    /* The root of the variance at its scale, to a digit past it, then
     * rounded: as many places as fit. */
    for (places = scale;; places--) {
        m = q;
        if (2 * (places + 1) >= scale) {
            if (m.n + 2 * (places + 1) - scale > (int)sizeof(m.d) - 2)
                return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
            shift(&m, 2 * (places + 1) - scale);
        } else shift(&m, 2 * (places + 1) - scale);
        square_root(&m, &root);
        digit = root.n ? root.d[0] : 0;
        shift(&root, -1);
        if (digit >= 5) increment(&root);
        if (root.n <= DB_PRECISION) break;
        if (!places) return db_fail(db, DB_RANGE, 0, "value overflows numeric format");
    }
    pack(out, DB_DECIMAL, &root, 0, places);
    return DB_OK;
}

db_status_t db_aggregate_result(db_t *db, db_aggregate_kind_t kind, const db_average_t *avg, db_value_t *out)
{
    double variance;
    unsigned long n;
    if (kind == AGG_AVG) {
        db_average_result(avg, out);
        return DB_OK;
    }
    if (DB_PAIR_AGGREGATE(kind)) {
        pair_result(kind, avg, out);
        return DB_OK;
    }
    db_value_clear(out);
    n = avg->count;
    if (!n || ((kind == AGG_VAR_SAMP || kind == AGG_STDDEV_SAMP) && n < 2)) return DB_OK;
    if (!avg->approximate) return exact_variance(db, kind, avg, out);
    variance = avg->m2 / (double)(kind == AGG_VAR_SAMP || kind == AGG_STDDEV_SAMP ? n - 1 : n);
    if (variance < 0) variance = 0;
    out->type = DB_DOUBLE;
    out->u.real = kind == AGG_STDDEV_POP || kind == AGG_STDDEV_SAMP ? sqrt(variance) : variance;
    return DB_OK;
}

void db_average_result(const db_average_t *avg, db_value_t *out)
{
    magnitude_t sum, count, quotient, rem;
    unsigned long n;
    int scale, drop, adjust, negative, sum_scale;
    db_value_clear(out);
    if (!avg->count) return;
    if (avg->approximate) {
        out->type = DB_DOUBLE;
        out->u.real = avg->real / (double)avg->count;
        return;
    }
    average_sum(avg, &sum, &negative, &sum_scale);
    count.n = 0;
    for (n = avg->count; n; n /= 10)
        count.d[count.n++] = (unsigned char)(n % 10);
    /* The scale of the sum divided by the count, as PostgreSQL's AVG
     * gives it. */
    scale = division_scale(&sum, sum_scale, &count, 0);
    if (scale < sum_scale) {
        shift(&sum, scale - sum_scale);
        trim(&sum);
    } else shift(&sum, scale - sum_scale);
    divide(&sum, &count, &quotient, &rem);
    drop = quotient.n > DB_PRECISION ? quotient.n - DB_PRECISION : 0;
    if (drop) {
        adjust = quotient.d[drop-1] >= 5;
        shift(&quotient, -drop);
        scale -= drop;
    } else {
        add(&rem, &rem);
        adjust = compare(&rem, &count) >= 0;
    }
    if (adjust) increment(&quotient);
    if (quotient.n > DB_PRECISION) { shift(&quotient, -1); scale--; }
    pack(out, DB_DECIMAL, &quotient, negative, scale);
}

/* Index keys and persisted BIGINTs use the same eight little-endian bytes. */
int db_primary_key(const db_value_t *v, db_key_t *out)
{
    magnitude_t a;
    int neg,scale,i,j,carry,k;
    unsigned long small;
    memset(out,0,sizeof(*out));
    if (v->type == DB_INTEGER) {
        small = (unsigned long)v->u.basic.integer;
        for (j=0; j<4; j++) { out->bytes[j]=(unsigned char)(small & 255UL); small >>= 8; }
        memset(out->bytes+4,v->u.basic.integer < 0 ? 255 : 0,4);
        return 1;
    }
    if (!db_is_wide(v->type)) return 0;
    if (sizeof(unsigned long) >= 8 && !v->u.num.scale && (i = top_pair(v)) < 9) {
        /* Below 10^18, within a long of 64 bits: its two's complement. */
        for (small = 0; i >= 0; i--) small = small * 100UL + v->u.num.pair[i];
        if (v->u.num.negative) small = 0UL - small;
        for (j = 0; j < 8; j++) {
            out->bytes[j] = (unsigned char)(small & 255UL);
            small >>= 8;
        }
        return 1;
    }
    unpack(v,&a,&neg,&scale);
    for (i=0; i<scale && i<a.n; i++) if (a.d[i]) return 0;
    shift(&a,-scale);
    if (!fits_bigint(&a,neg)) return 0;
    for (i=a.n; i-- > 0;) {
        carry = a.d[i];
        for (j=0; j<8; j++) {
            k = 10*out->bytes[j]+carry;
            out->bytes[j]=(unsigned char)(k % 256); carry=k/256;
        }
    }
    if (neg) {
        carry=1;
        for (j=0; j<8; j++) {
            k=255-out->bytes[j]+carry; out->bytes[j]=(unsigned char)(k % 256); carry=k/256;
        }
    }
    return 1;
}

/* A BIGINT's key from its value: two's complement, low byte first, as
 * db_primary_key writes it. */
void db_long_key(long k, db_key_t *out)
{
    unsigned long u;
    int j;
    memset(out, 0, sizeof(*out));
    u = (unsigned long)k;
    for (j = 0; j < 8; j++) {
        out->bytes[j] = (unsigned char)(u & 255UL);
        u >>= 8;
    }
    if (sizeof(long) < 8 && k < 0) memset(out->bytes + sizeof(long), 255, 8 - sizeof(long));
}

/* The integers a DOUBLE equals, as a comparison of an exact number with a
 * DOUBLE reads them (the integer rounded to binary64): none for a fraction
 * or a value past BIGINT, one below 2^53, and from 2^53 on every
 * neighbour that rounds to it. Returns how many, *first the lowest. */
size_t db_double_keys(double x, long *first)
{
    long k, lo, hi;
    *first = 0;
    if (x - x != 0.0) return 0;
    if (x >= 9223372036854775808.0) {
        if (x > 9223372036854775808.0 || sizeof(long) < 8) return 0;
        k = LONG_MAX;
    } else if (x < -9223372036854775808.0) return 0;
    else if (sizeof(long) < 8 && (x > (double)LONG_MAX || x < (double)LONG_MIN)) return 0;
    else k = (long)x;
    if ((double)k != x) return 0;
    lo = hi = k;
    if (x >= 9007199254740992.0 || x <= -9007199254740992.0) {
        while (hi < LONG_MAX && (double)(hi + 1) == x) hi++;
        while (lo > LONG_MIN && (double)(lo - 1) == x) lo--;
    }
    *first = lo;
    return (size_t)((unsigned long)hi - (unsigned long)lo) + 1;
}

/* A value a probe of an integer key reads: 1 with its key, 0 when no key
 * can equal it, -1 when several can (a DOUBLE from 2^53 on). */
int db_probe_key(const db_value_t *v, db_key_t *out)
{
    long first;
    size_t n;
    if (v->type != DB_DOUBLE) return db_primary_key(v, out);
    n = db_double_keys(v->u.real, &first);
    if (n != 1) return n ? -1 : 0;
    db_long_key(first, out);
    return 1;
}

void db_decode_bigint(const db_key_t *key, db_value_t *out)
{
    magnitude_t a;
    int neg,i,j,carry,k;
    unsigned char bytes[8];
    neg = key->bytes[7] >= 128; carry = neg;
    for (i=0; i<8; i++) {
        k = neg ? 255-key->bytes[i]+carry : key->bytes[i];
        bytes[i]=(unsigned char)(k % 256); carry=k/256;
    }
    a.n=0;
    for (i=8; i-- > 0;) {
        carry=bytes[i];
        for (j=0; j<a.n || carry; j++) {
            k = carry + (j<a.n ? 256*a.d[j] : 0);
            if (j==a.n) a.n++;
            a.d[j]=(unsigned char)(k%10); carry=k/10;
        }
    }
    pack(out,DB_BIGINT,&a,neg,0);
}

db_value_t db_row_id_value(unsigned long id)
{
    size_t i;
    db_value_t value;
    db_value_clear(&value);
    if (id) {
        value.type = DB_BIGINT;
        i = 0;
        while (id) {
            value.u.num.pair[i++] = (unsigned char)(id % 100UL);
            id /= 100UL;
        }
    }
    return value;
}

/* Use the portable two's-complement key representation for both widths.
 * No host signed shifts, implementation-defined narrowing or C99 int64_t. */
void db_bitwise(db_op_t op, const db_value_t *left, const db_value_t *right, db_value_t *out)
{
    db_key_t a, b;
    size_t i, width;
    unsigned int bits;
    unsigned long low;
    long count;
    int shift;
    shift = op == OP_SHIFT_LEFT || op == OP_SHIFT_RIGHT;
    width = left->type == DB_BIGINT || (!shift && right->type == DB_BIGINT) ? 8 : 4;
    db_primary_key(left, &a);
    if (op != OP_BITNOT && op != OP_BIT_COUNT) db_primary_key(right, &b);
    count = 0;
    if (shift) {
        /* PostgreSQL's x << n and x >> n: n taken modulo the width in bits
         * (as the processor does), >> keeping the sign. */
        db_key_t r;
        size_t whole, from;
        unsigned int part, fill, lo, hi;
        whole = (size_t)(b.bytes[0] & (unsigned char)(width * 8 - 1));
        part = (unsigned int)(whole % 8);
        whole /= 8;
        fill = op == OP_SHIFT_RIGHT && (a.bytes[width - 1] & 0x80U) ? 0xFFU : 0;
        for (i = 0; i < width; i++) {
            if (op == OP_SHIFT_LEFT) {
                lo = i >= whole ? a.bytes[i - whole] : 0;
                hi = i >= whole + 1 ? a.bytes[i - whole - 1] : 0;
                r.bytes[i] = (unsigned char)(((lo << part) | (part ? hi >> (8 - part) : 0)) & 0xFFU);
            } else {
                from = i + whole;
                lo = from < width ? a.bytes[from] : fill;
                hi = from + 1 < width ? a.bytes[from + 1] : fill;
                r.bytes[i] = (unsigned char)(((lo >> part) | (part ? hi << (8 - part) : 0)) & 0xFFU);
            }
        }
        for (i = 0; i < width; i++) a.bytes[i] = r.bytes[i];
    } else for (i = 0; i < width; i++) {
        if (op == OP_BITAND) a.bytes[i] &= b.bytes[i];
        else if (op == OP_BITOR) a.bytes[i] |= b.bytes[i];
        else if (op == OP_BITXOR) a.bytes[i] ^= b.bytes[i];
        else if (op == OP_BITNOT) a.bytes[i] ^= 255U;
        else {
            bits = a.bytes[i];
            while (bits) { bits &= bits - 1U; count++; }
        }
    }
    db_value_clear(out);
    if (op == OP_BIT_COUNT) {
        out->type = DB_INTEGER;
        out->u.basic.integer = count;
    } else if (width == 8) db_decode_bigint(&a, out);
    else {
        low = 0;
        for (i = width; i > 0; i--) low = (low << 8) | a.bytes[i-1];
        out->type = DB_INTEGER;
        out->u.basic.integer = low <= DB_INTEGER_MAX ? (long)low : -1L - (long)(4294967295UL - low);
    }
}

/* The maps mix the hash themselves: the key's halves folded suffice. */
static unsigned long key_half(const unsigned char *b)
{
    return (unsigned long)b[0] | ((unsigned long)b[1] << 8) | ((unsigned long)b[2] << 16) |
           ((unsigned long)b[3] << 24);
}

static unsigned long key_hash(const void *key, void *user)
{
    const unsigned char *b;
    (void)user;
    b = ((const db_key_t *)key)->bytes;
    return (key_half(b) ^ (key_half(b + 4) * 0x9E3779B1UL)) & 0xFFFFFFFFUL;
}

static bool key_equal(const void *a, const void *b, void *user)
{
    const unsigned char *x, *y;
    (void)user;
    x = ((const db_key_t *)a)->bytes;
    y = ((const db_key_t *)b)->bytes;
    return key_half(x) == key_half(y) && key_half(x + 4) == key_half(y + 4);
}

void db_key_config(db_t *db, ds_rh_map_config_t *config)
{
    ds_rh_map_config_init(config);
    config->key_size = sizeof(db_key_t); config->value_size = sizeof(size_t);
    config->hash = key_hash; config->equal = key_equal; config->context = &db->context;
}

/* Elementary functions on DOUBLE PRECISION. Domain errors and non-finite
 * results report DB_RANGE instead of returning NaN or an infinity. */
db_status_t db_math_function(db_t *db, const db_instruction_t *ins, const db_value_t *args,
                             db_value_t *out)
{
    static const double pi = 3.14159265358979323846;
    double x, y, r;
    x = ins->index ? db_to_double(&args[0]) : 0.0;
    y = ins->index > 1 ? db_to_double(&args[1]) : 0.0;
    switch (ins->op) {
    case OP_SQRT:
        if (x < 0) return db_fail(db, DB_RANGE, ins->offset, "cannot take square root of a negative number");
        r = sqrt(x);
        break;
    case OP_CBRT:
        r = x < 0 ? -x : x;
        if (r != 0.0) {
            double root;
            root = pow(r, 1.0 / 3.0);
            root -= (root * root * root - r) / (3.0 * root * root);
            r = x < 0 ? -root : root;
        }
        break;
    case OP_EXP:
        r = exp(x);
        if (r == 0.0) return db_fail(db, DB_RANGE, ins->offset, "value out of range: underflow");
        break;
    case OP_LN: case OP_LOG10:
        if (x <= 0)
            return db_fail(db, DB_RANGE, ins->offset, x == 0 ? "cannot take logarithm of zero" :
                           "cannot take logarithm of a negative number");
        r = ins->op == OP_LN ? log(x) : log10(x);
        break;
    case OP_LOG:
        if (ins->index == 1) {
            if (x <= 0)
                return db_fail(db, DB_RANGE, ins->offset, x == 0 ? "cannot take logarithm of zero" :
                               "cannot take logarithm of a negative number");
            r = log10(x);
        } else {
            if (x <= 0 || y <= 0 || x == 1.0)
                return db_fail(db, DB_RANGE, ins->offset, "invalid logarithm base or argument");
            r = log(y) / log(x);
            {
                /* An exact power's logarithm is its exponent, which the
                 * quotient of two rounded logarithms can miss by an ulp:
                 * LOG(10, 1000) is 3, not 2.9999999999999996. */
                double n;
                n = floor(r + 0.5);
                if (n != r && fabs(r - n) < 1e-12 * (fabs(n) > 1.0 ? fabs(n) : 1.0) && pow(x, n) == y) r = n;
            }
        }
        break;
    case OP_SIN: r = sin(x); break;
    case OP_COS: r = cos(x); break;
    case OP_TAN: r = tan(x); break;
    case OP_COT:
        r = tan(x);
        if (r == 0.0) return db_fail(db, DB_RANGE, ins->offset, "cotangent is undefined");
        r = 1.0 / r;
        break;
    case OP_ASIN: case OP_ACOS:
        if (x < -1.0 || x > 1.0) return db_fail(db, DB_RANGE, ins->offset, "argument outside [-1, 1]");
        r = ins->op == OP_ASIN ? asin(x) : acos(x);
        break;
    case OP_ATAN: r = atan(x); break;
    case OP_ATAN2: r = atan2(x, y); break;
    case OP_SINH: r = sinh(x); break;
    case OP_COSH: r = cosh(x); break;
    case OP_TANH: r = tanh(x); break;
    case OP_DEGREES: r = x * (180.0 / pi); break;
    case OP_RADIANS: r = x * (pi / 180.0); break;
    case OP_PI: r = pi; break;
    case OP_POWER:
        if (x == 0.0 && y < 0)
            return db_fail(db, DB_RANGE, ins->offset, "zero raised to a negative power is undefined");
        if (x < 0 && floor(y) != y)
            return db_fail(db, DB_RANGE, ins->offset,
                           "a negative number raised to a non-integer power yields a complex result");
        r = pow(x, y);
        if (r == 0.0 && x != 0.0) return db_fail(db, DB_RANGE, ins->offset, "value out of range: underflow");
        break;
    default: return db_fail(db, DB_ERROR, ins->offset, "invalid math function");
    }
    return db_double_value(db, r, ins->offset, out);
}

/* Keys are eight-byte little-endian two's complement integers. */
int db_key_compare(const db_key_t *a, const db_key_t *b)
{
    unsigned long x, y;
    /* The high halves with the sign bit flipped, then the low halves. */
    x = ((unsigned long)(a->bytes[7] ^ 128) << 24) | ((unsigned long)a->bytes[6] << 16) |
        ((unsigned long)a->bytes[5] << 8) | a->bytes[4];
    y = ((unsigned long)(b->bytes[7] ^ 128) << 24) | ((unsigned long)b->bytes[6] << 16) |
        ((unsigned long)b->bytes[5] << 8) | b->bytes[4];
    if (x != y) return x < y ? -1 : 1;
    x = ((unsigned long)a->bytes[3] << 24) | ((unsigned long)a->bytes[2] << 16) |
        ((unsigned long)a->bytes[1] << 8) | a->bytes[0];
    y = ((unsigned long)b->bytes[3] << 24) | ((unsigned long)b->bytes[2] << 16) |
        ((unsigned long)b->bytes[1] << 8) | b->bytes[0];
    if (x != y) return x < y ? -1 : 1;
    return 0;
}

void db_note_key(db_t *db, db_table_t *t, const db_key_t *key)
{
    if (!t->has_key_high || db_key_compare(key, &t->key_high) > 0) {
        t->key_high = *key;
        t->has_key_high = 1;
    }
    if (t->key_order) db_key_order_note(db, t, key);
}

/* Advance *next past the largest key, to at least 1, and return it as a
 * value of the primary key column's type. */
db_status_t db_next_key(db_t *db, db_table_t *t, db_key_t *next, db_value_t *out)
{
    unsigned char digits[8];
    char text[24], reversed[24];
    size_t i, n;
    unsigned remainder;
    db_column_t *column;
    /* A copy's highest key lags the primary's (writeset.c). */
    if (db->reader_copy && !db->applying) return db_reader_refuses(db, "a generated key");
    if (next->bytes[7] & 128) memset(next, 0, sizeof(*next));
    for (i = 0; i < 8; i++) if (++next->bytes[i]) break;
    if (next->bytes[7] & 128) return db_fail(db, DB_RANGE, 0, "primary key space exhausted");
    column = (db_column_t *)ds_vec_at(&t->columns, t->primary);
    db_value_clear(out);
    if (column->type == DB_INTEGER) {
        if (next->bytes[7] || next->bytes[6] || next->bytes[5] || next->bytes[4] || next->bytes[3] & 128)
            return db_fail(db, DB_RANGE, 0, "primary key space exhausted");
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)next->bytes[0] | ((long)next->bytes[1] << 8) |
                               ((long)next->bytes[2] << 16) | ((long)next->bytes[3] << 24);
        return DB_OK;
    }
    /* Positive 63-bit value to decimal by repeated division of the bytes. */
    memcpy(digits, next->bytes, 8);
    n = 0;
    do {
        remainder = 0;
        for (i = 8; i-- > 0;) {
            unsigned current;
            current = (remainder << 8) | digits[i];
            digits[i] = (unsigned char)(current / 10);
            remainder = current % 10;
        }
        reversed[n++] = (char)('0' + remainder);
        for (i = 0; i < 8 && !digits[i]; i++) {}
    } while (i < 8);
    for (i = 0; i < n; i++) text[i] = reversed[n - 1 - i];
    return db_parse_number(db, text, n, 0, DB_BIGINT, 0, out);
}
