/* Other engines' date functions: MySQL's WEEK and YEARWEEK (its eight
 * week modes, as sql_time.cc's calc_week counts them), Oracle's TRUNC
 * of a datetime by a format model, and SQL Server's DATEPART and DATENAME
 * (DATEFIRST 7, us_english). */
#include "internal.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* ---- MySQL ----------------------------------------------------------------- */

#define WEEK_MONDAY_FIRST 1
#define WEEK_YEAR 2
#define WEEK_FIRST_WEEKDAY 4

/* MySQL's calc_daynr: days since year 0, by its formula. */
static long calc_daynr(long year, long month, long day)
{
    long delsum, temp, y;
    y = year;
    if (y == 0 && month == 0) return 0;
    delsum = 365 * y + 31 * (month - 1) + day;
    if (month <= 2) y--;
    else delsum -= (month * 4 + 23) / 10;
    temp = ((y / 100 + 1) * 3) / 4;
    return delsum + y / 4 - temp;
}

static long calc_days_in_year(long year)
{
    return ((year & 3) == 0 && (year % 100 || (year % 400 == 0 && year))) ? 366 : 365;
}

/* 0 for Monday (or Sunday when Sunday starts the week) to 6. */
static long calc_weekday(long daynr, int sunday_first)
{
    return (daynr + 5L + (sunday_first ? 1L : 0L)) % 7;
}

static long calc_week(long y, long m, long d, int behaviour, long *year)
{
    long days, daynr, first_daynr, weekday;
    int monday_first, week_year, first_weekday;
    daynr = calc_daynr(y, m, d);
    first_daynr = calc_daynr(y, 1, 1);
    monday_first = (behaviour & WEEK_MONDAY_FIRST) != 0;
    week_year = (behaviour & WEEK_YEAR) != 0;
    first_weekday = (behaviour & WEEK_FIRST_WEEKDAY) != 0;
    weekday = calc_weekday(first_daynr, !monday_first);
    *year = y;
    if (m == 1 && d <= 7 - weekday) {
        if (!week_year && ((first_weekday && weekday != 0) || (!first_weekday && weekday >= 4))) return 0;
        week_year = 1;
        (*year)--;
        first_daynr -= (days = calc_days_in_year(*year));
        weekday = (weekday + 53 * 7 - days) % 7;
    }
    if ((first_weekday && weekday != 0) || (!first_weekday && weekday >= 4))
        days = daynr - (first_daynr + (7 - weekday));
    else days = daynr - (first_daynr - weekday);
    if (week_year && days >= 52 * 7) {
        weekday = (weekday + calc_days_in_year(*year)) % 7;
        if ((!first_weekday && weekday < 4) || (first_weekday && weekday == 0)) {
            (*year)++;
            return 1;
        }
    }
    return days / 7 + 1;
}

/* MySQL's week_mode: the mode's bits, a Sunday-first mode's first-weekday
 * rule flipped. */
static int week_mode(long mode)
{
    int format;
    format = (int)(mode & 7);
    if (!(format & WEEK_MONDAY_FIRST)) format ^= WEEK_FIRST_WEEKDAY;
    return format;
}

static db_status_t mysql_week(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    long y, m, d, year, week, mode;
    db_value_t local;
    local = args[0];
    if (db_has_zone(local.type)) {
        local = db_zone_reading(db, &local);
        local = db_zone_local(&local);
    }
    db_decode_date(local.u.temporal.day, &y, &m, &d);
    mode = ins->index > 1 ? args[1].u.basic.integer : 0;
    db_value_clear(out);
    out->type = DB_INTEGER;
    if (ins->op == OP_MYSQL_YEARWEEK) {
        week = calc_week(y, m, d, week_mode(mode) | WEEK_YEAR, &year);
        out->u.basic.integer = year * 100 + week;
    } else out->u.basic.integer = calc_week(y, m, d, week_mode(mode), &year);
    return DB_OK;
}

/* ---- Oracle ---------------------------------------------------------------- */

/* 0 for Monday to 6. */
static long weekday_of(long day)
{
    return day % 7;
}

