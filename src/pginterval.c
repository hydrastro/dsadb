/* PostgreSQL's interval (DB_INTERVAL): months, days and microseconds, each
 * with its own sign, as PostgreSQL keeps them (u.pgi). Its text as
 * PostgreSQL reads it (DecodeInterval's quantities with units, H:M:S,
 * SQL's Y-M and D H:M:S with a sign per field, ISO 8601's P..., 'ago')
 * and writes it (IntervalStyle postgres: 1 year 2 mons 3 days 04:05:06);
 * its comparisons, a month being 30 days and a day 24 hours; its
 * arithmetic with datetimes (months, then days on the calendar, then the
 * time), with intervals (field by field) and with numbers (fractions
 * cascading down: a month to 30 days, a day to 24 hours); EXTRACT,
 * justify_days, justify_hours, justify_interval, make_interval and age.
 * Months and days keep within 32 bits and microseconds within 64, as
 * PostgreSQL's do. A year-month or day-time value (DB_INTERVAL_YM, _DT)
 * that meets one becomes one: its months, or its days and time. */
#include "internal.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define USECS_PER_SEC 1000000L
#define USECS_PER_MINUTE 60000000L
#define USECS_PER_HOUR 3600000000L
#define USECS_PER_DAY 86400000000L
#define SECS_PER_DAY 86400.0
#define DAYS_PER_MONTH 30
#define MONTHS_PER_YEAR 12
#define I32_MAX 2147483647L
#define I32_MIN (-2147483647L - 1)

/* The fields DecodeInterval adds up: years, months, days, microseconds. */
typedef struct itm {
    long year, mon, mday, usec;
} itm_t;

/* Units of a quantity. */
enum { U_NONE, U_MICRO, U_MILLI, U_SECOND, U_MINUTE, U_HOUR, U_DAY, U_WEEK, U_MONTH, U_QUARTER, U_YEAR,
       U_DECADE, U_CENTURY, U_MILLENNIUM, U_AGO, U_IGNORE };

/* Token kinds (ParseDateTime's). */
enum { F_NUMBER, F_DATE, F_TIME, F_TZ, F_STRING, F_SPECIAL };

/* What went wrong: a bad format (22007), a field out of range (22015),
 * the whole out of range (22008). */
enum { E_OK, E_FORMAT, E_FIELD, E_RANGE };

/* The fields seen (DecodeInterval's fmask): each at most once. */
#define M_MICRO 1
#define M_MILLI 2
#define M_SECOND 4
#define M_MINUTE 8
#define M_HOUR 16
#define M_DAY 32
#define M_WEEK 64
#define M_MONTH 128
#define M_YEAR 256
#define M_DECADE 512
#define M_CENTURY 1024
#define M_MILLENNIUM 2048
#define M_ALL_SECS (M_SECOND | M_MILLI | M_MICRO)
#define M_TIME (M_HOUR | M_MINUTE | M_ALL_SECS)

/* ---- 64-bit arithmetic with overflow checks ------------------------------ */

static int add_ok(long a, long b, long *out)
{
    if ((b > 0 && a > LONG_MAX - b) || (b < 0 && a < LONG_MIN - b)) return 0;
    *out = a + b;
    return 1;
}

static int mul_ok(long a, long b, long *out)
{
    if (a && b) {
        if (a == -1 && b == LONG_MIN) return 0;
        if (b == -1 && a == LONG_MIN) return 0;
        if ((a > 0) == (b > 0) ? (a > 0 ? a > LONG_MAX / b : a < LONG_MAX / b)
                               : (a > 0 ? b < LONG_MIN / a : a < LONG_MIN / b))
            return 0;
    }
    *out = a * b;
    return 1;
}

static int fits32(long v)
{
    return v >= I32_MIN && v <= I32_MAX;
}

/* Division toward zero, whatever the compiler's / does with negatives
 * (C89 may round a negative quotient either way), without negating a. */
static long tdiv(long a, long b)
{
    long q, r;
    q = a / b;
    r = a % b;
    if (r != 0 && (r < 0) != (a < 0)) q++;
    return q;
}

/* a's remainder after division rounding down by b > 0: 0 to b - 1. */
static long floor_rem(long a, long b)
{
    long r;
    r = a % b;
    return r < 0 ? r + b : r;
}

static long trem(long a, long b)
{
    return a - tdiv(a, b) * b;
}

/* Division rounding down, and its remainder (0 to b - 1, b > 0). */
static long fdiv(long a, long b)
{
    long q;
    q = tdiv(a, b);
    if (q * b != a && a < 0) q--;
    return q;
}

/* ---- values ---------------------------------------------------------------- */

db_status_t db_pgi_set(db_t *db, long months, long days, long micros, size_t offset, db_value_t *out)
{
    if (!fits32(months) || !fits32(days)) return db_fail_state(db, "22008", DB_RANGE, offset, "interval out of range");
    db_value_clear(out);
    out->type = DB_INTERVAL;
    out->u.pgi.months = months;
    out->u.pgi.days = days;
    out->u.pgi.micros = micros;
    return DB_OK;
}

/* A year-month or day-time value as months, or as days and time (each with
 * the value's sign); DB_INTERVAL as it is. */
void db_pgi_of(const db_value_t *v, long *months, long *days, long *micros)
{
    *months = *days = *micros = 0;
    if (v->type == DB_INTERVAL) {
        *months = v->u.pgi.months;
        *days = v->u.pgi.days;
        *micros = v->u.pgi.micros;
    } else if (v->type == DB_INTERVAL_YM) {
        long field[7];
        db_interval_fields(v, field);
        *months = field[0] * 12 + field[1];
    } else if (v->type == DB_INTERVAL_DT) {
        long field[7];
        db_interval_fields(v, field);
        *days = field[2];
        *micros = ((field[3] * 60 + field[4]) * 60 + field[5]) * USECS_PER_SEC + field[6];
    }
}

db_status_t db_pgi_from(db_t *db, const db_value_t *v, size_t offset, db_value_t *out)
{
    long months, days, micros;
    if (v->type == DB_NULL || v->type == DB_INTERVAL) {
        if (out != v) *out = *v;
        return DB_OK;
    }
    db_pgi_of(v, &months, &days, &micros);
    return db_pgi_set(db, months, days, micros, offset, out);
}

/* The value as PostgreSQL compares it: whole days (a month 30 of them,
 * plus the days the time makes) and the microseconds left of a day. */
static void normalized(const db_value_t *v, long *days, long *micros)
{
    long months, d, t;
    db_pgi_of(v, &months, &d, &t);
    *days = months * DAYS_PER_MONTH + d + fdiv(t, USECS_PER_DAY);
    *micros = floor_rem(t, USECS_PER_DAY);
}

int db_pgi_compare(const db_value_t *a, const db_value_t *b)
{
    long da, ma, db_, mb;
    normalized(a, &da, &ma);
    normalized(b, &db_, &mb);
    if (da != db_) return da < db_ ? -1 : 1;
    return ma < mb ? -1 : ma > mb;
}

