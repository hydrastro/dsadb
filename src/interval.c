#include "internal.h"
#include <math.h>
#include <stdio.h>

/* INTERVAL YEAR TO MONTH and INTERVAL DAY TO SECOND (SQL:2023 4.6.3,
 * F052). A year-month interval is a whole number of months and a day-time
 * interval a number of seconds with six decimal places; both are kept in
 * u.num. Qualifiers decide how text is read, which class a column or
 * CAST has, and what an assignment truncates or rounds; values print as
 * [-]Y-M or [-][D ]HH:MM:SS[.ffffff]. Months stay below 10^9 and seconds
 * below 10^14, so their integral parts are exact in a double. */

#define MONTH_LIMIT 999999999.0
#define SECOND_LIMIT 1e14

typedef struct span {
    int negative;
    double seconds;                /* Whole seconds. */
    long micros;                   /* 0 to 999999. */
} span_t;

int (db_is_interval)(int type)
{
    return type == DB_INTERVAL_YM || type == DB_INTERVAL_DT;
}

int db_interval_class(int qualifier)
{
    return DB_QUALIFIER_START(qualifier) <= DB_FIELD_MONTH ? DB_INTERVAL_YM : DB_INTERVAL_DT;
}

static db_status_t overflow(db_t *db, size_t offset)
{
    return db_fail(db, DB_RANGE, offset, "interval field overflow");
}

/* Whole seconds and microseconds of a day-time value. */
static void get_span(const db_value_t *v, span_t *s)
{
    size_t k;
    int digit, weight;
    double power;
    s->negative = v->u.num.negative;
    s->seconds = 0;
    s->micros = 0;
    power = 1;
    for (k = 0; k < 2 * sizeof(v->u.num.pair); k++) {
        digit = k % 2 ? v->u.num.pair[k / 2] / 10 : v->u.num.pair[k / 2] % 10;
        weight = (int)k - (int)v->u.num.scale;
        if (weight >= 0) {
            if (digit) s->seconds += digit * power;
            power *= 10;
        } else if (weight >= -6 && digit) {
            long m;
            int i;
            for (m = digit, i = weight + 6; i > 0; i--) m *= 10;
            s->micros += m;
        }
    }
    if (!s->seconds && !s->micros) s->negative = 0;
}

static double get_months(const db_value_t *v)
{
    size_t k;
    double months, power;
    int digit;
    months = 0;
    power = 1;
    for (k = 0; k < 2 * sizeof(v->u.num.pair); k++) {
        digit = k % 2 ? v->u.num.pair[k / 2] / 10 : v->u.num.pair[k / 2] % 10;
        if ((int)k < (int)v->u.num.scale) continue;
        if (digit) months += digit * power;
        power *= 10;
    }
    return v->u.num.negative ? -months : months;
}

static db_status_t make_months(db_t *db, double months, size_t offset, db_value_t *out)
{
    char text[40];
    db_status_t status;
    if (months > MONTH_LIMIT || months < -MONTH_LIMIT) return overflow(db, offset);
    sprintf(text, "%.0f", months < 0 ? -months : months);
    status = db_parse_number(db, text, strlen(text), months < 0, DB_DECIMAL, offset, out);
    if (status == DB_OK) out->type = (db_type_t)DB_INTERVAL_YM;
    return status;
}

static db_status_t make_span(db_t *db, const span_t *s, size_t offset, db_value_t *out)
{
    char text[48];
    db_status_t status;
    if (s->seconds >= SECOND_LIMIT) return overflow(db, offset);
    sprintf(text, "%.0f.%06ld", s->seconds, s->micros);
    status = db_parse_number(db, text, strlen(text), s->negative, DB_DECIMAL, offset, out);
    if (status == DB_OK) out->type = (db_type_t)DB_INTERVAL_DT;
    return status;
}

/* A signed span from whole seconds and microseconds of any sign; all
 * values stay integral and below 2^53, so the arithmetic is exact. */
static void normalize(span_t *s, double seconds, double micros)
{
    double carry;
    carry = floor(micros / 1000000.0);
    seconds += carry;
    micros -= carry * 1000000.0;       /* Now 0 <= micros < 1000000. */
    if (seconds >= 0) {
        s->negative = 0;
        s->seconds = seconds;
        s->micros = (long)micros;
    } else {
        s->negative = 1;
        s->seconds = micros > 0 ? -seconds - 1 : -seconds;
        s->micros = micros > 0 ? (long)(1000000.0 - micros) : 0;
    }
    if (!s->seconds && !s->micros) s->negative = 0;
}

/* Digits, with an optional sign and fraction, as a double. */
static double decimal_text(const char *text)
{
    double value, scale;
    int negative;
    negative = *text == '-';
    if (*text == '-' || *text == '+') text++;
    for (value = 0; *text >= '0' && *text <= '9'; text++) value = value * 10 + (*text - '0');
    if (*text == '.')
        for (text++, scale = 0.1; *text >= '0' && *text <= '9'; text++, scale /= 10) value += (*text - '0') * scale;
    return negative ? -value : value;
}

