/* SQL Server's CONVERT (type, value, style) between datetimes and text by
 * its date styles (0 to 14 with two-digit years, 100 to 114, 20 to 25,
 * 120, 121, 126 and 127), and FORMAT (value, format[, culture]) with
 * .NET's format strings in the en-US culture: for datetimes (custom
 * specifiers and the standard letters), for times (as .NET's TimeSpan)
 * and for numbers (C, D, E, F, G, N, P, R, X and custom 0 # . , % ;
 * patterns). As in .NET Framework, a double is read to 15 significant
 * digits before it is rounded, half away from zero. */
#include "internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const months_short[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct",
                                           "Nov", "Dec"};
static const char *const months_long[] = {"January", "February", "March", "April", "May", "June", "July",
                                          "August", "September", "October", "November", "December"};
static const char *const days_short[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const days_long[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
                                        "Saturday"};

/* Nonzero when n characters differ, case aside. */
static int differ_ascii(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 1;
    return 0;
}

typedef struct fields {
    long year, month, day, hour, minute, second, micro, weekday; /* weekday: 0 for Sunday */
    int zone, zoned;
} fields_t;

/* The local fields of a datetime (a time's date is 1900-01-01's). */
static void fields_of(db_t *db, const db_value_t *v, int utc, fields_t *f)
{
    db_value_t local;
    memset(f, 0, sizeof(*f));
    local = *v;
    if (db_has_zone(v->type)) {
        local = db_zone_reading(db, v);
        f->zone = local.zone;
        f->zoned = 1;
        if (!utc) local = db_zone_local(&local);
        else f->zone = 0;
    }
    if (db_zoneless(local.type) == DB_TIME) db_encode_date(1900, 1, 1, &local.u.temporal.day);
    db_decode_date(local.u.temporal.day, &f->year, &f->month, &f->day);
    f->weekday = ((local.u.temporal.day % 7 + 7) % 7 + 1) % 7;
    if (local.type != DB_DATE) {
        f->hour = local.u.temporal.second / 3600;
        f->minute = local.u.temporal.second / 60 % 60;
        f->second = local.u.temporal.second % 60;
        f->micro = local.u.temporal.microsecond;
    }
}

static db_status_t text_out(db_stmt_t *stmt, const char *text, size_t n, db_value_t *out)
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

/* ---- CONVERT's styles ------------------------------------------------------ */

enum { ORDER_NONE, ORDER_MDY, ORDER_DMY, ORDER_YMD };

/* A style's date layout, time layout and the date order it reads: the
 * styles below 100 with two-digit years are their century styles less
 * 100. */
typedef struct style {
    int number;
    const char *date;   /* 'm' month, 'n' month's name, 'd' day, 'y' year, other characters as they are */
    const char *time;   /* 'h' 12-hour, 'H' 24-hour, 'M' minute, 'S' second, 'f' milliseconds, 'F' microseconds
                         * when not zero, 'a' AM or PM */
    const char *between;
    int order;
} style_t;

static const style_t styles[] = {
    {100, "n dd y", "hh:Ma", " ", ORDER_MDY}, {101, "mm/dd/y", NULL, NULL, ORDER_MDY},
    {102, "y.mm.dd", NULL, NULL, ORDER_YMD}, {103, "dd/mm/y", NULL, NULL, ORDER_DMY},
    {104, "dd.mm.y", NULL, NULL, ORDER_DMY}, {105, "dd-mm-y", NULL, NULL, ORDER_DMY},
    {106, "dd n y", NULL, NULL, ORDER_DMY}, {107, "n dd, y", NULL, NULL, ORDER_MDY},
    {108, NULL, "HH:MM:SS", NULL, ORDER_MDY}, {109, "n dd y", "hh:MM:SS:fa", " ", ORDER_MDY},
    {110, "mm-dd-y", NULL, NULL, ORDER_MDY}, {111, "y/mm/dd", NULL, NULL, ORDER_YMD},
    {112, "ymmdd", NULL, NULL, ORDER_YMD}, {113, "dd n y", "HH:MM:SS:f", " ", ORDER_DMY},
    {114, NULL, "HH:MM:SS:f", NULL, ORDER_MDY}, {120, "y-mm-dd", "HH:MM:SS", " ", ORDER_YMD},
    {121, "y-mm-dd", "HH:MM:SS.f", " ", ORDER_YMD}, {22, "mm/dd/y", "hh:MM:SS a", " ", ORDER_MDY},
    {23, "y-mm-dd", NULL, NULL, ORDER_YMD}, {24, NULL, "HH:MM:SS", NULL, ORDER_MDY},
    {25, "y-mm-dd", "HH:MM:SS.f", " ", ORDER_YMD}, {126, "y-mm-dd", "HH:MM:SSF", "T", ORDER_YMD},
    {127, "y-mm-dd", "HH:MM:SSF", "T", ORDER_YMD}
};

/* The style's entry and whether its years have two digits; NULL for a
 * style SQL Server does not have. */
static const style_t *style_entry(int number, int *two)
{
    size_t k;
    int century;
    *two = 0;
    century = number;
    if (number == 0) century = 100;
    else if (number == 9) century = 109;
    else if (number == 13) century = 113;
    else if (number == 14) century = 114;
    else if (number == 8) century = 108;
    else if (number == 20) century = 120;
    else if (number == 21) century = 121;
    else if (number >= 1 && number <= 12) {
        century = number + 100;
        *two = 1;
    } else if (number == 22) *two = 1;
    for (k = 0; k < sizeof(styles) / sizeof(styles[0]); k++)
        if (styles[k].number == century) return &styles[k];
    return NULL;
}

static size_t layout_text(const char *layout, const fields_t *f, int two, char *out)
{
    size_t n, k;
    long h12;
    n = 0;
    h12 = f->hour % 12 ? f->hour % 12 : 12;
    for (k = 0; layout[k]; k++) {
        char c;
        c = layout[k];
        if (c == 'n') n += (size_t)sprintf(out + n, "%s", months_short[f->month - 1]);
        else if (c == 'y') n += (size_t)sprintf(out + n, two ? "%02ld" : "%04ld", two ? f->year % 100 : f->year);
        else if (c == 'm' && layout[k + 1] == 'm') n += (size_t)sprintf(out + n, "%02ld", f->month), k++;
        else if (c == 'd' && layout[k + 1] == 'd') {
            /* Styles 100 and 109 pad the day with a space. */
            n += (size_t)sprintf(out + n, layout[0] == 'n' && layout[3] == 'd' && !strchr(layout, ',') ? "%2ld" :
                                 "%02ld", f->day);
            k++;
        } else if (c == 'h' && layout[k + 1] == 'h') n += (size_t)sprintf(out + n, "%2ld", h12), k++;
        else if (c == 'H' && layout[k + 1] == 'H') n += (size_t)sprintf(out + n, "%02ld", f->hour), k++;
        else if (c == 'M') {
            n += (size_t)sprintf(out + n, "%02ld", f->minute);
            if (layout[k + 1] == 'M') k++;
        } else if (c == 'S' && layout[k + 1] == 'S') n += (size_t)sprintf(out + n, "%02ld", f->second), k++;
        else if (c == 'f') n += (size_t)sprintf(out + n, "%03ld", f->micro / 1000);
        else if (c == 'F') {
            if (f->micro / 1000) n += (size_t)sprintf(out + n, ".%03ld", f->micro / 1000);
        } else if (c == 'a') n += (size_t)sprintf(out + n, "%s", f->hour < 12 ? "AM" : "PM");
        else out[n++] = c;
    }
    out[n] = '\0';
    return n;
}

/* A datetime's text in a style (a date's without its time, a time's
 * without its date when the style has a time); 0 for an unknown style. */
static size_t style_text(int number, int type, const fields_t *f, char *out)
{
    const style_t *s;
    int two;
    size_t n;
    s = style_entry(number, &two);
    if (!s) return 0;
    n = 0;
    if (s->date && !(type == DB_TIME && s->time)) n += layout_text(s->date, f, two, out + n);
    if (s->time && !(type == DB_DATE && s->date)) {
        if (n) n += (size_t)sprintf(out + n, "%s", s->between);
        n += layout_text(s->time, f, two, out + n);
    }
    if (number == 127 && type != DB_DATE && type != DB_TIME) out[n++] = 'Z';
    else if (number == 126 && f->zoned) {
        int z;
        z = f->zone;
        n += (size_t)sprintf(out + n, "%c%02d:%02d", z < 0 ? '-' : '+', abs(z) / 60, abs(z) % 60);
    }
    out[n] = '\0';
    return n;
}

static int month_named(const char *s, size_t n, size_t *i, long *month)
{
    size_t k, len;
    for (k = 0; k < 12; k++) {
        len = strlen(months_long[k]);
        if (*i + len <= n && !differ_ascii(s + *i, months_long[k], len)) {
            *i += len;
            *month = (long)k + 1;
            return 1;
        }
    }
    for (k = 0; k < 12; k++)
        if (*i + 3 <= n && !differ_ascii(s + *i, months_short[k], 3)) {
            *i += 3;
            *month = (long)k + 1;
            return 1;
        }
    return 0;
}

/* Text read in a style's date order (month names anywhere, two-digit
 * years in 1950 to 2049), then any time with AM or PM: the ISO text the
 * cast reads, or 0. */
static int style_read(int number, const char *s, size_t n, char *iso)
{
    const style_t *st;
    long part[3], value, month, hour, minute, second, fraction, scale;
    int parts, named, two, digits[3], k, pm, am, has_time;
    size_t i, start;
    st = style_entry(number, &two);
    if (!st) return 0;
    i = 0;
    parts = 0;
    named = 0;
    month = 0;
    hour = minute = second = fraction = 0;
    scale = 1;
    has_time = 0;
    while (i < n && isspace((unsigned char)s[i])) i++;
    /* The date: numbers and a month's name, apart by / . - , or spaces. */
    while (i < n && parts < 3) {
        if (isalpha((unsigned char)s[i])) {
            if (named || !month_named(s, n, &i, &month)) break;
            named = 1;
        } else if (isdigit((unsigned char)s[i])) {
            start = i;
            value = 0;
            while (i < n && isdigit((unsigned char)s[i]) && i - start < 8) value = value * 10 + (s[i++] - '0');
            if (i < n && s[i] == ':') {
                i = start;
                break;
            }
            if (i - start == 8 && !parts && !named) {
                /* yyyymmdd */
                part[0] = value / 10000;
                part[1] = value / 100 % 100;
                part[2] = value % 100;
                digits[0] = 4;
                digits[1] = digits[2] = 2;
                parts = 3;
                break;
            }
            if (i - start == 6 && !parts && !named && number % 100 == 12) {
                part[0] = value / 10000;
                part[1] = value / 100 % 100;
                part[2] = value % 100;
                digits[0] = digits[1] = digits[2] = 2;
                parts = 3;
                break;
            }
            digits[parts] = (int)(i - start);
            part[parts++] = value;
        } else break;
        while (i < n && (s[i] == '/' || s[i] == '.' || s[i] == '-' || s[i] == ',' || s[i] == ' ')) {
            if (parts + named >= 3 && s[i] != ' ' && s[i] != ',') break;
            i++;
        }
        if (parts + named >= 3) break;
    }
    if (parts + named == 0) {
        /* A time alone: January 1, 1900. */
        part[0] = 1900;
        part[1] = part[2] = 1;
        digits[0] = 4;
        parts = 3;
        named = 0;
        st = style_entry(120, &two);
        two = 0;
    }
    if (parts + named != 3) return 0;
    {
        long year, day;
        if (named) {
            /* The month's name: the numbers are the day and the year, the
             * four-digit one the year. */
            if (digits[0] == 4) { year = part[0]; day = part[1]; }
            else if (digits[1] == 4 || st->order != ORDER_YMD) { day = part[0]; year = part[1]; }
            else { year = part[0]; day = part[1]; }
            if (digits[0] == 4 ? 0 : digits[1] <= 2 && st->order == ORDER_YMD ? digits[0] <= 2 : digits[1] <= 2)
                year += year < 50 ? 2000 : 1900;
        } else if (st->order == ORDER_YMD || digits[0] == 4) {
            year = part[0]; month = part[1]; day = part[2];
            if (digits[0] <= 2) year += year < 50 ? 2000 : 1900;
        } else if (st->order == ORDER_DMY) {
            day = part[0]; month = part[1]; year = part[2];
            if (digits[2] <= 2) year += year < 50 ? 2000 : 1900;
        } else {
            month = part[0]; day = part[1]; year = part[2];
            if (digits[2] <= 2) year += year < 50 ? 2000 : 1900;
        }
        sprintf(iso, "%04ld-%02ld-%02ld", year, month, day);
    }
    while (i < n && (isspace((unsigned char)s[i]) || s[i] == 'T')) i++;
    pm = am = 0;
    if (i < n && isdigit((unsigned char)s[i])) {
        long *slot[3];
        slot[0] = &hour;
        slot[1] = &minute;
        slot[2] = &second;
        has_time = 1;
        for (k = 0; k < 3; k++) {
            if (i >= n || !isdigit((unsigned char)s[i])) return 0;
            for (*slot[k] = 0, start = i; i < n && isdigit((unsigned char)s[i]) && i - start < 2; i++)
                *slot[k] = *slot[k] * 10 + (s[i] - '0');
            if (i >= n || s[i] != ':' || k == 2) break;
            i++;
        }
        if (i < n && (s[i] == '.' || s[i] == ':') && i + 1 < n && isdigit((unsigned char)s[i + 1])) {
            for (i++, start = i; i < n && isdigit((unsigned char)s[i]); i++)
                if (i - start < 6) {
                    fraction = fraction * 10 + (s[i] - '0');
                    scale *= 10;
                }
        }
        while (i < n && isspace((unsigned char)s[i])) i++;
        if (i + 1 < n && (s[i] == 'A' || s[i] == 'a' || s[i] == 'P' || s[i] == 'p') &&
            (s[i + 1] == 'M' || s[i + 1] == 'm')) {
            pm = s[i] == 'P' || s[i] == 'p';
            am = !pm;
            i += 2;
        }
        if (am || pm) {
            if (hour < 1 || hour > 12) return 0;
            hour = hour % 12 + (pm ? 12 : 0);
        }
    }
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i < n && (s[i] == 'Z' || s[i] == 'z')) i++;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i < n) return 0;
    if (has_time) {
        size_t m;
        m = strlen(iso);
        m += (size_t)sprintf(iso + m, " %02ld:%02ld:%02ld", hour, minute, second);
        if (scale > 1) {
            while (scale < 1000000) {
                fraction *= 10;
                scale *= 10;
            }
            sprintf(iso + m, ".%06ld", fraction);
        }
    }
    return 1;
}

