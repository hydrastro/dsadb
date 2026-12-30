#include "internal.h"
#include <stdio.h>
#include <math.h>

/* Format models (Oracle's and PostgreSQL's): TO_CHAR of a datetime or a
 * number, TO_DATE and TO_TIMESTAMP of a string, and TO_NUMBER. */

static const char *const month_names[12] = {
    "January", "February", "March", "April", "May", "June", "July", "August", "September", "October",
    "November", "December"
};
/* Day zero, 0001-01-01, is a Monday. */
static const char *const day_names[7] = {
    "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"
};

typedef struct out_text {
    char *data;
    size_t size, capacity;
    int failed;
    db_stmt_t *s;
} out_text_t;

static void put_bytes(out_text_t *o, const char *text, size_t n)
{
    char *grown;
    size_t want;
    if (o->failed) return;
    if (o->size + n + 1 > o->capacity) {
        want = o->capacity ? o->capacity * 2 : 64;
        while (want < o->size + n + 1) want *= 2;
        if (want > 1048576) { o->failed = 2; return; }
        grown = (char *)db_text_alloc(o->s, want);
        if (!grown) { o->failed = 1; return; }
        if (o->size) memcpy(grown, o->data, o->size);
        o->data = grown;
        o->capacity = want;
    }
    memcpy(o->data + o->size, text, n);
    o->size += n;
}