/* A DAY TO SECOND interval as whole minutes: 0 when it has a fraction. */
/* An interval's fields as PostgreSQL's to_char reads them, each with the
 * value's sign: years and months of a year-month value; days, hours (below
 * 24), minutes, seconds and microseconds of a day-time one. */
void db_interval_fields(const db_value_t *v, long *field)
{
    span_t s;
    double months, rest;
    int k;
    for (k = 0; k < 7; k++) field[k] = 0;
    if (v->type == DB_INTERVAL_YM) {
        months = get_months(v);
        field[0] = (long)(months / 12);
        field[1] = (long)(months - (double)field[0] * 12);
        return;
    }
    get_span(v, &s);
    field[2] = (long)floor(s.seconds / 86400);
    rest = s.seconds - (double)field[2] * 86400;
    field[3] = (long)(rest / 3600);
    field[4] = (long)(rest / 60) % 60;
    field[5] = (long)fmod(rest, 60);
    field[6] = s.micros;
    if (s.negative)
        for (k = 2; k < 7; k++) field[k] = -field[k];
}

int db_interval_minutes(const db_value_t *v, long *minutes)
{
    span_t s;
    if (v->type == DB_INTERVAL) {
        /* PostgreSQL's: whole minutes of time alone, within two days. */
        if (v->u.pgi.months || v->u.pgi.days || v->u.pgi.micros % 60000000L ||
            v->u.pgi.micros > 172800000000L || v->u.pgi.micros < -172800000000L)
            return 0;
        *minutes = v->u.pgi.micros / 60000000L;
        return 1;
    }
    if (v->type != DB_INTERVAL_DT) return 0;
    get_span(v, &s);
    if (s.micros || s.seconds > 86400.0 * 2 || s.seconds != (double)(long)s.seconds || (long)s.seconds % 60) return 0;
    *minutes = (long)s.seconds / 60;
    if (s.negative) *minutes = -*minutes;
    return 1;
}

double db_interval_length(const db_value_t *v)
{
    span_t s;
    if (v->type == DB_INTERVAL_YM) return get_months(v);
    get_span(v, &s);
    return (s.seconds * 1000000.0 + (double)s.micros) * (s.negative ? -1 : 1);
}

static double signed_seconds(const span_t *s)
{
    return s->negative ? -s->seconds : s->seconds;
}

static long signed_micros(const span_t *s)
{
    return s->negative ? -s->micros : s->micros;
}

/* ---- Text ---------------------------------------------------------------- */

size_t db_format_interval(const db_value_t *v, char *out)
{
    size_t n;
    if (v->type == DB_INTERVAL) return db_pgi_text(v, out);
    if (v->type == DB_INTERVAL_YM) {
        double months;
        months = get_months(v);
        n = (size_t)sprintf(out, "%s%.0f-%.0f", months < 0 ? "-" : "", floor(fabs(months) / 12),
                            fmod(fabs(months), 12));
    } else {
        span_t s;
        double days, rest;
        long hours, minutes, seconds;
        get_span(v, &s);
        days = floor(s.seconds / 86400);
        rest = s.seconds - days * 86400;
        hours = (long)(rest / 3600);
        minutes = (long)(rest - hours * 3600.0) / 60;
        seconds = (long)(rest - hours * 3600.0 - minutes * 60.0);
        n = 0;
        if (s.negative) out[n++] = '-';
        if (days) n += (size_t)sprintf(out + n, "%.0f ", days);
        n += (size_t)sprintf(out + n, "%02ld:%02ld:%02ld", hours, minutes, seconds);
        if (s.micros) {
            n += (size_t)sprintf(out + n, ".%06ld", s.micros);
            while (out[n - 1] == '0') n--;
        }
        out[n] = '\0';
    }
    return n;
}

static int digits(const char **p, const char *end, double *value, size_t limit)
{
    size_t count;
    *value = 0;
    for (count = 0; *p < end && **p >= '0' && **p <= '9'; (*p)++, count++) {
        if (count == limit) return 0;
        *value = *value * 10 + (**p - '0');
    }
    return count > 0;
}

/* Up to six fractional digits after a '.', as microseconds. */
static int fraction(const char **p, const char *end, long *micros)
{
    long scale;
    *micros = 0;
    if (*p >= end || **p != '.') return 1;
    (*p)++;
    for (scale = 100000; *p < end && **p >= '0' && **p <= '9'; (*p)++, scale /= 10) {
        if (!scale) return 0;
        *micros += (**p - '0') * scale;
    }
    return 1;
}

/* Text in the form the qualifier names: 'Y-M', 'D H:M:S.f', 'H:M', ...
 * A DAY TO SECOND value may omit its days, as values print. */