/* CAST with a style: SQL Server's CONVERT (type, value, style). */
db_status_t db_convert_styled(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out)
{
    db_instruction_t cast;
    db_value_t source;
    int style, two;
    char text[200];
    size_t n;
    style = ins->value.u.cast.style - 1;
    cast = *ins;
    cast.value.u.cast.style = 0;
    source = args[0];
    if (source.type == DB_NULL) return db_scalar(stmt, &cast, &source, out);
    if (!style_entry(style, &two)) {
        /* The other styles of numbers, money and binary strings: the cast
         * as it is. */
        if (db_is_temporal(source.type) || db_is_temporal(cast.value.type))
            return db_fail_state(stmt->db, "22007", DB_RANGE, ins->offset,
                                 "the style is not one of SQL Server's datetime styles");
        return db_scalar(stmt, &cast, &source, out);
    }
    if (db_infinite(&source)) return db_scalar(stmt, &cast, &source, out); /* 'infinity', as CAST writes it */
    if (db_is_temporal(source.type) && cast.value.type == DB_TEXT) {
        fields_t f;
        char *copy;
        fields_of(stmt->db, &source, style == 127, &f);
        n = style_text(style, db_zoneless(source.type), &f, text);
        /* The text outlives this call: the statement's. */
        copy = (char *)db_text_alloc(stmt, n + 1);
        if (!copy) return db_alloc_error(stmt->db);
        memcpy(copy, text, n + 1);
        db_value_clear(&source);
        source.type = DB_TEXT;
        source.u.basic.text.data = copy;
        source.u.basic.text.size = n;
        return db_scalar(stmt, &cast, &source, out);
    }
    if (source.type == DB_TEXT && db_is_temporal(cast.value.type)) {
        if (source.u.basic.text.size > 120 ||
            !style_read(style, source.u.basic.text.data, source.u.basic.text.size, text))
            return db_fail_state(stmt->db, "22007", DB_RANGE, ins->offset,
                                 "conversion failed when converting date and/or time from character string");
        source.u.basic.text.data = text;
        source.u.basic.text.size = strlen(text);
    }
    return db_scalar(stmt, &cast, &source, out);
}