/* The same value for equal intervals ('1 mon' and '30 days' too). */
void db_pgi_key(const db_value_t *v, long *days, long *micros)
{
    normalized(v, days, micros);
}

/* Any interval's hash, equal ones alike across the three types. */
unsigned long db_interval_hash(const db_value_t *v)
{
    long days, micros;
    normalized(v, &days, &micros);
    return (DB_LONG_HASH(days) * 0x85EBCA6BUL ^ DB_LONG_HASH(micros)) & 0xFFFFFFFFUL;
}

/* ---- text out -------------------------------------------------------------- */

static char *postgres_part(char *cp, long value, const char *units, int *is_zero, int *is_before)
{
    if (!value) return cp;
    sprintf(cp, "%s%s%ld %s%s", !*is_zero ? " " : "", *is_before && value > 0 ? "+" : "", value, units,
            value != 1 ? "s" : "");
    *is_before = value < 0;
    *is_zero = 0;
    return cp + strlen(cp);
}

size_t db_pgi_text(const db_value_t *v, char *out)
{
    long months, days, time, year, mon, hour, min, sec, fsec;
    int is_zero, is_before;
    char *cp;
    db_pgi_of(v, &months, &days, &time);
    year = tdiv(months, MONTHS_PER_YEAR);
    mon = trem(months, MONTHS_PER_YEAR);
    hour = tdiv(time, USECS_PER_HOUR);
    time -= hour * USECS_PER_HOUR;
    min = tdiv(time, USECS_PER_MINUTE);
    time -= min * USECS_PER_MINUTE;
    sec = tdiv(time, USECS_PER_SEC);
    fsec = time - sec * USECS_PER_SEC;
    is_zero = 1;
    is_before = 0;
    cp = out;
    *cp = '\0';
    cp = postgres_part(cp, year, "year", &is_zero, &is_before);
    cp = postgres_part(cp, mon, "mon", &is_zero, &is_before);
    cp = postgres_part(cp, days, "day", &is_zero, &is_before);
    if (is_zero || hour || min || sec || fsec) {
        int minus;
        minus = hour < 0 || min < 0 || sec < 0 || fsec < 0;
        sprintf(cp, "%s%s%02ld:%02ld:%02ld", is_zero ? "" : " ", minus ? "-" : is_before ? "+" : "",
                hour < 0 ? -hour : hour, min < 0 ? -min : min, sec < 0 ? -sec : sec);
        cp += strlen(cp);
        if (fsec) {
            int k;
            sprintf(cp, ".%06ld", fsec < 0 ? -fsec : fsec);
            for (k = 6; k > 0 && cp[k] == '0'; k--) cp[k] = '\0';
            cp += strlen(cp);
        }
    }
    return (size_t)(cp - out);
}

/* ---- text in --------------------------------------------------------------- */

#define MAXFIELDS 25
#define FIELDROOM 256

typedef struct fields {
    char buffer[FIELDROOM * 2];
    char *field[MAXFIELDS];
    int type[MAXFIELDS];
    int count;
} fields_t;

/* ParseDateTime's fields of interval text: numbers, Y-M and D-shaped
 * dates, H:M:S times, signed numbers and times (F_TZ), words. */
static int tokenize(const char *s, fields_t *f)
{
    char *bp, *end;
    bp = f->buffer;
    end = f->buffer + sizeof(f->buffer) - 1;
    f->count = 0;
    while (*s) {
        if (isspace((unsigned char)*s)) {
            s++;
            continue;
        }
        if (f->count >= MAXFIELDS || bp >= end - 2) return E_FORMAT;
        f->field[f->count] = bp;
#define PUT(c) do { if (bp >= end) return E_FORMAT; *bp++ = (char)(c); } while (0)
        if (isdigit((unsigned char)*s)) {
            PUT(*s++);
            while (isdigit((unsigned char)*s)) PUT(*s++);
            if (*s == ':') {
                f->type[f->count] = F_TIME;
                PUT(*s++);
                while (isdigit((unsigned char)*s) || *s == ':' || *s == '.') PUT(*s++);
            } else if (*s == '-' || *s == '/' || *s == '.') {
                char delim;
                delim = *s;
                PUT(*s++);
                if (isdigit((unsigned char)*s)) {
                    f->type[f->count] = delim == '.' ? F_NUMBER : F_DATE;
                    while (isdigit((unsigned char)*s)) PUT(*s++);
                    if (*s == delim) {
                        f->type[f->count] = F_DATE;
                        PUT(*s++);
                        while (isdigit((unsigned char)*s) || *s == delim) PUT(*s++);
                    }
                } else {
                    f->type[f->count] = F_DATE;
                    while (isalnum((unsigned char)*s) || *s == delim) PUT(tolower((unsigned char)*s++));
                }
            } else f->type[f->count] = F_NUMBER;
        } else if (*s == '.') {
            PUT(*s++);
            while (isdigit((unsigned char)*s)) PUT(*s++);
            f->type[f->count] = F_NUMBER;
        } else if (isalpha((unsigned char)*s)) {
            f->type[f->count] = F_STRING;
            PUT(tolower((unsigned char)*s++));
            while (isalpha((unsigned char)*s)) PUT(tolower((unsigned char)*s++));
            if (*s == '-' || *s == '/' || *s == '.' || *s == '+' || isdigit((unsigned char)*s)) {
                /* A date or a zone name: no unit; an error below. */
                f->type[f->count] = F_DATE;
                do PUT(tolower((unsigned char)*s++));
                while (*s == '+' || *s == '-' || *s == '/' || *s == '_' || *s == '.' || *s == ':' ||
                       isalnum((unsigned char)*s));
            }
        } else if (*s == '+' || *s == '-') {
            PUT(*s++);
            while (isspace((unsigned char)*s)) s++;
            if (isdigit((unsigned char)*s)) {
                f->type[f->count] = F_TZ;
                PUT(*s++);
                while (isdigit((unsigned char)*s) || *s == ':' || *s == '.' || *s == '-') PUT(*s++);
            } else if (isalpha((unsigned char)*s)) {
                f->type[f->count] = F_SPECIAL;
                PUT(tolower((unsigned char)*s++));
                while (isalpha((unsigned char)*s)) PUT(tolower((unsigned char)*s++));
            } else return E_FORMAT;
        } else if (ispunct((unsigned char)*s)) {
            s++;
            continue;
        } else return E_FORMAT;
#undef PUT
        *bp++ = '\0';
        f->count++;
    }
    return E_OK;
}

