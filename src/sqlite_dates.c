/* SQLite's date and time functions: date, time, datetime, julianday,
 * unixepoch and strftime of a time value and modifiers, computed as
 * SQLite's date.c computes them. A time value is SQLite's text
 * (YYYY-MM-DD, HH:MM[:SS[.fff]], both, a zone suffix, 'now'), a number
 * (a julian day, or seconds with 'unixepoch' or 'auto'), or a datetime of
 * this engine; modifiers move it ('+1 month', '-02:30', '+0001-02-03',
 * 'start of month', 'weekday 1', 'floor', 'ceiling', 'localtime', 'utc',
 * 'subsec'). What SQLite cannot read gives NULL, as there. The time is
 * a julian day in milliseconds (iJD), within years -4713 to 9999; it
 * needs a 64-bit long, as the interval's microseconds do. 'now' is the
 * statement's time; 'localtime' and 'utc' use the session's zone. */
#include "internal.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS_PER_DAY 86400000L
#define JD_MAX 464269060799999L        /* 9999-12-31 23:59:59.999 */
#define JD_EPOCH_MS 210866760000000L   /* 1970-01-01, a julian day in ms */
#define JD_DAY0_MS 148731163200000L    /* 0001-01-01, this engine's day 0 */

typedef struct sdt {
    long iJD;                      /* The julian day number times 86400000. */
    int Y, M, D;                   /* Year, month and day. */
    int h, m;                      /* Hour and minutes. */
    int tz;                        /* Zone offset in minutes. */
    double s;                      /* Seconds. */
    int validJD, validYMD, validHMS;
    int nFloor;                    /* Days "floor" takes back. */
    int rawS;                      /* A raw number in s. */
    int isError, useSubsec, isUtc, isLocal;
} sdt_t;

static int is_digit(int c)
{
    return c >= '0' && c <= '9';
}

static int is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

/* Case-insensitive equality with a lower-case word. */
static int same_word(const char *a, const char *lower)
{
    for (; *a && *lower; a++, lower++)
        if (tolower((unsigned char)*a) != *lower) return 0;
    return !*a && !*lower;
}

static int same_prefix(const char *a, const char *lower, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!a[i] || tolower((unsigned char)a[i]) != lower[i]) return 0;
    return 1;
}

/* SQLite's getDigits: groups "NMXs" of N digits from M to the X'th
 * maximum (a 12, b 14, c 24, d 31, e 59, f 14712) followed by s. */
static int get_digits(const char *z, const char *format, int *out1, int *out2, int *out3)
{
    static const int maxima[] = {12, 14, 24, 31, 59, 14712};
    int *outs[3];
    int count, n, min, max, val;
    char next;
    outs[0] = out1;
    outs[1] = out2;
    outs[2] = out3;
    count = 0;
    do {
        n = format[0] - '0';
        min = format[1] - '0';
        max = maxima[format[2] - 'a'];
        next = format[3];
        val = 0;
        while (n--) {
            if (!is_digit((unsigned char)*z)) return count;
            val = val * 10 + *z - '0';
            z++;
        }
        if (val < min || val > max || (next != 0 && next != *z)) return count;
        *outs[count] = val;
        z++;
        count++;
        format += 4;
    } while (next);
    return count;
}

/* SQLite's sqlite3AtoF: a number, spaces around it allowed: 1 and its
 * value, or 0. */
static int read_number(const char *z, size_t n, double *out)
{
    char buffer[64], *end;
    size_t i;
    while (n && is_space((unsigned char)*z)) { z++; n--; }
    while (n && is_space((unsigned char)z[n - 1])) n--;
    if (!n || n >= sizeof(buffer)) return 0;
    for (i = 0; i < n; i++) {
        char c;
        c = z[i];
        if (!is_digit((unsigned char)c) && c != '+' && c != '-' && c != '.' && c != 'e' && c != 'E') return 0;
        buffer[i] = c;
    }
    buffer[n] = '\0';
    *out = strtod(buffer, &end);
    return end == buffer + n && *out == *out;
}

static void datetime_error(sdt_t *p)
{
    memset(p, 0, sizeof(*p));
    p->isError = 1;
}

static int valid_jd(long iJD)
{
    return iJD >= 0 && iJD <= JD_MAX;
}

static void compute_floor(sdt_t *p)
{
    if (p->D <= 28) p->nFloor = 0;
    else if ((1 << p->M) & 0x15aa) p->nFloor = 0;
    else if (p->M != 2) p->nFloor = p->D == 31;
    else if (p->Y % 4 != 0 || (p->Y % 100 == 0 && p->Y % 400 != 0)) p->nFloor = p->D - 28;
    else p->nFloor = p->D - 29;
}

