#define _POSIX_C_SOURCE 200809L
#include "internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>

/* Day zero is Monday 0001-01-01. All components fit a 32-bit long. */
static long year_start(long year)
{
    long y;
    y = year - 1;
    return y * 365 + y / 4 - y / 100 + y / 400;
}

static int month_days(long year, int month)
{
    static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    return days[month-1] + (month == 2 && year % 4 == 0 &&
                             (year % 100 != 0 || year % 400 == 0));
}

static int encode_date(long y, long m, long d, long *ordinal)
{
    int i;
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1 || d > month_days(y,(int)m))
        return 0;
    *ordinal = year_start(y) + d - 1;
    for (i = 1; i < m; i++) *ordinal += month_days(y,i);
    return 1;
}

static void decode_date(long ordinal, long *year, long *month, long *day)
{
    long lo, hi, mid, m;
    int length;
    lo = 1;
    hi = 10000;
    while (lo + 1 < hi) {
        mid = (lo + hi) / 2;
        if (year_start(mid) <= ordinal) lo = mid;
        else hi = mid;
    }
    *year = lo;
    ordinal -= year_start(lo);
    for (m = 1; m < 12; m++) {
        length = month_days(lo,(int)m);
        if (ordinal < length) break;
        ordinal -= length;
    }
    *month = m;
    *day = ordinal + 1;
}

int db_encode_date(long y, long m, long d, long *ordinal)
{
    return encode_date(y, m, d, ordinal);
}

void db_decode_date(long ordinal, long *year, long *month, long *day)
{
    decode_date(ordinal, year, month, day);
}

static int encode_time(long h, long m, long s, long us, db_temporal_t *v)
{
    if (h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 59 ||
        us < 0 || us > 999999) return 0;
    v->second = h*3600 + m*60 + s;
    v->microsecond = us;
    return 1;
}

/* Add whole months, keeping the day within the new month. */
int db_add_months(long day, double months, long *out)
{
    long y, m, d, last, total;
    decode_date(day, &y, &m, &d);
    if (months <= -120000.0 || months >= 120000.0) return 0;
    total = (y - 1) * 12 + m - 1 + (long)months;
    if (total < 0 || total >= 9999L * 12) return 0;
    y = total / 12 + 1;
    m = total % 12 + 1;
    last = month_days(y, (int)m);
    return encode_date(y, m, d < last ? d : last, out);
}

int (db_is_temporal)(int type)
{
    return type == DB_DATE || type == DB_TIME || type == DB_TIMESTAMP || type == DB_TIME_TZ ||
           type == DB_TIMESTAMP_TZ;
}

db_value_t db_temporal_part(db_type_t type, db_temporal_t value)
{
    db_value_t result;
    db_value_clear(&result);
    result.type = type;
    if (db_zoneless(type) == DB_TIME) value.day = 0;
    if (type == DB_DATE) value.second = value.microsecond = 0;
    result.u.temporal = value;
    return result;
}

static long digits(const char *p, size_t count);

/* Move a datetime by whole minutes. A time of day wraps; a timestamp
 * changes day and must stay within years 0001 to 9999. */
static int shift_minutes(db_temporal_t *t, int time_only, long minutes)
{
    long seconds, days;
    seconds = t->second + minutes * 60L;
    days = seconds >= 0 ? seconds / 86400L : -((86399L - seconds) / 86400L);
    t->second = seconds - days * 86400L;
    if (time_only) { t->day = 0; return 1; }
    t->day += days;
    return t->day >= 0 && t->day <= DB_LAST_DAY;
}

/* A value WITH TIME ZONE as the local datetime of its own zone (an
 * infinite one as it is). */
db_value_t db_zone_local(const db_value_t *v)
{
    db_value_t local;
    local = *v;
    local.type = db_zoneless(v->type);
    local.zone = 0;
    if (!db_infinite(v)) shift_minutes(&local.u.temporal, local.type == DB_TIME, v->zone);
    return local;
}

/* ---- named zones' displacements (zones.c), in minutes ----------------- */

#define EPOCH_DAY 719162L          /* 1970-01-01 */

static double utc_seconds_of(const db_temporal_t *t)
{
    return ((double)t->day - (double)EPOCH_DAY) * 86400.0 + (double)t->second;
}

/* A zone's seconds as the minutes a value keeps, within -14:00 to +14:00
 * (a few places' local mean times of the 19th century passed them). */
static int zone_minutes(long seconds)
{
    long m;
    m = seconds / 60;
    if (m > DB_ZONE_LIMIT) m = DB_ZONE_LIMIT;
    if (m < -DB_ZONE_LIMIT) m = -DB_ZONE_LIMIT;
    return (int)m;
}

/* A time of day without a date is placed on today's (PostgreSQL's way). */
static long today(db_t *db)
{
    db_temporal_t now;
    if (db_read_clock(db, &now) != DB_OK) {
        db_clear_error(db);
        return EPOCH_DAY;
    }
    return now.day;
}

/* Zone z's displacement at the instant of v, a value WITH TIME ZONE (its
 * fields are UTC). */
int db_zone_minutes_at(db_t *db, const db_zone_t *z, const db_value_t *v)
{
    db_temporal_t t;
    t = v->u.temporal;
    if (v->type == DB_TIME_TZ || v->type == DB_TIME) t.day = today(db);
    return zone_minutes(db_zone_utc_offset(z, utc_seconds_of(&t)));
}

/* Zone z's displacement for a local datetime (TIMESTAMP, DATE or TIME). */
int db_zone_minutes_for(db_t *db, const db_zone_t *z, const db_value_t *local)
{
    db_temporal_t t;
    t = local->u.temporal;
    if (local->type == DB_TIME) t.day = today(db);
    if (local->type == DB_DATE) t.second = 0;
    return zone_minutes(db_zone_local_offset(z, utc_seconds_of(&t)));
}

/* The session's zone: a displacement, or a named zone's at an instant or
 * for a local datetime. */
int db_session_minutes_at(db_t *db, const db_value_t *v)
{
    return db->session_named ? db_zone_minutes_at(db, db->session_named, v) : db->session_zone;
}

int db_session_minutes_for(db_t *db, const db_value_t *local)
{
    return db->session_named ? db_zone_minutes_for(db, db->session_named, local) : db->session_zone;
}

/* The statement's clock (UTC) as a value of type: WITH TIME ZONE, the
 * instant in the session's zone; otherwise the session's local time. */
db_value_t db_clock_value(db_t *db, db_type_t type, db_temporal_t utc)
{
    db_value_t v;
    int zone;
    zone = db->session_zone;
    if (db->session_named) {
        db_value_t at;
        memset(&at, 0, sizeof(at));
        at.type = DB_TIMESTAMP_TZ;
        at.u.temporal = utc;
        zone = db_zone_minutes_at(db, db->session_named, &at);
    }
    if (db_has_zone(type)) {
        v = db_temporal_part(type, utc);
        v.zone = (short)zone;
        return v;
    }
    if (zone) shift_minutes(&utc, 0, zone);
    return db_temporal_part(type, utc);
}

/* A local datetime (TIME, TIMESTAMP or DATE) read in a zone of `zone`
 * minutes: the value WITH TIME ZONE at that instant. */
db_status_t db_zone_from_local(db_t *db, const db_value_t *local, int zone, size_t offset, db_value_t *out)
{
    db_value_t v;
    v = *local;
    if (v.type == DB_DATE) v.u.temporal.second = v.u.temporal.microsecond = 0;
    if (db_infinite(&v)) {
        /* Infinity is so in every zone. */
        v.type = DB_TIMESTAMP_TZ;
        v.zone = 0;
        *out = v;
        return DB_OK;
    }
    v.type = v.type == DB_TIME ? DB_TIME_TZ : DB_TIMESTAMP_TZ;
    v.zone = (short)zone;
    if (!shift_minutes(&v.u.temporal, v.type == DB_TIME_TZ, -(long)zone))
        return db_fail(db, DB_RANGE, offset, "datetime arithmetic exceeds years 0001 through 9999");
    *out = v;
    return DB_OK;
}

/* v widened to type, as db_widen, and a DATE, TIMESTAMP or TIME to the
 * type WITH TIME ZONE read in the session's zone. */
db_status_t db_widen_zoned(db_t *db, db_value_t *v, int type, size_t offset)
{
    if (db_has_zone(type) && db_zone_mixed(v->type, type))
        return db_zone_from_local(db, v, db_session_minutes_for(db, v), offset, v);
    db_widen(v, type);
    return DB_OK;
}

/* A TIMESTAMP WITH TIME ZONE as timestamptz_model reads it: standard, as
 * it is; postgresql, the same instant in the session's zone (a value the
 * session's zone cannot show, past year 9999, stays as it is). */
db_value_t db_zone_reading(db_t *db, const db_value_t *v)
{
    db_value_t shown, local;
    if (v->type != DB_TIMESTAMP_TZ || !db->settings[DB_SETTING_TIMESTAMPTZ_MODEL]) return *v;
    shown = *v;
    shown.zone = (short)db_session_minutes_at(db, v);
    local = db_zone_local(&shown);
    return local.u.temporal.day < 0 || local.u.temporal.day > DB_LAST_DAY ? *v : shown;
}

/* A datetime's text as timestamptz_model reads it: standard, its own;
 * postgresql, a TIMESTAMP WITH TIME ZONE in the session's zone, and a
 * whole-hour displacement as PostgreSQL writes it, +HH. */
size_t db_format_reading(db_t *db, const db_value_t *v, char *out)
{
    db_value_t shown;
    size_t n;
    shown = db_zone_reading(db, v);
    n = db_format_temporal(&shown, out);
    if (db->settings[DB_SETTING_TIMESTAMPTZ_MODEL] && db_has_zone(v->type) && n >= 6 && out[n - 3] == ':' &&
        out[n - 2] == '0' && out[n - 1] == '0') {
        n -= 3;
        out[n] = '\0';
    }
    return n;
}

/* A datetime as the kind of type, with or without a time zone, through
 * the session's zone (as a cast goes); any other value as it is. */