db_status_t db_parse_interval(db_t *db, const char *text, size_t size, int qualifier, size_t offset,
                              db_value_t *out)
{
    const char *p, *end;
    int start, last, field, negative;
    double value[7], number;
    long micros;
    span_t s;
    p = text;
    end = text + size;
    while (p < end && *p == ' ') p++;
    while (end > p && end[-1] == ' ') end--;
    start = DB_QUALIFIER_START(qualifier);
    last = DB_QUALIFIER_END(qualifier);
    negative = 0;
    if (p < end && (*p == '-' || *p == '+')) { negative = *p == '-'; p++; }
    memset(value, 0, sizeof(value));
    micros = 0;
    if (start == DB_FIELD_DAY && last == DB_FIELD_SECOND) {
        const char *q;
        for (q = p; q < end && *q != ' '; q++) {}
        if (q == end) start = DB_FIELD_HOUR;
    }
    for (field = start; field <= last; field++) {
        if (field > start) {
            int separator;
            separator = field == DB_FIELD_MONTH ? '-' : field == DB_FIELD_HOUR ? ' ' : ':';
            if (p >= end || *p != separator) goto invalid;
            p++;
        }
        if (!digits(&p, end, &number, field == start ? 15 : 2)) goto invalid;
        value[field] = number;
        if (field > start && ((field == DB_FIELD_MONTH && number > 11) || (field == DB_FIELD_HOUR && number > 23) ||
                              (field >= DB_FIELD_MINUTE && number > 59)))
            goto invalid;
        if (field == DB_FIELD_SECOND && !fraction(&p, end, &micros)) goto invalid;
    }
    if (p != end) goto invalid;
    if (start <= DB_FIELD_MONTH) {
        number = value[DB_FIELD_YEAR] * 12 + value[DB_FIELD_MONTH];
        return make_months(db, negative ? -number : number, offset, out);
    }
    s.negative = negative;
    s.seconds = value[DB_FIELD_DAY] * 86400 + value[DB_FIELD_HOUR] * 3600 + value[DB_FIELD_MINUTE] * 60 +
                value[DB_FIELD_SECOND];
    s.micros = micros;
    if (!s.seconds && !s.micros) s.negative = 0;
    return make_span(db, &s, offset, out);
invalid:
    return db_fail(db, DB_RANGE, offset, "invalid interval text for its qualifier");
}

/* '1 year 2 months', '3 days 04:05:06', '-1.5 hours': quantities with
 * units, all of one class. The class decides the type. */