/* The Monday that starts the ISO year of the day. */
static long iso_year_start(long day)
{
    long y, m, d, start, thursday;
    thursday = day + 3 - weekday_of(day);
    db_decode_date(thursday, &y, &m, &d);
    db_encode_date(y, 1, 4, &start);
    return start - weekday_of(start);
}

/* TRUNC (datetime[, format]): the start of the format's unit (DD by
 * default), in a value WITH TIME ZONE's local time; NULL from an unknown
 * format would be an error there: 22007 here too. */
static db_status_t oracle_trunc(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    char model[16];
    db_value_t local;
    db_temporal_t t;
    long y, m, d, start;
    size_t i, n;
    local = args[0];
    if (db_has_zone(local.type)) {
        local = db_zone_reading(db, &local);
        local = db_zone_local(&local);
    }
    t = local.u.temporal;
    n = ins->index > 1 ? args[1].u.basic.text.size : 2;
    if (n >= sizeof(model)) goto bad;
    for (i = 0; i < n; i++)
        model[i] = (char)toupper((unsigned char)(ins->index > 1 ? args[1].u.basic.text.data[i] : 'D'));
    model[n] = '\0';
    db_decode_date(t.day, &y, &m, &d);
    if (!strcmp(model, "CC") || !strcmp(model, "SCC")) {
        long first;
        first = y > 0 ? (y - 1) / 100 * 100 + 1 : 1;
        if (!db_encode_date(first, 1, 1, &t.day)) goto bad;
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "SYYYY") || !strcmp(model, "YYYY") || !strcmp(model, "YEAR") ||
               !strcmp(model, "SYEAR") || !strcmp(model, "YYY") || !strcmp(model, "YY") || !strcmp(model, "Y")) {
        db_encode_date(y, 1, 1, &t.day);
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "IYYY") || !strcmp(model, "IYY") || !strcmp(model, "IY") || !strcmp(model, "I")) {
        t.day = iso_year_start(t.day);
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "Q")) {
        db_encode_date(y, (m - 1) / 3 * 3 + 1, 1, &t.day);
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "MONTH") || !strcmp(model, "MON") || !strcmp(model, "MM") || !strcmp(model, "RM")) {
        db_encode_date(y, m, 1, &t.day);
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "WW")) {
        /* The weekday January 1 has. */
        db_encode_date(y, 1, 1, &start);
        t.day -= (t.day - start) % 7;
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "IW")) {
        t.day -= weekday_of(t.day);
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "W")) {
        /* The weekday the month's first day has. */
        db_encode_date(y, m, 1, &start);
        t.day -= (t.day - start) % 7;
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "DDD") || !strcmp(model, "DD") || !strcmp(model, "J")) {
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "DAY") || !strcmp(model, "DY") || !strcmp(model, "D")) {
        /* The week's first day, Sunday (an American territory's). */
        t.day -= (weekday_of(t.day) + 1) % 7;
        t.second = t.microsecond = 0;
    } else if (!strcmp(model, "HH") || !strcmp(model, "HH12") || !strcmp(model, "HH24")) {
        t.second -= t.second % 3600;
        t.microsecond = 0;
    } else if (!strcmp(model, "MI")) {
        t.second -= t.second % 60;
        t.microsecond = 0;
    } else goto bad;
    if (t.day < 0) goto bad;
    db_value_clear(out);
    out->type = local.type;
    out->u.temporal = t;
    if (local.type == DB_DATE) out->u.temporal.second = out->u.temporal.microsecond = 0;
    if (db_has_zone(args[0].type)) {
        int zone;
        zone = db->settings[DB_SETTING_TIMESTAMPTZ_MODEL] ? db_session_minutes_for(db, out) : local.zone;
        return db_zone_from_local(db, out, zone, ins->offset, out);
    }
    return DB_OK;
bad:
    return db_fail_state(db, "22007", DB_RANGE, ins->offset, "invalid format model for TRUNC of a datetime");
}

/* ---- SQL Server ------------------------------------------------------------ */

static const char *const month_names[] = {"January", "February", "March", "April", "May", "June", "July",
                                          "August", "September", "October", "November", "December"};
static const char *const day_names[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
                                        "Saturday"};