/* DecodeUnits': the first ten letters of a word count. */
static int unit_of(const char *word)
{
    static const struct { const char *name; int unit; } units[] = {
        {"@", U_IGNORE}, {"ago", U_AGO}, {"c", U_CENTURY}, {"cent", U_CENTURY}, {"centuries", U_CENTURY},
        {"century", U_CENTURY}, {"d", U_DAY}, {"day", U_DAY}, {"days", U_DAY}, {"dec", U_DECADE},
        {"decade", U_DECADE}, {"decades", U_DECADE}, {"decs", U_DECADE}, {"h", U_HOUR}, {"hour", U_HOUR},
        {"hours", U_HOUR}, {"hr", U_HOUR}, {"hrs", U_HOUR}, {"m", U_MINUTE}, {"microsecon", U_MICRO},
        {"mil", U_MILLENNIUM}, {"millennia", U_MILLENNIUM}, {"millennium", U_MILLENNIUM}, {"millisecon", U_MILLI},
        {"mils", U_MILLENNIUM}, {"min", U_MINUTE}, {"mins", U_MINUTE}, {"minute", U_MINUTE},
        {"minutes", U_MINUTE}, {"mon", U_MONTH}, {"mons", U_MONTH}, {"month", U_MONTH}, {"months", U_MONTH},
        {"ms", U_MILLI}, {"msec", U_MILLI}, {"mseconds", U_MILLI}, {"msecs", U_MILLI}, {"qtr", U_QUARTER},
        {"quarter", U_QUARTER}, {"s", U_SECOND}, {"sec", U_SECOND}, {"second", U_SECOND},
        {"seconds", U_SECOND}, {"secs", U_SECOND}, {"us", U_MICRO}, {"usec", U_MICRO}, {"useconds", U_MICRO},
        {"usecs", U_MICRO}, {"w", U_WEEK}, {"week", U_WEEK}, {"weeks", U_WEEK}, {"y", U_YEAR},
        {"year", U_YEAR}, {"years", U_YEAR}, {"yr", U_YEAR}, {"yrs", U_YEAR}
    };
    size_t i;
    for (i = 0; i < sizeof(units) / sizeof(units[0]); i++)
        if (!strncmp(units[i].name, word, 10)) return units[i].unit;
    return U_NONE;
}

static int fract_micros(double frac, long scale, itm_t *t)
{
    long usec;
    if (frac == 0) return 1;
    frac *= (double)scale;
    usec = (long)frac;
    frac -= (double)usec;
    if (frac > 0.5) usec++;
    else if (frac < -0.5) usec--;
    return add_ok(t->usec, usec, &t->usec);
}

static int fract_days(double frac, int scale, itm_t *t)
{
    long extra;
    if (frac == 0) return 1;
    frac *= scale;
    extra = (long)frac;
    if (!fract_micros(frac - (double)extra, USECS_PER_DAY, t)) return 0;
    t->mday += extra;
    return fits32(t->mday);
}

/* rint's: to the nearest, a half to the even neighbour. */
static double rint_half_even(double d)
{
    double f, r;
    f = floor(d);
    r = d - f;
    if (r > 0.5) return f + 1;
    if (r < 0.5) return f;
    return fmod(f, 2.0) == 0 ? f : f + 1;
}

static int fract_years(double frac, int scale, itm_t *t)
{
    t->mon += (long)rint_half_even(frac * scale * MONTHS_PER_YEAR);
    return fits32(t->mon);
}

static int add_micros(long val, double fval, long scale, itm_t *t)
{
    if (!mul_ok(val, scale, &val) || !add_ok(t->usec, val, &t->usec)) return 0;
    return fract_micros(fval, scale, t);
}

static int add_days(long val, int scale, itm_t *t)
{
    if (!fits32(val) || !fits32(val * scale)) return 0;
    t->mday += val * scale;
    return fits32(t->mday);
}

static int add_months(long val, itm_t *t)
{
    if (!fits32(val)) return 0;
    t->mon += val;
    return fits32(t->mon);
}

static int add_years(long val, int scale, itm_t *t)
{
    if (!fits32(val) || !fits32(val * scale)) return 0;
    t->year += val * scale;
    return fits32(t->year);
}

/* ".digits" as microseconds, rounded. */
static int fraction_micros(const char *cp, long *usec)
{
    char *end;
    double frac;
    errno = 0;
    frac = strtod(cp, &end);
    if (*end || errno) return E_FORMAT;
    *usec = (long)rint_half_even(frac * 1000000.0);
    return E_OK;
}

/* DecodeTime's H:M[:S[.f]] (a MINUTE TO SECOND field's M:S), as
 * microseconds; minutes below 60, seconds at most 60. */
static int decode_time(const char *s, int minute_to_second, long *usec)
{
    char *cp;
    long hour, min, sec, fsec;
    int e;
    errno = 0;
    hour = strtol(s, &cp, 10);
    if (errno) return E_FIELD;
    if (*cp != ':') return E_FORMAT;
    min = strtol(cp + 1, &cp, 10);
    if (errno) return E_FIELD;
    sec = fsec = 0;
    if (!*cp) {
        if (minute_to_second) {
            sec = min;
            min = hour;
            hour = 0;
        }
    } else if (*cp == '.') {
        e = fraction_micros(cp, &fsec);
        if (e) return e;
        sec = min;
        min = hour;
        hour = 0;
    } else if (*cp == ':') {
        sec = strtol(cp + 1, &cp, 10);
        if (errno) return E_FIELD;
        if (*cp == '.') {
            e = fraction_micros(cp, &fsec);
            if (e) return e;
        } else if (*cp) return E_FORMAT;
    } else return E_FORMAT;
    if (hour < 0 || min < 0 || min > 59 || sec < 0 || sec > 60 || fsec < 0 || fsec > USECS_PER_SEC ||
        min > I32_MAX || sec > I32_MAX)
        return E_FIELD;
    if (!mul_ok(hour, USECS_PER_HOUR, usec) || !add_ok(*usec, min * USECS_PER_MINUTE, usec) ||
        !add_ok(*usec, sec * USECS_PER_SEC + fsec, usec))
        return E_FIELD;
    return E_OK;
}

/* The unit of a number without one, from the qualifier's last field. */
static int default_unit(int qualifier)
{
    int start, end;
    if (!qualifier) return U_SECOND;
    start = DB_QUALIFIER_START(qualifier);
    end = DB_QUALIFIER_END(qualifier);
    switch (end) {
    case DB_FIELD_YEAR: return U_YEAR;
    case DB_FIELD_MONTH: return U_MONTH;
    case DB_FIELD_DAY: return U_DAY;
    case DB_FIELD_HOUR: return U_HOUR;
    case DB_FIELD_MINUTE: return U_MINUTE;
    default: (void)start; return U_SECOND;
    }
}

/* DecodeInterval: the fields read from the last, each number taking the
 * unit after it (or the qualifier's last field, or seconds); each field
 * once. */
