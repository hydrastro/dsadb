/* BSON and the Document API's JSON (bson.h): MongoDB's wire protocol
 * reads its commands and writes its replies in BSON, and the documents
 * are kept as JSON with Extended JSON's wrappers for the types JSON has
 * not. Integers are read and written in two's complement through
 * unsigned long, which holds 64 bits on the platforms the server runs. */
#include "bson.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BSON_DEPTH 100

void db_bson_put(db_bson_out_t *out, const void *data, size_t n)
{
    if (out->failed) return;
    if (out->used + n + 1 > out->size) {
        size_t size;
        unsigned char *grown;
        size = out->size ? out->size : 256;
        while (out->used + n + 1 > size) size *= 2;
        grown = (unsigned char *)realloc(out->data, size);
        if (!grown) {
            out->failed = 1;
            return;
        }
        out->data = grown;
        out->size = size;
    }
    memcpy(out->data + out->used, data, n);
    out->used += n;
}

void db_bson_free(db_bson_out_t *out)
{
    free(out->data);
    out->data = NULL;
    out->used = out->size = 0;
    out->failed = 0;
}

static void put_text(db_bson_out_t *out, const char *s)
{
    db_bson_put(out, s, strlen(s));
}

static void put_byte(db_bson_out_t *out, int c)
{
    unsigned char b;
    b = (unsigned char)c;
    db_bson_put(out, &b, 1);
}

static void put_le(db_bson_out_t *out, unsigned long v, int bytes)
{
    unsigned char b[8];
    int i;
    for (i = 0; i < bytes; i++) {
        b[i] = (unsigned char)(v & 0xFF);
        v >>= 8;
    }
    db_bson_put(out, b, (size_t)bytes);
}