/* ---- FORMAT: output -------------------------------------------------------- */

typedef struct put {
    char data[512];
    size_t size;
    int overflow, invalid;
} put_t;

static void put_text(put_t *o, const char *s, size_t n)
{
    if (o->size + n >= sizeof(o->data)) {
        o->overflow = 1;
        return;
    }
    memcpy(o->data + o->size, s, n);
    o->size += n;
    o->data[o->size] = '\0';
}

static void put_string(put_t *o, const char *s)
{
    put_text(o, s, strlen(s));
}

static void put_number(put_t *o, long v, int width)
{
    char piece[40];
    if (width > 30) width = 30;
    sprintf(piece, "%0*ld", width, v);
    put_string(o, piece);
}

static size_t run_of(const char *f, size_t n, size_t i)
{
    size_t k;
    for (k = i; k < n && f[k] == f[i]; k++) {}
    return k - i;
}

/* ---- FORMAT: datetimes ----------------------------------------------------- */

static void put_offset(put_t *o, int zone, int width)
{
    char text[32];
    if (width == 1) sprintf(text, "%c%d", zone < 0 ? '-' : '+', abs(zone) / 60);
    else if (width == 2) sprintf(text, "%c%02d", zone < 0 ? '-' : '+', abs(zone) / 60);
    else sprintf(text, "%c%02d:%02d", zone < 0 ? '-' : '+', abs(zone) / 60, abs(zone) % 60);
    put_string(o, text);
}