/* DATEPART's number of part, from the local datetime (the value's own
 * zone for tzoffset). */
static long datepart_of(int part, const db_value_t *v, int zone)
{
    long y, m, d, jan1;
    const db_temporal_t *t;
    t = &v->u.temporal;
    db_decode_date(t->day, &y, &m, &d);
    switch (part) {
    case DB_DATEPART_YEAR: return y;
    case DB_DATEPART_QUARTER: return (m - 1) / 3 + 1;
    case DB_DATEPART_MONTH: return m;
    case DB_DATEPART_DAYOFYEAR:
        db_encode_date(y, 1, 1, &jan1);
        return t->day - jan1 + 1;
    case DB_DATEPART_DAY: return d;
    case DB_DATEPART_WEEK:
        /* Weeks from Sunday: January 1's is week 1. */
        db_encode_date(y, 1, 1, &jan1);
        return (t->day - jan1 + (weekday_of(jan1) + 1) % 7) / 7 + 1;
    case DB_DATEPART_WEEKDAY: return (weekday_of(t->day) + 1) % 7 + 1;
    case DB_DATEPART_HOUR: return t->second / 3600;
    case DB_DATEPART_MINUTE: return t->second / 60 % 60;
    case DB_DATEPART_SECOND: return t->second % 60;
    case DB_DATEPART_MILLISECOND: return t->microsecond / 1000;
    case DB_DATEPART_MICROSECOND: return t->microsecond;
    case DB_DATEPART_NANOSECOND: return t->microsecond * 1000;
    case DB_DATEPART_TZOFFSET: return zone;
    default: return (t->day - iso_year_start(t->day)) / 7 + 1;   /* The ISO week. */
    }
}

static db_status_t sqlserver_datepart(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                                      db_value_t *out)
{
    db_t *db;
    db_value_t local;
    int part, zone;
    long value;
    char text[32];
    char *copy;
    const char *name;
    db = stmt->db;
    part = (int)ins->value.u.basic.integer;
    local = args[0];
    zone = 0;
    if (db_has_zone(local.type)) {
        local = db_zone_reading(db, &local);
        zone = local.zone;
        local = db_zone_local(&local);
    }
    if (local.type == DB_DATE) local.u.temporal.second = local.u.temporal.microsecond = 0;
    if (db_zoneless(local.type) == DB_TIME) {
        /* A time's date parts are 1900-01-01's. */
        if (part <= DB_DATEPART_WEEKDAY || part == DB_DATEPART_ISO_WEEK)
            db_encode_date(1900, 1, 1, &local.u.temporal.day);
    }
    value = datepart_of(part, &local, zone);
    db_value_clear(out);
    if (ins->op == OP_DATEPART) {
        out->type = DB_INTEGER;
        out->u.basic.integer = value;
        return DB_OK;
    }
    name = NULL;
    if (part == DB_DATEPART_MONTH) name = month_names[value - 1];
    else if (part == DB_DATEPART_WEEKDAY) name = day_names[value - 1];
    else if (part == DB_DATEPART_TZOFFSET) {
        sprintf(text, "%c%02ld:%02ld", value < 0 ? '-' : '+', (value < 0 ? -value : value) / 60,
                (value < 0 ? -value : value) % 60);
        name = text;
    } else {
        sprintf(text, "%ld", value);
        name = text;
    }
    copy = (char *)db_text_alloc(stmt, strlen(name) + 1);
    if (!copy) return db_alloc_error(db);
    strcpy(copy, name);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = strlen(copy);
    return DB_OK;
}

db_status_t db_dialect_date_function(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                                     db_value_t *out)
{
    if (db_infinite(&args[0])) {
        /* An infinite date: truncated, itself; its parts, none. */
        if (ins->op == OP_ORACLE_TRUNC) *out = args[0];
        else db_value_clear(out);
        return DB_OK;
    }
    if (ins->op == OP_MYSQL_WEEK || ins->op == OP_MYSQL_YEARWEEK) return mysql_week(stmt->db, ins, args, out);
    if (ins->op == OP_ORACLE_TRUNC) return oracle_trunc(stmt->db, ins, args, out);
    return sqlserver_datepart(stmt, ins, args, out);
}