static void compute_jd(sdt_t *p)
{
    int Y, M, D, A, B, X1, X2;
    if (p->validJD) return;
    if (p->validYMD) {
        Y = p->Y;
        M = p->M;
        D = p->D;
    } else {
        Y = 2000;
        M = 1;
        D = 1;
    }
    if (Y < -4713 || Y > 9999 || p->rawS) {
        datetime_error(p);
        return;
    }
    if (M <= 2) {
        Y--;
        M += 12;
    }
    A = (Y + 4800) / 100;
    B = 38 - A + (A / 4);
    X1 = 36525 * (Y + 4716) / 100;
    X2 = 306001 * (M + 1) / 10000;
    p->iJD = (long)((X1 + X2 + D + B - 1524.5) * 86400000);
    p->validJD = 1;
    if (p->validHMS) {
        p->iJD += p->h * 3600000L + p->m * 60000L + (long)(p->s * 1000 + 0.5);
        if (p->tz) {
            p->iJD -= p->tz * 60000L;
            p->validYMD = 0;
            p->validHMS = 0;
            p->tz = 0;
            p->isUtc = 1;
            p->isLocal = 0;
        }
    }
}

static void compute_ymd(sdt_t *p)
{
    int Z, alpha, A, B, C, D, E, X1;
    if (p->validYMD) return;
    if (!p->validJD) {
        p->Y = 2000;
        p->M = 1;
        p->D = 1;
    } else if (!valid_jd(p->iJD)) {
        datetime_error(p);
        return;
    } else {
        Z = (int)((p->iJD + 43200000L) / 86400000L);
        alpha = (int)((Z + 32044.75) / 36524.25) - 52;
        A = Z + 1 + alpha - ((alpha + 100) / 4) + 25;
        B = A + 1524;
        C = (int)((B - 122.1) / 365.25);
        D = (36525 * (C & 32767)) / 100;
        E = (int)((B - D) / 30.6001);
        X1 = (int)(30.6001 * E);
        p->D = B - D - X1;
        p->M = E < 14 ? E - 1 : E - 13;
        p->Y = p->M > 2 ? C - 4716 : C - 4715;
    }
    p->validYMD = 1;
}

static void compute_hms(sdt_t *p)
{
    int day_ms, day_min;
    if (p->validHMS) return;
    compute_jd(p);
    day_ms = (int)((p->iJD + 43200000L) % 86400000L);
    p->s = (day_ms % 60000) / 1000.0;
    day_min = day_ms / 60000;
    p->m = day_min % 60;
    p->h = day_min / 60;
    p->rawS = 0;
    p->validHMS = 1;
}

static void compute_ymd_hms(sdt_t *p)
{
    compute_ymd(p);
    compute_hms(p);
}

static void clear_ymd_hms_tz(sdt_t *p)
{
    p->validYMD = 0;
    p->validHMS = 0;
    p->tz = 0;
}

/* [+-]HH:MM or Z after a time, then only spaces. */
static int parse_timezone(const char *z, sdt_t *p)
{
    int sgn, nHr, nMn, c;
    while (is_space((unsigned char)*z)) z++;
    p->tz = 0;
    c = *z;
    if (c == '-') sgn = -1;
    else if (c == '+') sgn = 1;
    else if (c == 'Z' || c == 'z') {
        z++;
        p->isLocal = 0;
        p->isUtc = 1;
        goto zulu;
    } else return c != 0;
    z++;
    if (get_digits(z, "20b:20e", &nHr, &nMn, NULL) != 2) return 1;
    z += 5;
    p->tz = sgn * (nMn + nHr * 60);
zulu:
    while (is_space((unsigned char)*z)) z++;
    return *z != 0;
}

static int parse_hh_mm_ss(const char *z, sdt_t *p)
{
    int h, m, s;
    double ms;
    ms = 0.0;
    if (get_digits(z, "20c:20e", &h, &m, NULL) != 2) return 1;
    z += 5;
    if (*z == ':') {
        z++;
        if (get_digits(z, "20e", &s, NULL, NULL) != 1) return 1;
        z += 2;
        if (*z == '.' && is_digit((unsigned char)z[1])) {
            double scale;
            scale = 1.0;
            z++;
            while (is_digit((unsigned char)*z)) {
                ms = ms * 10.0 + *z - '0';
                scale *= 10.0;
                z++;
            }
            ms /= scale;
            if (ms > 0.999) ms = 0.999;
        }
    } else s = 0;
    /* 24:00, 24:00:00: the end of the day, as SQLite 3.55 reads it; any
     * later hour 24 is not a time. */
    if (h == 24 && (m || s || ms > 0.0)) return 1;
    p->validJD = 0;
    p->rawS = 0;
    p->validHMS = 1;
    p->h = h;
    p->m = m;
    p->s = s + ms;
    return parse_timezone(z, p);
}