db_status_t db_zone_as(db_t *db, const db_value_t *v, int type, size_t offset, db_value_t *out)
{
    db_status_t status;
    if (!db_zone_mixed(v->type, type)) {
        *out = *v;
        return DB_OK;
    }
    if (!db_has_zone(v->type)) return db_zone_from_local(db, v, db_session_minutes_for(db, v), offset, out);
    status = db_zone_shift(db, v, db_session_minutes_at(db, v), offset, out);
    if (status == DB_OK) *out = db_zone_local(out);
    return status;
}

/* The same instant shown in another zone. */
db_status_t db_zone_shift(db_t *db, const db_value_t *v, int zone, size_t offset, db_value_t *out)
{
    db_value_t local;
    if (zone < -DB_ZONE_LIMIT || zone > DB_ZONE_LIMIT)
        return db_fail(db, DB_RANGE, offset, "time zone displacement must be between -14:00 and +14:00");
    *out = *v;
    if (db_infinite(v)) return DB_OK;
    out->zone = (short)zone;
    local = db_zone_local(out);
    /* A timestamp shown in another zone must still be a valid local datetime. */
    if (v->type == DB_TIMESTAMP_TZ && (local.u.temporal.day < 0 || local.u.temporal.day > DB_LAST_DAY))
        return db_fail(db, DB_RANGE, offset, "datetime arithmetic exceeds years 0001 through 9999");
    return DB_OK;
}

/* A displacement written +HH:MM, -HH:MM, +HH, +HHMM, or Z for UTC. */
static int parse_zone(const char *str, size_t size, int *zone)
{
    long hours, minutes;
    int sign;
    if (size == 1 && (str[0] == 'Z' || str[0] == 'z')) { *zone = 0; return 1; }
    if (size < 3 || (str[0] != '+' && str[0] != '-')) return 0;
    sign = str[0] == '-' ? -1 : 1;
    hours = digits(str + 1, 2);
    if (size == 3) minutes = 0;
    else if (size == 6 && str[3] == ':') minutes = digits(str + 4, 2);
    else if (size == 5) minutes = digits(str + 3, 2);
    else return 0;
    if (hours < 0 || minutes < 0 || minutes > 59 || hours * 60 + minutes > DB_ZONE_LIMIT) return 0;
    *zone = (int)(sign * (hours * 60 + minutes));
    return 1;
}

/* Where a datetime's displacement starts, if it has one: after the time,
 * a sign, or Z, perhaps after a space. size when there is none. */
static size_t zone_start(const char *str, size_t size, int dated)
{
    size_t i, first;
    first = dated ? 10 : 0;
    if (size && (str[size - 1] == 'Z' || str[size - 1] == 'z')) return size - 1;
    for (i = size; i > first; i--)
        if (str[i - 1] == '+' || str[i - 1] == '-') return i - 1;
    return size;
}

/* A time zone named by text: +HH:MM and its kin, Z, UTC or GMT. */
int db_zone_text(const char *text, size_t size, int *zone)
{
    if (size == 3 && (!memcmp(text, "UTC", 3) || !memcmp(text, "utc", 3) || !memcmp(text, "GMT", 3))) {
        *zone = 0;
        return 1;
    }
    return parse_zone(text, size, zone);
}

static int same_word(const char *text, size_t size, const char *word)
{
    size_t i;
    if (strlen(word) != size) return 0;
    for (i = 0; i < size; i++) {
        char c;
        c = text[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c != word[i]) return 0;
    }
    return 1;
}

/* A zone's text read as PostgreSQL reads AT TIME ZONE's: UTC, GMT or Z
 * (in any case), a zone's name, or a POSIX TZ string, whose hours are
 * west of Greenwich and whose abbreviation may be empty: '+03' is three
 * hours behind UTC, '-05:30' five and a half ahead. 1 when it is one: a
 * displacement (*named NULL) or a named zone. */
int db_pg_zone(db_t *db, const char *text, size_t size, int *minutes, const db_zone_t **named)
{
    int zone;
    *named = NULL;
    *minutes = 0;
    if (same_word(text, size, "UTC") || same_word(text, size, "GMT") || same_word(text, size, "Z")) return 1;
    if (db_abbreviation_minutes(text, size, minutes)) return 1;
    if ((size == 3 || (size == 6 && text[3] == ':')) && parse_zone(text, size, &zone)) {
        *minutes = -zone;
        return 1;
    }
    *named = db_zone_find_lenient(db, text, size);
    return *named != NULL;
}

/* A zone's name (a literal's, make_timestamptz's): under at_time_zone =
 * postgresql an abbreviation first (CET is +01:00 all year), then a
 * zone's or POSIX TZ string's; else those, then an abbreviation. 1 when
 * it is one: a displacement (*named NULL) or a named zone. */
int db_zone_name_text(db_t *db, const char *text, size_t size, int *minutes, const db_zone_t **named)
{
    *named = NULL;
    if (db->settings[DB_SETTING_AT_TIME_ZONE] && db_abbreviation_minutes(text, size, minutes)) return 1;
    if ((*named = db_zone_find(db, text, size)) != NULL) return 1;
    return db_abbreviation_minutes(text, size, minutes);
}

/* SET TIME ZONE's text as PostgreSQL reads a plain number: hours east of
 * Greenwich ('+3', '-7', '5.5'). 1 for one within -14:00 to +14:00 (its
 * minutes set), -1 for one past them, 0 for text that is no number. */
int db_pg_zone_hours(const char *text, size_t size, int *minutes)
{
    char buffer[64], *end;
    size_t i;
    int digits;
    double hours;
    i = 0;
    if (size >= sizeof(buffer) || !size) return 0;
    if (text[i] == '+' || text[i] == '-') i++;
    for (digits = 0; i < size && text[i] >= '0' && text[i] <= '9'; i++) digits++;
    if (i < size && text[i] == '.')
        for (i++; i < size && text[i] >= '0' && text[i] <= '9'; i++) digits++;
    if (!digits) return 0;
    if (i < size && (text[i] == 'e' || text[i] == 'E')) {
        size_t at;
        at = ++i;
        if (i < size && (text[i] == '+' || text[i] == '-')) i++;
        for (; i < size && text[i] >= '0' && text[i] <= '9'; i++) {}
        if (i == at || !(text[i - 1] >= '0' && text[i - 1] <= '9')) return 0;
    }
    if (i != size) return 0;
    memcpy(buffer, text, size);
    buffer[size] = '\0';
    hours = strtod(buffer, &end);
    if (!(hours >= -14.0 && hours <= 14.0)) return -1;
    *minutes = (int)((long)(hours * 3600.0) / 60);
    return 1;
}

/* TO_CHAR's TZ of v, WITH TIME ZONE: the session zone's abbreviation at
 * v's instant when that zone shows v's displacement then; otherwise the
 * displacement, as PostgreSQL names a fixed zone ("+03", "-05:30"). */
static const char *abbreviation_at(db_t *db, double utc, int zone, char *buffer)
{
    int minutes;
    if (db->session_named) {
        if (zone_minutes(db_zone_utc_offset(db->session_named, utc)) == zone)
            return db_zone_abbreviation(db->session_named, utc);
    } else if (!db->session_zone && !zone) return "UTC";
    minutes = zone < 0 ? -zone : zone;
    sprintf(buffer, "%c%02d", zone < 0 ? '-' : '+', minutes / 60);
    if (minutes % 60) sprintf(buffer + 3, ":%02d", minutes % 60);
    return buffer;
}

const char *db_zone_abbreviation_of(db_t *db, const db_value_t *v, char *buffer)
{
    db_temporal_t t;
    t = v->u.temporal;
    if (v->type == DB_TIME_TZ) t.day = today(db);
    return abbreviation_at(db, utc_seconds_of(&t), v->zone, buffer);
}

/* The same for a local datetime read with a displacement of zone. */
const char *db_zone_abbreviation_local(db_t *db, const db_value_t *local, int zone, char *buffer)
{
    db_temporal_t t;
    t = local->u.temporal;
    if (local->type == DB_TIME) t.day = today(db);
    return abbreviation_at(db, utc_seconds_of(&t) - 60.0 * zone, zone, buffer);
}

/* Where a zone's name follows the time ('... 12:00 Europe/Rome', 'UTC'):
 * a word after the last space that begins with a letter; size if none. */
static size_t zone_name_start(const char *str, size_t size, int dated)
{
    size_t i, first;
    first = dated ? 10 : 1;
    for (i = size; i > first; i--)
        if (str[i - 1] == ' ') {
            char c;
            c = str[i];
            return i < size && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) ? i : size;
        }
    return size;
}

/* Whether a datetime literal's text ends with a displacement or a zone's name. */
int db_temporal_zoned(const char *str, size_t size, int dated)
{
    size_t at;
    int zone;
    if (zone_name_start(str, size, dated) < size) return 1;
    at = zone_start(str, size, dated);
    return at < size && parse_zone(str + at, size - at, &zone);
}

static long digits(const char *p, size_t count)
{
    long n;
    n = 0;
    while (count--) {
        if (*p < '0' || *p > '9') return -1;
        n = n*10 + (*p++ - '0');
    }
    return n;
}

/* PostgreSQL's special values: now, today, tomorrow and yesterday (from
 * the clock, in the session's zone), epoch and allballs (TIME's
 * midnight), infinity and -infinity (no TIME's), in any case with spaces
 * around; *found 0 for other text. */