/* .NET's custom date and time format. */
static void format_custom_date(put_t *o, const char *f, size_t n, const fields_t *t)
{
    size_t i, r;
    for (i = 0; i < n && !o->overflow; i += r) {
        char c;
        c = f[i];
        r = run_of(f, n, i);
        switch (c) {
        case 'd':
            if (r == 1) put_number(o, t->day, 1);
            else if (r == 2) put_number(o, t->day, 2);
            else if (r == 3) put_string(o, days_short[t->weekday]);
            else put_string(o, days_long[t->weekday]);
            break;
        case 'f': case 'F': {
            char digits[8];
            size_t k, keep;
            if (r > 7) {
                o->invalid = 1;
                return;
            }
            sprintf(digits, "%06ld0", t->micro);
            keep = r;
            if (c == 'F') {
                while (keep && digits[keep - 1] == '0') keep--;
                if (!keep && i && f[i - 1] == '.' && o->size && o->data[o->size - 1] == '.') {
                    o->size--;
                    o->data[o->size] = '\0';
                }
            }
            for (k = 0; k < keep; k++) put_text(o, &digits[k], 1);
            break;
        }
        case 'g': put_string(o, "A.D."); break;
        case 'h': put_number(o, t->hour % 12 ? t->hour % 12 : 12, r >= 2 ? 2 : 1); break;
        case 'H': put_number(o, t->hour, r >= 2 ? 2 : 1); break;
        case 'K':
            if (t->zoned) put_offset(o, t->zone, 3);
            break;
        case 'm': put_number(o, t->minute, r >= 2 ? 2 : 1); break;
        case 'M':
            if (r == 1) put_number(o, t->month, 1);
            else if (r == 2) put_number(o, t->month, 2);
            else if (r == 3) put_string(o, months_short[t->month - 1]);
            else put_string(o, months_long[t->month - 1]);
            break;
        case 's': put_number(o, t->second, r >= 2 ? 2 : 1); break;
        case 't': put_text(o, t->hour < 12 ? "AM" : "PM", r >= 2 ? 2 : 1); break;
        case 'y':
            if (r <= 2) put_number(o, t->year % 100, (int)r);
            else put_number(o, t->year, (int)r);
            break;
        case 'z': put_offset(o, t->zone, (int)(r > 3 ? 3 : r)); break;
        case '\'': case '"': {
            size_t k;
            for (k = i + 1; k < n && f[k] != c; k++) put_text(o, &f[k], 1);
            if (k >= n) {
                o->invalid = 1;
                return;
            }
            r = k - i + 1;
            break;
        }
        case '\\':
            if (i + 1 >= n) {
                o->invalid = 1;
                return;
            }
            put_text(o, &f[i + 1], 1);
            r = 2;
            break;
        case '%':
            r = 1;
            break;
        default:
            put_text(o, &f[i], 1);
            r = 1;
            break;
        }
    }
}