static int parse_yyyy_mm_dd(const char *z, sdt_t *p)
{
    int Y, M, D, neg;
    if (z[0] == '-') {
        z++;
        neg = 1;
    } else neg = 0;
    if (get_digits(z, "40f-21a-21d", &Y, &M, &D) != 3) return 1;
    z += 10;
    while (is_space((unsigned char)*z) || *z == 'T') z++;
    if (parse_hh_mm_ss(z, p) == 0) {
        /* The time too. */
    } else if (*z == 0) p->validHMS = 0;
    else return 1;
    p->validJD = 0;
    p->validYMD = 1;
    p->Y = neg ? -Y : Y;
    p->M = M;
    p->D = D;
    compute_floor(p);
    if (p->tz) compute_jd(p);
    return 0;
}

static void set_raw_number(sdt_t *p, double r)
{
    p->s = r;
    p->rawS = 1;
    if (r >= 0.0 && r < 5373484.5) {
        p->iJD = (long)(r * 86400000.0 + 0.5);
        p->validJD = 1;
    }
}

/* The statement's time, to the millisecond, in UTC. */
static void set_now(db_stmt_t *stmt, sdt_t *p)
{
    const db_temporal_t *t;
    t = &stmt->clock_value;
    p->iJD = JD_DAY0_MS + t->day * MS_PER_DAY + t->second * 1000L + t->microsecond / 1000L;
    p->validJD = 1;
    p->isUtc = 1;
    p->isLocal = 0;
    clear_ymd_hms_tz(p);
}

/* A time of 24:00 is the next day's midnight: shown as such. */
static int end_of_day(sdt_t *p)
{
    if (p->validHMS && p->h == 24) {
        compute_jd(p);
        p->validYMD = 0;
        p->validHMS = 0;
    }
    return 0;
}

static int parse_date_or_time(db_stmt_t *stmt, const char *z, sdt_t *p)
{
    double r;
    if (parse_yyyy_mm_dd(z, p) == 0) return end_of_day(p);
    if (parse_hh_mm_ss(z, p) == 0) return end_of_day(p);
    if (same_word(z, "now")) {
        set_now(stmt, p);
        return 0;
    }
    if (read_number(z, strlen(z), &r)) {
        set_raw_number(p, r);
        return 0;
    }
    if (same_word(z, "subsec") || same_word(z, "subsecond")) {
        p->useSubsec = 1;
        set_now(stmt, p);
        return 0;
    }
    return 1;
}

/* The session's zone at a UTC julian day, in minutes east. */
static int session_offset(db_t *db, long iJD)
{
    db_value_t at;
    long ms;
    db_value_clear(&at);
    at.type = DB_TIMESTAMP_TZ;
    ms = iJD - JD_DAY0_MS;
    if (ms < 0 || ms / MS_PER_DAY > DB_LAST_DAY) return db->session_zone;
    at.u.temporal.day = ms / MS_PER_DAY;
    at.u.temporal.second = ms % MS_PER_DAY / 1000;
    at.u.temporal.microsecond = ms % 1000 * 1000;
    return db_session_minutes_at(db, &at);
}

/* toLocaltime: the fields of the time in the session's zone. Outside
 * 1970 to 2037 the year is mapped into it and back, as SQLite does; an
 * error before leaves 2000-01-01 then, as there. */
static void to_localtime(db_stmt_t *stmt, sdt_t *p)
{
    sdt_t x, local;
    long t;
    int year_diff;
    compute_jd(p);
    if (p->iJD < 2108667600L * 100000L || p->iJD > 2130141456L * 100000L) {
        x = *p;
        compute_ymd_hms(&x);
        year_diff = (2000 + x.Y % 4) - x.Y;
        x.Y += year_diff;
        x.validJD = 0;
        compute_jd(&x);
        t = x.iJD / 1000 * 1000;
    } else {
        year_diff = 0;
        t = p->iJD / 1000 * 1000;
    }
    memset(&local, 0, sizeof(local));
    local.iJD = t + session_offset(stmt->db, t) * 60000L;
    local.validJD = 1;
    compute_ymd_hms(&local);
    p->Y = local.Y - year_diff;
    p->M = local.M;
    p->D = local.D;
    p->h = local.h;
    p->m = local.m;
    p->s = (int)local.s + (p->iJD % 1000) * 0.001;
    p->validYMD = 1;
    p->validHMS = 1;
    p->validJD = 0;
    p->rawS = 0;
    p->tz = 0;
    p->isError = 0;
}