db_status_t db_parse_interval_units(db_t *db, const char *text, size_t size, int wanted, size_t offset,
                                    db_value_t *out)
{
    static const struct { const char *name; int field; double factor; } units[] = {
        {"years", 1, 12}, {"year", 1, 12}, {"yrs", 1, 12}, {"yr", 1, 12}, {"y", 1, 12},
        {"months", 2, 1}, {"month", 2, 1}, {"mons", 2, 1}, {"mon", 2, 1},
        {"weeks", 3, 604800}, {"week", 3, 604800}, {"w", 3, 604800},
        {"days", 3, 86400}, {"day", 3, 86400}, {"d", 3, 86400},
        {"hours", 4, 3600}, {"hour", 4, 3600}, {"hrs", 4, 3600}, {"hr", 4, 3600}, {"h", 4, 3600},
        {"minutes", 5, 60}, {"minute", 5, 60}, {"mins", 5, 60}, {"min", 5, 60}, {"m", 5, 60},
        {"seconds", 6, 1}, {"second", 6, 1}, {"secs", 6, 1}, {"sec", 6, 1}, {"s", 6, 1},
        /* Below a second the factor counts microseconds. */
        {"milliseconds", 7, 1000}, {"millisecond", 7, 1000}, {"ms", 7, 1000},
        {"microseconds", 7, 1}, {"microsecond", 7, 1}, {"us", 7, 1}
    };
    const char *p, *end, *word;
    double months, seconds, micros, whole, part;
    long frac;
    int negative, any, ym, dt, i;
    size_t k, length;
    p = text;
    end = text + size;
    months = seconds = micros = 0;
    any = ym = dt = 0;
    for (;;) {
        while (p < end && *p == ' ') p++;
        if (p == end) break;
        negative = 0;
        if (*p == '-' || *p == '+') { negative = *p == '-'; p++; }
        if (!digits(&p, end, &whole, 15)) goto invalid;
        if (p < end && *p == ':') {
            /* H:M[:S[.f]] */
            double h, m, sec;
            h = whole;
            p++;
            if (!digits(&p, end, &m, 2) || m > 59) goto invalid;
            sec = 0;
            frac = 0;
            if (p < end && *p == ':') {
                p++;
                if (!digits(&p, end, &sec, 2) || sec > 59 || !fraction(&p, end, &frac)) goto invalid;
            }
            part = h * 3600 + m * 60 + sec;
            seconds += negative ? -part : part;
            micros += negative ? -frac : frac;
            dt = any = 1;
            continue;
        }
        frac = 0;
        if (!fraction(&p, end, &frac)) goto invalid;
        while (p < end && *p == ' ') p++;
        word = p;
        while (p < end && *p != ' ' && !(*p >= '0' && *p <= '9') && *p != '-' && *p != '+') p++;
        length = (size_t)(p - word);
        for (k = 0; k < sizeof(units) / sizeof(units[0]); k++) {
            if (strlen(units[k].name) != length) continue;
            for (i = 0; i < (int)length; i++) {
                int c;
                c = (unsigned char)word[i];
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (c != units[k].name[i]) break;
            }
            if (i == (int)length) break;
        }
        if (k == sizeof(units) / sizeof(units[0])) goto invalid;
        any = 1;
        if (units[k].field <= DB_FIELD_MONTH) {
            part = whole * units[k].factor + frac * units[k].factor / 1000000.0;
            if (part != floor(part)) return db_fail(db, DB_RANGE, offset, "interval has a fraction of a month");
            months += negative ? -part : part;
            ym = 1;
        } else if (units[k].field == 7) {
            /* Milliseconds and microseconds; finer parts round. */
            part = whole * units[k].factor + floor(frac * units[k].factor / 1000000.0 + 0.5);
            micros += negative ? -part : part;
            dt = 1;
        } else {
            part = whole * units[k].factor;
            seconds += negative ? -part : part;
            part = frac * units[k].factor;   /* Millionths of a unit: microseconds. */
            micros += negative ? -part : part;
            dt = 1;
        }
    }
    if (!any) goto invalid;
    if (ym && dt)
        return db_fail(db, DB_RANGE, offset, "an interval holds years and months or days and time, not both");
    if (wanted && (wanted == DB_INTERVAL_YM ? dt : ym))
        return db_fail(db, DB_TYPE, offset, "interval text has the other interval class");
    if (ym || wanted == DB_INTERVAL_YM) return make_months(db, months, offset, out);
    {
        span_t s;
        normalize(&s, seconds, micros);
        if (s.seconds >= SECOND_LIMIT) return overflow(db, offset);
        return make_span(db, &s, offset, out);
    }
invalid:
    return db_fail(db, DB_RANGE, offset, "invalid interval text");
}

/* ---- Qualifiers and arithmetic ------------------------------------------- */