/* .NET's standard date and time formats (one letter), en-US. */
static int format_standard_date(put_t *o, char c, db_t *db, const db_value_t *v)
{
    static const struct { char letter; const char *pattern; } patterns[] = {
        {'d', "M/d/yyyy"}, {'D', "dddd, MMMM d, yyyy"}, {'f', "dddd, MMMM d, yyyy h:mm tt"},
        {'F', "dddd, MMMM d, yyyy h:mm:ss tt"}, {'g', "M/d/yyyy h:mm tt"}, {'G', "M/d/yyyy h:mm:ss tt"},
        {'M', "MMMM d"}, {'m', "MMMM d"}, {'O', "yyyy'-'MM'-'dd'T'HH':'mm':'ss'.'fffffffK"},
        {'o', "yyyy'-'MM'-'dd'T'HH':'mm':'ss'.'fffffffK"}, {'R', "ddd, dd MMM yyyy HH':'mm':'ss 'GMT'"},
        {'r', "ddd, dd MMM yyyy HH':'mm':'ss 'GMT'"}, {'s', "yyyy'-'MM'-'dd'T'HH':'mm':'ss"},
        {'t', "h:mm tt"}, {'T', "h:mm:ss tt"}, {'u', "yyyy'-'MM'-'dd HH':'mm':'ss'Z'"},
        {'U', "dddd, MMMM d, yyyy h:mm:ss tt"}, {'Y', "MMMM yyyy"}, {'y', "MMMM yyyy"}
    };
    size_t k;
    fields_t t;
    for (k = 0; k < sizeof(patterns) / sizeof(patterns[0]); k++)
        if (patterns[k].letter == c) {
            if (c == 'U' && db_has_zone(v->type)) return 0;
            /* R, u and U write the instant in UTC. */
            fields_of(db, v, c == 'R' || c == 'r' || c == 'u' || c == 'U', &t);
            format_custom_date(o, patterns[k].pattern, strlen(patterns[k].pattern), &t);
            return 1;
        }
    return 0;
}

/* .NET's TimeSpan formats, for times: custom (d, h, m, s, f and F with
 * escaped or quoted literals) and the standard c, g and G. */
static void format_timespan(put_t *o, const char *f, size_t n, const fields_t *t)
{
    size_t i, r;
    char text[40];
    if (n == 1) {
        if (f[0] == 'c' || f[0] == 't' || f[0] == 'T') {
            sprintf(text, "%02ld:%02ld:%02ld", t->hour, t->minute, t->second);
            put_string(o, text);
            if (t->micro) {
                sprintf(text, ".%06ld0", t->micro);
                put_string(o, text);
            }
        } else if (f[0] == 'g') {
            sprintf(text, "%ld:%02ld:%02ld", t->hour, t->minute, t->second);
            put_string(o, text);
            if (t->micro) {
                size_t k;
                sprintf(text, ".%06ld", t->micro);
                for (k = strlen(text); text[k - 1] == '0'; k--) text[k - 1] = '\0';
                put_string(o, text);
            }
        } else if (f[0] == 'G') {
            sprintf(text, "0:%02ld:%02ld:%02ld.%06ld0", t->hour, t->minute, t->second, t->micro);
            put_string(o, text);
        } else o->invalid = 1;
        return;
    }
    for (i = 0; i < n && !o->overflow && !o->invalid; i += r) {
        char c;
        c = f[i];
        r = run_of(f, n, i);
        switch (c) {
        case 'd': if (r > 8) o->invalid = 1; else put_number(o, 0, (int)r); break;
        case 'h': if (r > 2) o->invalid = 1; else put_number(o, t->hour, (int)r); break;
        case 'm': if (r > 2) o->invalid = 1; else put_number(o, t->minute, (int)r); break;
        case 's': if (r > 2) o->invalid = 1; else put_number(o, t->second, (int)r); break;
        case 'f': case 'F': {
            char digits[8];
            size_t keep, k;
            if (r > 7) {
                o->invalid = 1;
                break;
            }
            sprintf(digits, "%06ld0", t->micro);
            keep = r;
            if (c == 'F')
                while (keep && digits[keep - 1] == '0') keep--;
            for (k = 0; k < keep; k++) put_text(o, &digits[k], 1);
            break;
        }
        case '\'': case '"': {
            size_t k;
            for (k = i + 1; k < n && f[k] != c; k++) put_text(o, &f[k], 1);
            if (k >= n) o->invalid = 1;
            r = k - i + 1;
            break;
        }
        case '\\':
            if (i + 1 >= n) o->invalid = 1;
            else put_text(o, &f[i + 1], 1);
            r = 2;
            break;
        case '%':
            r = 1;
            break;
        default:
            /* An unescaped literal is not a TimeSpan format. */
            o->invalid = 1;
            break;
        }
    }
}

/* ---- FORMAT: numbers ------------------------------------------------------- */

/* A number's decimal digits: its integer and fraction digits (no sign;
 * no leading zeros in the integer part, which is empty for zero). */
typedef struct digits {
    char integer[400], fraction[400];
    int negative;
} digits_t;