static db_status_t special_temporal(db_t *db, const char *str, size_t size, db_type_t type, size_t offset,
                                    db_value_t *out, int *found)
{
    static const char *const words[] = {"now", "today", "tomorrow", "yesterday", "epoch", "allballs",
                                        "infinity", "-infinity", "+infinity"};
    char word[10];
    size_t i, k;
    db_temporal_t utc;
    db_value_t local;
    db_status_t status;
    int time;
    const char *written;
    size_t written_size;
    *found = 0;
    written = str;
    written_size = size;
    while (size && *str == ' ') { str++; size--; }
    while (size && str[size - 1] == ' ') size--;
    if (size < 3 || size > 9) return DB_OK;
    for (i = 0; i < size; i++) word[i] = (char)(str[i] >= 'A' && str[i] <= 'Z' ? str[i] + 'a' - 'A' : str[i]);
    word[size] = '\0';
    for (k = 0; k < sizeof(words) / sizeof(words[0]) && strcmp(word, words[k]); k++) {}
    if (k == sizeof(words) / sizeof(words[0])) return DB_OK;
    *found = 1;
    time = db_zoneless(type) == DB_TIME;
    if (k >= 6) {
        /* PostgreSQL's infinity and -infinity of a date or timestamp. */
        db_temporal_t forever;
        char message[96];
        if (time) {
            sprintf(message, "invalid input syntax for type time: \"%.*s\"",
                    (int)(written_size < 40 ? written_size : 40), written);
            return db_fail_state(db, "22007", DB_RANGE, offset, message);
        }
        memset(&forever, 0, sizeof(forever));
        forever.day = k == 7 ? DB_DAY_NEG_INFINITY : DB_DAY_INFINITY;
        *out = db_temporal_part(type, forever);
        return DB_OK;
    }
    if (time ? k != 0 && k != 5 : k == 5) return db_fail(db, DB_RANGE, offset, "invalid or out-of-range ISO date/time");
    memset(&utc, 0, sizeof(utc));
    if (k == 5) {
        *out = db_temporal_part(type, utc);
        return DB_OK;
    }
    if (k == 4) {
        (void)encode_date(1970, 1, 1, &utc.day);
        *out = db_has_zone(type) ? db_clock_value(db, type, utc) : db_temporal_part(type, utc);
        return DB_OK;
    }
    status = db_read_clock(db, &utc);
    if (status != DB_OK) return status;
    if (!k) {
        *out = db_clock_value(db, type, utc);
        return DB_OK;
    }
    /* A day's midnight where the session is. */
    local = db_clock_value(db, DB_TIMESTAMP, utc);
    local.u.temporal.second = local.u.temporal.microsecond = 0;
    local.u.temporal.day += k == 2 ? 1 : k == 3 ? -1 : 0;
    if (local.u.temporal.day < 0 || local.u.temporal.day > DB_LAST_DAY)
        return db_fail(db, DB_RANGE, offset, "invalid or out-of-range ISO date/time");
    if (db_has_zone(type)) return db_zone_from_local(db, &local, db_session_minutes_for(db, &local), offset, out);
    *out = db_temporal_part(type, local.u.temporal);
    return DB_OK;
}

db_status_t db_parse_temporal(db_t *db, const char *str, size_t size,
                              db_type_t type, size_t offset, db_value_t *out)
{
    db_temporal_t v;
    long fraction;
    size_t i, n;
    int up;
    if (size >= 3 && size <= 40 && (str[0] > '9' || str[size - 1] > '9' || str[0] == ' ' || str[0] == '-' ||
                                     str[0] == '+')) {
        db_status_t status;
        int found;
        status = special_temporal(db, str, size, type, offset, out, &found);
        if (found) return status;
    }
    if (db_has_zone(type)) {
        /* The local datetime, then its displacement or zone (a name, such
         * as Europe/Rome); without one, the session's time zone. */
        db_value_t local;
        db_status_t status;
        const db_zone_t *named;
        size_t at, end;
        int zone, given;
        named = NULL;
        given = 0;
        zone = 0;
        at = zone_name_start(str, size, type == DB_TIMESTAMP_TZ);
        if (at < size) {
            if (db_zone_text(str + at, size - at, &zone)) given = 1;
            else if (!db_zone_name_text(db, str + at, size - at, &zone, &named)) {
                char message[160];
                sprintf(message, "time zone \"%.*s\" not recognized", (int)(size - at < 100 ? size - at : 100), str + at);
                return db_fail_state(db, "22023", DB_RANGE, offset, message);
            } else given = named == NULL;
        } else {
            at = zone_start(str, size, type == DB_TIMESTAMP_TZ);
            if (at < size) {
                if (!parse_zone(str + at, size - at, &zone)) goto invalid;
                given = 1;
            }
        }
        for (end = at; end > 0 && str[end - 1] == ' '; end--) {}
        status = db_parse_temporal(db, str, end, db_zoneless(type), offset, &local);
        if (status != DB_OK) return status;
        if (!given) zone = named ? db_zone_minutes_for(db, named, &local) : db_session_minutes_for(db, &local);
        return db_zone_from_local(db, &local, zone, offset, out);
    }
    if (type == DB_TIMESTAMP || type == DB_TIME) {
        /* A displacement or zone after a datetime WITHOUT TIME ZONE is
         * read and ignored, as PostgreSQL does (now()'s text, bound to a
         * TIMESTAMP parameter). */
        size_t at, end;
        int zone;
        at = zone_name_start(str, size, type == DB_TIMESTAMP);
        if (at < size) {
            const db_zone_t *any;
            if (!db_zone_text(str + at, size - at, &zone) && !db_zone_name_text(db, str + at, size - at, &zone, &any)) {
                /* An area/location name not known; another word is text
                 * that is no datetime. */
                if (memchr(str + at, '/', size - at)) {
                    char message[160];
                    sprintf(message, "time zone \"%.*s\" not recognized", (int)(size - at < 100 ? size - at : 100),
                            str + at);
                    return db_fail_state(db, "22023", DB_RANGE, offset, message);
                }
                at = size;
            }
        } else {
            at = zone_start(str, size, type == DB_TIMESTAMP);
            if (at < size && !parse_zone(str + at, size - at, &zone)) at = size;
        }
        if (at < size) {
            for (end = at; end > 0 && str[end - 1] == ' '; end--) {}
            size = end;
        }
    }
    memset(&v,0,sizeof(v));
    if (type != DB_TIME) {
        if (size < 10 || str[4] != '-' || str[7] != '-' ||
            !encode_date(digits(str,4),digits(str+5,2),digits(str+8,2),&v.day))
            goto invalid;
        str += 10;
        size -= 10;
        if (type == DB_TIMESTAMP) {
            if (!size) {
                /* A date alone: its midnight, as PostgreSQL reads it. */
                *out = db_temporal_part(type, v);
                return DB_OK;
            }
            if (*str != ' ' && *str != 'T') goto invalid;
            str++;
            size--;
        } else if (size) goto invalid;
    }
    if (type != DB_DATE) {
        char whole[8];
        if (size == 5 && str[2] == ':') {
            /* HH:MM, as PostgreSQL reads it: no seconds. */
            memcpy(whole, str, 5);
            memcpy(whole + 5, ":00", 3);
            str = whole;
            size = 8;
        }
        if (size < 8 || size > 40 || str[2] != ':' || str[5] != ':') goto invalid;
        fraction = 0;
        up = 0;
        if (size > 8) {
            /* Microseconds; digits past the sixth round (F555). */
            if (size == 9 || str[8] != '.') goto invalid;
            n = size - 9 > 6 ? 6 : size - 9;
            fraction = digits(str+9,n);
            if (fraction < 0) goto invalid;
            for (i = n; i < 6; i++) fraction *= 10;
            for (i = 15; i < size; i++) if (str[i] < '0' || str[i] > '9') goto invalid;
            up = size > 15 && str[15] >= '5';
        }
        if (!encode_time(digits(str,2),digits(str+3,2),digits(str+6,2),fraction,&v))
            goto invalid;
        if (up && ++v.microsecond == 1000000) {
            v.microsecond = 0;
            if (++v.second == 86400) {
                v.second = 0;
                if (type == DB_TIMESTAMP && ++v.day > DB_LAST_DAY) goto invalid;
            }
        }
    }
    *out = db_temporal_part(type,v);
    return DB_OK;
invalid:
    return db_fail(db, DB_RANGE, offset, "invalid or out-of-range ISO date/time");
}

static char *put_digits(char *p, long value, int width)
{
    char *end;
    end = p + width;
    while (width--) { p[width] = (char)('0' + value % 10); value /= 10; }
    return end;
}

size_t db_format_temporal(const db_value_t *v, char *out)
{
    char *p;
    const db_temporal_t *t;
    long y, m, d;
    if (db_infinite(v)) {
        strcpy(out, v->u.temporal.day < 0 ? "-infinity" : "infinity");
        return strlen(out);
    }
    if (db_has_zone(v->type)) {
        /* The local datetime in the value's zone, then +HH:MM. */
        db_value_t local;
        int zone;
        local = db_zone_local(v);
        p = out + db_format_temporal(&local, out);
        zone = v->zone;
        *p++ = (char)(zone < 0 ? '-' : '+');
        if (zone < 0) zone = -zone;
        p = put_digits(p, zone / 60, 2); *p++ = ':';
        p = put_digits(p, zone % 60, 2);
        *p = '\0';
        return (size_t)(p - out);
    }
    t = &v->u.temporal;
    p = out;
    if (v->type != DB_TIME) {
        decode_date(t->day,&y,&m,&d);
        p = put_digits(p,y,4); *p++ = '-';
        p = put_digits(p,m,2); *p++ = '-';
        p = put_digits(p,d,2);
        if (v->type == DB_TIMESTAMP) *p++ = ' ';
    }
    if (v->type != DB_DATE) {
        p = put_digits(p,t->second/3600,2); *p++ = ':';
        p = put_digits(p,t->second/60%60,2); *p++ = ':';
        p = put_digits(p,t->second%60,2);
        if (t->microsecond) {
            *p++ = '.';
            p = put_digits(p,t->microsecond,6);
            while (p[-1] == '0') p--;
        }
    }
    *p = '\0';
    return (size_t)(p-out);
}

db_status_t db_temporal_precision(db_t *db, db_value_t *v, unsigned int precision, size_t offset)
{
    static const long quantum[] = {1000000,100000,10000,1000,100,10,1};
    db_temporal_t *t;
    long step;
    if (v->type == DB_DATE || precision == 6) return DB_OK;
    t = &v->u.temporal;
    step = quantum[precision];
    t->microsecond = ((t->microsecond + step/2)/step)*step;
    if (t->microsecond == 1000000) {
        t->microsecond = 0;
        if (++t->second == 86400) {
            t->second = 0;
            if (db_zoneless(v->type) == DB_TIMESTAMP && ++t->day > DB_LAST_DAY)
                return db_fail(db,DB_RANGE,offset,"TIMESTAMP rounding exceeds year 9999");
        }
    }
    return DB_OK;
}