static void put_number(out_text_t *o, long value, int width, int fill)
{
    char digits[24];
    int n, negative;
    unsigned long v;
    negative = value < 0;
    v = negative ? (unsigned long)(-(value + 1)) + 1 : (unsigned long)value;
    n = 0;
    do { digits[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    if (negative) put_bytes(o, "-", 1);
    if (!fill) while (width-- > n) put_bytes(o, "0", 1);
    while (n--) put_bytes(o, &digits[n], 1);
}

static void put_name(out_text_t *o, const char *name, int upper, int initial, size_t limit, int pad)
{
    char c;
    size_t i, n;
    n = strlen(name);
    if (limit && n > limit) n = limit;
    for (i = 0; i < n; i++) {
        c = name[i];
        if (upper || (initial && i == 0)) { if (c >= 'a' && c <= 'z') c = (char)(c - 32); }
        else if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        put_bytes(o, &c, 1);
    }
    for (; pad && i < 9; i++) put_bytes(o, " ", 1);
}

static void put_ordinal(out_text_t *o, long n, int upper)
{
    const char *suffix;
    long tens;
    tens = n % 100;
    suffix = tens >= 11 && tens <= 13 ? "th" : n % 10 == 1 ? "st" : n % 10 == 2 ? "nd" : n % 10 == 3 ? "rd" : "th";
    put_name(o, suffix, upper, 0, 0, 0);
}

/* Whether fmt at i starts with word, ignoring ASCII case. */
static int starts(const char *fmt, size_t size, size_t i, const char *word)
{
    size_t k;
    for (k = 0; word[k]; k++) {
        int a;
        if (i + k >= size) return 0;
        a = (unsigned char)fmt[i + k];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (a != word[k]) return 0;
    }
    return 1;
}

/* The case a name pattern asks for: "MONTH" upper, "Month" initial, "month" lower. */
static void name_case(const char *fmt, size_t i, int *upper, int *initial)
{
    int first, second;
    first = (unsigned char)fmt[i];
    second = (unsigned char)fmt[i + 1];
    *upper = first >= 'A' && first <= 'Z' && second >= 'A' && second <= 'Z';
    *initial = !*upper && first >= 'A' && first <= 'Z';
}

typedef struct parts {
    long year, month, day, doy, dow, hour, minute, second, microsecond, julian;
    long iso_year, iso_week;
    int zone, zoned, dated, timed, interval;
} parts_t;

static void split(const db_value_t *v, parts_t *p)
{
    db_value_t local;
    db_temporal_t t;
    long thursday, y, m, d;
    memset(p, 0, sizeof(*p));
    if (v->type == DB_INTERVAL) {
        /* PostgreSQL's interval: years and months of its months, its days,
         * hours (past 24 too), minutes, seconds and microseconds of its
         * time, each with its sign. */
        long months, days, time, sign;
        unsigned long mag;
        db_pgi_of(v, &months, &days, &time);
        p->interval = 1;
        p->year = months < 0 ? -(-months / 12) : months / 12;
        p->month = months - p->year * 12;
        p->day = days;
        sign = time < 0 ? -1 : 1;
        mag = time < 0 ? 0UL - (unsigned long)time : (unsigned long)time;
        p->hour = sign * (long)(mag / 3600000000UL);
        mag %= 3600000000UL;
        p->minute = sign * (long)(mag / 60000000UL);
        mag %= 60000000UL;
        p->second = sign * (long)(mag / 1000000UL);
        p->microsecond = sign * (long)(mag % 1000000UL);
        p->doy = (p->year * 12 + p->month) * 30 + p->day;
        return;
    }
    if (db_is_interval(v->type)) {
        /* PostgreSQL's fields of an interval: its own, each signed; a
         * "day of the year" of 30-day months. */
        long field[7];
        db_interval_fields(v, field);
        p->interval = 1;
        p->year = field[0];
        p->month = field[1];
        p->day = field[2];
        p->hour = field[3];
        p->minute = field[4];
        p->second = field[5];
        p->microsecond = field[6];
        p->doy = (p->year * 12 + p->month) * 30 + p->day;
        return;
    }
    local = *v;
    if (db_has_zone(v->type)) {
        p->zoned = 1;
        p->zone = v->zone;
        local = db_zone_local(v);
    }
    t = local.u.temporal;
    p->dated = local.type != DB_TIME;
    p->timed = local.type != DB_DATE;
    if (p->dated) {
        db_decode_date(t.day, &p->year, &p->month, &p->day);
        db_encode_date(p->year, 1, 1, &y);
        p->doy = t.day - y + 1;
        p->dow = t.day % 7;
        p->julian = t.day + 1721426L;
        thursday = t.day + 3 - t.day % 7;
        db_decode_date(thursday, &y, &m, &d);
        p->iso_year = y;
        db_encode_date(y, 1, 1, &m);
        p->iso_week = (thursday - m) / 7 + 1;
    }
    if (p->timed) {
        p->hour = t.second / 3600;
        p->minute = t.second / 60 % 60;
        p->second = t.second % 60;
        p->microsecond = t.microsecond;
    }
}

/* A zone's pattern at i, in upper or lower case: 'H' for TZH, 'M' for
 * TZM, 'O' for OF, 'T' for TZ, 't' for tz; 0 for none. */
static int zone_word(const char *f, size_t n, size_t i)
{
    static const char *const words[5] = { "TZH", "TZM", "OF", "TZ", "tz" };
    static const char kinds[5] = { 'H', 'M', 'O', 'T', 't' };
    size_t k, j, length;
    for (k = 0; k < 5; k++) {
        int upper, lower;
        length = strlen(words[k]);
        if (i + length > n) continue;
        upper = lower = 1;
        for (j = 0; j < length; j++) {
            char c, w;
            c = f[i + j];
            w = words[k][j];
            if (w >= 'a' && w <= 'z') w = (char)(w - 32);
            if (c != w) upper = 0;
            if (c != w + 32) lower = 0;
        }
        if (k == 3 ? upper : k == 4 ? lower : upper || lower) return kinds[k];
    }
    return 0;
}

/* A zone's field: TZ's abbreviation (upper case, tz lower), "" for a
 * value without a zone; OF, TZH and TZM its displacement, +00 without. */
static void put_zone(out_text_t *o, const parts_t *p, const char *name, int which, int fill)
{
    long zone;
    zone = p->zone < 0 ? -p->zone : p->zone;
    if (which == 'T' || which == 't') {
        put_name(o, p->zoned ? name : "", which == 'T', 0, 0, 0);
        return;
    }
    if (which != 'M') {
        put_bytes(o, p->zone < 0 ? "-" : "+", 1);
        put_number(o, zone / 60, 2, which == 'O' && fill);
    }
    if (which == 'M') put_number(o, zone % 60, 2, 0);
    else if (which == 'O' && zone % 60) {
        put_bytes(o, ":", 1);
        put_number(o, zone % 60, 2, 0);
    }
}

/* TO_CHAR(datetime, format). */
static db_status_t format_datetime(db_stmt_t *s, const db_value_t *v, const db_text_t *fmt, db_value_t *out)
{
    out_text_t o;
    parts_t p;
    const char *f, *abbreviation;
    char abbreviation_text[16];
    size_t i, n;
    int fill, upper, initial, ordinal;
    long value;
    memset(&o, 0, sizeof(o));
    o.s = s;
    abbreviation = "";
    if (db_infinite(v)) {
        /* Infinity has no fields: NULL, as in PostgreSQL. */
        db_value_clear(out);
        return DB_OK;
    }
    if (v->type == DB_DATE) {
        /* A date as PostgreSQL formats it: the timestamptz of its
         * midnight in the session's zone. */
        db_value_t midnight;
        midnight = *v;
        midnight.type = DB_TIMESTAMP;
        midnight.u.temporal.second = midnight.u.temporal.microsecond = 0;
        split(&midnight, &p);
        p.zoned = 1;
        p.zone = db_session_minutes_for(s->db, &midnight);
        abbreviation = db_zone_abbreviation_local(s->db, &midnight, p.zone, abbreviation_text);
    } else {
        /* timestamptz in the session's zone, as timestamptz_model reads it. */
        db_value_t shown;
        shown = db_zone_reading(s->db, v);
        split(&shown, &p);
        if (p.zoned) abbreviation = db_zone_abbreviation_of(s->db, &shown, abbreviation_text);
    }
    f = fmt->data;
    n = fmt->size;
    for (i = 0; i < n && !o.failed;) {
        fill = 0;
        if (starts(f, n, i, "FM")) { fill = 1; i += 2; if (i >= n) break; }
        if (f[i] == '"') {
            /* "literal text" */
            for (i++; i < n && f[i] != '"'; i++) {
                if (f[i] == '\\' && i + 1 < n) i++;
                put_bytes(&o, &f[i], 1);
            }
            if (i < n) i++;
            continue;
        }
        value = -1;
        ordinal = 0;
        if (p.interval) {
            /* PostgreSQL's widths: digits after a sign for most fields; DD,
             * DDD and WW count the sign. No names, weekdays or zones. */
            static const char *const refused[] = { "MONTH", "MON", "DAY", "DY", "TZH", "TZM", "TZ", "OF", "IYYY",
                                                   "IW", "ID", "D", "J" };
            static const struct { const char *word; int width, sign_inside; } fields[] = {
                { "YYYY", 4, 0 }, { "YYY", 3, 0 }, { "YY", 2, 0 }, { "Y", 1, 0 }, { "MM", 2, 0 }, { "DDD", 3, 1 },
                { "DD", 2, 1 }, { "WW", 2, 1 }, { "W", 0, 0 }, { "CC", 2, 0 }, { "Q", 0, 0 }, { "HH24", 2, 0 },
                { "HH12", 2, 0 }, { "HH", 2, 0 }, { "MI", 2, 0 }, { "SSSSS", 0, 0 }, { "SSSS", 0, 0 },
                { "SS", 2, 0 }, { "MS", 3, 0 }, { "US", 6, 0 }
            };
            size_t k;
            int found;
            found = 0;
            for (k = 0; k < sizeof(fields) / sizeof(fields[0]); k++) {
                long x;
                int width;
                if (!starts(f, n, i, fields[k].word)) continue;
                switch (k) {
                case 0: x = p.year; break;
                case 1: x = p.year % 1000; break;
                case 2: x = p.year % 100; break;
                case 3: x = p.year % 10; break;
                case 4: x = p.month; break;
                case 5: x = p.doy; break;
                case 6: x = p.day; break;
                case 7: x = (p.doy - 1) / 7 + 1; break;
                case 8: x = (p.day - 1) / 7 + 1; break;
                case 9: x = p.year / 100; break;
                case 10: x = p.month ? (p.month - 1) / 3 + 1 : 0; break;
                case 11: x = p.hour; break;
                case 12: case 13: x = p.hour % 12 ? p.hour % 12 : 12; break;
                case 14: x = p.minute; break;
                case 15: case 16: x = p.hour * 3600 + p.minute * 60 + p.second; break;
                case 17: x = p.second; break;
                case 18: x = p.microsecond / 1000; break;
                default: x = p.microsecond; break;
                }
                width = fields[k].width;
                if (fields[k].sign_inside && x < 0) width--;
                /* Q of no months is empty. */
                if (k != 10 || p.month) put_number(&o, x, width, fill);
                i += strlen(fields[k].word);
                if (starts(f, n, i, "TH")) {
                    put_ordinal(&o, x < 0 ? -x : x, f[i] == 'T');
                    i += 2;
                }
                found = 1;
                break;
            }
            if (found) continue;
            if (starts(f, n, i, "FF") && i + 2 < n && f[i + 2] >= '1' && f[i + 2] <= '6') {
                static const long scale[7] = { 1, 100000L, 10000L, 1000L, 100L, 10L, 1L };
                put_number(&o, p.microsecond / scale[f[i + 2] - '0'], f[i + 2] - '0', 0);
                i += 3;
                continue;
            }
            if (starts(f, n, i, "AM") || starts(f, n, i, "PM") || starts(f, n, i, "A.M.") ||
                starts(f, n, i, "P.M.")) {
                int dots;
                dots = f[i + 1] == '.';
                put_name(&o, p.hour % 24 >= 12 ? (dots ? "p.m." : "pm") : (dots ? "a.m." : "am"),
                         f[i] >= 'A' && f[i] <= 'Z', 0, 0, 0);
                i += dots ? 4 : 2;
                continue;
            }
            for (k = 0; k < sizeof(refused) / sizeof(refused[0]); k++)
                if (starts(f, n, i, refused[k]))
                    return db_fail_state(s->db, "22007", DB_RANGE, 0,
                                         "invalid format specification for an interval value");
            put_bytes(&o, &f[i], 1);
            i++;
            continue;
        }
#define FIELD(word, val, width) \
        if (value < 0 && starts(f, n, i, word)) { \
            put_number(&o, (val), (width), fill); value = (val); i += strlen(word); ordinal = 1; continue_after = 1; }
        {
            int continue_after;
            continue_after = 0;
            if (p.dated) {
                if (starts(f, n, i, "MONTH") || starts(f, n, i, "MON")) {
                    int full;
                    full = starts(f, n, i, "MONTH");
                    name_case(f, i, &upper, &initial);
                    put_name(&o, month_names[p.month - 1], upper, initial, full ? 0 : 3, full && !fill);
                    i += full ? 5 : 3;
                    continue;
                }
                if (starts(f, n, i, "DAY") || starts(f, n, i, "DY")) {
                    int full;
                    full = starts(f, n, i, "DAY");
                    name_case(f, i, &upper, &initial);
                    put_name(&o, day_names[p.dow], upper, initial, full ? 0 : 3, full && !fill);
                    i += full ? 3 : 2;
                    continue;
                }
                FIELD("YYYY", p.year, 4)
                if (!continue_after && starts(f, n, i, "IYYY")) {
                    put_number(&o, p.iso_year, 4, fill); value = p.iso_year; i += 4; continue_after = 1;
                }
                FIELD("YYY", p.year % 1000, 3)
                FIELD("YY", p.year % 100, 2)
                FIELD("IW", p.iso_week, 2)
                FIELD("WW", (p.doy - 1) / 7 + 1, 2)
                FIELD("W", (p.day - 1) / 7 + 1, 1)
                FIELD("DDD", p.doy, 3)
                FIELD("DD", p.day, 2)
                FIELD("ID", p.dow + 1, 1)
                FIELD("CC", (p.year + 99) / 100, 2)
                FIELD("MM", p.month, 2)
                FIELD("Q", (p.month - 1) / 3 + 1, 1)
                FIELD("J", p.julian, 1)
                FIELD("D", (p.dow + 1) % 7 + 1, 1)
                FIELD("Y", p.year % 10, 1)
            }
            if (p.timed && !continue_after) {
                FIELD("HH24", p.hour, 2)
                FIELD("HH12", p.hour % 12 ? p.hour % 12 : 12, 2)
                FIELD("HH", p.hour % 12 ? p.hour % 12 : 12, 2)
                FIELD("MI", p.minute, 2)
                FIELD("SSSSS", p.hour * 3600 + p.minute * 60 + p.second, 0)
                FIELD("SSSS", p.hour * 3600 + p.minute * 60 + p.second, 0)
                FIELD("SS", p.second, 2)
                FIELD("MS", p.microsecond / 1000, 3)
                FIELD("US", p.microsecond, 6)
                if (!continue_after && starts(f, n, i, "FF") && i + 2 < n && f[i + 2] >= '1' && f[i + 2] <= '6') {
                    static const long scale[7] = { 1, 100000L, 10000L, 1000L, 100L, 10L, 1L };
                    int digits;
                    digits = f[i + 2] - '0';
                    put_number(&o, p.microsecond / scale[digits], digits, 0);
                    i += 3;
                    continue;
                }
                if (!continue_after && (starts(f, n, i, "AM") || starts(f, n, i, "PM"))) {
                    put_name(&o, p.hour < 12 ? "am" : "pm", f[i] >= 'A' && f[i] <= 'Z', 0, 0, 0);
                    i += 2;
                    continue;
                }
                if (!continue_after && (starts(f, n, i, "A.M.") || starts(f, n, i, "P.M."))) {
                    put_name(&o, p.hour < 12 ? "a.m." : "p.m.", f[i] >= 'A' && f[i] <= 'Z', 0, 0, 0);
                    i += 4;
                    continue;
                }
            }
            if (!continue_after && p.dated) {
                /* The zone's fields; a timestamp's, of no zone, are empty
                 * and +00 (PostgreSQL's). A suffix TH changes nothing. */
                int which;
                which = zone_word(f, n, i);
                if (which) {
                    put_zone(&o, &p, abbreviation, which, fill);
                    i += which == 'H' || which == 'M' ? 3 : 2;
                    if (starts(f, n, i, "TH")) i += 2;
                    continue;
                }
            } else if (!continue_after && zone_word(f, n, i)) {
                /* A time formats as PostgreSQL's interval does, with no
                 * zone; TIME WITH TIME ZONE has its displacement. */
                int which;
                which = zone_word(f, n, i);
                if (!p.zoned)
                    return db_fail_state(s->db, "22007", DB_RANGE, 0,
                                         "invalid format specification for an interval value");
                put_zone(&o, &p, abbreviation, which, fill);
                i += which == 'H' || which == 'M' ? 3 : 2;
                continue;
            }
            if (continue_after) {
                /* A number may take an ordinal suffix: DDth, DDTH. */
                if (ordinal && starts(f, n, i, "TH")) {
                    put_ordinal(&o, value, f[i] == 'T');
                    i += 2;
                }
                continue;
            }
        }
#undef FIELD
        put_bytes(&o, &f[i], 1);
        i++;
    }
    if (o.failed == 2) return db_fail(s->db, DB_LIMIT, 0, "TO_CHAR result too long");
    if (o.failed) return db_alloc_error(s->db);
    out->type = DB_TEXT;
    out->u.basic.text.data = o.data ? o.data : "";
    out->u.basic.text.size = o.size;
    return DB_OK;
}

/* The digits of |v| rounded to frac places: integer part, then fraction. */
static int number_digits(const db_value_t *v, int frac, char *buffer, size_t size, int *negative)
{
    char text[200], *dot;
    size_t n, i, int_len;
    int carry;
    if (v->type == DB_DOUBLE) {
        /* Ten digits past those shown, then rounded half away from zero
         * like a DECIMAL, not by printf's ties to even. */
        double x;
        x = v->u.real;
        *negative = x < 0;
        if (x < 0) x = -x;
        if (x >= 1e60 || frac > 100) return 0;
        sprintf(text, "%.*f", frac + 10, x);
        n = strlen(text);
    } else {
        n = db_format_number(v, text);
        *negative = text[0] == '-';
        memmove(text, text + *negative, n + 1 - (size_t)*negative);
        n -= (size_t)*negative;
    }
    dot = strchr(text, '.');
    int_len = dot ? (size_t)(dot - text) : n;
    if (int_len + (size_t)frac + 3 > size) return 0;
    /* Integer digits, then frac fraction digits (padded), then round. */
    memcpy(buffer, text, int_len);
    for (i = 0; i < (size_t)frac; i++)
        buffer[int_len + i] = dot && int_len + 1 + i < n ? text[int_len + 1 + i] : '0';
    buffer[int_len + (size_t)frac] = '\0';
    carry = dot && int_len + 1 + (size_t)frac < n && text[int_len + 1 + (size_t)frac] >= '5';
    for (i = int_len + (size_t)frac; carry && i-- > 0;) {
        if (buffer[i] == '9') buffer[i] = '0';
        else { buffer[i]++; carry = 0; }
    }
    if (carry) {
        memmove(buffer + 1, buffer, int_len + (size_t)frac + 1);
        buffer[0] = '1';
        int_len++;
    }
    if (frac) {
        memmove(buffer + int_len + 1, buffer + int_len, (size_t)frac + 1);
        buffer[int_len] = '.';
    }
    return 1;
}

/* TO_CHAR(number, format): 9 a digit (blank when leading), 0 a digit kept,
 * . or D the decimal point, , or G a group separator, S a sign, MI a
 * trailing minus, PL a plus, PR <negative>, FM no padding. Too wide a
 * number is #s. */
static db_status_t format_number(db_stmt_t *s, const db_value_t *v, const db_text_t *fmt, db_value_t *out)
{
    out_text_t o;
    char digits[200], *dot;
    const char *f;
    size_t n, i, int_digits, frac_digits, have, pos, used;
    int negative, fill, sign_shown, seen_dot, zero_from, pending;
    f = fmt->data;
    n = fmt->size;
    fill = 0;
    int_digits = frac_digits = 0;
    seen_dot = 0;
    sign_shown = 0;
    zero_from = -1;
    for (i = 0; i < n; i++) {
        if (starts(f, n, i, "FM")) { fill = 1; i++; continue; }
        if (f[i] == '9' || f[i] == '0') {
            if (seen_dot) frac_digits++;
            else {
                if (f[i] == '0' && zero_from < 0) zero_from = (int)int_digits;
                int_digits++;
            }
        } else if (f[i] == '.' || f[i] == 'D' || f[i] == 'd') seen_dot = 1;
        else if (f[i] == 'S' || f[i] == 's' || starts(f, n, i, "MI") || starts(f, n, i, "PL") ||
                 starts(f, n, i, "PR") || starts(f, n, i, "SG")) sign_shown = 1;
    }
    memset(&o, 0, sizeof(o));
    o.s = s;
    if (!number_digits(v, (int)frac_digits, digits, sizeof(digits), &negative)) {
        if (v->type == DB_DOUBLE) negative = v->u.real < 0;
        have = int_digits + 1;
    } else {
        dot = strchr(digits, '.');
        have = dot ? (size_t)(dot - digits) : strlen(digits);
        /* A zero integer part shows as no digits where 9s allow it. */
        if (have == 1 && digits[0] == '0') have = 0;
    }
    if (negative) {
        /* -0 after rounding is 0. */
        for (i = 0; digits[i] && (digits[i] == '0' || digits[i] == '.'); i++) {}
        if (!digits[i]) negative = 0;
    }
    if (!sign_shown && !fill) put_bytes(&o, negative ? "-" : " ", 1);
    else if (!sign_shown && negative) put_bytes(&o, "-", 1);
    used = 0;
    pos = 0;
    seen_dot = 0;
    pending = 0;
#define SIGN_NOW() if (pending) { put_bytes(&o, negative ? "-" : "+", 1); pending = 0; }
    for (i = 0; i < n && !o.failed; i++) {
        if (starts(f, n, i, "FM")) { i++; continue; }
        if (f[i] == '9' || f[i] == '0') {
            if (!seen_dot) {
                /* Integer position pos of int_digits: digit have - (int_digits - pos). */
                long idx;
                idx = (long)have - (long)(int_digits - pos);
                if (have > int_digits) { SIGN_NOW() put_bytes(&o, "#", 1); }
                else if (idx >= 0) { SIGN_NOW() put_bytes(&o, &digits[idx], 1); }
                else if (f[i] == '0' || (zero_from >= 0 && (int)pos >= zero_from) ||
                         (pos == int_digits - 1 && !frac_digits && have == 0)) {
                    SIGN_NOW()
                    put_bytes(&o, "0", 1);
                } else if (!fill) put_bytes(&o, " ", 1);
                pos++;
            } else {
                if (have > int_digits) put_bytes(&o, "#", 1);
                else put_bytes(&o, &digits[(have ? have : 1) + 1 + used], 1);
                used++;
            }
        } else if (f[i] == '.' || f[i] == 'D' || f[i] == 'd') {
            seen_dot = 1;
            if (have == 0 && !frac_digits) continue;
            SIGN_NOW()
            put_bytes(&o, ".", 1);
        } else if (f[i] == ',' || f[i] == 'G' || f[i] == 'g') {
            /* A separator shows between digits shown. */
            long idx;
            idx = (long)have - (long)(int_digits - pos);
            if (idx > 0 || (zero_from >= 0 && (int)pos > zero_from)) put_bytes(&o, ",", 1);
            else if (!fill) put_bytes(&o, " ", 1);
        } else if (f[i] == 'S' || f[i] == 's') {
            /* A leading S sits next to the first digit shown. */
            if (!pos && !seen_dot) pending = 1;
            else put_bytes(&o, negative ? "-" : "+", 1);
        }
        else if (starts(f, n, i, "MI")) { put_bytes(&o, negative ? "-" : fill ? "" : " ", negative || !fill); i++; }
        else if (starts(f, n, i, "PL")) { put_bytes(&o, negative ? "" : "+", !negative); i++; }
        else if (starts(f, n, i, "SG")) { put_bytes(&o, negative ? "-" : "+", 1); i++; }
        else if (starts(f, n, i, "PR")) { i++; }
        else put_bytes(&o, &f[i], 1);
    }
    SIGN_NOW()
#undef SIGN_NOW
    if (o.failed == 2) return db_fail(s->db, DB_LIMIT, 0, "TO_CHAR result too long");
    if (o.failed) return db_alloc_error(s->db);
    out->type = DB_TEXT;
    out->u.basic.text.data = o.data ? o.data : "";
    out->u.basic.text.size = o.size;
    if (sign_shown) {
        /* PR wraps a negative number in angle brackets. */
        for (i = 0; i + 1 < n && !starts(f, n, i, "PR"); i++) {}
        if (i + 1 < n && (negative || !fill)) {
            /* Blanks where the brackets go for a positive number. */
            char *wrapped;
            wrapped = (char *)db_text_alloc(s, o.size + 3);
            if (!wrapped) return db_alloc_error(s->db);
            wrapped[0] = negative ? '<' : ' ';
            memcpy(wrapped + 1, o.data, o.size);
            wrapped[o.size + 1] = negative ? '>' : ' ';
            out->u.basic.text.data = wrapped;
            out->u.basic.text.size = o.size + 2;
        }
    }
    return DB_OK;
}

/* ---- parsing ------------------------------------------------------------- */

static int read_digits(const char *s, size_t size, size_t *i, int max, long *out)
{
    long v;
    int k, negative;
    *out = 0;
    while (*i < size && s[*i] == ' ') (*i)++;
    negative = *i < size && s[*i] == '-' && max >= 4;
    if (negative) (*i)++;
    v = 0;
    for (k = 0; k < max && *i < size && s[*i] >= '0' && s[*i] <= '9'; k++, (*i)++) v = v * 10 + (s[*i] - '0');
    if (!k) return 0;
    *out = negative ? -v : v;
    return 1;
}

static int read_name(const char *s, size_t size, size_t *i, const char *const *names, int count, int abbreviated,
                     long *out)
{
    int k;
    size_t len, j;
    *out = 0;
    for (k = 0; k < count; k++) {
        len = abbreviated ? 3 : strlen(names[k]);
        for (j = 0; j < len && *i + j < size; j++) {
            int a, b;
            a = (unsigned char)s[*i + j];
            b = (unsigned char)names[k][j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (j == len) { *i += len; *out = k; return 1; }
    }
    return 0;
}

/* TO_DATE(text, format) and TO_TIMESTAMP(text, format). */
static db_status_t parse_datetime(db_stmt_t *s, const db_text_t *in, const db_text_t *fmt, int timestamp,
                                  db_value_t *out)
{
    const char *f, *t;
    size_t i, j, n, m;
    long year, month, day, doy, hour, minute, second, micro, value, ordinal;
    int pm, twelve, ok;
    f = fmt->data; n = fmt->size;
    t = in->data; m = in->size;
    year = 1; month = 1; day = 1; doy = 0;
    hour = minute = second = micro = 0;
    value = ordinal = 0;
    pm = -1;
    twelve = 0;
    ok = 1;
    for (i = j = 0; i < n && ok;) {
        if (starts(f, n, i, "FM")) { i += 2; continue; }
        if (f[i] == '"') {
            for (i++; i < n && f[i] != '"'; i++) if (j < m) j++;
            if (i < n) i++;
            continue;
        }
        if (starts(f, n, i, "YYYY")) { ok = read_digits(t, m, &j, 4, &year); i += 4; }
        else if (starts(f, n, i, "YY")) {
            ok = read_digits(t, m, &j, 2, &value);
            if (ok) year = value < 70 ? 2000 + value : 1900 + value;
            i += 2;
        } else if (starts(f, n, i, "MONTH")) { ok = read_name(t, m, &j, month_names, 12, 0, &value); month = value + 1; i += 5; }
        else if (starts(f, n, i, "MON")) { ok = read_name(t, m, &j, month_names, 12, 1, &value); month = value + 1; i += 3; }
        else if (starts(f, n, i, "MM")) { ok = read_digits(t, m, &j, 2, &month); i += 2; }
        else if (starts(f, n, i, "DAY")) { ok = read_name(t, m, &j, day_names, 7, 0, &value); i += 3; }
        else if (starts(f, n, i, "DY")) { ok = read_name(t, m, &j, day_names, 7, 1, &value); i += 2; }
        else if (starts(f, n, i, "DDD")) { ok = read_digits(t, m, &j, 3, &doy); i += 3; }
        else if (starts(f, n, i, "DD")) { ok = read_digits(t, m, &j, 2, &day); i += 2; }
        else if (starts(f, n, i, "HH24")) { ok = read_digits(t, m, &j, 2, &hour); i += 4; }
        else if (starts(f, n, i, "HH12") || starts(f, n, i, "HH")) {
            ok = read_digits(t, m, &j, 2, &hour);
            twelve = 1;
            i += starts(f, n, i, "HH12") ? 4 : 2;
        } else if (starts(f, n, i, "MI")) { ok = read_digits(t, m, &j, 2, &minute); i += 2; }
        else if (starts(f, n, i, "SS")) { ok = read_digits(t, m, &j, 2, &second); i += 2; }
        else if (starts(f, n, i, "MS")) {
            size_t from;
            from = j;
            ok = read_digits(t, m, &j, 3, &value);
            while (ok && j - from < 3) { value *= 10; from--; }
            micro = value * 1000;
            i += 2;
        } else if (starts(f, n, i, "US") || (starts(f, n, i, "FF") && i + 2 < n && f[i + 2] >= '1' && f[i + 2] <= '6')) {
            size_t from;
            int width;
            width = f[i] == 'U' || f[i] == 'u' ? 6 : f[i + 2] - '0';
            from = j;
            ok = read_digits(t, m, &j, width, &value);
            while (ok && j - from < 6) { value *= 10; from--; }
            micro = value;
            i += f[i] == 'U' || f[i] == 'u' ? 2 : 3;
        } else if (starts(f, n, i, "AM") || starts(f, n, i, "PM") || starts(f, n, i, "A.M.") || starts(f, n, i, "P.M.")) {
            int dotted;
            dotted = f[i + 1] == '.';
            while (j < m && t[j] == ' ') j++;
            if (j < m && (t[j] == 'p' || t[j] == 'P')) pm = 1;
            else if (j < m && (t[j] == 'a' || t[j] == 'A')) pm = 0;
            else ok = 0;
            j += dotted ? 4 : 2;
            i += dotted ? 4 : 2;
        } else {
            /* Any other character matches one of the input's. */
            if (f[i] == ' ') { while (j < m && t[j] == ' ') j++; }
            else if (j < m) j++;
            i++;
        }
    }
    while (ok && j < m && t[j] == ' ') j++;
    if (!ok || j != m)
        return db_fail_state(s->db, "22007", DB_TYPE, 0, "the string does not match the format");
    if (twelve) {
        if (hour < 1 || hour > 12) return db_fail_state(s->db, "22008", DB_RANGE, 0, "hour out of range");
        if (hour == 12) hour = 0;
        if (pm == 1) hour += 12;
    } else if (pm == 1 && hour < 12) hour += 12;
    if (doy) {
        if (!db_encode_date(year, 1, 1, &ordinal) || doy < 1 || doy > 366)
            return db_fail_state(s->db, "22008", DB_RANGE, 0, "date out of range");
        ordinal += doy - 1;
    } else if (!db_encode_date(year, month, day, &ordinal))
        return db_fail_state(s->db, "22008", DB_RANGE, 0, "date out of range");
    if (hour > 23 || minute > 59 || second > 59)
        return db_fail_state(s->db, "22008", DB_RANGE, 0, "time out of range");
    db_value_clear(out);
    out->type = timestamp ? DB_TIMESTAMP : DB_DATE;
    out->u.temporal.day = ordinal;
    out->u.temporal.second = timestamp ? hour * 3600 + minute * 60 + second : 0;
    out->u.temporal.microsecond = timestamp ? micro : 0;
    return DB_OK;
}

/* TO_NUMBER(text, format): the digits, sign and decimal point the format
 * allows; group separators, currency and spaces dropped. */
static db_status_t parse_number(db_stmt_t *s, const db_text_t *in, const db_text_t *fmt, db_value_t *out)
{
    char digits[160];
    size_t i, n;
    int negative, seen_dot, any;
    (void)fmt;
    n = 0;
    negative = seen_dot = any = 0;
    for (i = 0; i < in->size; i++) {
        char c;
        c = in->data[i];
        if (c >= '0' && c <= '9') { if (n + 2 >= sizeof(digits)) break; digits[n++] = c; any = 1; }
        else if (c == '.' && !seen_dot) { digits[n++] = '.'; seen_dot = 1; }
        else if (c == '-' || c == '<') negative = 1;
        else if (c == ',' || c == ' ' || c == '+' || c == '>' || c == '$') continue;
        else return db_fail_state(s->db, "22P02", DB_TYPE, 0, "the string does not match the format");
    }
    if (!any || i < in->size) return db_fail_state(s->db, "22P02", DB_TYPE, 0, "the string does not match the format");
    return db_parse_number(s->db, digits, n, negative, DB_DECIMAL, 0, out);
}

/* PostgreSQL's TO_HEX: lowercase hexadecimal, a negative INTEGER as its
 * 32-bit two's complement and a negative BIGINT as its 64-bit one. */
static db_status_t to_hex(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *x, db_value_t *out)
{
    static const char digits[] = "0123456789abcdef";
    unsigned long n;
    char buffer[32], *text;
    size_t used;
    int i;
    if (x->type == DB_INTEGER) {
        n = (unsigned long)x->u.basic.integer & 0xFFFFFFFFUL;
    } else {
        /* The BIGINT's digit pairs, from the most significant. */
        n = 0;
        for (i = DB_PRECISION / 2 - 1; i >= 0; i--) {
            if (n > (~0UL - 99) / 100) goto range;
            n = n * 100 + x->u.num.pair[i];
        }
        if (x->u.num.negative && n) {
            if (sizeof(unsigned long) < 8) goto range;
            n = ~n + 1;
        }
    }
    used = 0;
    do {
        buffer[used++] = digits[n & 15];
        n >>= 4;
    } while (n);
    text = (char *)db_text_alloc(s, used + 1);
    if (!text) return db_alloc_error(s->db);
    for (i = 0; i < (int)used; i++) text[i] = buffer[used - 1 - i];
    text[used] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = text;
    out->u.basic.text.size = used;
    return DB_OK;
range:
    return db_fail(s->db, DB_RANGE, ins->offset, "TO_HEX value out of range");
}

db_status_t db_format_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_clear(out);
    if (ins->op == OP_TO_HEX) return args[0].type == DB_NULL ? DB_OK : to_hex(s, ins, &args[0], out);
    if (args[0].type == DB_NULL || args[1].type == DB_NULL) return DB_OK;
    if (ins->op == OP_TO_CHAR) {
        if (db_is_temporal(args[0].type) || db_is_any_interval(args[0].type))
            return format_datetime(s, &args[0], &args[1].u.basic.text, out);
        return format_number(s, &args[0], &args[1].u.basic.text, out);
    }
    if (ins->op == OP_TO_NUMBER) return parse_number(s, &args[0].u.basic.text, &args[1].u.basic.text, out);
    return parse_datetime(s, &args[0].u.basic.text, &args[1].u.basic.text, ins->op == OP_TO_TIMESTAMP, out);
}