static int decode(fields_t *f, int qualifier, itm_t *t)
{
    int i, type, parsing_unit, before, mask, seen;
    memset(t, 0, sizeof(*t));
    type = U_NONE;
    parsing_unit = before = seen = 0;
    for (i = f->count - 1; i >= 0; i--) {
        const char *s;
        s = f->field[i];
        mask = 0;
        switch (f->type[i]) {
        case F_TIME: {
            /* The time is the microseconds, as PostgreSQL's
             * DecodeTimeForInterval sets them: a fraction of a day, week,
             * month or year read before it (to its right) is dropped. */
            int e;
            e = decode_time(s, qualifier == DB_QUALIFIER(DB_FIELD_MINUTE, DB_FIELD_SECOND), &t->usec);
            if (e) return e;
            type = U_DAY;
            mask = M_TIME;
            break;
        }
        case F_TZ:
            if (strchr(s + 1, ':')) {
                long usec;
                if (decode_time(s + 1, qualifier == DB_QUALIFIER(DB_FIELD_MINUTE, DB_FIELD_SECOND), &usec) == E_OK) {
                    t->usec = *s == '-' ? -usec : usec;
                    type = U_DAY;
                    mask = M_TIME;
                    break;
                }
            }
            /* A signed number or year-month: as below. */
            /* FALLTHROUGH */
        case F_DATE: case F_NUMBER: {
            char *cp;
            long val;
            double fval;
            if (type == U_NONE) type = default_unit(qualifier);
            errno = 0;
            val = strtol(s, &cp, 10);
            if (errno == ERANGE) return E_FIELD;
            if (*cp == '-') {
                /* SQL's years-months. */
                long val2;
                val2 = strtol(cp + 1, &cp, 10);
                if (errno == ERANGE || val2 < 0 || val2 >= MONTHS_PER_YEAR) return E_FIELD;
                if (*cp) return E_FORMAT;
                type = U_MONTH;
                if (*s == '-') val2 = -val2;
                if (!mul_ok(val, MONTHS_PER_YEAR, &val) || !add_ok(val, val2, &val)) return E_FIELD;
                fval = 0;
            } else if (*cp == '.') {
                if (!cp[1]) fval = 0;
                else {
                    char *e;
                    errno = 0;
                    fval = strtod(cp, &e);
                    if (*e || errno) return E_FORMAT;
                }
                if (*s == '-') fval = -fval;
            } else if (!*cp) fval = 0;
            else return E_FORMAT;
            switch (type) {
            case U_MICRO:
                if (!add_micros(val, fval, 1, t)) return E_FIELD;
                mask = M_MICRO;
                break;
            case U_MILLI:
                if (!add_micros(val, fval, 1000, t)) return E_FIELD;
                mask = M_MILLI;
                break;
            case U_SECOND:
                if (!add_micros(val, fval, USECS_PER_SEC, t)) return E_FIELD;
                /* A fraction is milliseconds and microseconds too. */
                mask = fval == 0 ? M_SECOND : M_ALL_SECS;
                break;
            case U_MINUTE:
                if (!add_micros(val, fval, USECS_PER_MINUTE, t)) return E_FIELD;
                mask = M_MINUTE;
                break;
            case U_HOUR:
                if (!add_micros(val, fval, USECS_PER_HOUR, t)) return E_FIELD;
                mask = M_HOUR;
                type = U_DAY;
                break;
            case U_DAY:
                if (!add_days(val, 1, t) || !fract_micros(fval, USECS_PER_DAY, t)) return E_FIELD;
                mask = M_DAY;
                break;
            case U_WEEK:
                if (!add_days(val, 7, t) || !fract_days(fval, 7, t)) return E_FIELD;
                mask = M_WEEK;
                break;
            case U_MONTH:
                if (!add_months(val, t) || !fract_days(fval, DAYS_PER_MONTH, t)) return E_FIELD;
                mask = M_MONTH;
                break;
            case U_YEAR:
                if (!add_years(val, 1, t) || !fract_years(fval, 1, t)) return E_FIELD;
                mask = M_YEAR;
                break;
            case U_DECADE:
                if (!add_years(val, 10, t) || !fract_years(fval, 10, t)) return E_FIELD;
                mask = M_DECADE;
                break;
            case U_CENTURY:
                if (!add_years(val, 100, t) || !fract_years(fval, 100, t)) return E_FIELD;
                mask = M_CENTURY;
                break;
            case U_MILLENNIUM:
                if (!add_years(val, 1000, t) || !fract_years(fval, 1000, t)) return E_FIELD;
                mask = M_MILLENNIUM;
                break;
            default:
                return E_FORMAT;
            }
            parsing_unit = 0;
            break;
        }
        case F_STRING: case F_SPECIAL: {
            int unit;
            if (parsing_unit) return E_FORMAT;
            unit = unit_of(s);
            if (unit == U_IGNORE) continue;
            if (unit == U_AGO) {
                if (i != f->count - 1) return E_FORMAT;
                before = 1;
                continue;
            }
            if (unit == U_NONE) return E_FORMAT;
            type = unit;
            parsing_unit = 1;
            continue;
        }
        default:
            return E_FORMAT;
        }
        if (mask & seen) return E_FORMAT;
        seen |= mask;
    }
    if (!seen || parsing_unit) return E_FORMAT;
    if (before) {
        if (t->usec == LONG_MIN) return E_FIELD;
        t->usec = -t->usec;
        t->mday = -t->mday;
        t->mon = -t->mon;
        t->year = -t->year;
    }
    return E_OK;
}

/* ISO 8601's number: strtod's text, within 1e15; its whole and fraction. */
static int iso_number(const char *s, const char **end, long *ipart, double *fpart)
{
    char *e;
    double val;
    if (!(isdigit((unsigned char)*s) || *s == '-' || *s == '.')) return E_FORMAT;
    errno = 0;
    val = strtod(s, &e);
    if (e == s || errno) return E_FORMAT;
    if (val != val || val < -1.0e15 || val > 1.0e15) return E_FIELD;
    *end = e;
    *ipart = (long)val;
    *fpart = val - (double)*ipart;
    return E_OK;
}

static size_t iso_width(const char *s)
{
    if (*s == '-') s++;
    return strspn(s, "0123456789");
}

/* DecodeISO8601Interval: P[nY][nM][nW][nD][T[nH][nM][nS]], and the
 * alternative forms PYYYYMMDDTHHMMSS and PYYYY-MM-DDTHH:MM:SS. */