/* Truncate to the qualifier's last field; round seconds to its precision. */
db_status_t db_interval_assign(db_t *db, int qualifier, int precision, db_value_t *v, size_t offset)
{
    int last;
    if (v->type == DB_NULL) return DB_OK;
    last = DB_QUALIFIER_END(qualifier);
    if (v->type == DB_INTERVAL_YM) {
        double months;
        if (last != DB_FIELD_YEAR) return DB_OK;
        months = get_months(v);
        months = months < 0 ? -floor(-months / 12) * 12 : floor(months / 12) * 12;
        return make_months(db, months, offset, v);
    } else {
        span_t s;
        double unit;
        static const long quantum[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
        get_span(v, &s);
        if (last < DB_FIELD_SECOND) {
            unit = last == DB_FIELD_DAY ? 86400 : last == DB_FIELD_HOUR ? 3600 : 60;
            s.seconds = floor(s.seconds / unit) * unit;
            s.micros = 0;
        } else if (precision < 6) {
            long q, rounded;
            q = quantum[precision < 0 ? 0 : precision];
            rounded = (s.micros + q / 2) / q * q;
            if (rounded >= 1000000) { s.seconds += 1; rounded -= 1000000; }
            s.micros = rounded;
        } else return DB_OK;
        if (!s.seconds && !s.micros) s.negative = 0;
        return make_span(db, &s, offset, v);
    }
}

/* A single-field interval from an exact number: CAST(5 AS INTERVAL DAY). */
db_status_t db_interval_from_number(db_t *db, int qualifier, const db_value_t *n, size_t offset,
                                    db_value_t *out)
{
    char text[64];
    int start;
    double amount;
    start = DB_QUALIFIER_START(qualifier);
    if (start != DB_QUALIFIER_END(qualifier))
        return db_fail(db, DB_TYPE, offset, "a number converts only to a single-field interval");
    if (n->type == DB_INTEGER) sprintf(text, "%ld", n->u.basic.integer);
    else if (n->type == DB_DOUBLE) sprintf(text, "%.6f", n->u.real);
    else db_format_number(n, text);
    amount = decimal_text(text);
    if (start <= DB_FIELD_MONTH) {
        if (amount != floor(amount)) return db_fail(db, DB_RANGE, offset, "interval has a fraction of a month");
        return make_months(db, start == DB_FIELD_YEAR ? amount * 12 : amount, offset, out);
    } else {
        static const double factor[] = {0, 0, 0, 86400, 3600, 60, 1};
        span_t s;
        double whole, micros;
        whole = floor(fabs(amount));
        micros = floor((fabs(amount) - whole) * factor[start] * 1000000.0 + 0.5);
        normalize(&s, whole * factor[start], micros);
        if (amount < 0 && (s.seconds || s.micros)) s.negative = 1;
        if (s.seconds >= SECOND_LIMIT) return overflow(db, offset);
        return make_span(db, &s, offset, out);
    }
}

/* SECOND field and EPOCH of a day-time value, signed, with six places. */
static db_status_t seconds_value(db_t *db, int negative, double whole, long micros, size_t offset,
                                 db_value_t *out)
{
    char text[48];
    sprintf(text, "%.0f.%06ld", whole, micros);
    return db_parse_number(db, text, strlen(text), negative && (whole || micros), DB_DECIMAL, offset, out);
}

db_status_t db_interval_extract(db_t *db, db_op_t op, const db_value_t *v, size_t offset, db_value_t *out)
{
    double field;
    db_value_clear(out);
    if (v->type == DB_INTERVAL_YM) {
        double months;
        months = get_months(v);
        field = op == OP_YEAR ? (months < 0 ? -floor(-months / 12) : floor(months / 12)) :
                                (months < 0 ? -fmod(-months, 12) : fmod(months, 12));
    } else {
        span_t s;
        double rest;
        get_span(v, &s);
        if (op == OP_EPOCH) return seconds_value(db, s.negative, s.seconds, s.micros, offset, out);
        rest = fmod(s.seconds, 86400);
        if (op == OP_SECOND) return seconds_value(db, s.negative, fmod(rest, 60), s.micros, offset, out);
        field = op == OP_DAY ? floor(s.seconds / 86400) : op == OP_HOUR ? floor(rest / 3600) :
                floor(fmod(rest, 3600) / 60);
        if (s.negative) field = -field;
    }
    if (field > DB_INTEGER_MAX || field < -DB_INTEGER_MAX)
        return db_fail(db, DB_RANGE, offset, "interval field exceeds INTEGER range");
    out->type = DB_INTEGER;
    out->u.basic.integer = (long)field;
    return DB_OK;
}

/* Result type of arithmetic with an interval, or of datetime - datetime;
 * -1 when unsupported. */
int db_interval_arithmetic_type(db_op_t op, int a, int b)
{
    int ia, ib;
    ia = db_is_any_interval(a);
    ib = db_is_any_interval(b);
    if (op == OP_NEG || op == OP_POS) return ia ? a : -1;
    if (op == OP_SUB && !ia && !ib) {
        /* TIMESTAMP and TIME differences; DATE - DATE stays a day count.
         * Values WITH TIME ZONE subtract their UTC instants. */
        if (db_has_zone(a) != db_has_zone(b) && a != DB_NULL && b != DB_NULL && a != DB_UNKNOWN && b != DB_UNKNOWN)
            return db_zone_mixed(a, b) ? DB_INTERVAL_DT : -1;
        a = db_zoneless(a);
        b = db_zoneless(b);
        if (a == DB_DATE && b == DB_DATE) return -1;
        if ((a == DB_TIME) != (b == DB_TIME)) return -1;
        if (db_is_temporal(a) && db_is_temporal(b)) return DB_INTERVAL_DT;
        return -1;
    }
    if (op == OP_ADD || op == OP_SUB) {
        /* PostgreSQL's interval beside any interval makes one; SQL's two
         * classes do not mix. */
        if (ia && ib) return a == b ? a : a == DB_INTERVAL || b == DB_INTERVAL ? DB_INTERVAL : -1;
        if (ia && (b == DB_NULL || b == DB_UNKNOWN)) return b == DB_UNKNOWN ? DB_UNKNOWN : a;
        if (ib && (a == DB_NULL || a == DB_UNKNOWN)) return a == DB_UNKNOWN ? DB_UNKNOWN : b;
        if (ib && op == OP_SUB) {
            if (!db_is_temporal(a)) return -1;
        } else if (ia && op == OP_ADD && db_is_temporal(b)) {
            int t;
            t = a; a = b; b = t;
            ia = 0; ib = 1;
        } else if (!ib || !db_is_temporal(a)) return -1;
        /* datetime +/- interval; WITH TIME ZONE stays so. */
        if (a == DB_TIME || a == DB_TIME_TZ) return b == DB_INTERVAL_DT || b == DB_INTERVAL ? a : -1;
        if (a == DB_DATE) return b == DB_INTERVAL_YM ? DB_DATE : DB_TIMESTAMP;
        return a == DB_TIMESTAMP_TZ ? DB_TIMESTAMP_TZ : DB_TIMESTAMP;
    }
    if (op == OP_MUL) {
        if (ia && (db_is_numeric(b) || b == DB_NULL || b == DB_UNKNOWN)) return a;
        if (ib && (db_is_numeric(a) || a == DB_NULL || a == DB_UNKNOWN)) return b;
        return -1;
    }
    if (op == OP_DIV) return ia && (db_is_numeric(b) || b == DB_NULL || b == DB_UNKNOWN) ? a : -1;
    return -1;
}

static db_status_t as_decimal(db_t *db, const db_value_t *v, size_t offset, db_value_t *out)
{
    char text[64];
    if (v->type == DB_DOUBLE) {
        sprintf(text, "%.17g", v->u.real);
        if (strchr(text, 'e') || strchr(text, 'E'))
            return db_fail(db, DB_RANGE, offset, "interval factor out of range");
        return db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, offset, out);
    }
    *out = *v;
    if (out->type == DB_INTEGER) {
        sprintf(text, "%ld", v->u.basic.integer);
        return db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, offset, out);
    }
    out->type = DB_DECIMAL;
    return DB_OK;
}