static void digits_of(const db_value_t *v, digits_t *d)
{
    char text[480], *point;
    memset(d, 0, sizeof(*d));
    if (v->type == DB_DOUBLE) {
        /* .NET Framework: 15 significant digits. */
        char mantissa[40];
        int exponent, k, len;
        char *e;
        sprintf(mantissa, "%.14e", v->u.real);
        d->negative = mantissa[0] == '-';
        e = strchr(mantissa, 'e');
        exponent = atoi(e + 1);
        *e = '\0';
        len = 0;
        for (k = d->negative; mantissa[k]; k++)
            if (isdigit((unsigned char)mantissa[k])) text[len++] = mantissa[k];
        text[len] = '\0';
        /* text holds 15 digits, the first at 10^exponent. */
        if (exponent >= 0) {
            int whole;
            whole = exponent + 1;
            for (k = 0; k < whole && k < 380; k++) d->integer[k] = k < len ? text[k] : '0';
            d->integer[k] = '\0';
            strcpy(d->fraction, whole < len ? text + whole : "");
        } else {
            int zeros;
            zeros = -exponent - 1;
            if (zeros > 380) zeros = 380;
            memset(d->fraction, '0', (size_t)zeros);
            strcpy(d->fraction + zeros, text);
        }
    } else {
        db_format_number(v, text);
        d->negative = text[0] == '-';
        point = strchr(text, '.');
        if (point) {
            *point = '\0';
            strcpy(d->fraction, point + 1);
        }
        strcpy(d->integer, text + d->negative);
    }
    while (d->integer[0] == '0') memmove(d->integer, d->integer + 1, strlen(d->integer));
}

static int digits_zero(const digits_t *d)
{
    return !d->integer[0] && strspn(d->fraction, "0") == strlen(d->fraction);
}

/* Multiplied by 10^power (power >= 0) or divided (power < 0). */
static void digits_shift(digits_t *d, int power)
{
    for (; power > 0; power--) {
        size_t n;
        n = strlen(d->integer);
        if (n >= 390) return;
        d->integer[n] = d->fraction[0] ? d->fraction[0] : '0';
        d->integer[n + 1] = '\0';
        if (d->fraction[0]) memmove(d->fraction, d->fraction + 1, strlen(d->fraction));
        while (d->integer[0] == '0') memmove(d->integer, d->integer + 1, strlen(d->integer));
    }
    for (; power < 0; power++) {
        size_t n, f;
        n = strlen(d->integer);
        f = strlen(d->fraction);
        if (f >= 390) return;
        memmove(d->fraction + 1, d->fraction, f + 1);
        d->fraction[0] = n ? d->integer[n - 1] : '0';
        if (n) d->integer[n - 1] = '\0';
    }
}

/* Rounded half away from zero to places fraction digits (exactly that
 * many digits are kept). */
static void digits_round(digits_t *d, int places)
{
    size_t f;
    int up, k;
    f = strlen(d->fraction);
    up = (size_t)places < f && d->fraction[places] >= '5';
    if ((size_t)places < f) d->fraction[places] = '\0';
    else {
        memset(d->fraction + f, '0', (size_t)places - f);
        d->fraction[places] = '\0';
    }
    if (!up) return;
    for (k = places - 1; k >= 0; k--) {
        if (d->fraction[k] == '9') d->fraction[k] = '0';
        else {
            d->fraction[k]++;
            return;
        }
    }
    for (k = (int)strlen(d->integer) - 1; k >= 0; k--) {
        if (d->integer[k] == '9') d->integer[k] = '0';
        else {
            d->integer[k]++;
            return;
        }
    }
    memmove(d->integer + 1, d->integer, strlen(d->integer) + 1);
    d->integer[0] = '1';
}

static void put_grouped(put_t *o, const char *digits)
{
    size_t n, k;
    n = strlen(digits);
    if (!n) {
        put_text(o, "0", 1);
        return;
    }
    for (k = 0; k < n; k++) {
        if (k && (n - k) % 3 == 0) put_text(o, ",", 1);
        put_text(o, &digits[k], 1);
    }
}

/* .NET's custom numeric format: sections for positive; negative; zero,
 * digit placeholders 0 and #, the point, commas to group (or, before the
 * point, to divide by 1000), % and quoted or escaped literals. */