db_status_t db_read_clock(db_t *db, db_temporal_t *value)
{
    struct timeval now;
    struct tm utc;
    if (db->clock_fixed) {
        *value = db->fixed_clock;
        return DB_OK;
    }
    if (gettimeofday(&now,NULL) || !gmtime_r(&now.tv_sec,&utc) ||
        !encode_date((long)utc.tm_year+1900,utc.tm_mon+1,utc.tm_mday,&value->day) ||
        !encode_time(utc.tm_hour,utc.tm_min,utc.tm_sec,now.tv_usec,value))
        return db_fail(db, DB_RANGE, 0, "could not read UTC statement time");
    return DB_OK;
}

/* A TIMESTAMP (UTC) from seconds since 1970; 0 when out of range. */
int db_temporal_from_seconds(double seconds, db_temporal_t *value)
{
    time_t whole;
    struct tm utc;
    long micro;
    whole = (time_t)seconds;
    micro = (long)((seconds - (double)whole) * 1000000.0);
    if (micro < 0) micro = 0;
    if (micro > 999999) micro = 999999;
    memset(value, 0, sizeof(*value));
    return gmtime_r(&whole, &utc) &&
           encode_date((long)utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, &value->day) &&
           encode_time(utc.tm_hour, utc.tm_min, utc.tm_sec, micro, value);
}

/* Return -1 for an invalid operator and UNKNOWN for an ambiguous parameter. */
int db_temporal_arithmetic_type(db_op_t op, int a, int b)
{
    if (op != OP_ADD && op != OP_SUB) return -1;
    if ((a == DB_UNKNOWN || b == DB_UNKNOWN) &&
        (a == DB_DATE || b == DB_DATE || a == DB_TIME || b == DB_TIME)) return DB_UNKNOWN;
    if (op == OP_ADD && ((a == DB_DATE && b == DB_TIME) || (a == DB_TIME && b == DB_DATE)))
        return DB_TIMESTAMP;
    if (op == OP_SUB && a == DB_DATE && b == DB_DATE) return DB_INTEGER;
    if (a == DB_DATE && (b == DB_INTEGER || b == DB_NULL)) return DB_DATE;
    if (op == OP_ADD && (a == DB_INTEGER || a == DB_NULL) && b == DB_DATE) return DB_DATE;
    if (a == DB_NULL || b == DB_NULL) return DB_NULL;
    return -1;
}

db_status_t db_temporal_arithmetic(db_t *db, db_op_t op, const db_value_t *a,
                                   const db_value_t *b, size_t offset, db_value_t *out)
{
    long days, day;
    int type;
    type = db_temporal_arithmetic_type(op,a->type,b->type);
    if (type == DB_INTEGER) {
        if (db_infinite(a) || db_infinite(b))
            return db_fail_state(db, "22008", DB_RANGE, offset, "cannot subtract infinite dates");
        out->type = DB_INTEGER;
        out->u.basic.integer = a->u.temporal.day - b->u.temporal.day;
    } else if (type == DB_TIMESTAMP) {
        out->type = DB_TIMESTAMP;
        out->u.temporal = (a->type == DB_TIME ? a : b)->u.temporal;
        out->u.temporal.day = (a->type == DB_DATE ? a : b)->u.temporal.day;
        /* An infinite date and a time: the infinite timestamp. */
        if (db_infinite(out)) out->u.temporal.second = out->u.temporal.microsecond = 0;
    } else if (type == DB_DATE) {
        day = (a->type == DB_DATE ? a : b)->u.temporal.day;
        days = (a->type == DB_INTEGER ? a : b)->u.basic.integer;
        if (db_infinite(a->type == DB_DATE ? a : b)) {
            *out = *(a->type == DB_DATE ? a : b);
            return DB_OK;
        }
        if (op == OP_SUB) {
            if (days > day || days < day - DB_LAST_DAY) goto overflow;
            day -= days;
        } else {
            if (days < -day || days > DB_LAST_DAY - day) goto overflow;
            day += days;
        }
        out->type = DB_DATE;
        out->u.temporal.day = day;
    } else return db_fail(db, DB_TYPE, offset, "unsupported temporal arithmetic");
    return DB_OK;
overflow:
    return db_fail(db, DB_RANGE, offset, "DATE arithmetic exceeds years 0001 through 9999");
}

/* SQL SECOND retains six decimal places, including for whole seconds. */
static void decimal_seconds(const db_temporal_t *v, db_value_t *out)
{
    long n;
    size_t i;
    out->type = DB_DECIMAL;
    out->u.num.scale = 6;
    n = (v->second % 60)*1000000 + v->microsecond;
    for (i = 0; n; i++) {
        out->u.num.pair[i] = (unsigned char)(n%100);
        n /= 100;
    }
}

/* Seconds since 1970-01-01 00:00:00, exact to the microsecond. */
static db_status_t epoch_seconds(db_t *db, const db_value_t *in, size_t offset, db_value_t *out)
{
    db_value_t days, scale, seconds, product, micro;
    long epoch_day;
    db_status_t status;
    encode_date(1970, 1, 1, &epoch_day);
    db_value_clear(&days);
    db_value_clear(&scale);
    db_value_clear(&seconds);
    days.type = scale.type = seconds.type = DB_INTEGER;
    days.u.basic.integer = in->type == DB_TIME ? 0 : in->u.temporal.day - epoch_day;
    scale.u.basic.integer = 86400;
    seconds.u.basic.integer = in->u.temporal.second;
    status = db_numeric_op(db, OP_MUL, &days, &scale, offset, &product);
    if (status == DB_OK) status = db_numeric_op(db, OP_ADD, &product, &seconds, offset, &days);
    if (status != DB_OK) return status;
    if (in->type == DB_DATE) {
        /* A date's epoch has no places, as PostgreSQL's. */
        db_widen(&days, DB_DECIMAL);
        *out = days;
        return DB_OK;
    }
    {
        db_temporal_t fraction;
        fraction = in->u.temporal;
        fraction.second = 0;
        db_value_clear(&micro);
        decimal_seconds(&fraction, &micro);
    }
    return db_numeric_op(db, OP_ADD, &days, &micro, offset, out);
}

/* PostgreSQL's JULIAN: a date's Julian day number, and a timestamp's with
 * the fraction of its day, of its local time. */
static db_status_t julian_day(db_t *db, const db_value_t *in, size_t offset, db_value_t *out)
{
    db_value_t local, day, seconds, micros, million, per_day, part, fraction;
    db_status_t status;
    if (db_has_zone(in->type)) {
        db_value_t shown;
        shown = db_zone_reading(db, in);
        local = db_zone_local(&shown);
    } else local = *in;
    db_value_clear(&day);
    day.type = DB_INTEGER;
    day.u.basic.integer = local.u.temporal.day + 1721426L;
    db_widen(&day, DB_DECIMAL);
    if (local.type == DB_DATE) {
        *out = day;
        return DB_OK;
    }
    /* The day's microseconds over a day's, divided as DECIMALs are. */
    db_value_clear(&seconds);
    db_value_clear(&micros);
    db_value_clear(&million);
    db_value_clear(&per_day);
    seconds.type = micros.type = million.type = per_day.type = DB_INTEGER;
    seconds.u.basic.integer = local.u.temporal.second;
    micros.u.basic.integer = local.u.temporal.microsecond;
    million.u.basic.integer = 1000000;
    per_day.u.basic.integer = 86400;
    db_widen(&seconds, DB_DECIMAL);
    db_widen(&micros, DB_DECIMAL);
    db_widen(&million, DB_DECIMAL);
    db_widen(&per_day, DB_DECIMAL);
    status = db_numeric_op(db, OP_MUL, &seconds, &million, offset, &part);
    if (status == DB_OK) status = db_numeric_op(db, OP_ADD, &part, &micros, offset, &seconds);
    if (status == DB_OK) status = db_numeric_op(db, OP_MUL, &per_day, &million, offset, &part);
    if (status == DB_OK) status = db_numeric_op(db, OP_DIV, &seconds, &part, offset, &fraction);
    if (status != DB_OK) return status;
    return db_numeric_op(db, OP_ADD, &day, &fraction, offset, out);
}

static void extract_field(db_op_t op, const db_temporal_t *v, db_value_t *out)
{
    long y, m, d, n, thursday;
    if (op == OP_SECOND) { decimal_seconds(v,out); return; }
    if (op == OP_MILLISECOND) {
        long ms;
        size_t i;
        /* Milliseconds within the minute, as PostgreSQL: SECOND * 1000. */
        db_value_clear(out);
        out->type = DB_DECIMAL;
        out->u.num.scale = 3;
        ms = (v->second % 60) * 1000000 + v->microsecond;
        for (i = 0; ms; i++) {
            out->u.num.pair[i] = (unsigned char)(ms % 100);
            ms /= 100;
        }
        return;
    }
    if (op == OP_HOUR) n = v->second / 3600;
    else if (op == OP_MINUTE) n = v->second / 60 % 60;
    else if (op == OP_MICROSECOND) n = v->microsecond + v->second%60*1000000;
    else if (op == OP_ISODOW) n = v->day % 7 + 1;
    else if (op == OP_DOW) n = (v->day + 1) % 7;
    else if (op == OP_WEEK || op == OP_ISOYEAR) {
        thursday = v->day + 3 - v->day%7;
        decode_date(thursday,&y,&m,&d);
        n = op == OP_ISOYEAR ? y : (thursday - year_start(y))/7 + 1;
    } else {
        decode_date(v->day,&y,&m,&d);
        if (op == OP_YEAR) n = y;
        else if (op == OP_DECADE) n = y / 10;
        else if (op == OP_CENTURY) n = (y + 99) / 100;
        else if (op == OP_MILLENNIUM) n = (y + 999) / 1000;
        else if (op == OP_MONTH) n = m;
        else if (op == OP_QUARTER) n = (m-1)/3+1;
        else if (op == OP_DOY) n = v->day - year_start(y) + 1;
        else n = d;
    }
    out->type = DB_INTEGER;
    out->u.basic.integer = n;
}