/* Back from an exact decimal: months truncate toward zero, seconds round
 * to microseconds half away from zero. */
static db_status_t from_decimal(db_t *db, int type, const db_value_t *d, size_t offset, db_value_t *out)
{
    char text[DB_NUMBER_BUFFER + 8], *point;
    double whole;
    long micros;
    span_t s;
    db_format_number(d, text);
    point = strchr(text, '.');
    if (type == DB_INTERVAL_YM) {
        if (point) *point = '\0';
        whole = decimal_text(text[0] == '-' ? text + 1 : text);
        return make_months(db, text[0] == '-' ? -whole : whole, offset, out);
    }
    micros = 0;
    if (point) {
        int i;
        char *q;
        *point = '\0';
        for (i = 0, q = point + 1; i < 7; i++) {
            int digit;
            digit = *q >= '0' && *q <= '9' ? *q++ - '0' : 0;
            if (i < 6) micros = micros * 10 + digit;
            else if (digit >= 5) micros++;
        }
    }
    whole = decimal_text(text[0] == '-' ? text + 1 : text);
    if (micros >= 1000000) { whole += 1; micros -= 1000000; }
    s.negative = text[0] == '-' && (whole || micros);
    s.seconds = whole;
    s.micros = micros;
    return make_span(db, &s, offset, out);
}

static db_status_t add_months_to(db_t *db, db_value_t *datetime, double months, size_t offset);

/* With PostgreSQL's interval (or two classes, or datetime - datetime as
 * PostgreSQL subtracts them): field by field, by numbers with fractions
 * cascading, and datetimes moved by months and days on the calendar (in
 * the session's zone for a timestamptz read as PostgreSQL's), then the
 * time. A DATE so moved is a TIMESTAMP. */
/* The interval between infinite datetimes, which an interval here
 * cannot hold (PostgreSQL 17's is infinite). */
static db_status_t infinite_difference(db_t *db, size_t offset)
{
    return db_fail_state(db, "22008", DB_RANGE, offset, "interval out of range");
}

static db_status_t pg_arithmetic(db_t *db, db_op_t op, const db_value_t *a, const db_value_t *b, size_t offset,
                                 db_value_t *out)
{
    int ia, ib;
    ia = db_is_any_interval(a->type);
    ib = db_is_any_interval(b->type);
    if (op == OP_POS) return db_pgi_from(db, a, offset, out);
    if (op == OP_NEG) return db_pgi_negate(db, a, offset, out);
    if (!ia && !ib && (db_infinite(a) || db_infinite(b))) return infinite_difference(db, offset);
    if (!ia && !ib) return db_pgi_difference(db, a, b, offset, out);
    if (op == OP_MUL || op == OP_DIV) {
        const db_value_t *factor;
        factor = ia ? b : a;
        return db_pgi_scale(db, ia ? a : b, factor->type == DB_DOUBLE ? factor->u.real : db_to_double(factor),
                            op == OP_DIV, offset, out);
    }
    if (ia && ib) return db_pgi_add(db, a, b, op == OP_SUB, offset, out);
    {
        const db_value_t *when, *amount;
        long months, days, micros;
        db_status_t status;
        when = ia ? b : a;
        amount = ia ? a : b;
        if (db_infinite(when)) {
            /* Infinity moved is infinity (a date's, a timestamp's). */
            *out = *when;
            if (out->type == DB_DATE) out->type = DB_TIMESTAMP;
            return DB_OK;
        }
        db_pgi_of(amount, &months, &days, &micros);
        if (op == OP_SUB) {
            months = -months;
            days = -days;
            micros = -micros;
        }
        *out = *when;
        if (out->type == DB_DATE) {
            out->type = DB_TIMESTAMP;
            out->u.temporal.second = out->u.temporal.microsecond = 0;
        }
        if (out->type == DB_TIMESTAMP_TZ && (months || days)) {
            /* Months and days on the local datetime; the time on the instant. */
            db_value_t shown, local;
            int session;
            session = db->settings[DB_SETTING_TIMESTAMPTZ_MODEL] != 0;
            shown = db_zone_reading(db, out);
            local = db_zone_local(&shown);
            status = db_pgi_move(db, &local, months, days, 0, offset);
            if (status != DB_OK) return status;
            status = db_zone_from_local(db, &local, session ? db_session_minutes_for(db, &local) : shown.zone, offset,
                                        out);
            if (status != DB_OK) return status;
            months = days = 0;
        }
        return db_pgi_move(db, out, months, days, micros, offset);
    }
}