static int parse_modifier(db_stmt_t *stmt, const char *z, sdt_t *p, int idx)
{
    static const struct { int n; const char *name; double limit, xform; } xforms[] = {
        {6, "second", 4.6427e+14, 1.0}, {6, "minute", 7.7379e+12, 60.0}, {4, "hour", 1.2897e+11, 3600.0},
        {3, "day", 5373485.0, 86400.0}, {5, "month", 176546.0, 2592000.0}, {4, "year", 14713.0, 31536000.0}
    };
    int rc, n, c, floor_days;
    double r;
    rc = 1;
    /* The days "floor" takes back are the last change's alone (the date or
     * a month or year step), as SQLite 3.55 has it: any modifier after it
     * ends them, "floor" itself too, so a second one changes nothing. */
    floor_days = p->nFloor;
    p->nFloor = 0;
    c = tolower((unsigned char)z[0]);
    switch (c) {
    case 'a':
        /* auto: a raw number as a julian day or unix seconds, by size. */
        if (same_word(z, "auto")) {
            if (idx > 1) return 1;
            if (!p->rawS || p->validJD) {
                rc = 0;
                p->rawS = 0;
            } else if (p->s >= -210866760000.0 && p->s <= 253402300799.0) {
                r = p->s * 1000.0 + (double)JD_EPOCH_MS;
                clear_ymd_hms_tz(p);
                p->iJD = (long)(r + 0.5);
                p->validJD = 1;
                p->rawS = 0;
                rc = 0;
            }
        }
        break;
    case 'c':
        if (same_word(z, "ceiling")) {
            compute_jd(p);
            clear_ymd_hms_tz(p);
            rc = 0;
            p->nFloor = 0;
        }
        break;
    case 'f':
        if (same_word(z, "floor")) {
            compute_jd(p);
            p->iJD -= floor_days * MS_PER_DAY;
            clear_ymd_hms_tz(p);
            rc = 0;
        }
        break;
    case 'j':
        if (same_word(z, "julianday")) {
            if (idx > 1) return 1;
            if (p->validJD && p->rawS) {
                rc = 0;
                p->rawS = 0;
            }
        }
        break;
    case 'l':
        if (same_word(z, "localtime")) {
            /* UTC to the session's zone; a moment out of range has none
             * (SQLite 3.55). */
            compute_jd(p);
            if (!valid_jd(p->iJD)) return 1;
            if (!p->isLocal) to_localtime(stmt, p);
            p->isUtc = 0;
            p->isLocal = 1;
            rc = 0;
        }
        break;
    case 'u':
        if (same_word(z, "unixepoch") && p->rawS) {
            if (idx > 1) return 1;
            r = p->s * 1000.0 + (double)JD_EPOCH_MS;
            if (r >= 0.0 && r < 464269060800000.0) {
                clear_ymd_hms_tz(p);
                p->iJD = (long)(r + 0.5);
                p->validJD = 1;
                p->rawS = 0;
                rc = 0;
            }
        } else if (same_word(z, "utc")) {
            /* The session's zone to UTC: the guess whose local time it is. */
            compute_jd(p);
            if (!valid_jd(p->iJD)) return 1;
            if (!p->isUtc) {
                long original, guess, err;
                int k;
                compute_jd(p);
                guess = original = p->iJD;
                err = 0;
                k = 0;
                do {
                    sdt_t probe;
                    memset(&probe, 0, sizeof(probe));
                    guess -= err;
                    probe.iJD = guess;
                    probe.validJD = 1;
                    to_localtime(stmt, &probe);
                    compute_jd(&probe);
                    err = probe.iJD - original;
                } while (err && k++ < 3);
                memset(p, 0, sizeof(*p));
                p->iJD = guess;
                p->validJD = 1;
                p->isUtc = 1;
            }
            rc = 0;
        }
        break;
    case 'w':
        /* weekday N: forward to the next such day (0 Sunday). */
        if (same_prefix(z, "weekday ", 8) && read_number(z + 8, strlen(z + 8), &r) && r >= 0.0 && r < 7.0 &&
            (n = (int)r) == r) {
            long Z;
            compute_ymd_hms(p);
            p->tz = 0;
            p->validJD = 0;
            compute_jd(p);
            Z = ((p->iJD + 129600000L) / 86400000L) % 7;
            if (Z > n) Z -= 7;
            p->iJD += (n - Z) * MS_PER_DAY;
            clear_ymd_hms_tz(p);
            rc = 0;
        }
        break;
    case 's':
        if (!same_prefix(z, "start of ", 9)) {
            if (same_word(z, "subsec") || same_word(z, "subsecond")) {
                p->useSubsec = 1;
                rc = 0;
            }
            break;
        }
        if (!p->validJD && !p->validYMD && !p->validHMS) break;
        z += 9;
        compute_ymd(p);
        p->validHMS = 1;
        p->h = p->m = 0;
        p->s = 0.0;
        p->rawS = 0;
        p->tz = 0;
        p->validJD = 0;
        if (same_word(z, "month")) {
            p->D = 1;
            rc = 0;
        } else if (same_word(z, "year")) {
            p->M = 1;
            p->D = 1;
            rc = 0;
        } else if (same_word(z, "day")) rc = 0;
        break;
    case '+': case '-': case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7':
    case '8': case '9': {
        double rounder;
        size_t i;
        int Y, M, D, h, m, x;
        const char *z2;
        char z0;
        z2 = z;
        z0 = z[0];
        for (n = 1; z[n]; n++) {
            if (z[n] == ':') break;
            if (is_space((unsigned char)z[n])) break;
            if (z[n] == '-') {
                if (n == 5 && get_digits(&z[1], "40f", &Y, NULL, NULL) == 1) break;
                if (n == 6 && get_digits(&z[1], "50f", &Y, NULL, NULL) == 1) break;
            }
        }
        if (!read_number(z, (size_t)n, &r)) break;
        if (z[n] == '-') {
            /* (+|-)YYYY-MM-DD: years, months (0 to 11) and days (0 to 30). */
            if (z0 != '+' && z0 != '-') break;
            if (n == 5) {
                if (get_digits(&z[1], "40f-20a-20d", &Y, &M, &D) != 3) break;
            } else {
                if (get_digits(&z[1], "50f-20a-20d", &Y, &M, &D) != 3) break;
                z++;
            }
            if (M >= 12 || D >= 31) break;
            compute_ymd_hms(p);
            p->validJD = 0;
            if (z0 == '-') {
                p->Y -= Y;
                p->M -= M;
                D = -D;
            } else {
                p->Y += Y;
                p->M += M;
            }
            x = p->M > 0 ? (p->M - 1) / 12 : (p->M - 12) / 12;
            p->Y += x;
            p->M -= x * 12;
            compute_floor(p);
            compute_jd(p);
            p->validHMS = 0;
            p->validYMD = 0;
            p->iJD += (long)D * MS_PER_DAY;
            if (z[11] == 0) {
                rc = 0;
                break;
            }
            if (is_space((unsigned char)z[11]) && get_digits(&z[12], "20c:20e", &h, &m, NULL) == 2) {
                z2 = &z[12];
                n = 2;
            } else break;
        }
        if (z2[n] == ':') {
            /* (+|-)HH:MM[:SS[.FFF]]: the time moved. */
            sdt_t tx;
            long day;
            if (!is_digit((unsigned char)*z2)) z2++;
            memset(&tx, 0, sizeof(tx));
            if (parse_hh_mm_ss(z2, &tx)) break;
            compute_jd(&tx);
            tx.iJD -= 43200000L;
            day = tx.iJD / 86400000L;
            tx.iJD -= day * 86400000L;
            /* +24:00 is a whole day (SQLite 3.55). */
            if (tx.h == 24) tx.iJD = 86400000L;
            if (z0 == '-') tx.iJD = -tx.iJD;
            compute_jd(p);
            clear_ymd_hms_tz(p);
            p->iJD += tx.iJD;
            rc = 0;
            break;
        }
        /* NNN units. */
        z += n;
        while (is_space((unsigned char)*z)) z++;
        n = (int)strlen(z);
        if (n < 3 || n > 10) break;
        if (tolower((unsigned char)z[n - 1]) == 's') n--;
        compute_jd(p);
        rounder = r < 0 ? -0.5 : 0.5;
        p->nFloor = 0;
        for (i = 0; i < sizeof(xforms) / sizeof(xforms[0]); i++) {
            if (xforms[i].n == n && same_prefix(z, xforms[i].name, (size_t)n) && r > -xforms[i].limit &&
                r < xforms[i].limit) {
                if (i == 4) {
                    compute_ymd_hms(p);
                    p->M += (int)r;
                    x = p->M > 0 ? (p->M - 1) / 12 : (p->M - 12) / 12;
                    p->Y += x;
                    p->M -= x * 12;
                    compute_floor(p);
                    p->validJD = 0;
                    r -= (int)r;
                } else if (i == 5) {
                    compute_ymd_hms(p);
                    p->Y += (int)r;
                    compute_floor(p);
                    p->validJD = 0;
                    r -= (int)r;
                }
                compute_jd(p);
                p->iJD += (long)(r * 1000.0 * xforms[i].xform + rounder);
                rc = 0;
                break;
            }
        }
        clear_ymd_hms_tz(p);
        break;
    }
    default:
        break;
    }
    return rc;
}