static int decode_iso(const char *s, itm_t *t)
{
    int datepart, havefield, e;
    memset(t, 0, sizeof(*t));
    if (strlen(s) < 2 || s[0] != 'P') return E_FORMAT;
    s++;
    datepart = 1;
    havefield = 0;
    while (*s) {
        const char *start;
        long val;
        double fval;
        char unit;
        if (*s == 'T') {
            datepart = 0;
            havefield = 0;
            s++;
            continue;
        }
        start = s;
        e = iso_number(s, &s, &val, &fval);
        if (e) return e;
        unit = *s;
        if (unit) s++;
        if (datepart) {
            switch (unit) {
            case 'Y':
                if (!add_years(val, 1, t) || !fract_years(fval, 1, t)) return E_FIELD;
                break;
            case 'M':
                if (!add_months(val, t) || !fract_days(fval, DAYS_PER_MONTH, t)) return E_FIELD;
                break;
            case 'W':
                if (!add_days(val, 7, t) || !fract_days(fval, 7, t)) return E_FIELD;
                break;
            case 'D':
                if (!add_days(val, 1, t) || !fract_micros(fval, USECS_PER_DAY, t)) return E_FIELD;
                break;
            case 'T': case '\0':
                if (iso_width(start) == 8 && !havefield) {
                    if (!add_years(val / 10000, 1, t) || !add_months((val / 100) % 100, t) ||
                        !add_days(val % 100, 1, t) || !fract_micros(fval, USECS_PER_DAY, t))
                        return E_FIELD;
                    if (!unit) return E_OK;
                    datepart = 0;
                    havefield = 0;
                    continue;
                }
                /* FALLTHROUGH */
            case '-':
                if (havefield) return E_FORMAT;
                if (!add_years(val, 1, t) || !fract_years(fval, 1, t)) return E_FIELD;
                if (!unit) return E_OK;
                if (unit == 'T') {
                    datepart = 0;
                    havefield = 0;
                    continue;
                }
                e = iso_number(s, &s, &val, &fval);
                if (e) return e;
                if (!add_months(val, t) || !fract_days(fval, DAYS_PER_MONTH, t)) return E_FIELD;
                if (!*s) return E_OK;
                if (*s == 'T') {
                    datepart = 0;
                    havefield = 0;
                    s++;
                    continue;
                }
                if (*s != '-') return E_FORMAT;
                s++;
                e = iso_number(s, &s, &val, &fval);
                if (e) return e;
                if (!add_days(val, 1, t) || !fract_micros(fval, USECS_PER_DAY, t)) return E_FIELD;
                if (!*s) return E_OK;
                if (*s == 'T') {
                    datepart = 0;
                    havefield = 0;
                    s++;
                    continue;
                }
                return E_FORMAT;
            default:
                return E_FORMAT;
            }
        } else {
            switch (unit) {
            case 'H': if (!add_micros(val, fval, USECS_PER_HOUR, t)) return E_FIELD; break;
            case 'M': if (!add_micros(val, fval, USECS_PER_MINUTE, t)) return E_FIELD; break;
            case 'S': if (!add_micros(val, fval, USECS_PER_SEC, t)) return E_FIELD; break;
            case '\0':
                if (iso_width(start) == 6 && !havefield) {
                    if (!add_micros(val / 10000, 0, USECS_PER_HOUR, t) ||
                        !add_micros((val / 100) % 100, 0, USECS_PER_MINUTE, t) ||
                        !add_micros(val % 100, 0, USECS_PER_SEC, t) || !fract_micros(fval, 1, t))
                        return E_FIELD;
                    return E_OK;
                }
                /* FALLTHROUGH */
            case ':':
                if (havefield) return E_FORMAT;
                if (!add_micros(val, fval, USECS_PER_HOUR, t)) return E_FIELD;
                if (!unit) return E_OK;
                e = iso_number(s, &s, &val, &fval);
                if (e) return e;
                if (!add_micros(val, fval, USECS_PER_MINUTE, t)) return E_FIELD;
                if (!*s) return E_OK;
                if (*s != ':') return E_FORMAT;
                s++;
                e = iso_number(s, &s, &val, &fval);
                if (e) return e;
                if (!add_micros(val, fval, USECS_PER_SEC, t)) return E_FIELD;
                if (!*s) return E_OK;
                return E_FORMAT;
            default:
                return E_FORMAT;
            }
        }
        havefield = 1;
    }
    return E_OK;
}

/* AdjustIntervalForTypmod: the fields a qualifier keeps (YEAR keeps whole
 * years, MONTH or YEAR TO MONTH the months, DAY the days, HOUR and MINUTE
 * truncate the time), and its seconds' precision (6: all). */