db_status_t db_interval_arithmetic(db_t *db, db_op_t op, const db_value_t *a, const db_value_t *b,
                                   size_t offset, db_value_t *out)
{
    db_value_t x, y, r;
    db_status_t status;
    int ia, ib;
    ia = db_is_any_interval(a->type);
    ib = db_is_any_interval(b->type);
    db_value_clear(out);
    if (a->type == DB_INTERVAL || b->type == DB_INTERVAL || (ia && ib && a->type != b->type) ||
        (!ia && !ib && db->settings[DB_SETTING_INTERVAL_MODEL]))
        return pg_arithmetic(db, op, a, b, offset, out);
    if (op == OP_NEG || op == OP_POS) {
        *out = *a;
        if (op == OP_NEG) {
            size_t i;
            int nonzero;
            for (i = 0, nonzero = 0; i < sizeof(a->u.num.pair); i++) nonzero |= a->u.num.pair[i];
            out->u.num.negative = (unsigned char)(nonzero && !a->u.num.negative);
        }
        return DB_OK;
    }
    if (!ia && !ib && (db_infinite(a) || db_infinite(b))) return infinite_difference(db, offset);
    if (!ia && !ib) {
        /* datetime - datetime */
        span_t s;
        db_temporal_t p, q;
        p = a->u.temporal;
        q = b->u.temporal;
        if (db_zoneless(a->type) == DB_TIME) p.day = 0;
        if (db_zoneless(b->type) == DB_TIME) q.day = 0;
        if (a->type == DB_DATE) p.second = p.microsecond = 0;
        if (b->type == DB_DATE) q.second = q.microsecond = 0;
        normalize(&s, (double)(p.day - q.day) * 86400 + (double)(p.second - q.second),
                  (double)(p.microsecond - q.microsecond));
        return make_span(db, &s, offset, out);
    }
    if (op == OP_MUL || op == OP_DIV) {
        const db_value_t *interval, *factor;
        interval = ia ? a : b;
        factor = ia ? b : a;
        x = *interval;
        x.type = DB_DECIMAL;
        status = as_decimal(db, factor, offset, &y);
        if (status != DB_OK) return status;
        if (op == OP_DIV) {
            size_t i;
            int nonzero;
            for (i = 0, nonzero = 0; i < sizeof(y.u.num.pair); i++) nonzero |= y.u.num.pair[i];
            if (!nonzero) return db_fail(db, DB_RANGE, offset, "division by zero");
        }
        /* DECIMAL division keeps at least six places: enough for microseconds. */
        status = db_numeric_op(db, op, &x, &y, offset, &r);
        if (status != DB_OK) return overflow(db, offset);
        return from_decimal(db, interval->type, &r, offset, out);
    }
    if (ia && ib) {
        x = *a;
        y = *b;
        x.type = y.type = DB_DECIMAL;
        status = db_numeric_op(db, op, &x, &y, offset, &r);
        if (status != DB_OK) return overflow(db, offset);
        return from_decimal(db, a->type, &r, offset, out);
    }
    /* datetime +/- interval, interval + datetime */
    {
        const db_value_t *when, *amount;
        db_value_t shown, rest;
        int negate;
        when = ia ? b : a;
        amount = ia ? a : b;
        negate = op == OP_SUB;
        if (db_infinite(when)) {
            *out = *when;
            if (out->type == DB_DATE && amount->type != DB_INTERVAL_YM) out->type = DB_TIMESTAMP;
            return DB_OK;
        }
        if (when->type == DB_TIMESTAMP_TZ) {
            /* Months move the local datetime, in the value's own zone or,
             * as PostgreSQL reads timestamptz, the session's; there whole
             * days do too, as long as the zone's daylight saving makes
             * them. The rest of the time moves the instant. */
            int session;
            session = db->settings[DB_SETTING_TIMESTAMPTZ_MODEL] != 0;
            shown = db_zone_reading(db, when);
            if (amount->type == DB_INTERVAL_YM) {
                db_value_t local;
                double months;
                months = get_months(amount);
                local = db_zone_local(&shown);
                status = add_months_to(db, &local, negate ? -months : months, offset);
                if (status != DB_OK) return status;
                return db_zone_from_local(db, &local, session ? db_session_minutes_for(db, &local) : shown.zone,
                                          offset, out);
            }
            if (session && db->session_named) {
                span_t s;
                double days;
                get_span(amount, &s);
                days = floor(s.seconds / 86400);
                if (days > 0) {
                    db_value_t local;
                    double day;
                    local = db_zone_local(&shown);
                    day = (double)local.u.temporal.day + (s.negative != negate ? -days : days);
                    if (day < 0 || day > DB_LAST_DAY)
                        return db_fail(db, DB_RANGE, offset, "datetime arithmetic exceeds years 0001 through 9999");
                    local.u.temporal.day = (long)day;
                    status = db_zone_from_local(db, &local, db_session_minutes_for(db, &local), offset, &shown);
                    if (status != DB_OK) return status;
                    s.seconds -= days * 86400;
                    status = make_span(db, &s, offset, &rest);
                    if (status != DB_OK) return status;
                    amount = &rest;
                }
            }
            when = &shown;
        }
        *out = *when;
        if (amount->type == DB_INTERVAL_YM) {
            double months;
            months = get_months(amount);
            return add_months_to(db, out, negate ? -months : months, offset);
        } else {
            span_t s;
            double days, seconds, micros;
            get_span(amount, &s);
            if (negate) s.negative = !s.negative && (s.seconds || s.micros);
            if (out->type == DB_DATE) {
                out->type = DB_TIMESTAMP;
                out->u.temporal.second = out->u.temporal.microsecond = 0;
            }
            micros = (double)out->u.temporal.microsecond + (double)signed_micros(&s);
            seconds = (double)out->u.temporal.second + signed_seconds(&s) + floor(micros / 1000000.0);
            micros -= floor(micros / 1000000.0) * 1000000.0;
            days = floor(seconds / 86400);
            seconds -= days * 86400;
            out->u.temporal.second = (long)seconds;
            out->u.temporal.microsecond = (long)micros;
            if (db_zoneless(out->type) == DB_TIME) return DB_OK;
            days += (double)out->u.temporal.day;
            if (days < 0 || days > DB_LAST_DAY)
                return db_fail(db, DB_RANGE, offset, "datetime arithmetic exceeds years 0001 through 9999");
            out->u.temporal.day = (long)days;
            return DB_OK;
        }
    }
}