static unsigned long get_le(const unsigned char *p, int bytes)
{
    unsigned long v;
    int i;
    for (v = 0, i = bytes - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

/* A signed 32- or 64-bit value read as unsigned. */
static long signed_of(unsigned long v, int bits)
{
    if (bits == 32) {
        v &= 0xFFFFFFFFUL;
        if (v & 0x80000000UL) return -(long)((~v & 0xFFFFFFFFUL) + 1);
        return (long)v;
    }
    if (v & (1UL << (sizeof(unsigned long) * 8 - 1))) return -(long)(~v) - 1;
    return (long)v;
}

/* ---- JSON text -------------------------------------------------------- */

static void put_string(db_bson_out_t *out, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    put_byte(out, '"');
    for (i = 0; i < n; i++) {
        unsigned char c;
        c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            put_byte(out, '\\');
            put_byte(out, c);
        } else if (c < 0x20) {
            char esc[7];
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = hex[c >> 4];
            esc[5] = hex[c & 15];
            db_bson_put(out, esc, 6);
        } else put_byte(out, c);
    }
    put_byte(out, '"');
}

static void put_long(db_bson_out_t *out, long v)
{
    char text[32];
    sprintf(text, "%ld", v);
    put_text(out, text);
}

static void put_double(db_bson_out_t *out, double d)
{
    char text[40];
    size_t i;
    if (d != d || d > 1.7976931348623157e308 || d < -1.7976931348623157e308) {
        put_text(out, "{\"$numberDouble\":\"");
        put_text(out, d != d ? "NaN" : d > 0 ? "Infinity" : "-Infinity");
        put_text(out, "\"}");
        return;
    }
    if (d == (double)(long)d && d < 1e15 && d > -1e15) sprintf(text, "%.1f", d);
    else {
        /* The shortest spelling that reads back the same. */
        int digits;
        sprintf(text, "%.17g", d);
        for (digits = 1; digits < 17; digits++) {
            char shorter[40];
            sprintf(shorter, "%.*g", digits, d);
            if (strtod(shorter, NULL) == d) {
                strcpy(text, shorter);
                break;
            }
        }
    }
    for (i = 0; text[i]; i++)
        if (text[i] == '.' || text[i] == 'e' || text[i] == 'E') break;
    put_text(out, text);
    if (!text[i]) put_text(out, ".0");
}

/* ---- dates ------------------------------------------------------------- */

/* Days since 1970-01-01 of a civil date, and back (Howard Hinnant's). */
static long days_of(long y, long m, long d)
{
    long era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_of(long z, long *y, long *m, long *d)
{
    long era, doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    *y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y += *m <= 2;
}

static void put_date(db_bson_out_t *out, long ms)
{
    long days, rest, y, m, d;
    char text[64];
    days = ms / 86400000L;
    rest = ms % 86400000L;
    if (rest < 0) {
        rest += 86400000L;
        days--;
    }
    civil_of(days, &y, &m, &d);
    if (y < 0 || y > 9999) {
        sprintf(text, "{\"$date\":{\"$numberLong\":\"%ld\"}}", ms);
        put_text(out, text);
        return;
    }
    sprintf(text, "{\"$date\":\"%04ld-%02ld-%02ldT%02ld:%02ld:%02ld.%03ldZ\"}", y, m, d, rest / 3600000L,
            rest / 60000L % 60, rest / 1000L % 60, rest % 1000);
    put_text(out, text);
}

static int digits_at(const char *s, size_t n, size_t at, size_t count, long *out)
{
    size_t i;
    long v;
    if (at + count > n) return 0;
    for (v = 0, i = at; i < at + count; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 1;
}

/* YYYY-MM-DD[THH:MM[:SS[.fff]]](Z|+HH:MM|-HH:MM|+HHMM), as milliseconds. */
static int date_of(const char *s, size_t n, long *ms)
{
    long y, m, d, h, mi, sec, frac, zh, zm;
    size_t at;
    int sign;
    h = mi = sec = frac = 0;
    if (!digits_at(s, n, 0, 4, &y) || n < 10 || s[4] != '-' || !digits_at(s, n, 5, 2, &m) || s[7] != '-' ||
        !digits_at(s, n, 8, 2, &d) || m < 1 || m > 12 || d < 1 || d > 31)
        return 0;
    at = 10;
    if (at < n && (s[at] == 'T' || s[at] == 't' || s[at] == ' ')) {
        if (!digits_at(s, n, at + 1, 2, &h) || at + 3 >= n || s[at + 3] != ':' || !digits_at(s, n, at + 4, 2, &mi))
            return 0;
        at += 6;
        if (at < n && s[at] == ':') {
            if (!digits_at(s, n, at + 1, 2, &sec)) return 0;
            at += 3;
            if (at < n && s[at] == '.') {
                size_t k;
                long scale;
                for (k = at + 1, scale = 100; k < n && s[k] >= '0' && s[k] <= '9'; k++) {
                    frac += (s[k] - '0') * scale;
                    scale /= 10;
                }
                if (k == at + 1) return 0;
                at = k;
            }
        }
    }
    zh = zm = 0;
    sign = 1;
    if (at < n && (s[at] == 'Z' || s[at] == 'z')) at++;
    else if (at < n && (s[at] == '+' || s[at] == '-')) {
        sign = s[at] == '-' ? -1 : 1;
        if (!digits_at(s, n, at + 1, 2, &zh)) return 0;
        at += 3;
        if (at < n && s[at] == ':') at++;
        if (!digits_at(s, n, at, 2, &zm)) return 0;
        at += 2;
    }
    if (at != n || h > 23 || mi > 59 || sec > 60) return 0;
    *ms = ((days_of(y, m, d) * 24 + h) * 60 + mi) * 60000L + sec * 1000L + frac - sign * (zh * 60 + zm) * 60000L;
    return 1;
}

/* ---- Decimal128 (IEEE 754-2008, the binary integer significand) ------- */

/* A 128-bit number in eight 16-bit limbs, least significant first. */
typedef struct wide {
    unsigned long limb[8];
} wide_t;

static int wide_zero(const wide_t *w)
{
    int i;
    for (i = 0; i < 8; i++)
        if (w->limb[i]) return 0;
    return 1;
}

static int wide_times10_plus(wide_t *w, unsigned long digit)
{
    unsigned long carry;
    int i;
    carry = digit;
    for (i = 0; i < 8; i++) {
        unsigned long v;
        v = w->limb[i] * 10 + carry;
        w->limb[i] = v & 0xFFFF;
        carry = v >> 16;
    }
    return carry == 0;
}

static unsigned long wide_divide10(wide_t *w)
{
    unsigned long rest;
    int i;
    for (rest = 0, i = 7; i >= 0; i--) {
        unsigned long v;
        v = (rest << 16) | w->limb[i];
        w->limb[i] = v / 10;
        rest = v % 10;
    }
    return rest;
}

void db_decimal128_text(const unsigned char *d, char *out)
{
    wide_t w;
    char digits[40];
    int i, n, sign;
    long exponent, adjusted;
    for (i = 0; i < 8; i++) w.limb[i] = (unsigned long)d[2 * i] | ((unsigned long)d[2 * i + 1] << 8);
    sign = (w.limb[7] >> 15) & 1;
    if (((w.limb[7] >> 10) & 0x1F) == 0x1F) {
        strcpy(out, "NaN");
        return;
    }
    if (((w.limb[7] >> 10) & 0x1F) == 0x1E) {
        strcpy(out, sign ? "-Infinity" : "Infinity");
        return;
    }
    if (((w.limb[7] >> 13) & 3) == 3) {
        /* A significand past the format's: zero, as the standard reads it. */
        exponent = (long)(((w.limb[7] & 0x1FFF) << 1) | (w.limb[6] >> 15)) - 6176;
        memset(&w, 0, sizeof(w));
    } else {
        exponent = (long)((w.limb[7] >> 1) & 0x3FFF) - 6176;
        w.limb[7] &= 1;
    }
    n = 0;
    if (wide_zero(&w)) digits[n++] = '0';
    while (!wide_zero(&w) && n < 39) digits[n++] = (char)('0' + wide_divide10(&w));
    /* digits are reversed: the least significant first. */
    adjusted = exponent + n - 1;
    i = 0;
    if (sign) out[i++] = '-';
    if (exponent <= 0 && adjusted >= -6) {
        long point;
        point = n + exponent;           /* Digits before the point. */
        if (point <= 0) {
            out[i++] = '0';
            if (exponent < 0) out[i++] = '.';
            for (; point < 0; point++) out[i++] = '0';
            while (n) out[i++] = digits[--n];
        } else {
            while (n) {
                out[i++] = digits[--n];
                if (--point == 0 && n) out[i++] = '.';
            }
        }
        out[i] = '\0';
        return;
    }
    out[i++] = digits[--n];
    if (n) out[i++] = '.';
    while (n) out[i++] = digits[--n];
    sprintf(out + i, "E%s%ld", adjusted >= 0 ? "+" : "", adjusted);
}

int db_decimal128_of(const char *s, size_t n, unsigned char *out)
{
    wide_t w;
    size_t at, digits;
    long exponent, more;
    int sign, seen, point, i;
    memset(&w, 0, sizeof(w));
    at = 0;
    sign = 0;
    if (at < n && (s[at] == '-' || s[at] == '+')) sign = s[at++] == '-';
    if (n - at == 3 && !strncmp(s + at, "NaN", 3)) {
        memset(out, 0, 16);
        out[15] = 0x7C;
        return 1;
    }
    if ((n - at == 8 && !strncmp(s + at, "Infinity", 8)) || (n - at == 3 && !strncmp(s + at, "Inf", 3))) {
        memset(out, 0, 16);
        out[15] = (unsigned char)(sign ? 0xF8 : 0x78);
        return 1;
    }
    exponent = 0;
    digits = 0;
    seen = point = 0;
    for (; at < n; at++) {
        if (s[at] == '.' && !point) {
            point = 1;
            continue;
        }
        if (s[at] < '0' || s[at] > '9') break;
        seen = 1;
        if (digits || s[at] != '0') {
            if (++digits > 34) return 0;
            if (!wide_times10_plus(&w, (unsigned long)(s[at] - '0'))) return 0;
        }
        if (point) exponent--;
    }
    if (!seen) return 0;
    if (at < n && (s[at] == 'e' || s[at] == 'E')) {
        int esign;
        at++;
        esign = 1;
        if (at < n && (s[at] == '-' || s[at] == '+')) esign = s[at++] == '-' ? -1 : 1;
        if (at == n) return 0;
        for (more = 0; at < n && s[at] >= '0' && s[at] <= '9'; at++) {
            more = more * 10 + (s[at] - '0');
            if (more > 100000) return 0;
        }
        exponent += esign * more;
    }
    if (at != n) return 0;
    if (exponent + 6176 < 0 || exponent + 6176 > 12287) return 0;
    w.limb[7] |= ((unsigned long)(exponent + 6176) & 0x3FFF) << 1;
    if (sign) w.limb[7] |= 0x8000;
    for (i = 0; i < 8; i++) {
        out[2 * i] = (unsigned char)(w.limb[i] & 0xFF);
        out[2 * i + 1] = (unsigned char)(w.limb[i] >> 8);
    }
    return 1;
}

/* ---- base64 ------------------------------------------------------------ */

static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void put_base64(db_bson_out_t *out, const unsigned char *p, size_t n)
{
    size_t i;
    for (i = 0; i + 2 < n; i += 3) {
        char q[4];
        q[0] = base64[p[i] >> 2];
        q[1] = base64[((p[i] & 3) << 4) | (p[i + 1] >> 4)];
        q[2] = base64[((p[i + 1] & 15) << 2) | (p[i + 2] >> 6)];
        q[3] = base64[p[i + 2] & 63];
        db_bson_put(out, q, 4);
    }
    if (n - i == 1) {
        char q[4];
        q[0] = base64[p[i] >> 2];
        q[1] = base64[(p[i] & 3) << 4];
        q[2] = q[3] = '=';
        db_bson_put(out, q, 4);
    } else if (n - i == 2) {
        char q[4];
        q[0] = base64[p[i] >> 2];
        q[1] = base64[((p[i] & 3) << 4) | (p[i + 1] >> 4)];
        q[2] = base64[(p[i + 1] & 15) << 2];
        q[3] = '=';
        db_bson_put(out, q, 4);
    }
}

static int base64_value(int c)
{
    const char *at;
    if (!c) return -1;
    at = strchr(base64, c);
    return at ? (int)(at - base64) : -1;
}

static int put_unbase64(db_bson_out_t *out, const char *s, size_t n, size_t *made)
{
    unsigned long bits;
    int have;
    size_t i;
    bits = 0;
    have = 0;
    *made = 0;
    for (i = 0; i < n; i++) {
        int v;
        if (s[i] == '=') break;
        v = base64_value((unsigned char)s[i]);
        if (v < 0) return 0;
        bits = (bits << 6) | (unsigned long)v;
        have += 6;
        if (have >= 8) {
            have -= 8;
            put_byte(out, (int)((bits >> have) & 0xFF));
            (*made)++;
        }
    }
    return 1;
}

/* ---- BSON to JSON ------------------------------------------------------ */

static int document_json(const unsigned char *p, size_t n, db_bson_out_t *out, int array, int depth);

static int cstring_end(const unsigned char *p, size_t n, size_t at, size_t *end)
{
    const unsigned char *z;
    if (at >= n) return 0;
    z = (const unsigned char *)memchr(p + at, 0, n - at);
    if (!z) return 0;
    *end = (size_t)(z - p);
    return 1;
}

static void put_hex(db_bson_out_t *out, const unsigned char *p, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        put_byte(out, hex[p[i] >> 4]);
        put_byte(out, hex[p[i] & 15]);
    }
}

/* The value of type t at p (n bytes left): its JSON; *used its size. */
static int value_json(int t, const unsigned char *p, size_t n, db_bson_out_t *out, size_t *used, int depth)
{
    unsigned long len;
    switch (t) {
    case 0x01: {
        double d;
        unsigned char b[8];
        unsigned long probe;
        int i;
        if (n < 8) return 0;
        /* IEEE 754 in the byte order of the platform's integers. */
        probe = 1;
        for (i = 0; i < 8; i++) b[i] = *(unsigned char *)&probe == 1 ? p[i] : p[7 - i];
        memcpy(&d, b, 8);
        put_double(out, d);
        *used = 8;
        return 1;
    }
    case 0x02: case 0x0D: case 0x0E:
        if (n < 5) return 0;
        len = get_le(p, 4);
        if (len < 1 || len > n - 4 || p[4 + len - 1] != 0) return 0;
        if (t == 0x0D) put_text(out, "{\"$code\":");
        put_string(out, (const char *)p + 4, len - 1);
        if (t == 0x0D) put_byte(out, '}');
        *used = 4 + len;
        return 1;
    case 0x03: case 0x04:
        if (n < 5) return 0;
        len = get_le(p, 4);
        if (len < 5 || len > n) return 0;
        if (!document_json(p, len, out, t == 0x04, depth + 1)) return 0;
        *used = len;
        return 1;
    case 0x05: {
        char sub[8];
        if (n < 5) return 0;
        len = get_le(p, 4);
        if (len > n - 5) return 0;
        put_text(out, "{\"$binary\":{\"base64\":\"");
        put_base64(out, p + 5, len);
        sprintf(sub, "%02x", p[4]);
        put_text(out, "\",\"subType\":\"");
        put_text(out, sub);
        put_text(out, "\"}}");
        *used = 5 + len;
        return 1;
    }
    case 0x06: case 0x0A:
        put_text(out, "null");
        *used = 0;
        return 1;
    case 0x07:
        if (n < 12) return 0;
        put_text(out, "{\"$oid\":\"");
        put_hex(out, p, 12);
        put_text(out, "\"}");
        *used = 12;
        return 1;
    case 0x08:
        if (n < 1 || p[0] > 1) return 0;
        put_text(out, p[0] ? "true" : "false");
        *used = 1;
        return 1;
    case 0x09:
        if (n < 8) return 0;
        put_date(out, signed_of(get_le(p, 8), 64));
        *used = 8;
        return 1;
    case 0x0B: {
        size_t e1, e2;
        if (!cstring_end(p, n, 0, &e1) || !cstring_end(p, n, e1 + 1, &e2)) return 0;
        put_text(out, "{\"$regularExpression\":{\"pattern\":");
        put_string(out, (const char *)p, e1);
        put_text(out, ",\"options\":");
        put_string(out, (const char *)p + e1 + 1, e2 - e1 - 1);
        put_text(out, "}}");
        *used = e2 + 1;
        return 1;
    }
    case 0x0F:
        return 0;
    case 0x10:
        if (n < 4) return 0;
        put_long(out, signed_of(get_le(p, 4), 32));
        *used = 4;
        return 1;
    case 0x11: {
        char text[64];
        if (n < 8) return 0;
        sprintf(text, "{\"$timestamp\":{\"t\":%lu,\"i\":%lu}}", get_le(p + 4, 4), get_le(p, 4));
        put_text(out, text);
        *used = 8;
        return 1;
    }
    case 0x12:
        if (n < 8) return 0;
        put_long(out, signed_of(get_le(p, 8), 64));
        *used = 8;
        return 1;
    case 0x13: {
        char text[48];
        if (n < 16) return 0;
        db_decimal128_text(p, text);
        put_text(out, "{\"$numberDecimal\":\"");
        put_text(out, text);
        put_text(out, "\"}");
        *used = 16;
        return 1;
    }
    case 0xFF:
        put_text(out, "{\"$minKey\":1}");
        *used = 0;
        return 1;
    case 0x7F:
        put_text(out, "{\"$maxKey\":1}");
        *used = 0;
        return 1;
    default:
        return 0;
    }
}

static int document_json(const unsigned char *p, size_t n, db_bson_out_t *out, int array, int depth)
{
    size_t at, end, used;
    int first;
    if (depth > BSON_DEPTH || n < 5 || get_le(p, 4) != n || p[n - 1] != 0) return 0;
    put_byte(out, array ? '[' : '{');
    at = 4;
    first = 1;
    while (at < n - 1) {
        int t;
        t = p[at++];
        if (!cstring_end(p, n - 1, at, &end)) return 0;
        if (!first) put_byte(out, ',');
        first = 0;
        if (!array) {
            put_string(out, (const char *)p + at, end - at);
            put_byte(out, ':');
        }
        at = end + 1;
        if (!value_json(t, p + at, n - 1 - at, out, &used, depth)) return 0;
        at += used;
    }
    if (at != n - 1) return 0;
    put_byte(out, array ? ']' : '}');
    return !out->failed;
}

int db_bson_to_json(const unsigned char *doc, size_t n, db_bson_out_t *out)
{
    return document_json(doc, n, out, 0, 0);
}

int db_bson_array_to_json(const unsigned char *doc, size_t n, db_bson_out_t *out)
{
    return document_json(doc, n, out, 1, 0);
}

/* ---- JSON to BSON ------------------------------------------------------ */

typedef struct jnode {
    int kind;                      /* '{' '[' '"' '0' 't' 'f' 'n' */
    char *text;                    /* '"': decoded; '0': its spelling. */
    size_t size;
    char *key;                     /* As a member: its name, decoded. */
    size_t key_size;
    struct jnode *first, *next;
} jnode_t;

typedef struct jparse {
    const char *s;
    size_t n, at;
    int bad;
} jparse_t;

static void jfree(jnode_t *j)
{
    while (j) {
        jnode_t *next;
        next = j->next;
        jfree(j->first);
        free(j->text);
        free(j->key);
        free(j);
        j = next;
    }
}

static void jspace(jparse_t *p)
{
    while (p->at < p->n && (p->s[p->at] == ' ' || p->s[p->at] == '\t' || p->s[p->at] == '\n' || p->s[p->at] == '\r'))
        p->at++;
}

static int jhex4(jparse_t *p, unsigned long *v)
{
    int i;
    *v = 0;
    if (p->at + 4 > p->n) return 0;
    for (i = 0; i < 4; i++) {
        int c, d;
        c = (unsigned char)p->s[p->at++];
        d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                                                                          : -1;
        if (d < 0) return 0;
        *v = (*v << 4) | (unsigned long)d;
    }
    return 1;
}

static char *jstring(jparse_t *p, size_t *size)
{
    db_bson_out_t b;
    memset(&b, 0, sizeof(b));
    p->at++;                       /* the opening quote */
    while (p->at < p->n && p->s[p->at] != '"') {
        unsigned char c;
        c = (unsigned char)p->s[p->at++];
        if (c != '\\') {
            put_byte(&b, c);
            continue;
        }
        if (p->at >= p->n) break;
        c = (unsigned char)p->s[p->at++];
        switch (c) {
        case 'n': put_byte(&b, '\n'); break;
        case 't': put_byte(&b, '\t'); break;
        case 'r': put_byte(&b, '\r'); break;
        case 'b': put_byte(&b, '\b'); break;
        case 'f': put_byte(&b, '\f'); break;
        case 'u': {
            unsigned long cp, low;
            char u[4];
            if (!jhex4(p, &cp)) {
                p->bad = 1;
                break;
            }
            if (cp >= 0xD800 && cp < 0xDC00 && p->at + 6 <= p->n && p->s[p->at] == '\\' && p->s[p->at + 1] == 'u') {
                p->at += 2;
                if (!jhex4(p, &low) || low < 0xDC00 || low > 0xDFFF) {
                    p->bad = 1;
                    break;
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            }
            if (cp < 0x80) put_byte(&b, (int)cp);
            else if (cp < 0x800) {
                u[0] = (char)(0xC0 | (cp >> 6));
                u[1] = (char)(0x80 | (cp & 0x3F));
                db_bson_put(&b, u, 2);
            } else if (cp < 0x10000) {
                u[0] = (char)(0xE0 | (cp >> 12));
                u[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                u[2] = (char)(0x80 | (cp & 0x3F));
                db_bson_put(&b, u, 3);
            } else {
                u[0] = (char)(0xF0 | (cp >> 18));
                u[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                u[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                u[3] = (char)(0x80 | (cp & 0x3F));
                db_bson_put(&b, u, 4);
            }
            break;
        }
        default: put_byte(&b, c); break;
        }
    }
    if (p->at >= p->n || p->bad || b.failed) {
        p->bad = 1;
        db_bson_free(&b);
        return NULL;
    }
    p->at++;
    *size = b.used;
    put_byte(&b, 0);
    if (b.failed) {
        p->bad = 1;
        db_bson_free(&b);
        return NULL;
    }
    if (!b.data) {
        b.data = (unsigned char *)calloc(1, 1);
        if (!b.data) p->bad = 1;
    }
    return (char *)b.data;
}

static jnode_t *jvalue(jparse_t *p, int depth)
{
    jnode_t *j;
    jspace(p);
    if (p->at >= p->n || depth > BSON_DEPTH) {
        p->bad = 1;
        return NULL;
    }
    j = (jnode_t *)calloc(1, sizeof(*j));
    if (!j) {
        p->bad = 1;
        return NULL;
    }
    if (p->s[p->at] == '{' || p->s[p->at] == '[') {
        jnode_t **tail;
        int object;
        object = p->s[p->at] == '{';
        j->kind = p->s[p->at++];
        tail = &j->first;
        jspace(p);
        if (p->at < p->n && p->s[p->at] == (object ? '}' : ']')) {
            p->at++;
            return j;
        }
        for (;;) {
            jnode_t *item;
            char *key;
            size_t key_size;
            key = NULL;
            key_size = 0;
            if (object) {
                jspace(p);
                if (p->at >= p->n || p->s[p->at] != '"' || !(key = jstring(p, &key_size))) break;
                jspace(p);
                if (p->at >= p->n || p->s[p->at] != ':') {
                    free(key);
                    break;
                }
                p->at++;
            }
            item = jvalue(p, depth + 1);
            if (!item) {
                free(key);
                break;
            }
            item->key = key;
            item->key_size = key_size;
            *tail = item;
            tail = &item->next;
            jspace(p);
            if (p->at < p->n && p->s[p->at] == ',') {
                p->at++;
                continue;
            }
            if (p->at < p->n && p->s[p->at] == (object ? '}' : ']')) {
                p->at++;
                return j;
            }
            break;
        }
        p->bad = 1;
        jfree(j);
        return NULL;
    }
    if (p->s[p->at] == '"') {
        j->kind = '"';
        j->text = jstring(p, &j->size);
        if (!j->text) {
            jfree(j);
            return NULL;
        }
        return j;
    }
    if (p->at + 4 <= p->n && !memcmp(p->s + p->at, "true", 4)) {
        j->kind = 't';
        p->at += 4;
        return j;
    }
    if (p->at + 5 <= p->n && !memcmp(p->s + p->at, "false", 5)) {
        j->kind = 'f';
        p->at += 5;
        return j;
    }
    if (p->at + 4 <= p->n && !memcmp(p->s + p->at, "null", 4)) {
        j->kind = 'n';
        p->at += 4;
        return j;
    }
    {
        size_t start;
        start = p->at;
        if (p->at < p->n && p->s[p->at] == '-') p->at++;
        while (p->at < p->n && ((p->s[p->at] >= '0' && p->s[p->at] <= '9') || p->s[p->at] == '.' ||
                                p->s[p->at] == 'e' || p->s[p->at] == 'E' || p->s[p->at] == '+' ||
                                p->s[p->at] == '-'))
            p->at++;
        if (p->at == start || (p->at == start + 1 && p->s[start] == '-')) {
            p->bad = 1;
            free(j);
            return NULL;
        }
        j->kind = '0';
        j->size = p->at - start;
        j->text = (char *)malloc(j->size + 1);
        if (!j->text) {
            p->bad = 1;
            free(j);
            return NULL;
        }
        memcpy(j->text, p->s + start, j->size);
        j->text[j->size] = '\0';
        return j;
    }
}

static int is_wrapper(const jnode_t *j, const char *key, int kind)
{
    return j->kind == '{' && j->first && !j->first->next && !strcmp(j->first->key, key) &&
           (!kind || j->first->kind == kind);
}

static const jnode_t *member(const jnode_t *j, const char *key)
{
    const jnode_t *m;
    for (m = j->first; m; m = m->next)
        if (!strcmp(m->key, key)) return m;
    return NULL;
}

static int integer_text(const char *s, long *v)
{
    char *end;
    long r;
    if (!*s) return 0;
    r = strtol(s, &end, 10);
    if (*end) return 0;
    *v = r;
    return 1;
}

static int document_bson(const jnode_t *j, db_bson_out_t *out);

static void put_double_bits(db_bson_out_t *out, double d)
{
    unsigned char b[8], r[8];
    unsigned long probe;
    int i;
    memcpy(b, &d, 8);
    probe = 1;
    if (*(unsigned char *)&probe != 1) {
        for (i = 0; i < 8; i++) r[i] = b[7 - i];
        db_bson_put(out, r, 8);
    } else db_bson_put(out, b, 8);
}

/* An element: its type, its key (key, size), its value. */
static int element_bson(const char *key, size_t key_size, const jnode_t *j, db_bson_out_t *out)
{
    size_t at;
    long v;
    at = out->used;
    put_byte(out, 0);              /* the type, set below */
    if (memchr(key, 0, key_size)) return 0;
    db_bson_put(out, key, key_size);
    put_byte(out, 0);
    switch (j->kind) {
    case '"':
        out->data[at] = 0x02;
        put_le(out, (unsigned long)j->size + 1, 4);
        db_bson_put(out, j->text, j->size);
        put_byte(out, 0);
        break;
    case 't': case 'f':
        out->data[at] = 0x08;
        put_byte(out, j->kind == 't');
        break;
    case 'n':
        out->data[at] = 0x0A;
        break;
    case '0': {
        size_t i;
        int real;
        for (real = 0, i = 0; i < j->size; i++)
            if (j->text[i] == '.' || j->text[i] == 'e' || j->text[i] == 'E') real = 1;
        if (!real) {
            /* An integer: int32 when it fits, int64 when that does. */
            char *end;
            errno = 0;
            v = strtol(j->text, &end, 10);
            if (!*end && errno != ERANGE) {
                if (v >= -2147483647L - 1 && v <= 2147483647L) {
                    out->data[at] = 0x10;
                    put_le(out, (unsigned long)v, 4);
                } else {
                    out->data[at] = 0x12;
                    put_le(out, (unsigned long)v, 8);
                }
                break;
            }
        }
        out->data[at] = 0x01;
        put_double_bits(out, strtod(j->text, NULL));
        break;
    }
    case '[': {
        size_t start;
        const jnode_t *e;
        unsigned long k;
        out->data[at] = 0x04;
        start = out->used;
        put_le(out, 0, 4);
        for (k = 0, e = j->first; e; e = e->next, k++) {
            char index[24];
            sprintf(index, "%lu", k);
            if (!element_bson(index, strlen(index), e, out)) return 0;
        }
        put_byte(out, 0);
        if (out->failed) return 0;
        {
            unsigned long size;
            size = (unsigned long)(out->used - start);
            out->data[start] = (unsigned char)(size & 0xFF);
            out->data[start + 1] = (unsigned char)((size >> 8) & 0xFF);
            out->data[start + 2] = (unsigned char)((size >> 16) & 0xFF);
            out->data[start + 3] = (unsigned char)((size >> 24) & 0xFF);
        }
        break;
    }
    case '{': {
        const jnode_t *w;
        if (is_wrapper(j, "$oid", '"') && j->first->size == 24) {
            size_t i;
            out->data[at] = 0x07;
            for (i = 0; i < 12; i++) {
                unsigned long byte;
                char pair[3];
                char *end;
                pair[0] = j->first->text[2 * i];
                pair[1] = j->first->text[2 * i + 1];
                pair[2] = '\0';
                byte = strtoul(pair, &end, 16);
                if (*end) return 0;
                put_byte(out, (int)byte);
            }
            break;
        }
        if (j->kind == '{' && j->first && !j->first->next && !strcmp(j->first->key, "$date")) {
            long ms;
            w = j->first;
            if (w->kind == '"' && date_of(w->text, w->size, &ms)) {
            } else if (w->kind == '0' && integer_text(w->text, &ms)) {
            } else if (is_wrapper(w, "$numberLong", '"') && integer_text(w->first->text, &ms)) {
            } else return 0;
            out->data[at] = 0x09;
            put_le(out, (unsigned long)ms, 8);
            break;
        }
        if (is_wrapper(j, "$numberLong", '"') && integer_text(j->first->text, &v)) {
            out->data[at] = 0x12;
            put_le(out, (unsigned long)v, 8);
            break;
        }
        if (is_wrapper(j, "$numberInt", '"') && integer_text(j->first->text, &v)) {
            out->data[at] = 0x10;
            put_le(out, (unsigned long)v, 4);
            break;
        }
        if (is_wrapper(j, "$numberDouble", '"')) {
            double d, zero;
            const char *t;
            t = j->first->text;
            zero = 0.0;
            d = !strcmp(t, "NaN") ? zero / zero : !strcmp(t, "Infinity") ? 1.0 / zero :
                !strcmp(t, "-Infinity") ? -1.0 / zero : strtod(t, NULL);
            out->data[at] = 0x01;
            put_double_bits(out, d);
            break;
        }
        if (is_wrapper(j, "$numberDecimal", '"')) {
            unsigned char d[16];
            if (!db_decimal128_of(j->first->text, j->first->size, d)) return 0;
            out->data[at] = 0x13;
            db_bson_put(out, d, 16);
            break;
        }
        if (is_wrapper(j, "$binary", '{') && member(j->first, "base64") && member(j->first, "subType") &&
            member(j->first, "base64")->kind == '"' && member(j->first, "subType")->kind == '"') {
            const jnode_t *b64, *sub;
            size_t start, made;
            unsigned long subtype;
            char *end;
            b64 = member(j->first, "base64");
            sub = member(j->first, "subType");
            subtype = strtoul(sub->text, &end, 16);
            if (*end || subtype > 255) return 0;
            out->data[at] = 0x05;
            start = out->used;
            put_le(out, 0, 4);
            put_byte(out, (int)subtype);
            if (!put_unbase64(out, b64->text, b64->size, &made) || out->failed) return 0;
            out->data[start] = (unsigned char)(made & 0xFF);
            out->data[start + 1] = (unsigned char)((made >> 8) & 0xFF);
            out->data[start + 2] = (unsigned char)((made >> 16) & 0xFF);
            out->data[start + 3] = (unsigned char)((made >> 24) & 0xFF);
            break;
        }
        if (is_wrapper(j, "$regularExpression", '{') && member(j->first, "pattern") &&
            member(j->first, "options") && member(j->first, "pattern")->kind == '"' &&
            member(j->first, "options")->kind == '"') {
            const jnode_t *pattern, *options;
            pattern = member(j->first, "pattern");
            options = member(j->first, "options");
            if (memchr(pattern->text, 0, pattern->size) || memchr(options->text, 0, options->size)) return 0;
            out->data[at] = 0x0B;
            db_bson_put(out, pattern->text, pattern->size);
            put_byte(out, 0);
            db_bson_put(out, options->text, options->size);
            put_byte(out, 0);
            break;
        }
        if (is_wrapper(j, "$timestamp", '{') && member(j->first, "t") && member(j->first, "i")) {
            long t, i;
            if (member(j->first, "t")->kind != '0' || member(j->first, "i")->kind != '0' ||
                !integer_text(member(j->first, "t")->text, &t) || !integer_text(member(j->first, "i")->text, &i))
                return 0;
            out->data[at] = 0x11;
            put_le(out, (unsigned long)i, 4);
            put_le(out, (unsigned long)t, 4);
            break;
        }
        if (is_wrapper(j, "$code", '"')) {
            out->data[at] = 0x0D;
            put_le(out, (unsigned long)j->first->size + 1, 4);
            db_bson_put(out, j->first->text, j->first->size);
            put_byte(out, 0);
            break;
        }
        if (is_wrapper(j, "$minKey", 0)) {
            out->data[at] = 0xFF;
            break;
        }
        if (is_wrapper(j, "$maxKey", 0)) {
            out->data[at] = 0x7F;
            break;
        }
        out->data[at] = 0x03;
        if (!document_bson(j, out)) return 0;
        break;
    }
    default:
        return 0;
    }
    return !out->failed;
}

static int document_bson(const jnode_t *j, db_bson_out_t *out)
{
    size_t start;
    const jnode_t *m;
    unsigned long size;
    start = out->used;
    put_le(out, 0, 4);
    for (m = j->first; m; m = m->next)
        if (!element_bson(m->key, m->key_size, m, out)) return 0;
    put_byte(out, 0);
    if (out->failed) return 0;
    size = (unsigned long)(out->used - start);
    out->data[start] = (unsigned char)(size & 0xFF);
    out->data[start + 1] = (unsigned char)((size >> 8) & 0xFF);
    out->data[start + 2] = (unsigned char)((size >> 16) & 0xFF);
    out->data[start + 3] = (unsigned char)((size >> 24) & 0xFF);
    return 1;
}

int db_json_to_bson(const char *json, size_t n, db_bson_out_t *out)
{
    jparse_t p;
    jnode_t *j;
    int ok;
    p.s = json;
    p.n = n;
    p.at = 0;
    p.bad = 0;
    j = jvalue(&p, 0);
    jspace(&p);
    ok = j && !p.bad && p.at == n && (j->kind == '{' || j->kind == '[');
    if (ok && j->kind == '[') {
        /* An array: a document keyed by position. */
        size_t start;
        const jnode_t *e;
        unsigned long k, size;
        start = out->used;
        put_le(out, 0, 4);
        for (k = 0, e = j->first; ok && e; e = e->next, k++) {
            char index[24];
            sprintf(index, "%lu", k);
            ok = element_bson(index, strlen(index), e, out);
        }
        put_byte(out, 0);
        if (ok && !out->failed) {
            size = (unsigned long)(out->used - start);
            out->data[start] = (unsigned char)(size & 0xFF);
            out->data[start + 1] = (unsigned char)((size >> 8) & 0xFF);
            out->data[start + 2] = (unsigned char)((size >> 16) & 0xFF);
            out->data[start + 3] = (unsigned char)((size >> 24) & 0xFF);
        }
    } else if (ok) ok = document_bson(j, out);
    jfree(j);
    return ok && !out->failed;
}

/* ---- ObjectId ---------------------------------------------------------- */

void db_bson_object_id(unsigned char id[12])
{
    static unsigned long counter;
    static unsigned char process[5];
    static int ready;
    unsigned long now, seed;
    int i;
    if (!ready) {
        /* Five bytes that tell this process from others. */
        seed = ((unsigned long)getpid() << 8) ^ (unsigned long)time(NULL) ^ (unsigned long)clock();
        for (i = 0; i < 5; i++) process[i] = (unsigned char)((((unsigned long)rand() >> 3) ^ (seed >> (8 * i))) & 0xFF);
        counter = ((unsigned long)rand() ^ seed) & 0xFFFFFF;
        ready = 1;
    }
    now = (unsigned long)time(NULL);
    counter = (counter + 1) & 0xFFFFFF;
    id[0] = (unsigned char)((now >> 24) & 0xFF);
    id[1] = (unsigned char)((now >> 16) & 0xFF);
    id[2] = (unsigned char)((now >> 8) & 0xFF);
    id[3] = (unsigned char)(now & 0xFF);
    for (i = 0; i < 5; i++) id[4 + i] = process[i];
    id[9] = (unsigned char)((counter >> 16) & 0xFF);
    id[10] = (unsigned char)((counter >> 8) & 0xFF);
    id[11] = (unsigned char)(counter & 0xFF);
}