void db_pgi_qualify(db_value_t *v, int qualifier, int precision)
{
    static const long scales[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
    static const long halves[] = {500000, 50000, 5000, 500, 50, 5, 0};
    int start, end;
    if (v->type != DB_INTERVAL || !qualifier) return;
    start = DB_QUALIFIER_START(qualifier);
    end = DB_QUALIFIER_END(qualifier);
    if (end == DB_FIELD_YEAR) {
        v->u.pgi.months = tdiv(v->u.pgi.months, MONTHS_PER_YEAR) * MONTHS_PER_YEAR;
        v->u.pgi.days = v->u.pgi.micros = 0;
    } else if (end == DB_FIELD_MONTH) v->u.pgi.days = v->u.pgi.micros = 0;
    else if (end == DB_FIELD_DAY) v->u.pgi.micros = 0;
    else if (end == DB_FIELD_HOUR) v->u.pgi.micros = tdiv(v->u.pgi.micros, USECS_PER_HOUR) * USECS_PER_HOUR;
    else if (end == DB_FIELD_MINUTE) v->u.pgi.micros = tdiv(v->u.pgi.micros, USECS_PER_MINUTE) * USECS_PER_MINUTE;
    (void)start;
    if (end == DB_FIELD_SECOND && precision >= 0 && precision < 6) {
        long t;
        t = v->u.pgi.micros;
        if (t >= 0) t = (t + halves[precision]) / scales[precision] * scales[precision];
        else t = -((-t + halves[precision]) / scales[precision] * scales[precision]);
        v->u.pgi.micros = t;
    }
}

/* PostgreSQL's text, then ISO 8601's, as months, days and microseconds:
 * E_OK, or what went wrong. */
static int read_text(const char *text, size_t size, int qualifier, long *months, long *days, long *micros)
{
    char copy[FIELDROOM];
    fields_t f;
    itm_t t;
    int e;
    if (size >= sizeof(copy)) return E_FIELD;
    memcpy(copy, text, size);
    copy[size] = '\0';
    e = tokenize(copy, &f);
    if (!e) e = decode(&f, qualifier, &t);
    if (e == E_FORMAT) e = decode_iso(copy, &t);
    if (e) return e;
    if (!mul_ok(t.year, MONTHS_PER_YEAR, months) || !add_ok(*months, t.mon, months) || !fits32(*months) ||
        !fits32(t.mday))
        return E_RANGE;
    *days = t.mday;
    *micros = t.usec;
    return E_OK;
}

/* The text of an interval as this module writes it (or PostgreSQL reads
 * it): 1 when it is one. */
int db_pgi_read(const char *text, size_t size, long *months, long *days, long *micros)
{
    return read_text(text, size, 0, months, days, micros) == E_OK;
}

/* interval_in: PostgreSQL's text, then ISO 8601's; a qualifier gives a
 * bare number its unit and keeps its fields (0: none). */
db_status_t db_pgi_parse(db_t *db, const char *text, size_t size, int qualifier, int precision, size_t offset,
                         db_value_t *out)
{
    char message[FIELDROOM + 64];
    int e;
    long months, days, micros;
    e = read_text(text, size, qualifier, &months, &days, &micros);
    if (e) goto failed;
    db_value_clear(out);
    out->type = DB_INTERVAL;
    out->u.pgi.months = months;
    out->u.pgi.days = days;
    out->u.pgi.micros = micros;
    db_pgi_qualify(out, qualifier, precision);
    return DB_OK;
failed:
    if (e == E_RANGE) return db_fail_state(db, "22008", DB_RANGE, offset, "interval out of range");
    sprintf(message, e == E_FORMAT ? "invalid input syntax for type interval: \"%.*s\"" :
            "interval field value out of range: \"%.*s\"", (int)(size < FIELDROOM ? size : FIELDROOM), text);
    return db_fail_state(db, e == E_FORMAT ? "22007" : "22015", DB_RANGE, offset, message);
}

/* ---- arithmetic ------------------------------------------------------------ */

static db_status_t out_of_range(db_t *db, size_t offset)
{
    return db_fail_state(db, "22008", DB_RANGE, offset, "interval out of range");
}

db_status_t db_pgi_add(db_t *db, const db_value_t *a, const db_value_t *b, int subtract, size_t offset,
                       db_value_t *out)
{
    long am, ad, at, bm, bd, bt;
    db_pgi_of(a, &am, &ad, &at);
    db_pgi_of(b, &bm, &bd, &bt);
    if (subtract) {
        if (bt == LONG_MIN) return out_of_range(db, offset);
        bm = -bm;
        bd = -bd;
        bt = -bt;
    }
    if (!add_ok(at, bt, &at)) return out_of_range(db, offset);
    return db_pgi_set(db, am + bm, ad + bd, at, offset, out);
}

db_status_t db_pgi_negate(db_t *db, const db_value_t *a, size_t offset, db_value_t *out)
{
    long m, d, t;
    db_pgi_of(a, &m, &d, &t);
    if (t == LONG_MIN || m == I32_MIN || d == I32_MIN) return out_of_range(db, offset);
    return db_pgi_set(db, -m, -d, -t, offset, out);
}

static double tsround(double j)
{
    double r;
    r = j * 1000000.0;
    r = r < 0 ? -floor(-r + 0.5) : floor(r + 0.5);
    return r / 1000000.0;
}

static int fits_double32(double d)
{
    return d == d && d > -2147483649.0 && d < 2147483648.0;
}

/* interval_mul and interval_div: whole months and days by the factor,
 * their fractions cascading down to days and seconds. */
db_status_t db_pgi_scale(db_t *db, const db_value_t *a, double factor, int divide, size_t offset,
                         db_value_t *out)
{
    long months, days, time, rm, rd;
    double result, month_days, sec_remainder;
    db_pgi_of(a, &months, &days, &time);
    if (divide) {
        if (factor == 0.0) return db_fail_state(db, "22012", DB_RANGE, offset, "division by zero");
    }
    result = divide ? (double)months / factor : (double)months * factor;
    if (!fits_double32(result)) return out_of_range(db, offset);
    rm = (long)result;
    result = divide ? (double)days / factor : (double)days * factor;
    if (!fits_double32(result)) return out_of_range(db, offset);
    rd = (long)result;
    month_days = ((divide ? (double)months / factor : (double)months * factor) - (double)rm) * DAYS_PER_MONTH;
    month_days = tsround(month_days);
    sec_remainder = ((divide ? (double)days / factor : (double)days * factor) - (double)rd + month_days -
                     (double)(long)month_days) * SECS_PER_DAY;
    sec_remainder = tsround(sec_remainder);
    if (fabs(sec_remainder) >= SECS_PER_DAY) {
        rd += (long)(sec_remainder / SECS_PER_DAY);
        sec_remainder -= (double)(long)(sec_remainder / SECS_PER_DAY) * SECS_PER_DAY;
    }
    rd += (long)month_days;
    result = rint_half_even((divide ? (double)time / factor : (double)time * factor) + sec_remainder * 1000000.0);
    if (result != result || result >= 9.2233720368547758e18 || result < -9.2233720368547758e18)
        return out_of_range(db, offset);
    return db_pgi_set(db, rm, rd, (long)result, offset, out);
}

/* justify_hours: whole days out of the time, the time's sign the days'. */
db_status_t db_pgi_justify_hours(db_t *db, const db_value_t *a, size_t offset, db_value_t *out)
{
    long m, d, t, whole;
    db_pgi_of(a, &m, &d, &t);
    whole = tdiv(t, USECS_PER_DAY);
    t -= whole * USECS_PER_DAY;
    d += whole;
    if (d > 0 && t < 0) {
        t += USECS_PER_DAY;
        d--;
    } else if (d < 0 && t > 0) {
        t -= USECS_PER_DAY;
        d++;
    }
    return db_pgi_set(db, m, d, t, offset, out);
}

/* justify_days: whole 30-day months out of the days. */
db_status_t db_pgi_justify_days(db_t *db, const db_value_t *a, size_t offset, db_value_t *out)
{
    long m, d, t, whole;
    db_pgi_of(a, &m, &d, &t);
    whole = tdiv(d, DAYS_PER_MONTH);
    d -= whole * DAYS_PER_MONTH;
    m += whole;
    if (m > 0 && d < 0) {
        d += DAYS_PER_MONTH;
        m--;
    } else if (m < 0 && d > 0) {
        d -= DAYS_PER_MONTH;
        m++;
    }
    return db_pgi_set(db, m, d, t, offset, out);
}

/* justify_interval: both, the signs made to agree. */
db_status_t db_pgi_justify_interval(db_t *db, const db_value_t *a, size_t offset, db_value_t *out)
{
    long m, d, t, whole;
    db_pgi_of(a, &m, &d, &t);
    if ((d > 0 && t > 0) || (d < 0 && t < 0)) {
        whole = tdiv(d, DAYS_PER_MONTH);
        d -= whole * DAYS_PER_MONTH;
        m += whole;
    }
    whole = tdiv(t, USECS_PER_DAY);
    t -= whole * USECS_PER_DAY;
    d += whole;
    whole = tdiv(d, DAYS_PER_MONTH);
    d -= whole * DAYS_PER_MONTH;
    m += whole;
    if (m > 0 && (d < 0 || (d == 0 && t < 0))) {
        d += DAYS_PER_MONTH;
        m--;
    } else if (m < 0 && (d > 0 || (d == 0 && t > 0))) {
        d -= DAYS_PER_MONTH;
        m++;
    }
    if (d > 0 && t < 0) {
        t += USECS_PER_DAY;
        d--;
    } else if (d < 0 && t > 0) {
        t -= USECS_PER_DAY;
        d++;
    }
    return db_pgi_set(db, m, d, t, offset, out);
}

/* make_interval(years, months, weeks, days, hours, mins, secs). */
db_status_t db_pgi_make(db_t *db, long years, long months, long weeks, long days, long hours, long mins,
                        double secs, size_t offset, db_value_t *out)
{
    long m, d, t, part;
    double usecs;
    if (!mul_ok(years, MONTHS_PER_YEAR, &m) || !add_ok(m, months, &m) || !mul_ok(weeks, 7, &d) ||
        !add_ok(d, days, &d))
        return out_of_range(db, offset);
    usecs = rint_half_even(secs * 1000000.0);
    if (usecs != usecs || usecs >= 9.2e18 || usecs <= -9.2e18) return out_of_range(db, offset);
    if (!mul_ok(hours, USECS_PER_HOUR, &t) || !mul_ok(mins, USECS_PER_MINUTE, &part) || !add_ok(t, part, &t) ||
        !add_ok(t, (long)usecs, &t))
        return out_of_range(db, offset);
    return db_pgi_set(db, m, d, t, offset, out);
}

/* ---- with datetimes -------------------------------------------------------- */

/* A datetime moved by months (the day of the month kept, or the month's
 * last), then days, then the time; TIME only by the time. */
db_status_t db_pgi_move(db_t *db, db_value_t *when, long months, long days, long micros, size_t offset)
{
    long day, second, micro, carry;
    if (db_infinite(when)) return DB_OK;   /* Infinity moved is infinity. */
    if (db_zoneless(when->type) == DB_TIME) {
        long total;
        total = (when->u.temporal.second * USECS_PER_SEC + when->u.temporal.microsecond) + trem(micros, USECS_PER_DAY);
        total -= fdiv(total, USECS_PER_DAY) * USECS_PER_DAY;
        when->u.temporal.second = total / USECS_PER_SEC;
        when->u.temporal.microsecond = total % USECS_PER_SEC;
        return DB_OK;
    }
    day = when->u.temporal.day;
    if (months && !db_add_months(day, (double)months, &day)) goto range;
    if (days) {
        if (days > DB_LAST_DAY || days < -DB_LAST_DAY) goto range;
        day += days;
        if (day < 0 || day > DB_LAST_DAY) goto range;
    }
    if (micros) {
        long total;
        carry = fdiv(micros, USECS_PER_DAY);
        total = floor_rem(micros, USECS_PER_DAY) + when->u.temporal.second * USECS_PER_SEC +
                when->u.temporal.microsecond;
        carry += fdiv(total, USECS_PER_DAY);
        total -= fdiv(total, USECS_PER_DAY) * USECS_PER_DAY;
        if (carry > DB_LAST_DAY || carry < -DB_LAST_DAY) goto range;
        day += carry;
        if (day < 0 || day > DB_LAST_DAY) goto range;
        second = total / USECS_PER_SEC;
        micro = total % USECS_PER_SEC;
        when->u.temporal.second = second;
        when->u.temporal.microsecond = micro;
    }
    when->u.temporal.day = day;
    return DB_OK;
range:
    return db_fail(db, DB_RANGE, offset, "datetime arithmetic exceeds years 0001 through 9999");
}

/* timestamp - timestamp as PostgreSQL's: the time apart, whole days of it
 * days (justify_hours). */
db_status_t db_pgi_difference(db_t *db, const db_value_t *a, const db_value_t *b, size_t offset,
                              db_value_t *out)
{
    long days, micros;
    db_temporal_t p, q;
    db_value_t span;
    p = a->u.temporal;
    q = b->u.temporal;
    if (db_zoneless(a->type) == DB_TIME) p.day = 0;
    if (db_zoneless(b->type) == DB_TIME) q.day = 0;
    if (a->type == DB_DATE) p.second = p.microsecond = 0;
    if (b->type == DB_DATE) q.second = q.microsecond = 0;
    days = p.day - q.day;
    micros = (p.second - q.second) * USECS_PER_SEC + (p.microsecond - q.microsecond);
    if (!mul_ok(days, USECS_PER_DAY, &days) || !add_ok(days, micros, &micros)) return out_of_range(db, offset);
    db_value_clear(&span);
    span.type = DB_INTERVAL;
    span.u.pgi.micros = micros;
    return db_pgi_justify_hours(db, &span, offset, out);
}

static int month_length(long year, long month)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) return 29;
    return days[month - 1];
}