static db_status_t add_months_to(db_t *db, db_value_t *datetime, double months, size_t offset)
{
    long day;
    if (!db_add_months(datetime->u.temporal.day, months, &day))
        return db_fail(db, DB_RANGE, offset, "datetime arithmetic exceeds years 0001 through 9999");
    datetime->u.temporal.day = day;
    return DB_OK;
}

/* An exact average of intervals, from the DECIMAL that AVG produces. */
db_status_t db_interval_average(db_t *db, int type, db_value_t *v)
{
    if (v->type != DB_DECIMAL) return DB_OK;
    return from_decimal(db, type, v, 0, v);
}

static long digits_at(const char *s, size_t n, size_t *i, int count)
{
    long v;
    int k;
    v = 0;
    for (k = 0; k < count && *i < n && s[*i] >= '0' && s[*i] <= '9'; k++) v = v * 10 + (s[(*i)++] - '0');
    return v;
}

size_t db_interval_pg_text(int type, const char *s, size_t n, char out[DB_INTERVAL_TEXT])
{
    size_t i, k;
    int negative;
    i = 0;
    negative = n && s[0] == '-';
    if (negative) i++;
    out[0] = '\0';
    if (type == DB_INTERVAL_YM) {
        long y, m;
        y = digits_at(s, n, &i, 12);
        if (i < n && s[i] == '-') i++;
        m = digits_at(s, n, &i, 4);
        if (y) sprintf(out, "%s%ld year%s", negative ? "-" : "", y, y == 1 ? "" : "s");
        if (m) sprintf(out + strlen(out), "%s%s%ld mon%s", y ? " " : "", negative ? "-" : "", m, m == 1 ? "" : "s");
        if (!y && !m) strcpy(out, "00:00:00");
        return strlen(out);
    }
    {
        long days;
        size_t mark, clock;
        mark = i;
        days = digits_at(s, n, &i, 12);
        if (i < n && s[i] == ' ') {
            i++;
            clock = i;
        } else {
            days = 0;
            clock = mark;
        }
        if (days) sprintf(out, "%s%ld day%s", negative ? "-" : "", days, days == 1 ? "" : "s");
        k = strlen(out);
        /* The clock part unless it is zero beside days. */
        if (!days || strspn(s + clock, "0:.") != n - clock) {
            if (days) out[k++] = ' ';
            if (negative) out[k++] = '-';
            if (n - clock > DB_INTERVAL_TEXT - k - 1) n = clock + DB_INTERVAL_TEXT - k - 1;
            memcpy(out + k, s + clock, n - clock);
            k += n - clock;
        }
        out[k] = '\0';
        return k;
    }
}