static void format_custom_number(put_t *o, const char *f, size_t n, const db_value_t *value)
{
    const char *section[3];
    size_t length[3], i, len;
    int sections, which, k;
    int int_places, first_zero, frac_places, last_zero, group, scale, percent, point_seen, seen_digit;
    digits_t d;
    const char *s;
    digits_of(value, &d);
    sections = 0;
    section[0] = f;
    for (i = 0; i <= n && sections < 3; i++)
        if (i == n || f[i] == ';') {
            length[sections] = (size_t)(f + i - section[sections]);
            sections++;
            if (i < n && sections < 3) section[sections] = f + i + 1;
        }
    which = 0;
    if (d.negative && !digits_zero(&d) && sections >= 2 && length[1]) which = 1;
    else if (digits_zero(&d) && sections >= 3 && length[2]) which = 2;
    s = section[which];
    len = length[which];
    /* The section's placeholders. */
    int_places = frac_places = group = scale = percent = point_seen = seen_digit = 0;
    first_zero = -1;
    last_zero = -1;
    for (i = 0; i < len; i++) {
        char c;
        c = s[i];
        if (c == '\'' || c == '"') {
            for (i++; i < len && s[i] != c; i++) {}
            continue;
        }
        if (c == '\\') {
            i++;
            continue;
        }
        if (c == '.' && !point_seen) point_seen = 1;
        else if (c == '0' || c == '#') {
            if (point_seen) {
                frac_places++;
                if (c == '0') last_zero = frac_places;
            } else {
                if (c == '0' && first_zero < 0) first_zero = int_places;
                int_places++;
            }
            seen_digit = 1;
            if (scale && !point_seen) {
                /* Commas followed by digits group. */
                group = 1;
                scale = 0;
            }
        } else if (c == ',' && !point_seen && seen_digit) scale++;
        else if (c == '%') percent++;
    }
    for (k = 0; k < percent; k++) digits_shift(&d, 2);
    for (k = 0; k < scale; k++) digits_shift(&d, -3);
    digits_round(&d, frac_places);
    /* Optional fraction digits dropped. */
    {
        size_t keep;
        keep = strlen(d.fraction);
        while (keep > (size_t)(last_zero < 0 ? 0 : last_zero) && d.fraction[keep - 1] == '0') keep--;
        d.fraction[keep] = '\0';
    }
    {
        char integer[400];
        size_t have, need, at, total, written;
        int place;
        have = strlen(d.integer);
        need = first_zero < 0 ? 0 : (size_t)(int_places - first_zero);
        if (have < need) {
            memset(integer, '0', need - have);
            strcpy(integer + need - have, d.integer);
        } else strcpy(integer, d.integer);
        total = strlen(integer);
        if (which == 0 && d.negative && !(!d.integer[0] && !d.fraction[0]) &&
            !(strspn(integer, "0") == total && strspn(d.fraction, "0") == strlen(d.fraction)))
            put_text(o, "-", 1);
        place = 0;
        written = 0;
        point_seen = 0;
        for (i = 0; i < len && !o->overflow; i++) {
            char c;
            c = s[i];
            if (c == '\'' || c == '"') {
                for (i++; i < len && s[i] != c; i++) put_text(o, &s[i], 1);
                continue;
            }
            if (c == '\\') {
                if (i + 1 < len) put_text(o, &s[++i], 1);
                continue;
            }
            if (!point_seen && (c == '0' || c == '#')) {
                /* This placeholder's digits: the excess ones at the first,
                 * then one by one from the right. */
                size_t from;
                from = (size_t)(int_places - place);
                at = 0;
                if (place == 0 && total > (size_t)int_places) at = total - (size_t)int_places;
                while (written < at) {
                    put_text(o, &integer[written], 1);
                    if (group && total - written - 1 > 0 && (total - written - 1) % 3 == 0) put_text(o, ",", 1);
                    written++;
                }
                if (from <= total) {
                    put_text(o, &integer[total - from], 1);
                    written++;
                    if (group && from - 1 > 0 && (from - 1) % 3 == 0) put_text(o, ",", 1);
                }
                place++;
                continue;
            }
            if (c == ',' && !point_seen) continue;
            if (c == '.' && !point_seen) {
                point_seen = 1;
                if (d.fraction[0]) put_text(o, ".", 1);
                place = 0;
                continue;
            }
            if (point_seen && (c == '0' || c == '#')) {
                if ((size_t)place < strlen(d.fraction)) put_text(o, &d.fraction[place], 1);
                place++;
                continue;
            }
            put_text(o, &c, 1);
        }
    }
}