/* age(a, b): the calendar fields apart, borrowing from the next as
 * PostgreSQL's timestamp_age does (a month borrowed is the length of the
 * month of the later of the two). */
db_status_t db_pgi_age(db_t *db, const db_value_t *a, const db_value_t *b, size_t offset, db_value_t *out)
{
    long y1, m1, d1, y2, m2, d2, year, mon, mday, hour, min, sec, fsec;
    int before;
    db_temporal_t p, q;
    p = a->u.temporal;
    q = b->u.temporal;
    if (a->type == DB_DATE) p.second = p.microsecond = 0;
    if (b->type == DB_DATE) q.second = q.microsecond = 0;
    db_decode_date(p.day, &y1, &m1, &d1);
    db_decode_date(q.day, &y2, &m2, &d2);
    before = p.day < q.day || (p.day == q.day && (p.second < q.second ||
                                                    (p.second == q.second && p.microsecond < q.microsecond)));
    fsec = p.microsecond - q.microsecond;
    sec = p.second % 60 - q.second % 60;
    min = p.second / 60 % 60 - q.second / 60 % 60;
    hour = p.second / 3600 - q.second / 3600;
    mday = d1 - d2;
    mon = m1 - m2;
    year = y1 - y2;
    if (before) {
        fsec = -fsec;
        sec = -sec;
        min = -min;
        hour = -hour;
        mday = -mday;
        mon = -mon;
        year = -year;
    }
    while (fsec < 0) { fsec += USECS_PER_SEC; sec--; }
    while (sec < 0) { sec += 60; min--; }
    while (min < 0) { min += 60; hour--; }
    while (hour < 0) { hour += 24; mday--; }
    while (mday < 0) {
        if (before) mday += month_length(y1, m1);
        else mday += month_length(y2, m2);
        mon--;
    }
    while (mon < 0) { mon += 12; year--; }
    if (before) {
        fsec = -fsec;
        sec = -sec;
        min = -min;
        hour = -hour;
        mday = -mday;
        mon = -mon;
        year = -year;
    }
    return db_pgi_set(db, year * MONTHS_PER_YEAR + mon, mday,
                      ((hour * 60 + min) * 60 + sec) * USECS_PER_SEC + fsec, offset, out);
}

/* ---- date_trunc ---------------------------------------------------------- */

/* interval_trunc: the fields below the unit zeroed (a quarter keeps its
 * first month, a decade, century or millennium its first year). */