db_time_unit_t db_time_unit(const char *text, size_t length)
{
    static const char *const names[] = {"year","quarter","month","week","day","hour",
        "minute","second","millisecond","microsecond"};
    size_t i,j;
    int ch;
    for (i=0; i<sizeof(names)/sizeof(names[0]); i++) {
        if (strlen(names[i]) != length) continue;
        for (j=0; j<length; j++) {
            ch = (unsigned char)text[j];
            if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
            if (ch != names[i][j]) break;
        }
        if (j == length) return (db_time_unit_t)i;
    }
    return UNIT_INVALID;
}

/* date_trunc's unit as PostgreSQL spells them (its first ten letters,
 * any case): the time units, or -1000, -100 and -10 for a millennium, a
 * century and a decade, -1 for one it does not truncate to (timezone);
 * UNIT_INVALID for none. */
static int trunc_unit(const char *text, size_t length)
{
    static const struct { const char *name; int unit; } names[] = {
        {"y", UNIT_YEAR}, {"yr", UNIT_YEAR}, {"yrs", UNIT_YEAR}, {"year", UNIT_YEAR}, {"years", UNIT_YEAR},
        {"qtr", UNIT_QUARTER}, {"quarter", UNIT_QUARTER}, {"mon", UNIT_MONTH}, {"mons", UNIT_MONTH},
        {"month", UNIT_MONTH}, {"months", UNIT_MONTH}, {"w", UNIT_WEEK}, {"week", UNIT_WEEK},
        {"weeks", UNIT_WEEK}, {"d", UNIT_DAY}, {"day", UNIT_DAY}, {"days", UNIT_DAY}, {"h", UNIT_HOUR},
        {"hr", UNIT_HOUR}, {"hrs", UNIT_HOUR}, {"hour", UNIT_HOUR}, {"hours", UNIT_HOUR}, {"m", UNIT_MINUTE},
        {"min", UNIT_MINUTE}, {"mins", UNIT_MINUTE}, {"minute", UNIT_MINUTE}, {"minutes", UNIT_MINUTE},
        {"s", UNIT_SECOND}, {"sec", UNIT_SECOND}, {"secs", UNIT_SECOND}, {"second", UNIT_SECOND},
        {"seconds", UNIT_SECOND}, {"ms", UNIT_MILLISECOND}, {"msec", UNIT_MILLISECOND},
        {"msecs", UNIT_MILLISECOND}, {"msecond", UNIT_MILLISECOND}, {"mseconds", UNIT_MILLISECOND},
        {"millisecon", UNIT_MILLISECOND}, {"us", UNIT_MICROSECOND}, {"usec", UNIT_MICROSECOND},
        {"usecs", UNIT_MICROSECOND}, {"usecond", UNIT_MICROSECOND}, {"useconds", UNIT_MICROSECOND},
        {"microsecon", UNIT_MICROSECOND}, {"dec", -10}, {"decs", -10}, {"decade", -10}, {"decades", -10},
        {"c", -100}, {"cent", -100}, {"century", -100}, {"centuries", -100}, {"mil", -1000}, {"mils", -1000},
        {"millennia", -1000}, {"millennium", -1000}, {"timezone", -1}, {"timezone_h", -1}, {"timezone_m", -1}
    };
    char word[11];
    size_t i, n;
    n = length < 10 ? length : 10;
    for (i = 0; i < n; i++) {
        char c;
        c = text[i];
        word[i] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
    }
    word[n] = '\0';
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(names[i].name, word)) return names[i].unit;
    return UNIT_INVALID;
}

/* PostgreSQL's errors for date_trunc's unit: none it knows (22023), or
 * one it does not truncate the type to (0A000). */
static db_status_t unit_refused(db_t *db, size_t offset, const db_text_t *unit, int type, int known)
{
    char message[160], word[64];
    size_t i, n;
    n = unit->size < sizeof(word) - 1 ? unit->size : sizeof(word) - 1;
    for (i = 0; i < n; i++) {
        char c;
        c = unit->data[i];
        word[i] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
    }
    word[n] = '\0';
    sprintf(message, "unit \"%s\" %s for type %s", word, known ? "not supported" : "not recognized",
            type == DB_TIMESTAMP_TZ ? "timestamp with time zone" :
            type == DB_TIMESTAMP ? "timestamp without time zone" :
            type == DB_TIME_TZ ? "time with time zone" : type == DB_TIME ? "time without time zone" : "date");
    return db_fail_state(db, known ? "0A000" : "22023", DB_TYPE, offset, message);
}

static db_status_t truncate_value(db_t *db, size_t offset, const db_value_t *args, db_value_t *out)
{
    int unit, timed;
    db_temporal_t v;
    long y,m,d;
    unit = trunc_unit(args[0].u.basic.text.data,args[0].u.basic.text.size);
    timed = db_zoneless(args[1].type) == DB_TIME;
    if (unit == UNIT_INVALID) return unit_refused(db, offset, &args[0].u.basic.text, args[1].type, 0);
    if (unit == -1 || (timed && (unit <= UNIT_DAY || unit < 0)) || (unit > UNIT_DAY && args[1].type == DB_DATE))
        return unit_refused(db, offset, &args[0].u.basic.text, args[1].type, 1);
    if (db_has_zone(args[1].type)) {
        /* The local datetime, in the value's own zone (the session's, read
         * as PostgreSQL reads timestamptz), truncated and read back there. */
        db_value_t part[2], shown, truncated;
        db_status_t status;
        int zone;
        shown = db_zone_reading(db, &args[1]);
        part[0] = args[0];
        part[1] = db_zone_local(&shown);
        status = truncate_value(db, offset, part, &truncated);
        if (status != DB_OK) return status;
        zone = shown.zone;
        if (args[1].type == DB_TIMESTAMP_TZ && db->settings[DB_SETTING_TIMESTAMPTZ_MODEL])
            zone = db_session_minutes_for(db, &truncated);
        return db_zone_from_local(db, &truncated, zone, offset, out);
    }
    v = args[1].u.temporal;
    if (unit < 0) {
        /* A decade from its year 0, a century or millennium from its
         * year 1 (2001, 1001), as PostgreSQL counts them. */
        long span;
        span = -unit;
        decode_date(v.day, &y, &m, &d);
        if (span == 10) y = y >= 0 ? y / 10 * 10 : -((9 - y) / 10) * 10;
        else y = y > 0 ? (y + span - 1) / span * span - span + 1 : -((span - y) / span) * span + 1;
        encode_date(y, 1, 1, &v.day);
        unit = UNIT_YEAR;
    } else if (unit <= UNIT_MONTH) {
        decode_date(v.day,&y,&m,&d);
        if (unit == UNIT_YEAR) m = 1;
        if (unit == UNIT_QUARTER) m = 1 + 3*((m-1)/3);
        encode_date(y,m,1,&v.day);
    } else if (unit == UNIT_WEEK) v.day -= v.day%7;
    if (unit <= UNIT_DAY) v.second = 0;
    if (unit == UNIT_HOUR) v.second -= v.second%3600;
    if (unit == UNIT_MINUTE) v.second -= v.second%60;
    if (unit <= UNIT_SECOND) v.microsecond = 0;
    if (unit == UNIT_MILLISECOND) v.microsecond -= v.microsecond%1000;
    *out = db_temporal_part(args[1].type,v);
    return DB_OK;
}

/* Return a nonnegative remainder even on hosts with C89 signed division. */
static long floor_split(long n, long divisor, long *remainder)
{
    if (n >= 0) {
        *remainder = n%divisor;
        return n/divisor;
    }
    n = -(n+1);
    *remainder = divisor - 1 - n%divisor;
    return -1 - n/divisor;
}

static db_status_t timestamp_add(db_t *db, const db_instruction_t *ins,
                                 const db_value_t *args, db_value_t *out)
{
    db_time_unit_t unit;
    db_temporal_t v;
    long count,days,part,per_day,y,m,d,months,last;
    db_type_t result;
    unit = (db_time_unit_t)ins->value.u.basic.integer;
    count = args[0].u.basic.integer;
    v = args[1].u.temporal;
    result = args[1].type;
    if (unit <= UNIT_MONTH) {
        if (count < -120000 || count > 120000) goto overflow;
        decode_date(v.day,&y,&m,&d);
        months = (y-1)*12 + m-1 + count*(unit == UNIT_YEAR ? 12 : unit == UNIT_QUARTER ? 3 : 1);
        if (months < 0 || months >= 9999L*12) goto overflow;
        y = months/12+1;
        m = months%12+1;
        last = month_days(y,(int)m);
        encode_date(y,m,d < last ? d : last,&v.day);
    } else {
        if (unit == UNIT_WEEK) {
            if (count > DB_LAST_DAY/7 || count < -(DB_LAST_DAY/7)) goto overflow;
            days = count*7;
        } else if (unit == UNIT_DAY) days = count;
        else {
            result = DB_TIMESTAMP;
            if (unit == UNIT_MILLISECOND || unit == UNIT_MICROSECOND) {
                count = floor_split(count,unit == UNIT_MILLISECOND ? 1000 : 1000000,&part);
                v.microsecond += unit == UNIT_MILLISECOND ? part*1000 : part;
                if (v.microsecond >= 1000000) { count++; v.microsecond -= 1000000; }
            }
            per_day = unit == UNIT_HOUR ? 24 : unit == UNIT_MINUTE ? 1440 : 86400;
            days = floor_split(count,per_day,&part);
            v.second += part*(86400/per_day);
            if (v.second >= 86400) { v.second -= 86400; days++; }
        }
        if (days < -v.day || days > DB_LAST_DAY-v.day) goto overflow;
        v.day += days;
    }
    *out = db_temporal_part(result,v);
    return DB_OK;
overflow:
    return db_fail(db,DB_RANGE,ins->offset,"TIMESTAMPADD exceeds years 0001 through 9999");
}

/* Accumulate an exact nonnegative BIGINT in base 100. Even the full date
 * range in microseconds fits in 18 digits. Factors are at most 1,000,000. */
