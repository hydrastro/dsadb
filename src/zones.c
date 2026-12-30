/* Named time zones: the IANA tz database's TZif files (RFC 8536), read as
 * PostgreSQL reads them.
 *
 * SET TIME ZONE 'Europe/Rome', AT TIME ZONE 'America/New_York' and
 * literals such as '2024-07-01 12:00 Asia/Tokyo' name a zone; its file is
 * found under $TZDIR, DSADB_TZDIR (a build's choice), /usr/share/zoneinfo,
 * /usr/lib/zoneinfo, /usr/share/lib/zoneinfo or /etc/zoneinfo, the name
 * matched without regard to case as PostgreSQL matches it, and kept for
 * the database's life. A name that is no file may be a POSIX TZ string
 * ('EST5EDT,M3.2.0,M11.1.0', '<+0330>-3:30').
 *
 * A zone is its transitions (UTC instants, each with the displacement
 * after it), the displacement before the first, and the POSIX TZ rule of
 * the file's footer for instants past the last transition: slim files
 * stop at the last change of rules and leave every later year to it.
 *
 * Two questions are asked of a zone: the displacement at a UTC instant,
 * and the displacement of a local time. A local time in a gap (spring
 * forward) or an overlap (fall back) has two candidates; as PostgreSQL's
 * DetermineTimeZoneOffset, the one before a gap and the one after an
 * overlap, which is the smaller displacement in both.
 *
 * Seconds are counted in doubles, exact for every instant of years 0001
 * to 9999 (C89 has no 64-bit integer to count them in). */
#define _POSIX_C_SOURCE 200809L
#include "internal.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DSADB_TZDIR
#define DSADB_TZDIR ""
#endif

#define ZONE_NAME 256
#define ZONE_ABBREVIATION 16
#define ZONE_FILE_LIMIT (1L << 20)
#define ZONE_TRANSITIONS 100000UL

typedef struct rule_date {
    int kind;                       /* 'J' (1-365, no 29 February), 'N' (0-365) or 'M' (month.week.day). */
    int month, week, wday, n;
    long time;                      /* Seconds after local midnight; may pass a day either way. */
} rule_date_t;

typedef struct zone_rule {
    long std_off, dst_off;          /* Seconds east of UTC. */
    int dst;
    rule_date_t start, end;         /* Daylight time begins (local standard time) and ends (local daylight time). */
    char std_name[ZONE_ABBREVIATION], dst_name[ZONE_ABBREVIATION];   /* "CET", "CEST"; perhaps "". */
} zone_rule_t;

struct db_zone {
    struct db_zone *next;
    char name[ZONE_NAME];
    size_t count;
    double *at;                     /* Transitions, UTC seconds since 1970, ascending. */
    long *after;                    /* The displacement after each. */
    long first;                     /* Before the first: time type 0. */
    int has_rule;
    zone_rule_t rule;
    char *names;                    /* The file's abbreviations ("LMT", "CET"), each ended by '\0'. */
    unsigned char *named;           /* Each transition's abbreviation: where in names it starts. */
    unsigned char first_named;
    int lenient;                    /* A POSIX TZ string only PostgreSQL's reading takes ('-05:30'). */
};

/* ---- the calendar (proleptic Gregorian, days since 1970-01-01) -------- */