db_status_t db_pgi_trunc(db_t *db, const char *unit_text, size_t size, const db_value_t *v, size_t offset,
                         db_value_t *out)
{
    char word[64], message[128];
    size_t i;
    long months, days, time, year, mon, hour, min, sec, usec;
    int unit;
    for (i = 0; i < size && i < sizeof(word) - 1; i++) word[i] = (char)tolower((unsigned char)unit_text[i]);
    word[i] = '\0';
    unit = unit_of(word);
    if (unit == U_NONE || unit == U_AGO || unit == U_IGNORE) {
        sprintf(message, "unit \"%.60s\" not recognized for type interval", word);
        return db_fail_state(db, "22023", DB_RANGE, offset, message);
    }
    db_pgi_of(v, &months, &days, &time);
    year = tdiv(months, MONTHS_PER_YEAR);
    mon = trem(months, MONTHS_PER_YEAR);
    hour = tdiv(time, USECS_PER_HOUR);
    time -= hour * USECS_PER_HOUR;
    min = tdiv(time, USECS_PER_MINUTE);
    time -= min * USECS_PER_MINUTE;
    sec = tdiv(time, USECS_PER_SEC);
    usec = time - sec * USECS_PER_SEC;
    switch (unit) {
    case U_MILLENNIUM: year = tdiv(year, 1000) * 1000; /* FALLTHROUGH */
    case U_CENTURY: year = tdiv(year, 100) * 100; /* FALLTHROUGH */
    case U_DECADE: year = tdiv(year, 10) * 10; /* FALLTHROUGH */
    case U_YEAR: mon = 0; /* FALLTHROUGH */
    case U_QUARTER: mon = 3 * tdiv(mon, 3); /* FALLTHROUGH */
    case U_MONTH: days = 0; /* FALLTHROUGH */
    case U_DAY: hour = 0; /* FALLTHROUGH */
    case U_HOUR: min = 0; /* FALLTHROUGH */
    case U_MINUTE: sec = 0; /* FALLTHROUGH */
    case U_SECOND: usec = 0; break;
    case U_MILLI: usec = tdiv(usec, 1000) * 1000; break;
    case U_MICRO: break;
    default:
        sprintf(message, "unit \"%.60s\" not supported for type interval", word);
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, offset, message);
    }
    if (!mul_ok(hour, USECS_PER_HOUR, &time) || !add_ok(time, min * USECS_PER_MINUTE, &time) ||
        !add_ok(time, sec * USECS_PER_SEC + usec, &time))
        return out_of_range(db, offset);
    return db_pgi_set(db, year * MONTHS_PER_YEAR + mon, days, time, offset, out);
}

/* ---- EXTRACT -------------------------------------------------------------- */

static db_status_t decimal_of(db_t *db, long whole, long micros, size_t offset, db_value_t *out)
{
    char text[64];
    int negative;
    negative = whole < 0 || micros < 0;
    sprintf(text, "%s%ld.%06ld", negative ? "-" : "", whole < 0 ? -whole : whole, micros < 0 ? -micros : micros);
    return db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, offset, out);
}

/* Whole and thousandths, three places (milliseconds). */
static db_status_t decimal_of3(db_t *db, long whole, long thousandths, size_t offset, db_value_t *out)
{
    char text[64];
    int negative;
    negative = whole < 0 || thousandths < 0;
    sprintf(text, "%s%ld.%03ld", negative ? "-" : "", whole < 0 ? -whole : whole,
            thousandths < 0 ? -thousandths : thousandths);
    return db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, offset, out);
}

/* interval_part: years, months (of the year), days, hours, minutes,
 * seconds (with six places), the epoch (a year 365.25 days, a month 30);
 * quarters of the year's months, decades, centuries and millennia of its
 * years; the second's milliseconds and microseconds. */
db_status_t db_pgi_extract(db_t *db, db_op_t op, const db_value_t *v, size_t offset, db_value_t *out)
{
    long months, days, time, hour, min, sec, fsec;
    db_pgi_of(v, &months, &days, &time);
    hour = tdiv(time, USECS_PER_HOUR);
    min = tdiv(time - hour * USECS_PER_HOUR, USECS_PER_MINUTE);
    sec = tdiv(time - hour * USECS_PER_HOUR - min * USECS_PER_MINUTE, USECS_PER_SEC);
    fsec = time - hour * USECS_PER_HOUR - min * USECS_PER_MINUTE - sec * USECS_PER_SEC;
    db_value_clear(out);
    out->type = DB_INTEGER;
    switch (op) {
    case OP_YEAR: out->u.basic.integer = tdiv(months, MONTHS_PER_YEAR); break;
    case OP_MONTH: out->u.basic.integer = trem(months, MONTHS_PER_YEAR); return DB_OK;
    case OP_QUARTER: out->u.basic.integer = trem(months, MONTHS_PER_YEAR) / 3 + 1; return DB_OK;
    case OP_DECADE: out->u.basic.integer = tdiv(months, MONTHS_PER_YEAR * 10); break;
    case OP_CENTURY: out->u.basic.integer = tdiv(months, MONTHS_PER_YEAR * 100); break;
    case OP_MILLENNIUM: out->u.basic.integer = tdiv(months, MONTHS_PER_YEAR * 1000); break;
    case OP_DAY: out->u.basic.integer = days; return DB_OK;
    case OP_HOUR: out->u.basic.integer = hour; break;
    case OP_MINUTE: out->u.basic.integer = min; return DB_OK;
    case OP_MICROSECOND: out->u.basic.integer = sec * USECS_PER_SEC + fsec; return DB_OK;
    case OP_MILLISECOND: {
        long scaled;
        scaled = sec * USECS_PER_SEC + fsec;
        return decimal_of3(db, tdiv(scaled, 1000), trem(scaled, 1000), offset, out);
    }
    case OP_SECOND: return decimal_of(db, sec, fsec, offset, out);
    case OP_EPOCH: {
        /* Whole seconds and the microseconds left: a year's 365.25 days
         * make a half day for an odd count of years. */
        long years, secs, micro;
        years = tdiv(months, MONTHS_PER_YEAR);
        secs = years * 31557600L + trem(months, MONTHS_PER_YEAR) * 2592000L + days * 86400L;
        micro = trem(time, USECS_PER_SEC);
        secs += tdiv(time, USECS_PER_SEC);
        if (secs > 0 && micro < 0) { secs--; micro += USECS_PER_SEC; }
        else if (secs < 0 && micro > 0) { secs++; micro -= USECS_PER_SEC; }
        return decimal_of(db, secs, micro, offset, out);
    }
    default:
        return db_fail(db, DB_TYPE, offset, "that field is not one of an interval's");
    }
    /* Years and hours can pass INTEGER's range: a BIGINT then. */
    if (out->u.basic.integer > DB_INTEGER_MAX || out->u.basic.integer < -DB_INTEGER_MAX)
        return db_fail_state(db, "22003", DB_RANGE, offset, "interval field exceeds INTEGER range");
    return DB_OK;
}