/* .NET's standard numeric formats (a letter and a precision), en-US. */
static int format_standard_number(put_t *o, char c, int precision, const db_value_t *value)
{
    digits_t d;
    char text[480];
    int places, integral, upper;
    integral = value->type == DB_INTEGER || value->type == DB_BIGINT;
    upper = toupper((unsigned char)c);
    digits_of(value, &d);
    switch (upper) {
    case 'C': case 'F': case 'N': case 'P': {
        int show_sign;
        places = precision >= 0 ? precision : 2;
        if (upper == 'P') digits_shift(&d, 2);
        digits_round(&d, places);
        show_sign = d.negative && !(strspn(d.integer, "0") == strlen(d.integer) &&
                                    strspn(d.fraction, "0") == strlen(d.fraction));
        if (show_sign) put_text(o, upper == 'C' ? "(" : "-", 1);
        if (upper == 'C') put_text(o, "$", 1);
        if (upper == 'F') put_string(o, d.integer[0] ? d.integer : "0");
        else put_grouped(o, d.integer);
        if (places) {
            put_text(o, ".", 1);
            put_string(o, d.fraction);
        }
        if (upper == 'P') put_string(o, " %");
        if (show_sign && upper == 'C') put_text(o, ")", 1);
        return 1;
    }
    case 'D': {
        size_t len;
        if (!integral) return -1;
        len = strlen(d.integer);
        if (d.negative && len) put_text(o, "-", 1);
        for (; (int)len < precision; len++) put_text(o, "0", 1);
        put_string(o, d.integer[0] ? d.integer : (precision > 0 ? "" : "0"));
        return 1;
    }
    case 'X': {
        unsigned long bits;
        long whole;
        if (!integral) return -1;
        whole = strtol(d.integer[0] ? d.integer : "0", NULL, 10);
        if (d.negative) whole = -whole;
        bits = value->type == DB_INTEGER ? (unsigned long)whole & 0xFFFFFFFFUL : (unsigned long)whole;
        sprintf(text, c == 'X' ? "%0*lX" : "%0*lx", precision > 0 ? (precision > 99 ? 99 : precision) : 1, bits);
        put_string(o, text);
        return 1;
    }
    case 'E': {
        /* d.ddddddE+ddd from the significant digits. */
        char all[800];
        size_t first, k;
        int exponent;
        places = precision >= 0 ? precision : 6;
        sprintf(all, "%s%s", d.integer, d.fraction);
        first = strspn(all, "0");
        if (!all[first]) {
            exponent = 0;
            memset(&d, 0, sizeof(d));
        } else {
            exponent = (int)strlen(d.integer) - (int)first - 1;
            memset(d.integer, 0, sizeof(d.integer));
            d.integer[0] = all[first];
            strcpy(d.fraction, all + first + 1);
            digits_round(&d, places);
            if (strlen(d.integer) > 1) {
                /* 9.99 rounded up to 10.0 */
                exponent++;
                d.integer[1] = '\0';
                d.fraction[places] = '\0';
                for (k = 0; k < (size_t)places; k++) d.fraction[k] = '0';
            }
        }
        {
            digits_t sign;
            digits_of(value, &sign);
            if (sign.negative) put_text(o, "-", 1);
        }
        if (!d.integer[0]) d.integer[0] = '0';
        put_string(o, d.integer);
        if (places) {
            put_text(o, ".", 1);
            if (!d.fraction[0]) memset(d.fraction, '0', (size_t)places), d.fraction[places] = '\0';
            put_string(o, d.fraction);
        }
        sprintf(text, "%c%c%03d", c == 'E' ? 'E' : 'e', exponent < 0 ? '-' : '+', exponent < 0 ? -exponent : exponent);
        put_string(o, text);
        return 1;
    }
    case 'G': case 'R': {
        if (value->type == DB_DOUBLE) {
            sprintf(text, "%.*G", upper == 'R' ? 15 : precision > 0 ? (precision > 99 ? 99 : precision) : 15,
                    value->u.real);
            if (upper == 'R' && strtod(text, NULL) != value->u.real) sprintf(text, "%.17G", value->u.real);
        } else if (precision > 0 && precision < 400) {
            /* Significant digits of an integer or decimal. */
            sprintf(text, "%.*G", precision, db_to_double(value));
        } else db_format_number(value, text);
        {
            /* .NET writes E+XX, not C's E+0XX with leading zeros beyond
             * two digits. */
            char *e;
            e = strchr(text, 'E');
            if (e && (e[1] == '+' || e[1] == '-') && e[2] == '0' && isdigit((unsigned char)e[3]))
                memmove(e + 2, e + 3, strlen(e + 3) + 1);
        }
        put_string(o, text);
        return 1;
    }
    default:
        return 0;
    }
}

/* FORMAT (value, format[, culture]): SQL Server's, for datetimes and
 * numbers (format (text, ...) is PostgreSQL's). */
db_status_t db_format_net(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    put_t o;
    const char *f;
    size_t n;
    memset(&o, 0, sizeof(o));
    db_value_clear(out);
    /* An infinite date has no fields to write, as TO_CHAR's has not. */
    if (args[0].type == DB_NULL || args[1].type != DB_TEXT || db_infinite(&args[0])) return DB_OK;
    if (ins->index > 2 && args[2].type != DB_NULL) {
        /* en-US, or the invariant culture: others are not kept here. */
        const db_text_t *culture;
        culture = &args[2].u.basic.text;
        if (args[2].type != DB_TEXT ||
            !(culture->size == 0 || (culture->size == 5 && !differ_ascii(culture->data, "en-US", 5)) ||
              (culture->size == 2 && !differ_ascii(culture->data, "en", 2))))
            return db_fail_state(stmt->db, "0A000", DB_UNSUPPORTED, ins->offset,
                                 "FORMAT formats in the en-US and invariant cultures only");
    }
    f = args[1].u.basic.text.data;
    n = args[1].u.basic.text.size;
    if (!n) return DB_OK;
    if (db_zoneless(args[0].type) == DB_TIME && args[0].type == DB_TIME) {
        fields_t t;
        fields_of(stmt->db, &args[0], 0, &t);
        format_timespan(&o, f, n, &t);
    } else if (db_is_temporal(args[0].type)) {
        fields_t t;
        if (n == 1) {
            if (!format_standard_date(&o, f[0], stmt->db, &args[0])) return DB_OK;
        } else {
            fields_of(stmt->db, &args[0], 0, &t);
            format_custom_date(&o, f, n, &t);
        }
    } else if (db_is_numeric(args[0].type)) {
        int handled;
        handled = 0;
        if (n <= 3 && isalpha((unsigned char)f[0])) {
            int precision;
            precision = -1;
            if (n > 1) {
                if (!isdigit((unsigned char)f[1]) || (n == 3 && !isdigit((unsigned char)f[2]))) goto custom;
                precision = atoi(f + 1);
            }
            handled = format_standard_number(&o, f[0], precision, &args[0]);
            if (handled < 0) return DB_OK;
            if (!handled) {
                if (n == 1 || isdigit((unsigned char)f[1])) return DB_OK;   /* An unknown standard format. */
            }
        }
    custom:
        if (!handled) format_custom_number(&o, f, n, &args[0]);
    } else return DB_OK;
    if (o.invalid) return DB_OK;    /* .NET's FormatException: NULL, as SQL Server gives. */
    if (o.overflow) return db_fail(stmt->db, DB_LIMIT, ins->offset, "FORMAT's result is too long");
    return text_out(stmt, o.data, o.size, out);
}