static long days_from_civil(long y, long m, long d)
{
    long era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static long year_of_days(long z)
{
    long era, doe, yoe, y, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    return y + (mp >= 10);
}

static int leap_year(long y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static long month_length(long y, int m)
{
    static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return m == 2 && leap_year(y) ? 29 : days[m - 1];
}

static long day_of(double seconds)
{
    double days;
    days = seconds / 86400.0;
    return (long)(days >= 0 || days == (double)(long)days ? days : days - 1);
}

/* ---- POSIX TZ strings ------------------------------------------------- */

static int digit(char c)
{
    return c >= '0' && c <= '9';
}

static int letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* A zone's abbreviation: three or more letters, or anything in <...>,
 * copied to name (its first ZONE_ABBREVIATION - 1 bytes). PostgreSQL
 * takes fewer letters too, or none ('-05:30'): lenient. */
static const char *rule_name(const char *p, char *name, int lenient)
{
    const char *start, *end;
    size_t n;
    if (*p == '<') {
        for (start = ++p; *p && *p != '>'; p++)
            if (!letter(*p) && !digit(*p) && *p != '+' && *p != '-') return NULL;
        if (*p != '>') return NULL;
        end = p++;
    } else {
        for (start = p; letter(*p); p++) {}
        end = p;
        if (end - start < 3 && !lenient) return NULL;
    }
    n = (size_t)(end - start);
    if (n >= ZONE_ABBREVIATION) n = ZONE_ABBREVIATION - 1;
    memcpy(name, start, n);
    name[n] = '\0';
    return p;
}

/* [+|-]hh[:mm[:ss]] in seconds, hours up to max. */
static const char *rule_clock(const char *p, long *seconds, long max)
{
    long h, m, s;
    int sign;
    sign = 1;
    if (*p == '+' || *p == '-') sign = *p++ == '-' ? -1 : 1;
    if (!digit(*p)) return NULL;
    for (h = 0; digit(*p); p++)
        if ((h = h * 10 + (*p - '0')) > max) return NULL;
    m = s = 0;
    if (*p == ':') {
        if (!digit(p[1]) || !digit(p[2])) return NULL;
        m = (p[1] - '0') * 10 + (p[2] - '0');
        p += 3;
        if (*p == ':') {
            if (!digit(p[1]) || !digit(p[2])) return NULL;
            s = (p[1] - '0') * 10 + (p[2] - '0');
            p += 3;
        }
        if (m > 59 || s > 59) return NULL;
    }
    *seconds = sign * (h * 3600 + m * 60 + s);
    return p;
}

static const char *rule_number(const char *p, int *n, int lo, int hi)
{
    long v;
    if (!digit(*p)) return NULL;
    for (v = 0; digit(*p); p++)
        if ((v = v * 10 + (*p - '0')) > hi) return NULL;
    if (v < lo) return NULL;
    *n = (int)v;
    return p;
}

static const char *rule_date(const char *p, rule_date_t *d)
{
    memset(d, 0, sizeof(*d));
    if (*p == 'J') {
        d->kind = 'J';
        p = rule_number(p + 1, &d->n, 1, 365);
    } else if (*p == 'M') {
        d->kind = 'M';
        p = rule_number(p + 1, &d->month, 1, 12);
        if (p && *p == '.') p = rule_number(p + 1, &d->week, 1, 5);
        else p = NULL;
        if (p && *p == '.') p = rule_number(p + 1, &d->wday, 0, 6);
        else p = NULL;
    } else {
        d->kind = 'N';
        p = rule_number(p, &d->n, 0, 365);
    }
    if (!p) return NULL;
    d->time = 7200;
    if (*p == '/') p = rule_clock(p + 1, &d->time, 167);
    return p;
}

/* std offset [dst [offset] [,start[/time],end[/time]]]: offsets are hours
 * west of UTC, as POSIX writes them; std may be empty when lenient. */
static int rule_parse(const char *text, size_t size, zone_rule_t *r, int lenient)
{
    char buffer[128];
    const char *p;
    long west;
    if (!size || size >= sizeof(buffer) || memchr(text, '\0', size)) return 0;
    memcpy(buffer, text, size);
    buffer[size] = '\0';
    memset(r, 0, sizeof(*r));
    p = rule_name(buffer, r->std_name, lenient);
    if (p) p = rule_clock(p, &west, 24);
    if (!p) return 0;
    r->std_off = -west;
    if (!*p) return 1;
    p = rule_name(p, r->dst_name, 0);
    if (!p) return 0;
    r->dst = 1;
    r->dst_off = r->std_off + 3600;
    if (*p && *p != ',') {
        p = rule_clock(p, &west, 24);
        if (!p) return 0;
        r->dst_off = -west;
    }
    if (!*p) {
        /* No rule: the United States', as POSIX implementations assume. */
        (void)rule_date("M3.2.0", &r->start);
        (void)rule_date("M11.1.0", &r->end);
        return 1;
    }
    if (*p != ',') return 0;
    p = rule_date(p + 1, &r->start);
    if (!p || *p != ',') return 0;
    p = rule_date(p + 1, &r->end);
    return p && !*p;
}

/* When a rule's date falls in year y: local seconds since 1970. */
static double rule_when(const rule_date_t *d, long y)
{
    long day;
    if (d->kind == 'J') day = days_from_civil(y, 1, 1) + d->n - 1 + (leap_year(y) && d->n >= 60);
    else if (d->kind == 'N') day = days_from_civil(y, 1, 1) + d->n;
    else {
        long first, wday;
        first = days_from_civil(y, d->month, 1);
        wday = ((first % 7) + 7 + 4) % 7;   /* 1970-01-01 was a Thursday; 0 is Sunday. */
        day = first + (d->wday - wday + 7) % 7 + 7L * (d->week - 1);
        while (day >= first + month_length(y, d->month)) day -= 7;
    }
    return (double)day * 86400.0 + (double)d->time;
}

/* Whether a rule keeps daylight time at the instant t. */
static int rule_daylight(const zone_rule_t *r, double t)
{
    double start, end;
    long y;
    if (!r->dst) return 0;
    y = year_of_days(day_of(t + (double)r->std_off));
    start = rule_when(&r->start, y) - (double)r->std_off;
    end = rule_when(&r->end, y) - (double)r->dst_off;
    if (start < end) return t >= start && t < end;
    /* The southern hemisphere's: daylight time over the new year. */
    return !(t >= end && t < start);
}

static long rule_offset(const zone_rule_t *r, double t)
{
    return rule_daylight(r, t) ? r->dst_off : r->std_off;
}

/* ---- TZif ------------------------------------------------------------- */

static unsigned long be32(const unsigned char *p)
{
    return (unsigned long)p[0] << 24 | (unsigned long)p[1] << 16 | (unsigned long)p[2] << 8 | p[3];
}

static long be32_signed(const unsigned char *p)
{
    unsigned long v;
    v = be32(p);
    return v >= 0x80000000UL ? -(long)(0xFFFFFFFFUL - v) - 1 : (long)v;
}

static double be64(const unsigned char *p)
{
    return (double)be32_signed(p) * 4294967296.0 + (double)be32(p + 4);
}

/* Where a time type's abbreviation starts among the file's charcnt bytes
 * of them: its index, or charcnt (the empty one) past them. */
static unsigned char type_name(const unsigned char *type, unsigned long charcnt)
{
    return type[5] < charcnt ? type[5] : (unsigned char)(charcnt < 255 ? charcnt : 255);
}

static void zone_release(db_t *db, struct db_zone *z)
{
    db_free(db, z->at);
    db_free(db, z->after);
    db_free(db, z->named);
    db_free(db, z->names);
    z->at = NULL;
    z->after = NULL;
    z->named = NULL;
    z->names = NULL;
}

/* The zone of a TZif file's bytes; 0 when they are not one. */
static int tzif_parse(db_t *db, const unsigned char *data, size_t size, struct db_zone *z)
{
    unsigned long counts[6], isut, isstd, leap, timecnt, typecnt, charcnt;
    const unsigned char *p, *end;
    size_t width, block, i;
    long *types;
    int version;
    if (size < 44 || memcmp(data, "TZif", 4)) return 0;
    version = data[4];
    p = data;
    end = data + size;
    width = 4;
    for (;;) {
        for (i = 0; i < 6; i++) counts[i] = be32(p + 20 + 4 * i);
        isut = counts[0];
        isstd = counts[1];
        leap = counts[2];
        timecnt = counts[3];
        typecnt = counts[4];
        charcnt = counts[5];
        if (typecnt < 1 || typecnt > 256 || timecnt > ZONE_TRANSITIONS || charcnt > 65536 || leap > 65536 ||
            (isut && isut != typecnt) || (isstd && isstd != typecnt))
            return 0;
        block = timecnt * width + timecnt + typecnt * 6 + charcnt + leap * (width + 4) + isstd + isut;
        if ((size_t)(end - p) < 44 + block) return 0;
        /* Version 2 and later repeat the data with 64-bit times: those. */
        if (width == 4 && version >= '2') {
            p += 44 + block;
            if ((size_t)(end - p) < 44 || memcmp(p, "TZif", 4)) return 0;
            width = 8;
            continue;
        }
        break;
    }
    p += 44;
    z->count = timecnt;
    z->at = timecnt ? (double *)db_alloc(db, timecnt * sizeof(double)) : NULL;
    z->after = timecnt ? (long *)db_alloc(db, timecnt * sizeof(long)) : NULL;
    z->named = timecnt ? (unsigned char *)db_alloc(db, timecnt) : NULL;
    z->names = (char *)db_alloc(db, charcnt + 1);
    types = (long *)db_alloc(db, typecnt * sizeof(long));
    if ((timecnt && (!z->at || !z->after || !z->named)) || !z->names || !types) {
        zone_release(db, z);
        db_free(db, types);
        return -1;
    }
    /* The abbreviations, each found by its type's index, past the last
     * read as the empty one at the end. */
    memcpy(z->names, p + timecnt * width + timecnt + typecnt * 6, charcnt);
    z->names[charcnt] = '\0';
    for (i = 0; i < typecnt; i++) types[i] = be32_signed(p + timecnt * width + timecnt + 6 * i);
    for (i = 0; i < timecnt; i++) {
        unsigned char type;
        z->at[i] = width == 8 ? be64(p + 8 * i) : (double)be32_signed(p + 4 * i);
        type = p[timecnt * width + i];
        if (type >= typecnt || (i && z->at[i] <= z->at[i - 1])) {
            db_free(db, types);
            return 0;
        }
        z->after[i] = types[type];
        z->named[i] = type_name(p + timecnt * width + timecnt + 6 * type, charcnt);
    }
    z->first = types[0];
    z->first_named = type_name(p + timecnt * width + timecnt, charcnt);
    db_free(db, types);
    p += block;
    /* The footer: a POSIX TZ string for the instants past the last. */
    if (width == 8 && p < end && *p == '\n') {
        const unsigned char *close;
        close = (const unsigned char *)memchr(p + 1, '\n', (size_t)(end - p - 1));
        if (close && close > p + 1)
            z->has_rule = rule_parse((const char *)p + 1, (size_t)(close - p - 1), &z->rule, 0);
    }
    return 1;
}

/* ---- finding a zone --------------------------------------------------- */

static int same_letters(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x, y;
        x = *a >= 'A' && *a <= 'Z' ? (char)(*a - 'A' + 'a') : *a;
        y = *b >= 'A' && *b <= 'Z' ? (char)(*b - 'A' + 'a') : *b;
        if (x != y) return 0;
    }
    return !*a && !*b;
}

/* A zone's name: letters, digits, _, -, + in components between slashes,
 * none of them . or .. and none empty. */
static int good_name(const char *name, size_t size)
{
    size_t i, part;
    if (!size || size >= ZONE_NAME - 1) return 0;
    for (i = part = 0; i < size; i++) {
        char c;
        c = name[i];
        if (c == '/') {
            if (!part) return 0;
            part = 0;
            continue;
        }
        if (!letter(c) && !digit(c) && c != '_' && c != '-' && c != '+' && c != '.') return 0;
        if (c == '.' && (!part || name[i - 1] == '.')) return 0;
        part++;
    }
    return part > 0 && name[0] != '.';
}

/* name under dir, its components matched without regard to case: the
 * file's path, and the name as found there, written to path and found. */
static FILE *open_zone(const char *dir, const char *name, char *path, size_t room, char *found)
{
    FILE *f;
    const char *part;
    size_t used, dn, nn;
    dn = strlen(dir);
    nn = strlen(name);
    if (dn + nn + 2 > room) return NULL;
    memcpy(path, dir, dn);
    path[dn] = '/';
    memcpy(path + dn + 1, name, nn + 1);
    f = fopen(path, "rb");
    if (f) {
        strcpy(found, name);
        return f;
    }
    memcpy(path, dir, dn + 1);
    used = dn;
    found[0] = '\0';
    for (part = name; *part;) {
        char wanted[ZONE_NAME];
        const char *slash;
        size_t n;
        DIR *d;
        struct dirent *e;
        int hit;
        slash = strchr(part, '/');
        n = slash ? (size_t)(slash - part) : strlen(part);
        memcpy(wanted, part, n);
        wanted[n] = '\0';
        d = opendir(path);
        if (!d) return NULL;
        hit = 0;
        while ((e = readdir(d)) != NULL) {
            size_t en, fn;
            en = strlen(e->d_name);
            fn = strlen(found);
            if (!same_letters(e->d_name, wanted) || used + 2 + en > room || fn + 2 + en > ZONE_NAME) continue;
            path[used] = '/';
            memcpy(path + used + 1, e->d_name, en + 1);
            used += 1 + en;
            if (fn) found[fn++] = '/';
            memcpy(found + fn, e->d_name, en + 1);
            hit = 1;
            break;
        }
        closedir(d);
        if (!hit) return NULL;
        part += n;
        if (*part == '/') part++;
    }
    return fopen(path, "rb");
}

static int load_file(db_t *db, FILE *f, struct db_zone *z)
{
    unsigned char *data;
    size_t size;
    int ok;
    data = (unsigned char *)malloc(ZONE_FILE_LIMIT);
    if (!data) return -1;
    size = fread(data, 1, ZONE_FILE_LIMIT, f);
    ok = size < (size_t)ZONE_FILE_LIMIT ? tzif_parse(db, data, size, z) : 0;
    free(data);
    return ok;
}

/* A zone by its name: a file's, or a POSIX TZ string (lenient: one
 * whose abbreviation is empty or short, as PostgreSQL takes them). */
static const db_zone_t *zone_find(db_t *db, const char *name, size_t size, int lenient)
{
    struct db_zone *z;
    const char *dirs[7];
    char wanted[ZONE_NAME], found[ZONE_NAME], path[1024];
    size_t k, n;
    zone_rule_t rule;
    int loaded;
    if (!good_name(name, size) && !rule_parse(name, size, &rule, lenient)) return NULL;
    if (size >= ZONE_NAME) return NULL;
    memcpy(wanted, name, size);
    wanted[size] = '\0';
    for (z = db->zones; z; z = z->next)
        if (same_letters(z->name, wanted) && (lenient || !z->lenient)) return z;
    z = (struct db_zone *)db_alloc(db, sizeof(*z));
    if (!z) return NULL;
    memset(z, 0, sizeof(*z));
    loaded = 0;
    if (good_name(name, size)) {
        n = 0;
        dirs[n++] = getenv("TZDIR");
        dirs[n++] = DSADB_TZDIR;
        dirs[n++] = "/usr/share/zoneinfo";
        dirs[n++] = "/usr/lib/zoneinfo";
        dirs[n++] = "/usr/share/lib/zoneinfo";
        dirs[n++] = "/etc/zoneinfo";
        for (k = 0; k < n && !loaded; k++) {
            FILE *f;
            if (!dirs[k] || dirs[k][0] != '/') continue;
            f = open_zone(dirs[k], wanted, path, sizeof(path), found);
            if (!f) continue;
            loaded = load_file(db, f, z);
            fclose(f);
            if (loaded <= 0) zone_release(db, z);
            if (loaded < 0) {
                db_free(db, z);
                return NULL;
            }
            if (loaded) strcpy(z->name, found);
        }
    }
    if (!loaded && rule_parse(name, size, &z->rule, lenient)) {
        z->has_rule = 1;
        z->first = z->rule.std_off;
        z->lenient = !rule_parse(name, size, &rule, 0);
        strcpy(z->name, wanted);
        loaded = 1;
    }
    if (!loaded) {
        db_free(db, z);
        return NULL;
    }
    z->next = db->zones;
    db->zones = z;
    return z;
}

const db_zone_t *db_zone_find(db_t *db, const char *name, size_t size)
{
    return zone_find(db, name, size, 0);
}

/* Time zone abbreviations as PostgreSQL's default set reads them: each a
 * fixed displacement in minutes east of UTC, daylight saving time's
 * included (CEST is +02:00 all year). Where one names several zones,
 * PostgreSQL's choice: CST is America's central, IST Israel's, BST
 * British summer time. Sorted, for the search. */
static const struct { const char *name; int minutes; } abbreviations[] = {
    {"ACDT", 630}, {"ACST", 570}, {"ADT", -180}, {"AEDT", 660}, {"AEST", 600}, {"AKDT", -480}, {"AKST", -540},
    {"AMT", -240}, {"ART", -180}, {"AST", -240}, {"AWST", 480}, {"BOT", -240}, {"BRT", -180}, {"BST", 60},
    {"CCT", 480}, {"CDT", -300}, {"CEST", 120}, {"CET", 60}, {"CETDST", 120}, {"COT", -300}, {"CST", -360},
    {"EAT", 180}, {"EDT", -240}, {"EEST", 180}, {"EET", 120}, {"EETDST", 180}, {"EST", -300}, {"GMT", 0},
    {"HKT", 480}, {"HST", -600}, {"ICT", 420}, {"IDT", 180}, {"IST", 120}, {"JST", 540}, {"KST", 540},
    {"MDT", -360}, {"MEST", 120}, {"MESZ", 120}, {"MET", 60}, {"MEZ", 60}, {"MSD", 240}, {"MSK", 180},
    {"MST", -420}, {"MYT", 480}, {"NDT", -150}, {"NPT", 345}, {"NST", -210}, {"NZDT", 780}, {"NZST", 720},
    {"PDT", -420}, {"PET", -300}, {"PHT", 480}, {"PKT", 300}, {"PST", -480}, {"PYT", -180}, {"SAST", 120},
    {"SGT", 480}, {"UT", 0}, {"UTC", 0}, {"UYT", -180}, {"VET", -240}, {"WAT", 60}, {"WET", 0}, {"Z", 0},
    {"ZULU", 0}
};

int db_abbreviation_minutes(const char *text, size_t size, int *minutes)
{
    char word[8];
    size_t i, lo, hi;
    if (!size || size >= sizeof(word)) return 0;
    for (i = 0; i < size; i++) {
        char c;
        c = text[i];
        word[i] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
    }
    word[size] = '\0';
    lo = 0;
    hi = sizeof(abbreviations) / sizeof(abbreviations[0]);
    while (lo < hi) {
        size_t mid;
        int c;
        mid = lo + (hi - lo) / 2;
        c = strcmp(abbreviations[mid].name, word);
        if (!c) {
            *minutes = abbreviations[mid].minutes;
            return 1;
        }
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

/* A zone's name read as PostgreSQL reads one: a POSIX TZ string's
 * abbreviation may be short or empty, so '-05:30' is five and a half
 * hours east of Greenwich. */
const db_zone_t *db_zone_find_lenient(db_t *db, const char *name, size_t size)
{
    return zone_find(db, name, size, 1);
}

const char *db_zone_name(const db_zone_t *z)
{
    return z->name;
}

void db_zones_close(db_t *db)
{
    struct db_zone *z;
    while ((z = db->zones) != NULL) {
        db->zones = z->next;
        zone_release(db, z);
        db_free(db, z);
    }
}

/* ---- displacements ---------------------------------------------------- */

/* Seconds east of UTC at the instant t (UTC seconds since 1970). */
static long offset_at(const struct db_zone *z, double t)
{
    size_t lo, hi;
    if (!z->count || t < z->at[0]) return z->count || !z->has_rule ? z->first : rule_offset(&z->rule, t);
    if (t >= z->at[z->count - 1]) return z->has_rule ? rule_offset(&z->rule, t) : z->after[z->count - 1];
    /* The last transition at or before t. */
    lo = 0;
    hi = z->count - 1;
    while (lo + 1 < hi) {
        size_t mid;
        mid = lo + (hi - lo) / 2;
        if (z->at[mid] <= t) lo = mid;
        else hi = mid;
    }
    return z->after[lo];
}

/* The abbreviation in use at the instant t ("CET", "CEST", "LMT"); ""
 * for none. */
const char *db_zone_abbreviation(const db_zone_t *z, double t)
{
    size_t lo, hi;
    if (!z->count || t < z->at[0]) {
        if (!z->count && z->has_rule) return rule_daylight(&z->rule, t) ? z->rule.dst_name : z->rule.std_name;
        return z->names ? z->names + z->first_named : "";
    }
    if (t >= z->at[z->count - 1]) {
        if (z->has_rule) return rule_daylight(&z->rule, t) ? z->rule.dst_name : z->rule.std_name;
        return z->names + z->named[z->count - 1];
    }
    lo = 0;
    hi = z->count - 1;
    while (lo + 1 < hi) {
        size_t mid;
        mid = lo + (hi - lo) / 2;
        if (z->at[mid] <= t) lo = mid;
        else hi = mid;
    }
    return z->names + z->named[lo];
}

/* The first change of displacement after t, if there is one. */
static int next_boundary(const struct db_zone *z, double t, double *boundary)
{
    if (z->count && t < z->at[z->count - 1]) {
        size_t lo, hi;
        if (t < z->at[0]) {
            *boundary = z->at[0];
            return 1;
        }
        lo = 0;
        hi = z->count - 1;
        while (lo + 1 < hi) {
            size_t mid;
            mid = lo + (hi - lo) / 2;
            if (z->at[mid] <= t) lo = mid;
            else hi = mid;
        }
        *boundary = z->at[hi];
        return 1;
    }
    if (z->has_rule && z->rule.dst) {
        double best, when;
        long y, k;
        int any;
        y = year_of_days(day_of(t + (double)z->rule.std_off));
        any = 0;
        best = 0;
        for (k = y - 1; k <= y + 1; k++) {
            when = rule_when(&z->rule.start, k) - (double)z->rule.std_off;
            if (when > t && (!any || when < best)) best = when, any = 1;
            when = rule_when(&z->rule.end, k) - (double)z->rule.dst_off;
            if (when > t && (!any || when < best)) best = when, any = 1;
        }
        if (any) *boundary = best;
        return any;
    }
    return 0;
}

long db_zone_utc_offset(const db_zone_t *z, double utc)
{
    return offset_at(z, utc);
}

/* A local time's displacement (local: its seconds since 1970 as if UTC):
 * PostgreSQL's choice in a gap or an overlap, the smaller of the two. */
long db_zone_local_offset(const db_zone_t *z, double local)
{
    double t, boundary, before_time, after_time;
    long before, after;
    t = local - 86400.0;
    before = offset_at(z, t);
    if (!next_boundary(z, t, &boundary)) return before;
    after = offset_at(z, boundary);
    before_time = local - (double)before;
    after_time = local - (double)after;
    if (before_time < boundary && after_time < boundary) return before;
    if (before_time >= boundary && after_time >= boundary) return after;
    return before < after ? before : after;
}