static void append_units(db_number_t *number, long factor, long remainder)
{
    size_t i;
    for (i = 0; i < sizeof(number->pair); i++) {
        remainder += number->pair[i]*factor;
        number->pair[i] = (unsigned char)(remainder%100);
        remainder /= 100;
    }
}

static void timestamp_diff(db_time_unit_t unit, const db_value_t *args, db_value_t *out)
{
    const db_temporal_t *start,*end;
    long y1,m1,d1,y2,m2,d2,days,seconds,micros,months,last,per_day;
    int negative;
    negative = db_compare_values(args,args+1) > 0;
    start = &args[negative ? 1 : 0].u.temporal;
    end = &args[negative ? 0 : 1].u.temporal;
    out->type = DB_BIGINT;
    if (unit <= UNIT_MONTH) {
        decode_date(start->day,&y1,&m1,&d1);
        decode_date(end->day,&y2,&m2,&d2);
        months = (y2-y1)*12 + m2-m1;
        last = month_days(y2,(int)m2);
        if (d1 > last) d1 = last;
        if (d2 < d1 || (d2 == d1 && (end->second < start->second ||
            (end->second == start->second && end->microsecond < start->microsecond)))) months--;
        append_units(&out->u.num,1,months/(unit == UNIT_YEAR ? 12 : unit == UNIT_QUARTER ? 3 : 1));
    } else {
        days = end->day - start->day;
        seconds = end->second - start->second;
        micros = end->microsecond - start->microsecond;
        if (micros < 0) { micros += 1000000; seconds--; }
        if (seconds < 0) { seconds += 86400; days--; }
        if (unit == UNIT_WEEK) append_units(&out->u.num,1,days/7);
        else {
            per_day = unit == UNIT_DAY ? 1 : unit == UNIT_HOUR ? 24 :
                      unit == UNIT_MINUTE ? 1440 : 86400;
            append_units(&out->u.num,1,days);
            append_units(&out->u.num,per_day,seconds/(86400/per_day));
            if (unit == UNIT_MILLISECOND) append_units(&out->u.num,1000,micros/1000);
            if (unit == UNIT_MICROSECOND) append_units(&out->u.num,1000000,micros);
        }
    }
    if (negative) {
        size_t i;
        for (i=0; i<sizeof(out->u.num.pair); i++)
            if (out->u.num.pair[i]) { out->u.num.negative = 1; break; }
    }
}

/* Oracle's ADD_MONTHS: the date n months on, its time kept; the last day
 * of a month, or a day past the end of the new month, becomes the new
 * month's last day. */
static db_status_t add_months(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_temporal_t v;
    long y, m, d, total, months;
    v = args[0].u.temporal;
    decode_date(v.day, &y, &m, &d);
    months = args[1].u.basic.integer;
    if (months > 120000L || months < -120000L) goto range;
    total = y * 12 + (m - 1) + months;
    if (total < 12 || total > 9999L * 12 + 11) goto range;
    if (d == month_days(y, (int)m) || d > month_days(total / 12, (int)(total % 12 + 1)))
        d = month_days(total / 12, (int)(total % 12 + 1));
    if (!encode_date(total / 12, total % 12 + 1, d, &v.day)) goto range;
    *out = db_temporal_part(args[0].type, v);
    return DB_OK;
range:
    return db_fail(db, DB_RANGE, ins->offset, "ADD_MONTHS exceeds years 0001 through 9999");
}

/* Oracle's MONTHS_BETWEEN (a, b): whole months when the days of the month
 * are equal or both last days, else the difference with the rest in 31sts
 * of a month. */
static void months_between(const db_value_t *args, db_value_t *out)
{
    long y1, m1, d1, y2, m2, d2;
    double months;
    const db_temporal_t *a, *b;
    a = &args[0].u.temporal;
    b = &args[1].u.temporal;
    decode_date(a->day, &y1, &m1, &d1);
    decode_date(b->day, &y2, &m2, &d2);
    months = (double)((y1 - y2) * 12 + (m1 - m2));
    if (d1 != d2 && !(d1 == month_days(y1, (int)m1) && d2 == month_days(y2, (int)m2)))
        months += ((double)(d1 - d2) + ((double)(a->second - b->second) +
                                        (double)(a->microsecond - b->microsecond) / 1e6) / 86400.0) / 31.0;
    db_value_clear(out);
    out->type = DB_DOUBLE;
    out->u.real = months;
}

/* SQL Server's DATEDIFF (unit, a, b): the boundaries of the unit between
 * a and b, so one second before midnight to midnight is a day. Weeks
 * begin on Sunday. */
static void datediff(db_time_unit_t unit, const db_value_t *args, db_value_t *out)
{
    const db_temporal_t *start, *end;
    long y1, m1, d1, y2, m2, d2, days, part, high, low, per;
    int negative;
    negative = db_compare_values(args, args + 1) > 0;
    start = &args[negative ? 1 : 0].u.temporal;
    end = &args[negative ? 0 : 1].u.temporal;
    db_value_clear(out);
    out->type = DB_BIGINT;
    if (unit <= UNIT_MONTH || unit == UNIT_WEEK) {
        decode_date(start->day, &y1, &m1, &d1);
        decode_date(end->day, &y2, &m2, &d2);
        part = unit == UNIT_YEAR ? y2 - y1 : unit == UNIT_QUARTER ? (y2 * 4 + (m2 - 1) / 3) - (y1 * 4 + (m1 - 1) / 3) :
               unit == UNIT_MONTH ? (y2 * 12 + m2) - (y1 * 12 + m1) : (end->day + 1) / 7 - (start->day + 1) / 7;
        append_units(&out->u.num, 1, part);
    } else {
        days = end->day - start->day;
        if (unit == UNIT_DAY) append_units(&out->u.num, 1, days);
        else if (unit == UNIT_HOUR || unit == UNIT_MINUTE) {
            per = unit == UNIT_HOUR ? 3600 : 60;
            part = end->second / per - start->second / per;
            if (part < 0) { part += 86400 / per; days--; }
            append_units(&out->u.num, 1, days);
            append_units(&out->u.num, 86400 / per, part);
        } else {
            /* Seconds, then the fraction's milliseconds or microseconds. */
            high = end->second - start->second;
            per = unit == UNIT_MILLISECOND ? 1000 : unit == UNIT_MICROSECOND ? 1000000 : 1;
            low = per == 1000 ? end->microsecond / 1000 - start->microsecond / 1000 :
                  per == 1000000 ? end->microsecond - start->microsecond : 0;
            if (low < 0) { low += per; high--; }
            if (high < 0) { high += 86400; days--; }
            append_units(&out->u.num, 1, days);
            append_units(&out->u.num, 86400, high);
            if (per > 1) append_units(&out->u.num, per, low);
        }
    }
    if (negative) {
        size_t i;
        for (i = 0; i < sizeof(out->u.num.pair); i++)
            if (out->u.num.pair[i]) { out->u.num.negative = 1; break; }
    }
}

/* AT TIME ZONE z (6.33): the same instant in zone z, an INTERVAL HOUR TO
 * MINUTE or text such as '+02:00' or 'UTC'; AT LOCAL: in the session's
 * zone. A datetime without a zone is first read in the session's zone. */
static db_status_t at_zone(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t zoned;
    db_status_t status;
    const db_zone_t *named;
    long minutes;
    int zone;
    if (args[0].type == DB_NULL || (ins->index == 2 && args[1].type == DB_NULL)) {
        db_value_clear(out);
        return DB_OK;
    }
    named = NULL;
    zone = 0;
    if (ins->index == 2 && args[1].type == DB_INTERVAL && (args[1].u.pgi.months || args[1].u.pgi.days))
        return db_fail_state(db, "22023", DB_RANGE, ins->offset, "interval time zone must not include months or days");
    if (ins->index == 2 && (args[1].type == DB_INTERVAL_DT || args[1].type == DB_INTERVAL)) {
        if (!db_interval_minutes(&args[1], &minutes) || minutes < -DB_ZONE_LIMIT || minutes > DB_ZONE_LIMIT)
            return db_fail(db, DB_RANGE, ins->offset, "time zone displacement must be between -14:00 and +14:00");
        zone = (int)minutes;
    } else if (ins->index == 2) {
        const char *text;
        size_t size;
        text = args[1].u.basic.text.data;
        size = args[1].u.basic.text.size;
        if (ins->value.u.basic.integer ? !db_pg_zone(db, text, size, &zone, &named) :
            !db_zone_text(text, size, &zone) && !db_zone_name_text(db, text, size, &zone, &named)) {
            char message[160];
            sprintf(message, "time zone \"%.*s\" not recognized", (int)(size < 100 ? size : 100), text);
            return db_fail_state(db, "22023", DB_RANGE, ins->offset, message);
        }
    }
    if (ins->value.u.basic.integer && ins->result_type == DB_TIMESTAMP_TZ && !db_has_zone(args[0].type)) {
        /* PostgreSQL's timestamp AT TIME ZONE z: the instant whose local
         * time in z it is, shown in the session's zone. */
        if (ins->index != 2) zone = db_session_minutes_for(db, &args[0]);
        else if (named) zone = db_zone_minutes_for(db, named, &args[0]);
        status = db_zone_from_local(db, &args[0], zone, ins->offset, &zoned);
        if (status != DB_OK) return status;
        return db_zone_shift(db, &zoned, db_session_minutes_at(db, &zoned), ins->offset, out);
    }
    zoned = args[0];
    if (!db_has_zone(zoned.type)) {
        status = db_zone_from_local(db, &args[0], db_session_minutes_for(db, &args[0]), ins->offset, &zoned);
        if (status != DB_OK) return status;
    }
    if (ins->value.u.basic.integer && ins->result_type == DB_TIMESTAMP) {
        /* PostgreSQL's timestamptz AT TIME ZONE z: z's local time. */
        db_value_t shown;
        if (ins->index != 2) zone = db_session_minutes_at(db, &zoned);
        else if (named) zone = db_zone_minutes_at(db, named, &zoned);
        status = db_zone_shift(db, &zoned, zone, ins->offset, &shown);
        if (status != DB_OK) return status;
        *out = db_zone_local(&shown);
        return DB_OK;
    }
    if (ins->index != 2) zone = db_session_minutes_at(db, &zoned);
    else if (named) zone = db_zone_minutes_at(db, named, &zoned);
    return db_zone_shift(db, &zoned, zone, ins->offset, out);
}