/* The argument's text, NUL-terminated, in buffer (or the statement's
 * text when longer). */
static const char *text_of(db_stmt_t *stmt, const db_value_t *v, char *buffer, size_t room)
{
    char *copy;
    if (v->u.basic.text.size < room) {
        memcpy(buffer, v->u.basic.text.data, v->u.basic.text.size);
        buffer[v->u.basic.text.size] = '\0';
        return buffer;
    }
    copy = (char *)db_text_alloc(stmt, v->u.basic.text.size + 1);
    if (!copy) return NULL;
    memcpy(copy, v->u.basic.text.data, v->u.basic.text.size);
    copy[v->u.basic.text.size] = '\0';
    return copy;
}

/* isDate: the time value and its modifiers; 1 when there is none. */
static int is_date(db_stmt_t *stmt, const db_value_t *args, size_t count, sdt_t *p)
{
    size_t i;
    char buffer[128];
    const char *z;
    memset(p, 0, sizeof(*p));
    if (!count) {
        set_now(stmt, p);
        return 0;
    }
    if (db_is_numeric(args[0].type)) set_raw_number(p, db_to_double(&args[0]));
    else if (db_infinite(&args[0])) return 1;   /* No date, as SQLite reads 'infinity'. */
    else if (db_is_temporal(args[0].type)) {
        /* A datetime of this engine: its UTC instant when it has a zone. */
        const db_temporal_t *t;
        t = &args[0].u.temporal;
        p->iJD = JD_DAY0_MS + (args[0].type == DB_TIME || args[0].type == DB_TIME_TZ ? 730119L : t->day) *
                 MS_PER_DAY;
        if (args[0].type != DB_DATE) p->iJD += t->second * 1000L + (t->microsecond + 500) / 1000;
        p->validJD = 1;
        if (db_has_zone(args[0].type)) p->isUtc = 1;
    } else if (args[0].type == DB_TEXT) {
        z = text_of(stmt, &args[0], buffer, sizeof(buffer));
        if (!z || parse_date_or_time(stmt, z, p)) return 1;
    } else return 1;
    for (i = 1; i < count; i++) {
        if (args[i].type != DB_TEXT) return 1;
        z = text_of(stmt, &args[i], buffer, sizeof(buffer));
        /* A modifier that found no date (a number past the last julian
         * day, a year out of range) ends it: no later one makes one up
         * (SQLite 3.55). */
        if (!z || parse_modifier(stmt, z, p, (int)i) || p->isError) return 1;
    }
    compute_jd(p);
    if (p->isError || !valid_jd(p->iJD)) return 1;
    if (count == 1 && p->validYMD && p->D > 28) p->validYMD = 0;
    return 0;
}