/* ---- DATE_BIN and TIME_BUCKET ---------------------------------------------- */

/* Microseconds since 0001-01-01 in a long when it has 64 bits (exact
 * across the years 0001 to 9999), else in a double (exact to 2^53). */
#if LONG_MAX > 2147483647L
typedef long instant_t;
#define INSTANT_EXACT 1
#else
typedef double instant_t;
#define INSTANT_EXACT 0
#endif

static instant_t instant_of(const db_temporal_t *t)
{
    return ((instant_t)t->day * 86400 + (instant_t)t->second) * 1000000 + (instant_t)t->microsecond;
}

static instant_t instant_floor(instant_t a, instant_t b)
{
#if INSTANT_EXACT
    instant_t q;
    q = a / b;
    if (a % b != 0 && (a < 0) != (b < 0)) q--;
    return q;
#else
    return floor(a / b);
#endif
}

static int temporal_at(instant_t us, db_temporal_t *t)
{
    instant_t day, rest;
    day = instant_floor(us, (instant_t)86400 * 1000000);
    rest = us - day * 86400 * 1000000;
    if (day < 1 || day > DB_LAST_DAY) return 0;
    t->day = (long)day;
    t->second = (long)(rest / 1000000);
    t->microsecond = (long)(rest - (instant_t)t->second * 1000000);
    return 1;
}

/* A datetime argument as the type: its text read, a date at midnight, an
 * instant moved into or out of a time zone through the session's. */
static db_status_t bin_operand(db_t *db, size_t offset, const db_value_t *v, int type, db_value_t *out)
{
    db_status_t status;
    if (v->type == DB_TEXT) return db_parse_temporal(db, v->u.basic.text.data, v->u.basic.text.size,
                                                     (db_type_t)type, offset, out);
    *out = *v;
    if (v->type == DB_DATE) {
        out->type = DB_TIMESTAMP;
        if (type == DB_TIMESTAMP_TZ)
            return db_zone_from_local(db, out, db_session_minutes_for(db, out), offset, out);
        return DB_OK;
    }
    if (v->type == DB_TIMESTAMP && type == DB_TIMESTAMP_TZ)
        return db_zone_from_local(db, v, db_session_minutes_for(db, v), offset, out);
    if (v->type == DB_TIMESTAMP_TZ && type == DB_TIMESTAMP) {
        status = db_zone_shift(db, v, db_session_minutes_at(db, v), offset, out);
        if (status != DB_OK) return status;
        *out = db_zone_local(out);
    }
    return DB_OK;
}

static db_status_t bin_range(db_t *db, size_t offset)
{
    return db_fail(db, DB_RANGE, offset, "the bucket is out of the datetime range");
}

/* TIME_BUCKET of integers: floor((x - offset) / width) * width + offset. */
static db_status_t bucket_integer(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t zero, shifted, quotient, product, back, one;
    db_status_t status;
    db_value_clear(&zero);
    zero.type = DB_INTEGER;
    one = zero;
    one.u.basic.integer = 1;
    status = db_apply(db, OP_GT, &args[0], &zero, ins->offset, &back);
    if (status != DB_OK) return status;
    if (!back.u.basic.integer) return db_fail(db, DB_RANGE, ins->offset, "the bucket width must be greater than zero");
    shifted = args[1];
    if (ins->index > 2) {
        status = db_apply(db, OP_SUB, &args[1], &args[2], ins->offset, &shifted);
        if (status != DB_OK) return status;
    }
    status = db_apply(db, OP_DIV, &shifted, &args[0], ins->offset, &quotient);
    if (status == DB_OK) status = db_apply(db, OP_MUL, &quotient, &args[0], ins->offset, &product);
    if (status != DB_OK) return status;
    if (db_compare_values(&product, &shifted) > 0) {
        /* Division truncated toward zero: a step lower for a negative rest. */
        status = db_apply(db, OP_SUB, &quotient, &one, ins->offset, &back);
        if (status == DB_OK) status = db_apply(db, OP_MUL, &back, &args[0], ins->offset, &product);
        if (status != DB_OK) return status;
    }
    if (ins->index > 2) return db_apply(db, OP_ADD, &product, &args[2], ins->offset, out);
    *out = product;
    return DB_OK;
}

static db_status_t bin_datetime(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t stride, source, origin;
    db_temporal_t start;
    db_status_t status;
    int type, bucket, monthly;
    double length;
    bucket = ins->op == OP_TIME_BUCKET;
    if (bucket && (args[0].type == DB_INTEGER || args[0].type == DB_BIGINT))
        return bucket_integer(db, ins, args, out);
    type = ins->result_type == DB_DATE ? DB_TIMESTAMP : ins->result_type;
    stride = args[0];
    if (stride.type == DB_TEXT) {
        status = db->settings[DB_SETTING_INTERVAL_MODEL] ?
                 db_pgi_parse(db, stride.u.basic.text.data, stride.u.basic.text.size, 0, 6, ins->offset, &stride) :
                 db_parse_interval_units(db, stride.u.basic.text.data, stride.u.basic.text.size, 0, ins->offset,
                                         &stride);
        if (status != DB_OK) return status;
    }
    if (!db_is_any_interval(stride.type)) return db_fail(db, DB_TYPE, ins->offset, "the bucket width is an interval");
    if (stride.type == DB_INTERVAL) {
        /* PostgreSQL's: months alone (TIME_BUCKET's), or days and time. */
        long months, days, micros;
        db_pgi_of(&stride, &months, &days, &micros);
        monthly = months != 0;
        if (monthly && bucket && (days || micros))
            return db_fail(db, DB_UNSUPPORTED, ins->offset, "month intervals cannot have day or time component");
        length = monthly ? (double)months : (double)days * 86400e6 + (double)micros;
    } else {
        monthly = stride.type == DB_INTERVAL_YM;
        length = db_interval_length(&stride);
    }
    if (monthly && !bucket)
        return db_fail(db, DB_UNSUPPORTED, ins->offset,
                       "timestamps cannot be binned into intervals containing months or years");
    if (length <= 0) return db_fail_state(db, "22008", DB_RANGE, ins->offset, "stride must be greater than zero");
    status = bin_operand(db, ins->offset, &args[1], type, &source);
    if (status != DB_OK) return status;
    if (ins->index > 2) status = bin_operand(db, ins->offset, &args[2], type, &origin);
    else {
        /* TimescaleDB's origins: Monday 2000-01-03, or 2000-01-01 for months. */
        db_value_clear(&origin);
        origin.type = DB_TIMESTAMP;
        if (!encode_date(2000, 1, monthly ? 1 : 3, &origin.u.temporal.day))
            return bin_range(db, ins->offset);
        if (type == DB_TIMESTAMP_TZ) {
            /* In UTC, as TimescaleDB buckets a timestamptz. */
            origin.type = DB_TIMESTAMP_TZ;
            origin.zone = 0;
        }
    }
    if (status != DB_OK) return status;
    if (monthly) {
        /* Whole months from the origin, the last start at or before the
         * datetime. */
        long sy, sm, sd, oy, om, od, months, width, q;
        decode_date(source.u.temporal.day, &sy, &sm, &sd);
        decode_date(origin.u.temporal.day, &oy, &om, &od);
        width = (long)length;
        months = (sy * 12 + sm) - (oy * 12 + om);
        q = months >= 0 ? months / width : -((-months + width - 1) / width);
        for (;;) {
            start = origin.u.temporal;
            if (!db_add_months(origin.u.temporal.day, (double)(q * width), &start.day))
                return bin_range(db, ins->offset);
            if (instant_of(&start) <= instant_of(&source.u.temporal)) break;
            q--;
        }
    } else {
        instant_t width, from;
        width = (instant_t)length;
        from = instant_of(&origin.u.temporal);
        if (!temporal_at(from + instant_floor(instant_of(&source.u.temporal) - from, width) * width, &start))
            return bin_range(db, ins->offset);
    }
    *out = db_temporal_part((db_type_t)ins->result_type, start);
    if (ins->result_type == DB_TIMESTAMP_TZ) out->zone = source.zone;
    return DB_OK;
}

/* Seconds that may carry a fraction, as whole seconds and microseconds;
 * 0 when out of range. */
static int fraction_seconds(const db_value_t *v, long *seconds, long *micros)
{
    double s, whole;
    s = v->type == DB_INTEGER || v->type == DB_BIGINT ? (double)v->u.basic.integer : db_to_double(v);
    if (!(s >= 0.0 && s < 60.0)) return 0;
    whole = floor(s);
    *seconds = (long)whole;
    *micros = (long)((s - whole) * 1000000.0 + 0.5);
    if (*micros > 999999) *micros = 999999;
    return 1;
}

/* PostgreSQL's MAKE_TIMESTAMP and MAKE_TIMESTAMPTZ (year, month, day,
 * hour, min, sec [, zone]): MAKE_TIMESTAMPTZ reads the time in the zone
 * given, or the session's, and shows the instant in the session's. */
static db_status_t make_timestamp(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_temporal_t v;
    db_value_t local, zoned;
    const db_zone_t *named;
    long part[5], seconds, micros;
    size_t i;
    int zone;
    db_value_clear(out);
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    for (i = 0; i < 5; i++) part[i] = args[i].u.basic.integer;
    memset(&v, 0, sizeof(v));
    if (!encode_date(part[0], part[1], part[2], &v.day) || !fraction_seconds(&args[5], &seconds, &micros) ||
        !encode_time(part[3], part[4], seconds, micros, &v))
        return db_fail_state(db, "22008", DB_RANGE, ins->offset, "date/time field value out of range");
    local = db_temporal_part(DB_TIMESTAMP, v);
    if (ins->op == OP_MAKE_TIMESTAMP) {
        *out = local;
        return DB_OK;
    }
    named = NULL;
    zone = db_session_minutes_for(db, &local);
    if (ins->index == 7) {
        const char *text;
        size_t size;
        text = args[6].u.basic.text.data;
        size = args[6].u.basic.text.size;
        if (!db_zone_text(text, size, &zone) && !db_zone_name_text(db, text, size, &zone, &named)) {
            char message[160];
            sprintf(message, "time zone \"%.*s\" not recognized", (int)(size < 100 ? size : 100), text);
            return db_fail_state(db, "22023", DB_RANGE, ins->offset, message);
        }
        if (named) zone = db_zone_minutes_for(db, named, &local);
    }
    {
        db_status_t status;
        status = db_zone_from_local(db, &local, zone, ins->offset, &zoned);
        if (status != DB_OK) return status;
        return db_zone_shift(db, &zoned, db_session_minutes_at(db, &zoned), ins->offset, out);
    }
}