static int days_after_jan01(sdt_t *p)
{
    sdt_t jan01;
    jan01 = *p;
    jan01.validJD = 0;
    jan01.M = 1;
    jan01.D = 1;
    compute_jd(&jan01);
    return (int)((p->iJD - jan01.iJD + 43200000L) / 86400000L);
}

static int days_after_monday(sdt_t *p)
{
    return (int)((p->iJD + 43200000L) / 86400000L) % 7;
}

static int days_after_sunday(sdt_t *p)
{
    return (int)((p->iJD + 129600000L) / 86400000L) % 7;
}

static db_status_t text_result(db_stmt_t *stmt, const char *text, size_t n, db_value_t *out)
{
    char *copy;
    copy = (char *)db_text_alloc(stmt, n + 1);
    if (!copy) return db_alloc_error(stmt->db);
    memcpy(copy, text, n);
    copy[n] = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* A growing text for strftime. */
typedef struct grow {
    db_stmt_t *stmt;
    char *data;
    size_t size, room;
    int failed;
} grow_t;

static void grow_put(grow_t *g, const char *s, size_t n)
{
    if (g->failed) return;
    if (g->size + n + 1 > g->room) {
        size_t room;
        char *bigger;
        room = g->room ? g->room : 64;
        while (room < g->size + n + 1) room *= 2;
        bigger = (char *)db_text_alloc(g->stmt, room);
        if (!bigger) {
            g->failed = 1;
            return;
        }
        if (g->size) memcpy(bigger, g->data, g->size);
        g->data = bigger;
        g->room = room;
    }
    memcpy(g->data + g->size, s, n);
    g->size += n;
    g->data[g->size] = '\0';
}

static void grow_printf2(grow_t *g, const char *format, long value)
{
    char piece[48];
    sprintf(piece, format, value);
    grow_put(g, piece, strlen(piece));
}

/* strftime's format over a computed time; 0 for an unknown conversion. */
static int strftime_text(grow_t *g, const char *f, size_t n, sdt_t *x)
{
    size_t i, j;
    char piece[48];
    compute_jd(x);
    compute_ymd_hms(x);
    for (i = j = 0; i < n; i++) {
        char cf;
        if (f[i] != '%') continue;
        if (j < i) grow_put(g, f + j, i - j);
        i++;
        j = i + 1;
        cf = i < n ? f[i] : '\0';
        switch (cf) {
        case 'd': case 'e': grow_printf2(g, cf == 'd' ? "%02ld" : "%2ld", (long)x->D); break;
        case 'f': {
            double s;
            s = x->s;
            if (s > 59.999) s = 59.999;
            sprintf(piece, "%06.3f", s);
            grow_put(g, piece, strlen(piece));
            break;
        }
        case 'F':
            /* A year before 1 keeps four digits after its sign (SQLite 3.55). */
            if (x->Y < 0) sprintf(piece, "-%04d-%02d-%02d", -x->Y, x->M, x->D);
            else sprintf(piece, "%04d-%02d-%02d", x->Y, x->M, x->D);
            grow_put(g, piece, strlen(piece));
            break;
        case 'G': case 'g': {
            sdt_t y;
            y = *x;
            y.iJD += (3 - days_after_monday(x)) * MS_PER_DAY;
            y.validYMD = 0;
            compute_ymd(&y);
            /* Before 1: %g the year's last two digits, %G its sign and four. */
            if (cf == 'g') grow_printf2(g, "%02ld", (long)((y.Y < 0 ? -y.Y : y.Y) % 100));
            else if (y.Y < 0) grow_printf2(g, "-%04ld", -(long)y.Y);
            else grow_printf2(g, "%04ld", (long)y.Y);
            break;
        }
        case 'H': case 'k': grow_printf2(g, cf == 'H' ? "%02ld" : "%2ld", (long)x->h); break;
        case 'I': case 'l': {
            int h;
            h = x->h;
            if (h > 12) h -= 12;
            if (h == 0) h = 12;
            grow_printf2(g, cf == 'I' ? "%02ld" : "%2ld", (long)h);
            break;
        }
        case 'j': grow_printf2(g, "%03ld", (long)(days_after_jan01(x) + 1)); break;
        case 'J':
            sprintf(piece, "%.16g", (double)x->iJD / 86400000.0);
            grow_put(g, piece, strlen(piece));
            break;
        case 'm': grow_printf2(g, "%02ld", (long)x->M); break;
        case 'M': grow_printf2(g, "%02ld", (long)x->m); break;
        case 'p': case 'P':
            if (x->h >= 12) grow_put(g, cf == 'p' ? "PM" : "pm", 2);
            else grow_put(g, cf == 'p' ? "AM" : "am", 2);
            break;
        case 'R':
            sprintf(piece, "%02d:%02d", x->h, x->m);
            grow_put(g, piece, strlen(piece));
            break;
        case 's':
            if (x->useSubsec) {
                sprintf(piece, "%.3f", (double)(x->iJD - JD_EPOCH_MS) / 1000.0);
                grow_put(g, piece, strlen(piece));
            } else grow_printf2(g, "%ld", x->iJD / 1000 - JD_EPOCH_MS / 1000);
            break;
        case 'S': grow_printf2(g, "%02ld", (long)(int)x->s); break;
        case 'T':
            sprintf(piece, "%02d:%02d:%02d", x->h, x->m, (int)x->s);
            grow_put(g, piece, strlen(piece));
            break;
        case 'u': case 'w': {
            char c;
            c = (char)(days_after_sunday(x) + '0');
            if (c == '0' && cf == 'u') c = '7';
            grow_put(g, &c, 1);
            break;
        }
        case 'U': grow_printf2(g, "%02ld", (long)((days_after_jan01(x) - days_after_sunday(x) + 7) / 7)); break;
        case 'V': {
            sdt_t y;
            y = *x;
            y.iJD += (3 - days_after_monday(x)) * MS_PER_DAY;
            y.validYMD = 0;
            compute_ymd(&y);
            grow_printf2(g, "%02ld", (long)(days_after_jan01(&y) / 7 + 1));
            break;
        }
        case 'W': grow_printf2(g, "%02ld", (long)((days_after_jan01(x) - days_after_monday(x) + 7) / 7)); break;
        case 'Y':
            /* A year before 1 keeps four digits after its sign (SQLite 3.55). */
            if (x->Y < 0) grow_printf2(g, "-%04ld", -(long)x->Y);
            else grow_printf2(g, "%04ld", (long)x->Y);
            break;
        case '%': grow_put(g, "%", 1); break;
        default: return 0;
        }
    }
    if (j < i && j < n) grow_put(g, f + j, n - j);
    return 1;
}

db_status_t db_sqlite_date_function(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                                    db_value_t *out)
{
    sdt_t x;
    char text[96];
    size_t count;
    int Y, s, n;
    db_value_clear(out);
    if (ins->op == OP_SQLITE_STRFTIME) {
        grow_t g;
        if (!ins->index || args[0].type != DB_TEXT) return DB_OK;
        if (is_date(stmt, args + 1, ins->index - 1, &x)) return DB_OK;
        memset(&g, 0, sizeof(g));
        g.stmt = stmt;
        if (!strftime_text(&g, args[0].u.basic.text.data, args[0].u.basic.text.size, &x)) return DB_OK;
        if (g.failed) return db_alloc_error(stmt->db);
        return text_result(stmt, g.data ? g.data : "", g.size, out);
    }
    count = ins->index;
    if (is_date(stmt, args, count, &x)) return DB_OK;
    switch (ins->op) {
    case OP_SQLITE_JULIANDAY:
        out->type = DB_DOUBLE;
        out->u.real = (double)x.iJD / 86400000.0;
        return DB_OK;
    case OP_SQLITE_UNIXEPOCH:
        if (x.useSubsec) {
            out->type = DB_DOUBLE;
            out->u.real = (double)(x.iJD - JD_EPOCH_MS) / 1000.0;
            return DB_OK;
        }
        {
            char number[32];
            sprintf(number, "%ld", x.iJD / 1000 - JD_EPOCH_MS / 1000);
            return db_parse_number(stmt->db, number, strlen(number), 0, DB_BIGINT, ins->offset, out);
        }
    case OP_SQLITE_DATE:
        compute_ymd(&x);
        Y = x.Y < 0 ? -x.Y : x.Y;
        n = sprintf(text, "%s%04d-%02d-%02d", x.Y < 0 ? "-" : "", Y, x.M, x.D);
        return text_result(stmt, text, (size_t)n, out);
    case OP_SQLITE_TIME:
        compute_hms(&x);
        if (x.useSubsec) {
            s = (int)(1000.0 * x.s + 0.5);
            n = sprintf(text, "%02d:%02d:%02d.%03d", x.h, x.m, s / 1000, s % 1000);
        } else n = sprintf(text, "%02d:%02d:%02d", x.h, x.m, (int)x.s);
        return text_result(stmt, text, (size_t)n, out);
    default:
        compute_ymd_hms(&x);
        Y = x.Y < 0 ? -x.Y : x.Y;
        if (x.useSubsec) {
            s = (int)(1000.0 * x.s + 0.5);
            n = sprintf(text, "%s%04d-%02d-%02d %02d:%02d:%02d.%03d", x.Y < 0 ? "-" : "", Y, x.M, x.D, x.h, x.m,
                        s / 1000, s % 1000);
        } else n = sprintf(text, "%s%04d-%02d-%02d %02d:%02d:%02d", x.Y < 0 ? "-" : "", Y, x.M, x.D, x.h, x.m,
                           (int)x.s);
        return text_result(stmt, text, (size_t)n, out);
    }
}