/* A function of an infinite date or timestamp, as PostgreSQL has it: 1
 * when answered (NULL fields, infinity truncated, binned or moved, an
 * age's error), 0 when the function reads it as it reads others. */
static int infinite_function(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out,
                             db_status_t *status)
{
    const db_value_t *when;
    size_t i;
    when = NULL;
    for (i = 0; i < ins->index && i < 3 && !when; i++)
        if (db_infinite(&args[i])) when = &args[i];
    if (!when) return 0;
    *status = DB_OK;
    switch (ins->op) {
    case OP_DATE_TRUNC: case OP_DATE_BIN: case OP_TIME_BUCKET: case OP_TIMESTAMPADD: case OP_ADD_MONTHS:
        /* Infinity truncated, binned or moved is itself. */
        *out = *when;
        if (ins->result_type == DB_TIMESTAMP_TZ && out->type != DB_TIMESTAMP_TZ) out->type = DB_TIMESTAMP_TZ;
        else if (ins->result_type == DB_TIMESTAMP && out->type == DB_DATE) out->type = DB_TIMESTAMP;
        return 1;
    case OP_AGE: case OP_TIMESTAMPDIFF: case OP_MONTHS_BETWEEN: case OP_DATEDIFF:
        *status = db_fail_state(db, "22008", DB_RANGE, ins->offset, "interval out of range");
        return 1;
    case OP_AT_ZONE:
        return 0;
    default:
        if ((ins->op >= OP_YEAR && ins->op <= OP_EPOCH) || ins->op == OP_TZ_HOUR || ins->op == OP_TZ_MINUTE ||
            ins->op == OP_TZ_SECONDS || ins->op == OP_JULIAN || ins->op == OP_LAST_DAY ||
            ins->op == OP_DAYS_IN_MONTH || ins->op == OP_LEAP_YEAR) {
            /* No field of infinity: NULL (PostgreSQL gives the years and
             * the epoch as infinite numbers, which a DECIMAL here is not). */
            db_value_clear(out);
            return 1;
        }
        return 0;
    }
}

db_status_t db_temporal_function(db_t *db, const db_instruction_t *ins,
                                 const db_value_t *args, db_value_t *out)
{
    db_temporal_t v;
    db_status_t status;
    memset(&v,0,sizeof(v));
    if (infinite_function(db, ins, args, out, &status)) return status;
    if (ins->op == OP_LAST_DAY || ins->op == OP_DAYS_IN_MONTH || ins->op == OP_LEAP_YEAR) {
        long y,m,d,last;
        decode_date(args->u.temporal.day,&y,&m,&d);
        last = month_days(y,(int)m);
        if (ins->op==OP_LAST_DAY) {
            v.day=args->u.temporal.day+last-d;
            *out=db_temporal_part(DB_DATE,v);
        } else {
            out->type=ins->op==OP_LEAP_YEAR ? DB_BOOLEAN : DB_INTEGER;
            out->u.basic.integer=ins->op==OP_LEAP_YEAR ? month_days(y,2)==29 : last;
        }
        return DB_OK;
    }
    if (ins->op == OP_JUSTIFY_HOURS) return db_pgi_justify_hours(db, args, ins->offset, out);
    if (ins->op == OP_JUSTIFY_DAYS) return db_pgi_justify_days(db, args, ins->offset, out);
    if (ins->op == OP_JUSTIFY_INTERVAL) return db_pgi_justify_interval(db, args, ins->offset, out);
    if (ins->op == OP_AGE) {
        /* A timestamptz as its local datetime in the session's zone. */
        db_value_t local[2];
        int k;
        for (k = 0; k < 2; k++) {
            local[k] = args[k];
            if (db_has_zone(args[k].type)) {
                local[k] = db_zone_reading(db, &args[k]);
                local[k] = db_zone_local(&local[k]);
            }
        }
        return db_pgi_age(db, &local[0], &local[1], ins->offset, out);
    }
    if (ins->op == OP_MAKE_INTERVAL) {
        long part[6];
        int k;
        for (k = 0; k < 6; k++) {
            if (args[k].type == DB_INTEGER) part[k] = args[k].u.basic.integer;
            else {
                double d;
                d = db_to_double(&args[k]);
                if (d > 2147483647.0 || d < -2147483648.0)
                    return db_fail_state(db, "22003", DB_RANGE, ins->offset, "integer out of range");
                part[k] = (long)d;
            }
        }
        return db_pgi_make(db, part[0], part[1], part[2], part[3], part[4], part[5], db_to_double(&args[6]),
                           ins->offset, out);
    }
    if (ins->op == OP_TIMESTAMPADD) return timestamp_add(db,ins,args,out);
    if (ins->op == OP_DATE_BIN || ins->op == OP_TIME_BUCKET) return bin_datetime(db, ins, args, out);
    if (ins->op == OP_ADD_MONTHS) return add_months(db, ins, args, out);
    if (ins->op == OP_MONTHS_BETWEEN) {
        months_between(args, out);
        return DB_OK;
    }
    if (ins->op == OP_DATEDIFF) {
        datediff((db_time_unit_t)ins->value.u.basic.integer, args, out);
        return DB_OK;
    }
    if (ins->op == OP_TIMESTAMPDIFF) {
        timestamp_diff((db_time_unit_t)ins->value.u.basic.integer,args,out);
        return DB_OK;
    }
    if (ins->op == OP_MAKE_DATE) {
        if (!encode_date(args[0].u.basic.integer,args[1].u.basic.integer,args[2].u.basic.integer,&v.day))
            return db_fail(db,DB_RANGE,ins->offset,"invalid MAKE_DATE components");
        *out = db_temporal_part(DB_DATE,v);
    } else if (ins->op == OP_MAKE_TIME) {
        long seconds, micros;
        seconds = args[2].u.basic.integer;
        micros = ins->index == 4 ? args[3].u.basic.integer : 0;
        if (ins->index == 3 && args[2].type != DB_INTEGER && args[2].type != DB_BIGINT &&
            !fraction_seconds(&args[2], &seconds, &micros))
            return db_fail(db,DB_RANGE,ins->offset,"invalid MAKE_TIME components");
        if (!encode_time(args[0].u.basic.integer,args[1].u.basic.integer,seconds,micros,&v))
            return db_fail(db,DB_RANGE,ins->offset,"invalid MAKE_TIME components");
        *out = db_temporal_part(DB_TIME,v);
    } else if (ins->op == OP_MAKE_TIMESTAMP && ins->index == 6) return make_timestamp(db, ins, args, out);
    else if (ins->op == OP_MAKE_TIMESTAMPTZ) return make_timestamp(db, ins, args, out);
    else if (ins->op == OP_MAKE_TIMESTAMP)
        return db_temporal_arithmetic(db,OP_ADD,args,args+1,ins->offset,out);
    else if (ins->op == OP_DATE_TRUNC && args[1].type == DB_INTERVAL)
        return db_pgi_trunc(db, args[0].u.basic.text.data, args[0].u.basic.text.size, &args[1], ins->offset, out);
    else if (ins->op == OP_DATE_TRUNC && args[1].type == DB_DATE) {
        /* PostgreSQL truncates a date as the timestamptz of its midnight
         * in the session's zone. */
        db_value_t part[2], local;
        db_status_t status;
        part[0] = args[0];
        local = args[1];
        local.type = DB_TIMESTAMP;
        local.u.temporal.second = local.u.temporal.microsecond = 0;
        status = db_zone_from_local(db, &local, db_session_minutes_for(db, &local), ins->offset, &part[1]);
        if (status != DB_OK) return status;
        return truncate_value(db, ins->offset, part, out);
    } else if (ins->op == OP_DATE_TRUNC) return truncate_value(db,ins->offset,args,out);
    else if (args->type == DB_INTERVAL) return db_pgi_extract(db,ins->op,args,ins->offset,out);
    else if (db_is_interval(args->type)) return db_interval_extract(db,ins->op,args,ins->offset,out);
    else if (ins->op == OP_TZ_HOUR || ins->op == OP_TZ_MINUTE || ins->op == OP_TZ_SECONDS) {
        /* The displacement's hours and minutes carry its sign (the
         * session's, read as PostgreSQL reads timestamptz). */
        long zone;
        zone = db_zone_reading(db, args).zone;
        out->type = DB_INTEGER;
        out->u.basic.integer = ins->op == OP_TZ_SECONDS ? zone * 60 :
                               ins->op == OP_TZ_HOUR ? (zone < 0 ? -(-zone / 60) : zone / 60) :
                               (zone < 0 ? -(-zone % 60) : zone % 60);
    } else if (ins->op == OP_AT_ZONE) return at_zone(db, ins, args, out);
    else if (ins->op == OP_EPOCH && db_has_zone(args->type)) {
        /* The instant: seconds since 1970-01-01 00:00:00 UTC. */
        db_value_t utc;
        utc = *args;
        utc.type = db_zoneless(args->type);
        return epoch_seconds(db,&utc,ins->offset,out);
    }
    else if (ins->op == OP_EPOCH) return epoch_seconds(db,args,ins->offset,out);
    else if (ins->op == OP_JULIAN) return julian_day(db, args, ins->offset, out);
    else if (db_has_zone(args->type)) {
        db_value_t shown, local;
        shown = db_zone_reading(db, args);
        local = db_zone_local(&shown);
        extract_field(ins->op,&local.u.temporal,out);
    }
    else extract_field(ins->op,&args->u.temporal,out);
    return DB_OK;
}
