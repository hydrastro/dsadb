/* dsadb --serve: PostgreSQL's frontend/backend protocol (3.0) over TCP and
 * a Unix socket, so psql, libpq, psycopg, JDBC and the rest connect to a
 * database here.
 *
 * One thread and one database. Connections take turns, each in a session
 * of its own (SET's values, the schema, PREPARE's names); a connection in
 * a transaction block, or reading a result it suspended, holds the
 * database until it ends, the others waiting. Commits run with the sync
 * owed (db_set_group_commit) and one sync pays for all the commits of a
 * round, whose replies wait for it: group commit, a sync shared by every
 * connection that committed meanwhile.
 *
 * Simple and extended queries (Parse, Bind, Describe, Execute, Sync,
 * Close, Flush) with $n parameters in text or binary, results in text or
 * binary, COPY FROM STDIN and TO STDOUT, and PostgreSQL's errors: an
 * error in a transaction block fails it until ROLLBACK. Authentication
 * is trust. With --tls-cert and --tls-key (a build with DSADB_TLS, OpenSSL)
 * an SSLRequest is answered S and the connection goes on in TLS 1.2 or
 * later; --require-tls refuses TCP connections without it. */
#define _POSIX_C_SOURCE 200809L
#include "server.h"
#include "script.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#ifdef DSADB_TLS
#include <limits.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#define MAX_MESSAGE (1UL << 30)
#define READ_CHUNK 65536
#define ROUND_MESSAGES 4096

/* ---- buffers ---------------------------------------------------------- */

typedef struct buffer {
    unsigned char *data;
    size_t used, capacity;
    int failed;
} buffer_t;

static int reserve(buffer_t *b, size_t more)
{
    size_t want;
    unsigned char *grown;
    if (b->failed) return 0;
    if (b->used + more <= b->capacity) return 1;
    want = b->capacity ? b->capacity : 4096;
    while (want < b->used + more) want *= 2;
    grown = (unsigned char *)realloc(b->data, want);
    if (!grown) { b->failed = 1; return 0; }
    b->data = grown;
    b->capacity = want;
    return 1;
}

static void put_bytes(buffer_t *b, const void *data, size_t size)
{
    if (!size || !reserve(b, size)) return;
    memcpy(b->data + b->used, data, size);
    b->used += size;
}

static void put_byte(buffer_t *b, int c)
{
    unsigned char ch;
    ch = (unsigned char)c;
    put_bytes(b, &ch, 1);
}

static void put_int16(buffer_t *b, long v)
{
    unsigned char x[2];
    x[0] = (unsigned char)((unsigned long)v >> 8);
    x[1] = (unsigned char)v;
    put_bytes(b, x, 2);
}

static void put_int32(buffer_t *b, long v)
{
    unsigned char x[4];
    unsigned long u;
    u = (unsigned long)v;
    x[0] = (unsigned char)(u >> 24); x[1] = (unsigned char)(u >> 16);
    x[2] = (unsigned char)(u >> 8); x[3] = (unsigned char)u;
    put_bytes(b, x, 4);
}

static void put_string(buffer_t *b, const char *s)
{
    put_bytes(b, s, strlen(s) + 1);
}

static void set_int32(unsigned char *p, unsigned long u)
{
    p[0] = (unsigned char)(u >> 24); p[1] = (unsigned char)(u >> 16);
    p[2] = (unsigned char)(u >> 8); p[3] = (unsigned char)u;
}

static unsigned long get_int32(const unsigned char *p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3];
}

static long get_int32_signed(const unsigned char *p)
{
    unsigned long u;
    u = get_int32(p);
    return u & 0x80000000UL ? -(long)((~u & 0xFFFFFFFFUL) + 1) : (long)u;
}

static int get_int16(const unsigned char *p)
{
    int v;
    v = (p[0] << 8) | p[1];
    return v & 0x8000 ? v - 0x10000 : v;
}

/* A message: its type byte, then a length patched by finish. */
static size_t begin(buffer_t *b, int type)
{
    size_t at;
    put_byte(b, type);
    at = b->used;
    put_int32(b, 0);
    return at;
}

static void finish(buffer_t *b, size_t at)
{
    if (!b->failed) set_int32(b->data + at, (unsigned long)(b->used - at));
}

/* ---- 64-bit integers as big-endian bytes (C89 has no long long) ------- */

static void be64_set(unsigned char b[8], long v)
{
    unsigned long u;
    int i, negative;
    negative = v < 0;
    u = negative ? (unsigned long)(-(v + 1)) : (unsigned long)v;
    for (i = 7; i >= 0; i--) {
        b[i] = (unsigned char)(u & 0xFF);
        u = i > 4 ? u >> 8 : (i == 4 ? (sizeof(unsigned long) > 4 ? u >> 8 : 0) : u >> 8);
    }
    if (negative) for (i = 0; i < 8; i++) b[i] = (unsigned char)~b[i];
}

/* b = b * m + a, modulo 2^64 (m, a below 2^16 each step). */
static void be64_mul_add(unsigned char b[8], unsigned long m, unsigned long a)
{
    int i;
    unsigned long carry;
    carry = a;
    for (i = 7; i >= 0; i--) {
        carry += (unsigned long)b[i] * m;
        b[i] = (unsigned char)(carry & 0xFF);
        carry >>= 8;
    }
}

static void be64_add(unsigned char b[8], const unsigned char c[8])
{
    int i;
    unsigned carry;
    carry = 0;
    for (i = 7; i >= 0; i--) {
        carry += (unsigned)b[i] + c[i];
        b[i] = (unsigned char)(carry & 0xFF);
        carry >>= 8;
    }
}

static void be64_negate(unsigned char b[8])
{
    int i;
    for (i = 0; i < 8; i++) b[i] = (unsigned char)~b[i];
    be64_mul_add(b, 1, 1);
}

/* Decimal digits (optional sign) to b; 0 when not an integer. */
static int be64_parse(unsigned char b[8], const char *s, size_t n)
{
    size_t i;
    int negative;
    memset(b, 0, 8);
    i = 0;
    negative = n && s[0] == '-';
    if (n && (s[0] == '-' || s[0] == '+')) i++;
    if (i == n) return 0;
    for (; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        be64_mul_add(b, 10, (unsigned long)(s[i] - '0'));
    }
    if (negative) be64_negate(b);
    return 1;
}

/* b as signed decimal text into out (24 bytes). */
static void be64_text(const unsigned char in[8], char *out)
{
    unsigned char b[8];
    char digits[24];
    int n, i, negative, zero;
    unsigned rem;
    memcpy(b, in, 8);
    negative = b[0] & 0x80;
    if (negative) be64_negate(b);
    n = 0;
    do {
        rem = 0;
        zero = 1;
        for (i = 0; i < 8; i++) {
            unsigned cur;
            cur = (rem << 8) | b[i];
            b[i] = (unsigned char)(cur / 10);
            rem = cur % 10;
            if (b[i]) zero = 0;
        }
        digits[n++] = (char)('0' + rem);
    } while (!zero);
    i = 0;
    if (negative) out[i++] = '-';
    while (n) out[i++] = digits[--n];
    out[i] = '\0';
}

/* ---- dates ------------------------------------------------------------- */

/* Days from 1970-01-01 (Howard Hinnant's days_from_civil). */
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

static void civil_from_days(long z, long *y, long *m, long *d)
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

#define PG_EPOCH_DAYS 10957L   /* 2000-01-01 from 1970-01-01 */

static long digits_at(const char *s, size_t n, size_t *i, int count)
{
    long v;
    int k;
    v = 0;
    for (k = 0; k < count && *i < n && s[*i] >= '0' && s[*i] <= '9'; k++) v = v * 10 + (s[(*i)++] - '0');
    return v;
}

/* "[-]YYYY-MM-DD": days from 2000-01-01. */
static int parse_date(const char *s, size_t n, size_t *i, long *days)
{
    long y, m, d;
    int negative;
    negative = *i < n && s[*i] == '-';
    if (negative) (*i)++;
    y = digits_at(s, n, i, 9);
    if (*i >= n || s[*i] != '-') return 0;
    (*i)++;
    m = digits_at(s, n, i, 2);
    if (*i >= n || s[*i] != '-') return 0;
    (*i)++;
    d = digits_at(s, n, i, 2);
    if (negative) y = -y;
    *days = days_from_civil(y, m, d) - PG_EPOCH_DAYS;
    return 1;
}

/* "HH:MM:SS[.ffffff]": microseconds as hi * 10^6 + lo. */
static int parse_clock(const char *s, size_t n, size_t *i, long *seconds, long *micros)
{
    long h, mi, se, f;
    int k;
    h = digits_at(s, n, i, 2);
    if (*i >= n || s[*i] != ':') return 0;
    (*i)++;
    mi = digits_at(s, n, i, 2);
    if (*i >= n || s[*i] != ':') return 0;
    (*i)++;
    se = digits_at(s, n, i, 2);
    f = 0;
    if (*i < n && s[*i] == '.') {
        (*i)++;
        for (k = 0; k < 6; k++) f = f * 10 + (*i < n && s[*i] >= '0' && s[*i] <= '9' ? s[(*i)++] - '0' : 0);
        while (*i < n && s[*i] >= '0' && s[*i] <= '9') (*i)++;
    }
    *seconds = (h * 60 + mi) * 60 + se;
    *micros = f;
    return 1;
}

/* "+HH[:MM[:SS]]": seconds east. */
static int parse_zone(const char *s, size_t n, size_t *i, long *east)
{
    long h, m, sec;
    int sign;
    if (*i >= n || (s[*i] != '+' && s[*i] != '-')) return 0;
    sign = s[*i] == '-' ? -1 : 1;
    (*i)++;
    h = digits_at(s, n, i, 2);
    m = sec = 0;
    if (*i < n && s[*i] == ':') { (*i)++; m = digits_at(s, n, i, 2); }
    if (*i < n && s[*i] == ':') { (*i)++; sec = digits_at(s, n, i, 2); }
    *east = sign * ((h * 60 + m) * 60 + sec);
    return 1;
}

/* days * 86400 * 10^6 + seconds * 10^6 + micros into b. */
static void micros_be64(unsigned char b[8], long days, long seconds, long micros)
{
    unsigned char t[8];
    be64_set(b, days);
    be64_mul_add(b, 86400, 0);
    be64_set(t, seconds);
    be64_add(b, t);
    be64_mul_add(b, 1000, 0);
    be64_mul_add(b, 1000, 0);
    be64_set(t, micros);
    be64_add(b, t);
}

/* b (microseconds) as days, seconds of the day and microseconds. */
static void be64_micros(const unsigned char in[8], long *days, long *seconds, long *micros)
{
    unsigned char b[8];
    char text[24];
    int negative;
    long q, r, i, n;
    /* Split through decimal text: |b| = D * 86400000000 + rest. */
    memcpy(b, in, 8);
    negative = b[0] & 0x80;
    if (negative) be64_negate(b);
    be64_text(b, text);
    n = (long)strlen(text);
    /* Long division of the decimal string by 86400000000 in steps. */
    q = 0;
    r = 0;
    {
        /* r < 86400000000 needs more than 32 bits: keep it as two parts,
         * microseconds below 10^6 and seconds above. */
        long rs, ru;
        rs = ru = 0;
        for (i = 0; i < n; i++) {
            int digit;
            digit = text[i] - '0';
            /* (rs * 10^6 + ru) * 10 + digit */
            ru = ru * 10 + digit;
            rs = rs * 10 + ru / 1000000L;
            ru %= 1000000L;
            q = q * 10 + rs / 86400L;
            rs %= 86400L;
        }
        r = rs;
        *micros = ru;
    }
    *days = q;
    *seconds = r;
    if (negative) {
        /* -(q days + r s + u us) = -(q+1) days + (86400 - r - 1) s + (10^6 - u) us */
        if (*micros) { *micros = 1000000L - *micros; r++; }
        if (r) { *seconds = 86400L - r; q++; } else *seconds = 0;
        *days = -q;
    }
}

/* ---- types ------------------------------------------------------------- */

typedef struct pg_type {
    int type;                /* db_type_t */
    unsigned long oid, array;
    int size;
} pg_type_t;

static const pg_type_t pg_types[] = {
    { DB_INTEGER, 23, 1007, 4 }, { DB_BOOLEAN, 16, 1000, 1 }, { DB_TEXT, 25, 1009, -1 },
    { DB_BIGINT, 20, 1016, 8 }, { DB_DECIMAL, 1700, 1231, -1 }, { DB_DATE, 1082, 1182, 4 },
    { DB_TIME, 1083, 1183, 8 }, { DB_TIMESTAMP, 1114, 1115, 8 }, { DB_DOUBLE, 701, 1022, 8 },
    { DB_INTERVAL_YM, 1186, 1187, 16 }, { DB_INTERVAL_DT, 1186, 1187, 16 }, { DB_BINARY, 17, 1001, -1 },
    { DB_TIME_TZ, 1266, 1270, 12 }, { DB_TIMESTAMP_TZ, 1184, 1185, 8 }
};

static unsigned long type_oid(int type, int *size)
{
    size_t i;
    int element;
    *size = -1;
    if (type >= DB_ARRAY) {
        element = type >= DB_MULTISET ? type - DB_MULTISET : type - DB_ARRAY;
        for (i = 0; i < sizeof(pg_types) / sizeof(pg_types[0]); i++)
            if (pg_types[i].type == element) return pg_types[i].array;
        return 1009;
    }
    for (i = 0; i < sizeof(pg_types) / sizeof(pg_types[0]); i++)
        if (pg_types[i].type == type) {
            *size = pg_types[i].size;
            return pg_types[i].oid;
        }
    return 25;
}

/* ---- statements and portals ------------------------------------------- */

typedef struct statement {
    struct statement *next;
    char *name;
    char *sql;                      /* As prepared: $n rewritten to ?. */
    char *text;                     /* As Parse gave it, for pg_stat_activity and the log. */
    db_stmt_t *stmt;                /* NULL for an empty query. */
    int params;                     /* The largest $n. */
    int *occurrence;                /* Of each ? (engine parameter), its n. */
    int occurrences;
    unsigned long *oids;            /* Declared by Parse, per $n (0: none). */
    int busy;                       /* A portal of it is suspended. */
    int notify;                     /* LISTEN, UNLISTEN or NOTIFY: the server's own. */
} statement_t;

typedef struct portal {
    struct portal *next;
    char *name;
    statement_t *source;
    db_stmt_t *stmt;                /* The source's, or a copy while it is busy. */
    int own;                        /* stmt is the portal's own copy. */
    short *formats;                 /* Result formats per column (0 text, 1 binary). */
    int format_count;
    int started, done, suspended;
    const db_batch_t *batch;        /* A batch read, and the next row of it. */
    size_t row;
    unsigned long rows;             /* Rows sent so far. */
} portal_t;

/* ---- connections ------------------------------------------------------- */

typedef struct client {
    struct client *next;
    int fd;
    buffer_t in;
    size_t consumed;
    buffer_t out;
    size_t sent;
    buffer_t held;                  /* Replies waiting for the round's sync. */
    int startup, closing, skipping, failed;
    db_session_t *session;
    statement_t *statements;
    portal_t *portals;
    char user[64];
    char application[64];
    buffer_t sets;                  /* Startup settings: strict byte, name NUL, value NUL, ...; SET at login. */
    long pid, secret;
    time_t active;                  /* Last message, for idle_transaction_ms. */
    /* COPY FROM STDIN: the data goes to a file, then the statement runs. */
    FILE *copy;
    char copy_path[64];
    char *copy_sql;
    size_t copy_at;
    int copy_simple;                /* The COPY came in a simple query. */
    char *rest;                     /* A simple query's statements after the COPY. */
    int copy_error;                 /* Writing the data failed: the COPY fails at its end. */
    /* LISTEN's channels; NOTIFYs of the open transaction, sent at COMMIT. */
    char **channels;
    size_t channel_count;
    buffer_t pending;               /* channel NUL payload NUL, ... */
    int rolled_back;                /* The statement that ended the block was a ROLLBACK. */
    /* Concurrent transactions: an open transaction parks in the session
     * while other connections run. A statement that must wait for another
     * transaction (a row it locked) leaves its message unread (busy) until
     * that transaction ends; a simple query resumes at the statement. */
    struct client *waits_for;
    long wait_deadline;             /* lock_timeout: when the waiting statement fails (now_ms); 0 never. */
    int in_transaction, busy, implicit_open;
    size_t resume;                  /* A simple query's statement offset + 1. */
    /* Simple queries prepared by shape: their integer and string literals
     * in a comparison, an expression, VALUES, an IN list, BETWEEN, LIMIT or
     * OFFSET become parameters, so a query that differs from an earlier
     * one in those literals only binds them and runs (shape.c below). */
    struct shape_entry *shapes;
    size_t shape_count;
    unsigned long shape_tick;
    /* Authentication: the method asked for (DB_AUTH_PASSWORD or
     * DB_AUTH_SCRAM, 0 once done), the SCRAM step, and a login whose
     * session logs in once the database is free (login_pending). */
    int local;                      /* Came through the Unix socket. */
    /* TLS: asked for (S sent, the handshake starts once it is out), in
     * the handshake, and in use; the handshake or a write waits for the
     * socket to take more. */
    int tls_start, tls_handshake, tls, tls_want_write;
#ifdef DSADB_TLS
    SSL *ssl;
#endif
    int auth, scram_step, login_pending, strict_login;
    db_login_t *login;
    /* pg_stat_activity: the role it runs as, its address, when it came,
     * its transaction began, its last query began (that query's text) and
     * its state last changed (seconds since 1970); what it waits for. A
     * cancel (CancelRequest or pg_cancel_backend) that came while its
     * statement waited or was not yet read fails that statement once it
     * runs (cancel_pending); rerun: the message runs again after a wait. */
    char role[64];
    char addr[64];
    int port;
    double backend_start, xact_start, query_start, state_change;
    char *query;
    const char *wait_event;
    int cancel_pending, rerun;
    char zone_reported[64];         /* The TimeZone its ParameterStatus last gave. */
} client_t;

typedef struct server {
#ifdef DSADB_TLS
    SSL_CTX *tls;
#endif
    db_t *db;
    db_server_options_t options;
    int listeners[2];
    int listener_local[2];
    int listener_count;
    char socket_path[200];
    client_t *clients;
    /* Holds the database: a transaction that cannot park (it changed the
     * schema, say, or is SERIALIZABLE), a suspended result or a COPY. */
    client_t *owner;
    long next_pid;
    int woken;                      /* A waiting connection can go on: no sleep before the next round. */
    unsigned long advisory_seen;    /* db_advisory_releases when last looked at. */
    /* The connection whose messages are being handled (a CancelRequest
     * that arrives while its statement runs stops it); pg_stat_activity's
     * walk over the connections; /dev/urandom for the cancel keys. */
    client_t *running;
    client_t *activity_at;
    size_t activity_index;
    int random_fd;
    /* The store is due for a rewrite (db_compaction_due): new transactions
     * wait until the open ones end and it is done, or a second passes. */
    int draining;
    time_t drain_started, drain_retry;
} server_t;

/* ---- simple queries by shape ------------------------------------------ */

#define SHAPE_ENTRIES 64
#define SHAPE_LITERALS 64

typedef struct shape_entry {
    char *text;                     /* The query, its literals replaced by ? */
    size_t size;
    unsigned long hash, used;
    db_stmt_t *stmt;                /* NULL: preparing the shape failed; the text runs as it is. */
} shape_entry_t;

typedef struct shape {
    char *text;
    size_t size, capacity;
    size_t count;
    struct { int string; const char *at; size_t length; long integer; } literals[SHAPE_LITERALS];
} shape_t;

enum { CL_NONE, CL_SELECT, CL_FROM, CL_WHERE, CL_GROUP, CL_ORDER, CL_HAVING, CL_SET, CL_VALUES, CL_LIMIT,
       CL_RETURNING, CL_ON, CL_OTHER };
enum { PREV_NONE, PREV_COMPARE, PREV_ARITH, PREV_OPEN, PREV_COMMA, PREV_LIMIT, PREV_BETWEEN, PREV_WORD,
       PREV_LITERAL, PREV_OTHER };

static int shape_put(shape_t *sh, const char *p, size_t n)
{
    if (sh->size + n + 1 > sh->capacity) {
        size_t want;
        char *grown;
        want = sh->capacity ? sh->capacity * 2 : 256;
        while (want < sh->size + n + 1) want *= 2;
        grown = (char *)realloc(sh->text, want);
        if (!grown) return 0;
        sh->text = grown;
        sh->capacity = want;
    }
    memcpy(sh->text + sh->size, p, n);
    sh->size += n;
    sh->text[sh->size] = '\0';
    return 1;
}

static int word_is(const char *p, size_t n, const char *word)
{
    size_t i;
    for (i = 0; i < n && word[i]; i++)
        if ((p[i] | 0x20) != word[i]) return 0;
    return i == n && !word[i];
}

/* The query's shape and literals; 0 when it is not one to prepare by
 * shape (another kind of statement, a ?, $, backslash or comment the
 * lexer leaves to the parser, too many literals, nothing to replace). */
static int query_shape(const char *sql, size_t n, shape_t *sh)
{
    unsigned char clause[64], in_list[64], between[64];
    size_t i, depth;
    int prev, first;
    sh->size = 0;
    sh->count = 0;
    depth = 0;
    clause[0] = CL_NONE;
    in_list[0] = between[0] = 0;
    prev = PREV_NONE;
    first = 1;
    i = 0;
    while (i < n) {
        char c;
        c = sql[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (sh->size && sh->text[sh->size - 1] != ' ' && !shape_put(sh, " ", 1)) return 0;
            i++;
            continue;
        }
        if (c == ';') {
            for (i++; i < n; i++)
                if (sql[i] != ' ' && sql[i] != '\t' && sql[i] != '\n' && sql[i] != '\r') return 0;
            break;
        }
        if (c == '?' || c == '$' || c == '\\' || (c == '-' && i + 1 < n && sql[i + 1] == '-') ||
            (c == '/' && i + 1 < n && sql[i + 1] == '*'))
            return 0;
        if (c == '"') {
            size_t j;
            for (j = i + 1; j < n; j++)
                if (sql[j] == '"') {
                    if (j + 1 < n && sql[j + 1] == '"') { j++; continue; }
                    break;
                }
            if (j >= n) return 0;
            if (!shape_put(sh, sql + i, j + 1 - i)) return 0;
            i = j + 1;
            prev = PREV_WORD;
            first = 0;
            continue;
        }
        if (c == '\'') {
            size_t j;
            int param;
            for (j = i + 1; j < n; j++)
                if (sql[j] == '\'') {
                    if (j + 1 < n && sql[j + 1] == '\'') { j++; continue; }
                    break;
                }
            if (j >= n) return 0;
            /* A string: where a quoted literal and an untyped parameter are
             * read alike (compared, assigned, listed), not in arithmetic,
             * where a parameter would take the other operand's type. */
            param = clause[depth] != CL_SELECT && clause[depth] != CL_GROUP && clause[depth] != CL_ORDER &&
                    clause[depth] != CL_RETURNING && clause[depth] != CL_NONE && clause[depth] != CL_OTHER &&
                    (prev == PREV_COMPARE || prev == PREV_BETWEEN ||
                     ((prev == PREV_OPEN || prev == PREV_COMMA) && (in_list[depth] || clause[depth] == CL_VALUES)));
            if (param && sh->count < SHAPE_LITERALS) {
                sh->literals[sh->count].string = 1;
                sh->literals[sh->count].at = sql + i + 1;
                sh->literals[sh->count].length = j - i - 1;
                sh->count++;
                if (!shape_put(sh, "?", 1)) return 0;
            } else if (param) return 0;
            else if (!shape_put(sh, sql + i, j + 1 - i)) return 0;
            i = j + 1;
            prev = PREV_LITERAL;
            continue;
        }
        if (c >= '0' && c <= '9') {
            size_t j;
            unsigned long v;
            int plain, param;
            v = 0;
            plain = 1;
            for (j = i; j < n && sql[j] >= '0' && sql[j] <= '9'; j++) {
                v = v * 10 + (unsigned long)(sql[j] - '0');
                if (v > 2147483647UL) plain = 0;
            }
            if (j < n && (sql[j] == '.' || sql[j] == '_' || (sql[j] | 0x20) == 'e' ||
                          ((sql[j] | 0x20) >= 'a' && (sql[j] | 0x20) <= 'z')))
                return 0;
            param = plain && clause[depth] != CL_SELECT && clause[depth] != CL_GROUP && clause[depth] != CL_ORDER &&
                    clause[depth] != CL_RETURNING && clause[depth] != CL_NONE && clause[depth] != CL_OTHER &&
                    (prev == PREV_COMPARE || prev == PREV_ARITH || prev == PREV_LIMIT || prev == PREV_BETWEEN ||
                     ((prev == PREV_OPEN || prev == PREV_COMMA) && (in_list[depth] || clause[depth] == CL_VALUES)));
            if (param && sh->count < SHAPE_LITERALS) {
                sh->literals[sh->count].string = 0;
                sh->literals[sh->count].integer = (long)v;
                sh->count++;
                if (!shape_put(sh, "?", 1)) return 0;
            } else if (param) return 0;
            else if (!shape_put(sh, sql + i, j - i)) return 0;
            i = j;
            prev = PREV_LITERAL;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (unsigned char)c >= 0x80) {
            size_t j;
            const char *w;
            for (j = i; j < n && ((sql[j] >= 'a' && sql[j] <= 'z') || (sql[j] >= 'A' && sql[j] <= 'Z') ||
                                  (sql[j] >= '0' && sql[j] <= '9') || sql[j] == '_' || (unsigned char)sql[j] >= 0x80);
                 j++)
                continue;
            /* E'...', B'...', X'...', N'...': a literal of its own kind. */
            if (j < n && sql[j] == '\'') return 0;
            w = sql + i;
            if (first) {
                if (!word_is(w, j - i, "select") && !word_is(w, j - i, "insert") && !word_is(w, j - i, "update") &&
                    !word_is(w, j - i, "delete"))
                    return 0;
                first = 0;
            }
            prev = PREV_WORD;
            if (word_is(w, j - i, "select")) { clause[depth] = CL_SELECT; in_list[depth] = 0; }
            else if (word_is(w, j - i, "from") || word_is(w, j - i, "join") || word_is(w, j - i, "using"))
                clause[depth] = CL_FROM;
            else if (word_is(w, j - i, "where")) clause[depth] = CL_WHERE;
            else if (word_is(w, j - i, "group")) clause[depth] = CL_GROUP;
            else if (word_is(w, j - i, "order")) clause[depth] = CL_ORDER;
            else if (word_is(w, j - i, "having")) clause[depth] = CL_HAVING;
            else if (word_is(w, j - i, "set")) clause[depth] = CL_SET;
            else if (word_is(w, j - i, "values")) clause[depth] = CL_VALUES;
            else if (word_is(w, j - i, "on")) clause[depth] = CL_ON;
            else if (word_is(w, j - i, "returning")) clause[depth] = CL_RETURNING;
            else if (word_is(w, j - i, "limit") || word_is(w, j - i, "offset")) {
                clause[depth] = CL_LIMIT;
                prev = PREV_LIMIT;
            } else if (word_is(w, j - i, "between")) {
                between[depth] = 1;
                prev = PREV_BETWEEN;
            } else if (word_is(w, j - i, "and") && between[depth]) {
                between[depth] = 0;
                prev = PREV_BETWEEN;
            } else if (word_is(w, j - i, "union") || word_is(w, j - i, "intersect") || word_is(w, j - i, "except") ||
                       word_is(w, j - i, "into") || word_is(w, j - i, "window") || word_is(w, j - i, "fetch") ||
                       word_is(w, j - i, "for") || word_is(w, j - i, "with"))
                clause[depth] = CL_OTHER;
            if (!shape_put(sh, w, j - i)) return 0;
            i = j;
            continue;
        }
        if (c == '(') {
            if (depth + 1 >= sizeof(clause)) return 0;
            depth++;
            /* A VALUES tuple's or an IN list's elements; a subquery's
             * SELECT says otherwise. */
            clause[depth] = clause[depth - 1];
            in_list[depth] = prev == PREV_WORD && sh->size >= 2 &&
                             word_is(sh->text + sh->size - 2, 2, "in") &&
                             (sh->size == 2 || sh->text[sh->size - 3] == ' ');
            between[depth] = 0;
            if (!shape_put(sh, "(", 1)) return 0;
            i++;
            prev = PREV_OPEN;
            continue;
        }
        if (c == ')') {
            if (!depth) return 0;
            depth--;
            if (!shape_put(sh, ")", 1)) return 0;
            i++;
            prev = PREV_OTHER;
            continue;
        }
        if (c == ',') {
            if (!shape_put(sh, ",", 1)) return 0;
            i++;
            prev = PREV_COMMA;
            continue;
        }
        {
            /* An operator: its characters together. */
            size_t j;
            for (j = i; j < n && strchr("+-*/<>=~!@#%^&|`:.[]{}", sql[j]); j++) {
                if (sql[j] == '-' && j + 1 < n && sql[j + 1] == '-') return 0;
                if (sql[j] == '/' && j + 1 < n && sql[j + 1] == '*') return 0;
                if (j > i && (sql[j] == '-' || sql[j] == '+') && sql[j - 1] != '<' && sql[j - 1] != '>' &&
                    sql[j - 1] != '=' && sql[j - 1] != '!')
                    break;
                if (sql[j] == '.' || sql[j] == '[' || sql[j] == ']' || sql[j] == '{' || sql[j] == '}') {
                    if (j == i) j++;
                    break;
                }
            }
            if (j == i) return 0;
            if (!shape_put(sh, sql + i, j - i)) return 0;
            if ((j - i == 1 && strchr("=<>", sql[i])) ||
                (j - i == 2 && (!memcmp(sql + i, "<>", 2) || !memcmp(sql + i, "!=", 2) || !memcmp(sql + i, "<=", 2) ||
                                !memcmp(sql + i, ">=", 2))))
                prev = PREV_COMPARE;
            else if (j - i == 1 && strchr("+-*/%", sql[i])) prev = PREV_ARITH;
            else prev = PREV_OTHER;
            i = j;
        }
    }
    return sh->count > 0 && depth == 0;
}

static unsigned long shape_hash(const char *p, size_t n)
{
    unsigned long h;
    size_t i;
    h = 2166136261UL;
    for (i = 0; i < n; i++) h = ((h ^ (unsigned char)p[i]) * 16777619UL) & 0xFFFFFFFFUL;
    return h;
}

static void shapes_free(client_t *c)
{
    size_t i;
    for (i = 0; i < c->shape_count; i++) {
        free(c->shapes[i].text);
        db_finalize(c->shapes[i].stmt);
    }
    free(c->shapes);
    c->shapes = NULL;
    c->shape_count = 0;
}

/* The prepared statement of the query's shape, its literals bound; NULL
 * when the text must run as it is. */
static db_stmt_t *shape_statement(server_t *s, client_t *c, const char *sql, shape_entry_t **out)
{
    static shape_t sh;
    shape_entry_t *e, *victim;
    unsigned long h;
    size_t i, k;
    *out = NULL;
    if (!query_shape(sql, strlen(sql), &sh)) return NULL;
    h = shape_hash(sh.text, sh.size);
    e = NULL;
    for (i = 0; i < c->shape_count; i++)
        if (c->shapes[i].hash == h && c->shapes[i].size == sh.size && !memcmp(c->shapes[i].text, sh.text, sh.size)) {
            e = &c->shapes[i];
            break;
        }
    if (!e) {
        if (!c->shapes) {
            c->shapes = (shape_entry_t *)calloc(SHAPE_ENTRIES, sizeof(*c->shapes));
            if (!c->shapes) return NULL;
        }
        if (c->shape_count < SHAPE_ENTRIES) victim = &c->shapes[c->shape_count++];
        else {
            victim = &c->shapes[0];
            for (i = 1; i < c->shape_count; i++)
                if (c->shapes[i].used < victim->used) victim = &c->shapes[i];
            free(victim->text);
            db_finalize(victim->stmt);
        }
        memset(victim, 0, sizeof(*victim));
        victim->text = (char *)malloc(sh.size + 1);
        if (!victim->text) {
            *victim = c->shapes[--c->shape_count];
            return NULL;
        }
        memcpy(victim->text, sh.text, sh.size + 1);
        victim->size = sh.size;
        victim->hash = h;
        if (db_prepare(s->db, sh.text, &victim->stmt) != DB_OK || db_parameter_count(victim->stmt) != sh.count) {
            db_finalize(victim->stmt);
            victim->stmt = NULL;
        }
        e = victim;
    }
    e->used = ++c->shape_tick;
    if (!e->stmt) return NULL;
    for (k = 0; k < sh.count; k++) {
        db_status_t status;
        if (!sh.literals[k].string) status = db_bind_integer(e->stmt, k + 1, sh.literals[k].integer);
        else {
            /* '' within the literal is one quote. */
            char *text;
            size_t a, b;
            text = (char *)malloc(sh.literals[k].length + 1);
            if (!text) return NULL;
            for (a = b = 0; a < sh.literals[k].length; a++) {
                text[b++] = sh.literals[k].at[a];
                if (sh.literals[k].at[a] == '\'') a++;
            }
            status = db_bind_untyped(e->stmt, k + 1, text, b);
            free(text);
        }
        if (status != DB_OK) return NULL;
    }
    *out = e;
    return e->stmt;
}

/* A shape whose statement failed: the text runs as it is from now on. */
static void shape_drop(shape_entry_t *e)
{
    if (!e) return;
    db_finalize(e->stmt);
    e->stmt = NULL;
}

static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
    (void)sig;
    stopping = 1;
}

static char *copy_text(const char *s, size_t n)
{
    char *t;
    t = (char *)malloc(n + 1);
    if (!t) return NULL;
    memcpy(t, s, n);
    t[n] = '\0';
    return t;
}

/* ---- replies ----------------------------------------------------------- */

static void send_error_fields(client_t *c, const char *severity, const char *sqlstate, const char *message,
                              long position)
{
    size_t at;
    char number[24];
    at = begin(&c->held, 'E');
    put_byte(&c->held, 'S'); put_string(&c->held, severity);
    put_byte(&c->held, 'V'); put_string(&c->held, severity);
    put_byte(&c->held, 'C'); put_string(&c->held, sqlstate);
    put_byte(&c->held, 'M'); put_string(&c->held, message);
    if (position > 0) {
        sprintf(number, "%ld", position);
        put_byte(&c->held, 'P'); put_string(&c->held, number);
    }
    put_byte(&c->held, 0);
    finish(&c->held, at);
}

static void send_db_error(server_t *s, client_t *c, const char *sql)
{
    const db_error_t *e;
    long position;
    e = db_last_error(s->db);
    position = 0;
    if (sql && e->offset && e->offset < strlen(sql)) {
        /* Characters, not bytes. */
        size_t i;
        for (i = 0; i <= e->offset; i++)
            if (((unsigned char)sql[i] & 0xC0) != 0x80) position++;
    }
    send_error_fields(c, "ERROR", e->sqlstate[0] ? e->sqlstate : db_status_sqlstate(e->code),
                      e->message[0] ? e->message : db_status_name(e->code), position);
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: %s: %s\n", c->pid, e->sqlstate, e->message);
}

static void parameter_status(client_t *c, const char *name, const char *value);

static void ready(server_t *s, client_t *c)
{
    size_t at;
    const char *zone;
    c->cancel_pending = 0;
    /* A changed TimeZone is reported, as PostgreSQL reports it. */
    zone = db_current_time_zone(s->db);
    if (strcmp(zone, c->zone_reported)) {
        strncpy(c->zone_reported, zone, sizeof(c->zone_reported) - 1);
        parameter_status(c, "TimeZone", c->zone_reported);
    }
    at = begin(&c->held, 'Z');
    put_byte(&c->held, !db_in_transaction(s->db) ? 'I' : c->failed ? 'E' : 'T');
    finish(&c->held, at);
}

static void command_complete(client_t *c, const char *tag)
{
    size_t at;
    at = begin(&c->held, 'C');
    put_string(&c->held, tag);
    finish(&c->held, at);
}

static void simple_message(client_t *c, int type)
{
    size_t at;
    at = begin(&c->held, type);
    finish(&c->held, at);
}

/* ---- SQL text ---------------------------------------------------------- */

/* Past white space and comments from i. */
static size_t skip_space(const char *sql, size_t n, size_t i)
{
    for (;;) {
        while (i < n && (sql[i] == ' ' || sql[i] == '\t' || sql[i] == '\n' || sql[i] == '\r' || sql[i] == '\f')) i++;
        if (i + 1 < n && sql[i] == '-' && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') i++;
        } else if (i + 1 < n && sql[i] == '/' && sql[i + 1] == '*') {
            int depth;
            depth = 1;
            i += 2;
            while (i < n && depth) {
                if (i + 1 < n && sql[i] == '/' && sql[i + 1] == '*') { depth++; i += 2; }
                else if (i + 1 < n && sql[i] == '*' && sql[i + 1] == '/') { depth--; i += 2; }
                else i++;
            }
        } else return i;
    }
}

/* The word at i, lower case, into w (size 32); its end. */
static size_t word_at(const char *sql, size_t n, size_t i, char *w)
{
    size_t k;
    k = 0;
    while (i < n && ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') || sql[i] == '_')) {
        if (k < 31) w[k++] = (char)(sql[i] >= 'A' && sql[i] <= 'Z' ? sql[i] + 32 : sql[i]);
        i++;
    }
    w[k] = '\0';
    return i;
}

/* The first words of a statement, lower case. */
static void first_words(const char *sql, size_t n, char w[3][32])
{
    size_t i;
    int k;
    i = 0;
    for (k = 0; k < 3; k++) {
        i = skip_space(sql, n, i);
        i = word_at(sql, n, i, w[k]);
    }
}

/* The end of a dollar quote's tag at i ($tag$), or 0. */
static size_t dollar_tag(const char *sql, size_t n, size_t i)
{
    size_t k;
    if (sql[i] != '$') return 0;
    for (k = i + 1; k < n && ((sql[k] >= 'a' && sql[k] <= 'z') || (sql[k] >= 'A' && sql[k] <= 'Z') ||
                              (sql[k] >= '0' && sql[k] <= '9' && k > i + 1) || sql[k] == '_'); k++) {}
    return k < n && sql[k] == '$' ? k + 1 : 0;
}

/* Where the statement starting at i ends: past its semicolon, or n. *end
 * is where its text ends (the semicolon itself excluded). Quotes, dollar
 * quotes, comments and BEGIN ... END blocks keep their semicolons. */
static size_t statement_end(const char *sql, size_t n, size_t i, size_t *end)
{
    script_block_t block;
    memset(&block, 0, sizeof(block));
    while (i < n) {
        char ch;
        ch = sql[i];
        if (ch == '\'' || ch == '"') {
            int escapes;
            escapes = ch == '\'' && i > 0 && (sql[i - 1] == 'E' || sql[i - 1] == 'e') &&
                      (i < 2 || !((sql[i - 2] >= 'a' && sql[i - 2] <= 'z') || (sql[i - 2] >= 'A' && sql[i - 2] <= 'Z') ||
                                  sql[i - 2] == '_' || (sql[i - 2] >= '0' && sql[i - 2] <= '9')));
            script_block_word(&block);
            for (i++; i < n; i++) {
                if (escapes && sql[i] == '\\') { i++; continue; }
                if (sql[i] == ch) {
                    if (i + 1 < n && sql[i + 1] == ch) { i++; continue; }
                    break;
                }
            }
            i++;
            continue;
        }
        if (ch == '$') {
            size_t tag;
            tag = dollar_tag(sql, n, i);
            if (tag) {
                size_t length, k;
                length = tag - i;
                script_block_word(&block);
                for (k = tag; k + length <= n; k++)
                    if (sql[k] == '$' && !memcmp(sql + k, sql + i, length)) break;
                i = k + length <= n ? k + length : n;
                continue;
            }
        }
        if ((ch == '-' && i + 1 < n && sql[i + 1] == '-') || (ch == '/' && i + 1 < n && sql[i + 1] == '*')) {
            script_block_word(&block);
            i = skip_space(sql, n, i);
            continue;
        }
        if (ch == ';' && !script_block_open(&block)) {
            *end = i;
            return i + 1;
        }
        script_block_char(&block, ch);
        i++;
    }
    *end = n;
    return n;
}

/* $n placeholders become ?; occurrence[k] is the n of the k-th. Quotes,
 * dollar quotes and comments are left as they are. */
static char *rewrite_parameters(const char *sql, size_t n, int **occurrence, int *count, int *largest)
{
    char *out;
    size_t i, o;
    int capacity;
    out = (char *)malloc(n + 1);
    *occurrence = NULL;
    *count = *largest = 0;
    capacity = 0;
    if (!out) return NULL;
    for (i = o = 0; i < n; ) {
        char ch;
        ch = sql[i];
        if (ch == '\'' || ch == '"') {
            size_t start;
            start = i;
            for (i++; i < n; i++) {
                if (sql[i] == '\\' && ch == '\'' && start > 0 && (sql[start - 1] == 'E' || sql[start - 1] == 'e')) {
                    i++;
                    continue;
                }
                if (sql[i] == ch) {
                    if (i + 1 < n && sql[i + 1] == ch) { i++; continue; }
                    break;
                }
            }
            if (i < n) i++;
            memcpy(out + o, sql + start, i - start);
            o += i - start;
            continue;
        }
        if (ch == '$' && i + 1 < n && sql[i + 1] >= '0' && sql[i + 1] <= '9' &&
            !(i > 0 && ((sql[i - 1] >= 'a' && sql[i - 1] <= 'z') || (sql[i - 1] >= 'A' && sql[i - 1] <= 'Z') ||
                        sql[i - 1] == '_' || (sql[i - 1] >= '0' && sql[i - 1] <= '9')))) {
            long number;
            number = 0;
            for (i++; i < n && sql[i] >= '0' && sql[i] <= '9'; i++)
                if (number < 100000) number = number * 10 + (sql[i] - '0');
            if (*count == capacity) {
                int *grown;
                capacity = capacity ? capacity * 2 : 8;
                grown = (int *)realloc(*occurrence, (size_t)capacity * sizeof(int));
                if (!grown) { free(out); free(*occurrence); *occurrence = NULL; return NULL; }
                *occurrence = grown;
            }
            (*occurrence)[(*count)++] = (int)number;
            if (number > *largest) *largest = (int)number;
            out[o++] = '?';
            continue;
        }
        if (ch == '$') {
            size_t tag;
            tag = dollar_tag(sql, n, i);
            if (tag) {
                size_t length, k, end;
                length = tag - i;
                for (k = tag; k + length <= n; k++)
                    if (sql[k] == '$' && !memcmp(sql + k, sql + i, length)) break;
                end = k + length <= n ? k + length : n;
                memcpy(out + o, sql + i, end - i);
                o += end - i;
                i = end;
                continue;
            }
        }
        if ((ch == '-' && i + 1 < n && sql[i + 1] == '-') || (ch == '/' && i + 1 < n && sql[i + 1] == '*')) {
            size_t end;
            end = skip_space(sql, n, i);
            memcpy(out + o, sql + i, end - i);
            o += end - i;
            i = end;
            continue;
        }
        out[o++] = ch;
        i++;
    }
    out[o] = '\0';
    return out;
}

/* Transaction control, and what runs only outside a transaction. */
static int controls_transaction(char w[3][32])
{
    return !strcmp(w[0], "begin") || !strcmp(w[0], "start") || !strcmp(w[0], "commit") || !strcmp(w[0], "end") ||
           !strcmp(w[0], "rollback") || !strcmp(w[0], "abort") || !strcmp(w[0], "savepoint") ||
           !strcmp(w[0], "release") || !strcmp(w[0], "vacuum") || !strcmp(w[0], "checkpoint") ||
           (!strcmp(w[0], "prepare") && !strcmp(w[1], "transaction"));
}

/* In a failed transaction block: what may still run. */
static int ends_failed_block(char w[3][32])
{
    return !strcmp(w[0], "rollback") || !strcmp(w[0], "abort") || !strcmp(w[0], "commit") || !strcmp(w[0], "end");
}

/* The command tag: CREATE TABLE, DROP INDEX, ... from the text when the
 * engine names none. */
static void text_tag(char w[3][32], char *tag)
{
    const char *first;
    size_t k;
    first = w[0];
    if (!strcmp(first, "create") || !strcmp(first, "drop") || !strcmp(first, "alter")) {
        const char *second;
        second = w[1];
        if (!strcmp(second, "or")) second = "function";   /* CREATE OR REPLACE x: rare beyond these */
        if (!strcmp(second, "unique")) second = "index";
        if (!strcmp(second, "temp") || !strcmp(second, "temporary") || !strcmp(second, "unlogged") ||
            !strcmp(second, "global") || !strcmp(second, "local")) second = w[2][0] ? w[2] : "table";
        if (!strcmp(second, "materialized")) second = "materialized view";
        sprintf(tag, "%.31s %.31s", first, second);
    } else if (!strcmp(first, "start")) strcpy(tag, "start transaction");
    else if (!strcmp(first, "end")) strcpy(tag, "commit");
    else if (!strcmp(first, "abort")) strcpy(tag, "rollback");
    else if (!strcmp(first, "truncate")) strcpy(tag, "truncate table");
    else if (!strcmp(first, "refresh")) strcpy(tag, "refresh materialized view");
    else if (!strcmp(first, "discard")) sprintf(tag, "discard %.31s", w[1][0] ? w[1] : "all");
    else if (!strcmp(first, "reset")) strcpy(tag, "reset");
    else strcpy(tag, first[0] ? first : "select");
    for (k = 0; tag[k]; k++) if (tag[k] >= 'a' && tag[k] <= 'z') tag[k] = (char)(tag[k] - 32);
}

/* ---- values ------------------------------------------------------------ */

static int needs_array_quotes(const char *s, size_t n)
{
    size_t i;
    if (!n || (n == 4 && (s[0] == 'N' || s[0] == 'n') && (s[1] == 'U' || s[1] == 'u') &&
               (s[2] == 'L' || s[2] == 'l') && (s[3] == 'L' || s[3] == 'l')))
        return 1;
    for (i = 0; i < n; i++)
        if (s[i] == '"' || s[i] == '\\' || s[i] == '{' || s[i] == '}' || s[i] == ',' || s[i] == ' ' ||
            s[i] == '\t' || s[i] == '\n' || s[i] == '\r')
            return 1;
    return 0;
}

/* An interval view as PostgreSQL prints it ("postgres" style). */
static void interval_text(buffer_t *b, int type, const char *s, size_t n)
{
    char out[96];
    size_t i;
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
        put_bytes(b, out, strlen(out));
        return;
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
        put_bytes(b, out, strlen(out));
        /* The clock part unless it is zero beside days. */
        if (!days || strspn(s + clock, "0:.") != n - clock) {
            if (days) put_byte(b, ' ');
            if (negative) put_byte(b, '-');
            put_bytes(b, s + clock, n - clock);
        }
    }
}

static void scalar_text(buffer_t *b, int type, long integer, const char *text, size_t size)
{
    char number[32];
    size_t i;
    static const char hex[] = "0123456789abcdef";
    switch (type) {
    case DB_INTEGER:
        sprintf(number, "%ld", integer);
        put_bytes(b, number, strlen(number));
        break;
    case DB_BOOLEAN:
        put_byte(b, integer ? 't' : 'f');
        break;
    case DB_BINARY:
        put_bytes(b, "\\x", 2);
        if (reserve(b, size * 2)) {
            for (i = 0; i < size; i++) {
                b->data[b->used++] = (unsigned char)hex[((const unsigned char *)text)[i] >> 4];
                b->data[b->used++] = (unsigned char)hex[((const unsigned char *)text)[i] & 15];
            }
        }
        break;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        interval_text(b, type, text, size);
        break;
    case DB_TIMESTAMP_TZ: case DB_TIME_TZ:
        /* +HH:00 as PostgreSQL writes it, +HH. */
        if (size >= 6 && (text[size - 6] == '+' || text[size - 6] == '-') && text[size - 3] == ':' &&
            text[size - 2] == '0' && text[size - 1] == '0')
            size -= 3;
        put_bytes(b, text, size);
        break;
    default:
        put_bytes(b, text, size);
    }
}

static void value_text(buffer_t *b, int type, long integer, const db_text_t *view);

static void array_text(buffer_t *b, int type, const db_text_t *view)
{
    int element, valid, first;
    size_t offset;
    long integer;
    db_text_t text;
    char scratch[DB_ELEMENT_BUFFER];
    element = type >= DB_MULTISET ? type - DB_MULTISET : type - DB_ARRAY;
    put_byte(b, '{');
    offset = 0;
    first = 1;
    while (db_collection_next(view, (db_type_t)element, &offset, &valid, &integer, &text, scratch)) {
        if (!first) put_byte(b, ',');
        first = 0;
        if (!valid) { put_bytes(b, "NULL", 4); continue; }
        if (element >= DB_ARRAY) { array_text(b, element, &text); continue; }
        {
            buffer_t one;
            memset(&one, 0, sizeof(one));
            scalar_text(&one, element, integer, text.data, text.size);
            if (one.failed) b->failed = 1;
            else if (needs_array_quotes((const char *)one.data, one.used)) {
                size_t i;
                put_byte(b, '"');
                for (i = 0; i < one.used; i++) {
                    if (one.data[i] == '"' || one.data[i] == '\\') put_byte(b, '\\');
                    put_byte(b, one.data[i]);
                }
                put_byte(b, '"');
            } else put_bytes(b, one.data, one.used);
            free(one.data);
        }
    }
    put_byte(b, '}');
}

static void value_text(buffer_t *b, int type, long integer, const db_text_t *view)
{
    if (type >= DB_ARRAY) array_text(b, type, view);
    else scalar_text(b, type, integer, view ? view->data : NULL, view ? view->size : 0);
}

static int little_endian(void)
{
    unsigned int one;
    one = 1;
    return *(unsigned char *)&one == 1;
}

/* NUMERIC's binary form: base 10000 digits around the point. */
static int numeric_binary(buffer_t *b, const char *s, size_t n)
{
    char integer_part[96], fraction[96];
    size_t i, ni, nf;
    int negative, groups[96], count, weight, k, dscale, lead;
    i = 0;
    negative = n && s[0] == '-';
    if (n && (s[0] == '-' || s[0] == '+')) i++;
    ni = nf = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9' && ni < sizeof(integer_part) - 1) integer_part[ni++] = s[i++];
    if (i < n && s[i] == '.') i++;
    while (i < n && s[i] >= '0' && s[i] <= '9' && nf < sizeof(fraction) - 1) fraction[nf++] = s[i++];
    if (i != n) return 0;
    dscale = (int)nf;
    /* Integer digits in groups from the point leftwards. */
    lead = 0;
    while (lead < (int)ni && integer_part[lead] == '0') lead++;
    count = 0;
    {
        int digits, first;
        digits = (int)ni - lead;
        first = digits % 4 ? digits % 4 : 4;
        weight = digits ? (digits + 3) / 4 - 1 : -1;
        for (k = lead; k < (int)ni; ) {
            int g, take;
            take = k == lead ? first : 4;
            for (g = 0; take--; k++) g = g * 10 + (integer_part[k] - '0');
            groups[count++] = g;
        }
    }
    for (k = 0; k < (int)nf; k += 4) {
        int g, j;
        for (g = 0, j = 0; j < 4; j++) g = g * 10 + (k + j < (int)nf ? fraction[k + j] - '0' : 0);
        groups[count++] = g;
    }
    /* Leading zero groups (a value below one) and trailing ones go. */
    k = 0;
    if (weight < 0) {
        while (k < count && groups[k] == 0) { k++; weight--; }
    }
    while (count > k && groups[count - 1] == 0) count--;
    if (count == k) weight = 0;
    put_int32(b, 8 + 2 * (count - k));
    put_int16(b, count - k);
    put_int16(b, weight);
    put_int16(b, count == k ? 0 : negative ? 0x4000 : 0);
    put_int16(b, dscale);
    for (; k < count; k++) put_int16(b, groups[k]);
    return 1;
}

/* A value in binary; 0 when its type has none here. */
static int value_binary(buffer_t *b, int type, long integer, const db_text_t *view)
{
    unsigned char x[8];
    size_t i, n;
    const char *s;
    s = view ? view->data : NULL;
    n = view ? view->size : 0;
    switch (type) {
    case DB_INTEGER:
        put_int32(b, 4);
        put_int32(b, integer);
        return 1;
    case DB_BOOLEAN:
        put_int32(b, 1);
        put_byte(b, integer != 0);
        return 1;
    case DB_TEXT: case DB_BINARY:
        put_int32(b, (long)n);
        put_bytes(b, s, n);
        return 1;
    case DB_BIGINT:
        if (!be64_parse(x, s, n)) return 0;
        put_int32(b, 8);
        put_bytes(b, x, 8);
        return 1;
    case DB_DOUBLE: {
        double d;
        unsigned char raw[sizeof(double)];
        char text[64];
        if (n >= sizeof(text) || sizeof(double) != 8) return 0;
        memcpy(text, s, n);
        text[n] = '\0';
        d = strtod(text, NULL);
        memcpy(raw, &d, 8);
        put_int32(b, 8);
        for (i = 0; i < 8; i++) put_byte(b, raw[little_endian() ? 7 - i : i]);
        return 1;
    }
    case DB_DECIMAL:
        return numeric_binary(b, s, n);
    case DB_DATE: {
        long days;
        i = 0;
        if (!parse_date(s, n, &i, &days)) return 0;
        put_int32(b, 4);
        put_int32(b, days);
        return 1;
    }
    case DB_TIME: {
        long seconds, micros;
        i = 0;
        if (!parse_clock(s, n, &i, &seconds, &micros)) return 0;
        micros_be64(x, 0, seconds, micros);
        put_int32(b, 8);
        put_bytes(b, x, 8);
        return 1;
    }
    case DB_TIME_TZ: {
        long seconds, micros, east;
        i = 0;
        if (!parse_clock(s, n, &i, &seconds, &micros) || !parse_zone(s, n, &i, &east)) return 0;
        micros_be64(x, 0, seconds, micros);
        put_int32(b, 12);
        put_bytes(b, x, 8);
        put_int32(b, -east);
        return 1;
    }
    case DB_TIMESTAMP: case DB_TIMESTAMP_TZ: {
        long days, seconds, micros, east;
        i = 0;
        if (!parse_date(s, n, &i, &days) || i >= n || (s[i] != ' ' && s[i] != 'T')) return 0;
        i++;
        if (!parse_clock(s, n, &i, &seconds, &micros)) return 0;
        east = 0;
        if (type == DB_TIMESTAMP_TZ && !parse_zone(s, n, &i, &east)) return 0;
        seconds -= east;
        micros_be64(x, days, seconds, micros);
        put_int32(b, 8);
        put_bytes(b, x, 8);
        return 1;
    }
    case DB_INTERVAL_YM: {
        long y, m;
        int negative;
        i = 0;
        negative = n && s[0] == '-';
        if (negative) i++;
        y = digits_at(s, n, &i, 12);
        if (i < n && s[i] == '-') i++;
        m = digits_at(s, n, &i, 4);
        put_int32(b, 16);
        memset(x, 0, 8);
        put_bytes(b, x, 8);
        put_int32(b, 0);
        put_int32(b, (negative ? -1 : 1) * (y * 12 + m));
        return 1;
    }
    case DB_INTERVAL_DT: {
        long days, seconds, micros;
        int negative;
        size_t mark;
        i = 0;
        negative = n && s[0] == '-';
        if (negative) i++;
        mark = i;
        days = digits_at(s, n, &i, 12);
        if (i < n && s[i] == ' ') i++;
        else { days = 0; i = mark; }
        if (!parse_clock(s, n, &i, &seconds, &micros)) return 0;
        micros_be64(x, 0, seconds, micros);
        if (negative) be64_negate(x);
        put_int32(b, 16);
        put_bytes(b, x, 8);
        put_int32(b, negative ? -days : days);
        put_int32(b, 0);
        return 1;
    }
    default:
        return 0;
    }
}

/* ---- parameters -------------------------------------------------------- */

static int text_oid(unsigned long oid)
{
    return oid == 0 || oid == 25 || oid == 1043 || oid == 1042 || oid == 19 || oid == 705 || oid == 114 ||
           oid == 3802 || oid == 2950;
}

static unsigned long wanted_oid(statement_t *st, int number)
{
    int k, size;
    if (st->oids && number <= st->params && st->oids[number - 1]) return st->oids[number - 1];
    for (k = 0; k < st->occurrences; k++)
        if (st->occurrence[k] == number) {
            int type;
            type = (int)db_parameter_type(st->stmt, (size_t)k + 1);
            return type == DB_NULL ? 25 : type_oid(type, &size);
        }
    return 25;
}

/* A bytea parameter's text: \x hex, or escapes. */
static unsigned char *bytea_text(const char *s, size_t n, size_t *out)
{
    unsigned char *b;
    size_t i, o;
    b = (unsigned char *)malloc(n + 1);
    if (!b) return NULL;
    o = 0;
    if (n >= 2 && s[0] == '\\' && s[1] == 'x') {
        for (i = 2; i + 1 < n; i += 2) {
            int hi, lo;
            hi = s[i] <= '9' ? s[i] - '0' : (s[i] | 32) - 'a' + 10;
            lo = s[i + 1] <= '9' ? s[i + 1] - '0' : (s[i + 1] | 32) - 'a' + 10;
            b[o++] = (unsigned char)(hi * 16 + lo);
        }
    } else {
        for (i = 0; i < n; i++) {
            if (s[i] == '\\' && i + 1 < n && s[i + 1] == '\\') { b[o++] = '\\'; i++; }
            else if (s[i] == '\\' && i + 3 < n) {
                b[o++] = (unsigned char)(((s[i + 1] - '0') << 6) | ((s[i + 2] - '0') << 3) | (s[i + 3] - '0'));
                i += 3;
            } else b[o++] = (unsigned char)s[i];
        }
    }
    *out = o;
    return b;
}

/* One value for engine parameter index (from one), as the client sent it. */
static db_status_t bind_one(db_stmt_t *stmt, size_t index, unsigned long oid, int format, const unsigned char *data,
                            long length)
{
    const char *s;
    size_t n;
    char text[96];
    if (length < 0) return db_bind_null(stmt, index);
    s = (const char *)data;
    n = (size_t)length;
    if (format == 1) {
        /* Binary: the type's own bytes, read into its text. */
        switch (oid) {
        case 16:
            return length == 1 ? db_bind_boolean(stmt, index, data[0] != 0) : DB_TYPE;
        case 21:
            return length == 2 ? db_bind_integer(stmt, index, get_int16(data)) : DB_TYPE;
        case 23:
            return length == 4 ? db_bind_integer(stmt, index, get_int32_signed(data)) : DB_TYPE;
        case 20:
            if (length != 8) return DB_TYPE;
            be64_text(data, text);
            return db_bind_bigint(stmt, index, text);
        case 700: case 701: {
            unsigned char raw[8];
            double d;
            int i;
            if (length == 4) {
                float f;
                for (i = 0; i < 4; i++) raw[i] = data[little_endian() ? 3 - i : i];
                memcpy(&f, raw, 4);
                d = f;
            } else if (length == 8) {
                for (i = 0; i < 8; i++) raw[i] = data[little_endian() ? 7 - i : i];
                memcpy(&d, raw, 8);
            } else return DB_TYPE;
            return db_bind_double(stmt, index, d);
        }
        case 17:
            return db_bind_blob(stmt, index, data, n);
        case 1082: {
            long y, m, d;
            if (length != 4) return DB_TYPE;
            civil_from_days(get_int32_signed(data) + PG_EPOCH_DAYS, &y, &m, &d);
            sprintf(text, "%04ld-%02ld-%02ld", y, m, d);
            return db_bind_date(stmt, index, text);
        }
        case 1114: case 1184: {
            long days, seconds, micros, y, m, d;
            if (length != 8) return DB_TYPE;
            be64_micros(data, &days, &seconds, &micros);
            civil_from_days(days + PG_EPOCH_DAYS, &y, &m, &d);
            sprintf(text, "%04ld-%02ld-%02ld %02ld:%02ld:%02ld.%06ld%s", y, m, d, seconds / 3600, seconds / 60 % 60,
                    seconds % 60, micros, oid == 1184 ? "+00:00" : "");
            return db_bind_timestamp(stmt, index, text);
        }
        case 1083: {
            long days, seconds, micros;
            if (length != 8) return DB_TYPE;
            be64_micros(data, &days, &seconds, &micros);
            sprintf(text, "%02ld:%02ld:%02ld.%06ld", seconds / 3600, seconds / 60 % 60, seconds % 60, micros);
            return db_bind_time(stmt, index, text);
        }
        case 1700: {
            int count, weight, sign, dscale, k, digit;
            char *t;
            size_t o;
            db_status_t status;
            if (length < 8) return DB_TYPE;
            count = get_int16(data);
            weight = get_int16(data + 2);
            sign = get_int16(data + 4) & 0xFFFF;
            dscale = get_int16(data + 6);
            if (count < 0 || length != 8 + 2 * count || dscale < 0) return DB_TYPE;
            t = (char *)malloc((size_t)(count + weight + 4) * 4 + (size_t)dscale + 16);
            if (!t) return DB_NOMEM;
            o = 0;
            if (sign == 0x4000) t[o++] = '-';
            if (weight < 0) t[o++] = '0';
            for (k = 0; k <= weight; k++) {
                digit = k < count ? get_int16(data + 8 + 2 * k) : 0;
                o += (size_t)sprintf(t + o, k ? "%04d" : "%d", digit);
            }
            if (dscale > 0) {
                int written;
                t[o++] = '.';
                written = 0;
                for (k = weight + 1; written < dscale; k++) {
                    char group[8];
                    int j;
                    digit = k >= 0 && k < count ? get_int16(data + 8 + 2 * k) : 0;
                    sprintf(group, "%04d", digit);
                    for (j = 0; j < 4 && written < dscale; j++, written++) t[o++] = group[j];
                }
            }
            t[o] = '\0';
            status = db_bind_decimal(stmt, index, t);
            free(t);
            return status;
        }
        case 25: case 1043: case 1042: case 19: case 705: case 114: case 0:
            return db_bind_text(stmt, index, s, n);
        case 2950:
            if (length != 16) return DB_TYPE;
            sprintf(text, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", data[0], data[1],
                    data[2], data[3], data[4], data[5], data[6], data[7], data[8], data[9], data[10], data[11],
                    data[12], data[13], data[14], data[15]);
            return db_bind_text(stmt, index, text, 36);
        default:
            return DB_TYPE;
        }
    }
    if (text_oid(oid)) return db_bind_untyped(stmt, index, s, n);
    if (oid == 17) {
        unsigned char *bytes;
        size_t size;
        db_status_t status;
        bytes = bytea_text(s, n, &size);
        if (!bytes) return DB_NOMEM;
        status = db_bind_blob(stmt, index, bytes, size);
        free(bytes);
        return status;
    }
    if (oid == 21 || oid == 23 || oid == 20) {
        unsigned char x[8];
        if (n < sizeof(text) && be64_parse(x, s, n)) {
            memcpy(text, s, n);
            text[n] = '\0';
            if (n <= 9 || (oid != 20 && n <= 10)) return db_bind_integer(stmt, index, strtol(text, NULL, 10));
            return db_bind_bigint(stmt, index, text);
        }
        return db_bind_untyped(stmt, index, s, n);
    }
    if (oid == 1184 || oid == 1266) {
        /* +HH as +HH:00, as the engine reads displacements. */
        if (n + 3 < sizeof(text) && n >= 3 && (s[n - 3] == '+' || s[n - 3] == '-')) {
            memcpy(text, s, n);
            memcpy(text + n, ":00", 4);
            return oid == 1184 ? db_bind_timestamp(stmt, index, text) : db_bind_time(stmt, index, text);
        }
    }
    if (n < sizeof(text)) {
        memcpy(text, s, n);
        text[n] = '\0';
        switch (oid) {
        case 16: {
            char c0;
            c0 = n ? (char)(s[0] | 32) : 0;
            if (c0 == 't' || c0 == 'y' || c0 == '1' || (c0 == 'o' && n > 1 && (s[1] | 32) == 'n'))
                return db_bind_boolean(stmt, index, 1);
            if (c0 == 'f' || c0 == 'n' || c0 == '0' || c0 == 'o') return db_bind_boolean(stmt, index, 0);
            return db_bind_untyped(stmt, index, s, n);
        }
        case 700: case 701: {
            char *end;
            double d;
            d = strtod(text, &end);
            if (*end) return db_bind_untyped(stmt, index, s, n);
            return db_bind_double(stmt, index, d);
        }
        case 1700: return db_bind_decimal(stmt, index, text);
        case 1082: return db_bind_date(stmt, index, text);
        case 1083: return db_bind_time(stmt, index, text);
        case 1114: case 1184: return db_bind_timestamp(stmt, index, text);
        default: break;
        }
    }
    return db_bind_untyped(stmt, index, s, n);
}

/* ---- results ----------------------------------------------------------- */

static void row_description(client_t *c, db_stmt_t *stmt, const short *formats, int format_count)
{
    size_t at, i, columns;
    columns = db_column_count(stmt);
    at = begin(&c->held, 'T');
    put_int16(&c->held, (long)columns);
    for (i = 0; i < columns; i++) {
        int type, size, format;
        unsigned long oid;
        type = (int)db_column_type(stmt, i);
        oid = type == DB_NULL ? 25 : type_oid(type, &size);
        if (type == DB_NULL) size = -1;
        format = format_count == 1 ? formats[0] : (int)i < format_count ? formats[i] : 0;
        put_string(&c->held, db_column_name(stmt, i));
        put_int32(&c->held, 0);
        put_int16(&c->held, 0);
        put_int32(&c->held, (long)oid);
        put_int16(&c->held, size);
        put_int32(&c->held, -1);
        put_int16(&c->held, format);
    }
    finish(&c->held, at);
}

/* One row of batch as a DataRow; 0 when a binary format is not to be had. */
static int data_row(client_t *c, const db_batch_t *batch, size_t r, const short *formats, int format_count)
{
    size_t at, k, start;
    start = c->held.used;
    at = begin(&c->held, 'D');
    put_int16(&c->held, (long)batch->column_count);
    for (k = 0; k < batch->column_count; k++) {
        const db_vector_t *v;
        int format;
        long integer;
        v = &batch->columns[k];
        format = format_count == 1 ? formats[0] : (int)k < format_count ? formats[k] : 0;
        if (!v->valid[r]) { put_int32(&c->held, -1); continue; }
        integer = v->integers ? v->integers[r] : 0;
        if (format == 1) {
            if (!value_binary(&c->held, (int)v->type, integer, v->texts ? &v->texts[r] : NULL)) {
                c->held.used = start;
                return 0;
            }
        } else {
            size_t mark;
            mark = c->held.used;
            put_int32(&c->held, 0);
            value_text(&c->held, (int)v->type, integer, v->texts ? &v->texts[r] : NULL);
            if (!c->held.failed) set_int32(c->held.data + mark, (unsigned long)(c->held.used - mark - 4));
        }
    }
    finish(&c->held, at);
    return 1;
}

static void complete_tag(client_t *c, db_stmt_t *stmt, const char *sql, unsigned long rows)
{
    char words[3][32], tag[96];
    const char *engine;
    first_words(sql, strlen(sql), words);
    engine = db_command_tag(stmt);
    if (engine && !strcmp(engine, "SELECT")) {
        if (!strcmp(words[0], "show")) strcpy(tag, "SHOW");
        else if (!strcmp(words[0], "explain")) strcpy(tag, "EXPLAIN");
        else if (!strcmp(words[0], "fetch") || !strcmp(words[0], "move"))
            sprintf(tag, "%s %lu", words[0][0] == 'f' ? "FETCH" : "MOVE", rows);
        else if (!strcmp(words[0], "create")) sprintf(tag, "SELECT %lu", (unsigned long)db_changes(stmt));
        else sprintf(tag, "SELECT %lu", rows);
    } else if (engine && !strcmp(engine, "INSERT"))
        sprintf(tag, "INSERT 0 %lu", (unsigned long)db_changes(stmt));
    else if (engine && (!strcmp(engine, "UPDATE") || !strcmp(engine, "DELETE") || !strcmp(engine, "MERGE")))
        sprintf(tag, "%s %lu", engine, (unsigned long)db_changes(stmt));
    else if (engine && !strcmp(engine, "ROLLBACK") && !strcmp(words[0], "release")) strcpy(tag, "RELEASE");
    else if (engine && strcmp(engine, "SET")) {
        if (!strcmp(words[0], "start")) strcpy(tag, "START TRANSACTION");
        else strcpy(tag, engine);
    } else if (!strcmp(words[0], "copy")) sprintf(tag, "COPY %lu", (unsigned long)db_changes(stmt));
    else text_tag(words, tag);
    command_complete(c, tag);
}

/* ---- the database's holder -------------------------------------------- */

/* The connection's session in use (its parked transaction back); 0 when
 * the switch failed (memory) and the message must wait. */
static int use_session(server_t *s, client_t *c)
{
    return db_session_use(s->db, c->session) == DB_OK;
}

/* Milliseconds of a clock that only goes forward. */
static long now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return (long)time(NULL) * 1000L;
    return (long)t.tv_sec * 1000L + (long)(t.tv_nsec / 1000000L);
}

/* ---- activity, cancellation, the slow-statement log --------------------- */

static double now_seconds(void)
{
    struct timeval t;
    if (gettimeofday(&t, NULL) != 0) return (double)time(NULL);
    return (double)t.tv_sec + (double)t.tv_usec / 1e6;
}

/* track_activity_query_size: a longer query is cut, at a character. */
#define ACTIVITY_QUERY_SIZE 1024

/* The time a log line begins with: PostgreSQL's default log_line_prefix,
 * '%m [%p] ', the time in UTC to the millisecond and the connection. */
static void log_stamp(char *out, size_t room, double now)
{
    time_t whole;
    struct tm utc;
    char day[32];
    whole = (time_t)now;
    if (!gmtime_r(&whole, &utc) || !strftime(day, sizeof(day), "%Y-%m-%d %H:%M:%S", &utc)) day[0] = '\0';
    if (room > 48) sprintf(out, "%s.%03d UTC", day, (int)((now - (double)whole) * 1000.0) % 1000);
    else if (room) out[0] = '\0';
}

/* A word, whole and without regard to case, somewhere in sql. */
static int has_word(const char *sql, size_t n, const char *word)
{
    size_t i, k, w;
    w = strlen(word);
    for (i = 0; i + w <= n; i++) {
        if (i && (isalnum((unsigned char)sql[i - 1]) || sql[i - 1] == '_')) continue;
        for (k = 0; k < w && tolower((unsigned char)sql[i + k]) == word[k]; k++) {}
        if (k == w && (i + w == n || (!isalnum((unsigned char)sql[i + w]) && sql[i + w] != '_'))) return 1;
    }
    return 0;
}

/* log_statement's class of one statement, as PostgreSQL's: 1 ddl, 2 a
 * data change (mod), 3 any other. */
static int statement_class(const char *sql, size_t n)
{
    static const char *const ddl[] = { "create", "alter", "drop", "grant", "revoke", "comment", "security", NULL };
    static const char *const mod[] = { "insert", "update", "delete", "merge", "truncate", "replace", "upsert",
                                       "load", NULL };
    char w[3][32];
    size_t k;
    first_words(sql, n, w);
    for (k = 0; ddl[k]; k++)
        if (!strcmp(w[0], ddl[k])) return 1;
    for (k = 0; mod[k]; k++)
        if (!strcmp(w[0], mod[k])) return 2;
    if (!strcmp(w[0], "copy")) return has_word(sql, n, "from") ? 2 : 3;
    if (!strcmp(w[0], "with") || (!strcmp(w[0], "explain") && has_word(sql, n, "analyze")))
        return has_word(sql, n, "insert") || has_word(sql, n, "update") || has_word(sql, n, "delete") ||
               has_word(sql, n, "merge") ? 2 : 3;
    return 3;
}

/* log_statement: a simple query's text when one of its statements is of a
 * class the setting logs; an Execute's statement likewise. */
static void log_statement(server_t *s, client_t *c, int type, const char *sql, size_t n)
{
    int level, least;
    char stamp[64];
    level = db_log_statement(s->db);
    if (!level || !sql) return;
    least = 3;
    if (type == 'Q') {
        size_t i, end, next;
        for (i = 0; i < n && least > 1; i = next) {
            int k;
            next = statement_end(sql, n, i, &end);
            if (skip_space(sql, end, i) == end) continue;
            k = statement_class(sql + i, end - i);
            if (k < least) least = k;
        }
    } else least = statement_class(sql, n);
    if (least > level) return;
    log_stamp(stamp, sizeof(stamp), now_seconds());
    fprintf(stderr, "%s [%ld] LOG:  %s: %.*s\n", stamp, c->pid, type == 'Q' ? "statement" : "execute <unnamed>",
            (int)(n > 1000000 ? 1000000 : n), sql);
}

/* A message that runs a query began: its text and time, logged if
 * log_statement says so; a statement that runs again after a wait keeps
 * both and is not logged again. */
static void activity_start(server_t *s, client_t *c, int type, const char *sql, size_t n)
{
    if (c->rerun) return;
    log_statement(s, c, type, sql, n);
    if (!c->in_transaction) c->xact_start = 0;
    c->query_start = c->state_change = now_seconds();
    c->wait_event = NULL;
    if (!sql) return;
    if (n > ACTIVITY_QUERY_SIZE - 1) {
        n = ACTIVITY_QUERY_SIZE - 1;
        while (n && ((unsigned char)sql[n] & 0xC0) == 0x80) n--;
    }
    if (!c->query) c->query = (char *)malloc(ACTIVITY_QUERY_SIZE);
    if (!c->query) return;
    memcpy(c->query, sql, n);
    c->query[n] = '\0';
}

/* The message ended: its transaction's start, the state's change, and the
 * log of a statement that ran at least log_min_duration_statement. */
static void activity_end(server_t *s, client_t *c, int type)
{
    double now;
    long limit;
    c->rerun = 0;
    now = now_seconds();
    if (c->in_transaction) {
        if (!c->xact_start) c->xact_start = c->query_start ? c->query_start : now;
    } else c->xact_start = 0;
    c->state_change = now;
    c->wait_event = NULL;
    if ((type != 'Q' && type != 'E') || !c->query_start) return;
    limit = db_log_min_duration(s->db);
    if (limit >= 0 && (now - c->query_start) * 1000.0 >= (double)limit) {
        char stamp[64];
        log_stamp(stamp, sizeof(stamp), now);
        fprintf(stderr, "%s [%ld] LOG:  duration: %.3f ms  %s: %s\n", stamp, c->pid,
                (now - c->query_start) * 1000.0, type == 'Q' ? "statement" : "execute <unnamed>",
                c->query ? c->query : "");
    }
}

/* pg_stat_activity's rows: the connections that logged in. */
static int activity_of(void *user, size_t index, db_activity_t *out)
{
    server_t *s;
    client_t *c;
    size_t k;
    s = (server_t *)user;
    if (s->activity_at && index == s->activity_index + 1) {
        c = s->activity_at->next;
        k = index;
    } else {
        c = s->clients;
        k = 0;
    }
    for (; c; c = c->next) {
        if (c->startup || c->auth || c->login_pending || c->closing == 2) continue;
        if (k == index) break;
        k++;
    }
    s->activity_at = c;
    s->activity_index = index;
    if (!c) return 0;
    memset(out, 0, sizeof(*out));
    out->pid = c->pid;
    out->user = c->role[0] ? c->role : c->user;
    out->application = c->application;
    if (!c->local && c->addr[0]) {
        out->client_addr = c->addr;
        out->client_port = c->port;
    } else out->client_port = -1;
    out->backend_start = c->backend_start;
    out->query_start = c->query_start;
    out->state_change = c->state_change;
    out->query = c->query ? c->query : "";
    if (c == s->running) {
        out->state = "active";
        out->xact_start = c->xact_start ? c->xact_start : c->query_start;
    } else if (c->waits_for || (c->in.used > c->consumed && !c->copy)) {
        /* Its statement waits for another transaction, or for the
         * database another one holds. */
        out->state = "active";
        out->xact_start = c->xact_start ? c->xact_start : c->query_start;
        out->wait_event_type = "Lock";
        out->wait_event = c->wait_event ? c->wait_event : c->waits_for ? "transactionid" : "relation";
    } else {
        out->state = !c->in_transaction && s->owner != c ? "idle" :
                     c->failed ? "idle in transaction (aborted)" : "idle in transaction";
        out->xact_start = c->in_transaction || s->owner == c ? c->xact_start : 0;
        out->wait_event_type = "Client";
        out->wait_event = "ClientRead";
    }
    return 1;
}

/* A cancel for the connection with pid (with a CancelRequest's key, which
 * must match): 1 when it is the one whose statement runs, which stops;
 * a statement that waits fails once it runs again, and a message not yet
 * read fails as it runs; an idle connection has nothing to cancel. */
static int cancel_backend(server_t *s, long pid, unsigned long key, int check_key)
{
    client_t *t;
    for (t = s->clients; t && t->pid != pid; t = t->next) continue;
    if (!t || t->startup || t->auth || t->closing || (check_key && (unsigned long)t->secret != key)) return 0;
    if (t == s->running) return 1;
    if (t->waits_for || t->in.used > t->consumed) {
        t->cancel_pending = 1;
        if (t->waits_for) {
            t->waits_for = NULL;
            s->woken = 1;
        }
    }
    return 0;
}

static void accept_client(server_t *s, int listener, int local);

/* The progress handler, every so many steps of a running statement: new
 * connections are taken, and a CancelRequest on one stops the statement
 * if it is the one it names. Other startup messages wait for the loop. */
static int server_progress(void *user)
{
    server_t *s;
    struct pollfd fds[2];
    client_t *c;
    int k, hit;
    s = (server_t *)user;
    if (!s->running) return 0;
    for (k = 0; k < s->listener_count; k++) {
        fds[k].fd = s->listeners[k];
        fds[k].events = POLLIN;
        fds[k].revents = 0;
    }
    if (poll(fds, (nfds_t)s->listener_count, 0) > 0)
        for (k = 0; k < s->listener_count; k++)
            if (fds[k].revents & POLLIN) accept_client(s, s->listeners[k], s->listener_local[k]);
    hit = 0;
    for (c = s->clients; c; c = c->next) {
        unsigned char packet[16];
        const unsigned char *p;
        if (!c->startup || c->closing || c->tls || c->tls_start) continue;
        if (c->in.used - c->consumed >= 16) p = c->in.data + c->consumed;
        else if (c->in.used == c->consumed && recv(c->fd, packet, 16, MSG_PEEK | MSG_DONTWAIT) == 16) p = packet;
        else continue;
        if (get_int32(p) != 16 || get_int32(p + 4) != 80877102UL) continue;
        if (p == packet && recv(c->fd, packet, 16, MSG_DONTWAIT) != 16) continue;
        c->closing = 2;
        if (cancel_backend(s, (long)get_int32(p + 8), get_int32(p + 12), 1)) hit = 1;
    }
    return hit;
}

/* pg_cancel_backend's and pg_terminate_backend's requests, after the
 * statement that made them: a cancel as a CancelRequest's (a connection's
 * own does nothing: its statement is over), a termination ends the
 * connection, its open transaction rolled back. */
static void drain_signals(server_t *s, client_t *c)
{
    long pid;
    int terminate;
    while (db_next_signal(s->db, &pid, &terminate)) {
        client_t *t;
        for (t = s->clients; t && t->pid != pid; t = t->next) continue;
        if (!t || t->startup || t->closing) continue;
        if (!terminate) {
            if (t != c) (void)cancel_backend(s, pid, 0, 0);
            continue;
        }
        send_error_fields(t, "FATAL", "57P01", "terminating connection due to administrator command", 0);
        t->closing = 1;
        if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld terminated by connection %ld\n", t->pid, c->pid);
    }
}

/* A cancel key no one can guess: a CancelRequest has no other proof. */
static long cancel_key(server_t *s)
{
    unsigned char b[4];
    unsigned long v;
    v = ((unsigned long)rand() << 16) ^ (unsigned long)rand() ^ (unsigned long)now_ms();
    if (s->random_fd >= 0 && read(s->random_fd, b, 4) == 4)
        v = (unsigned long)b[0] << 24 | (unsigned long)b[1] << 16 | (unsigned long)b[2] << 8 | b[3];
    return (long)(v & 0x7FFFFFFFUL);
}

/* A transaction ended (or its connection did): who waited for it runs. */
static void wake_waiters(server_t *s, client_t *c)
{
    client_t *w;
    for (w = s->clients; w; w = w->next)
        if (w->waits_for == c) {
            w->waits_for = NULL;
            s->woken = 1;
        }
}

/* A statement failed with DB_BUSY: another session's transaction holds
 * what it needs. 1: the connection waits for it, and the message runs
 * again once it ends; 0: no wait (an unknown holder, or a deadlock,
 * whose error is sent), and the statement failed. */
static int must_wait(server_t *s, client_t *c)
{
    db_session_t *holder;
    client_t *h, *k;
    size_t steps, count;
    int policy;
    holder = db_lock_holder(s->db);
    if (!holder) return 0;
    for (h = s->clients; h && h->session != holder; h = h->next) continue;
    if (!h || h == c) return 0;
    if (c->cancel_pending) {
        c->cancel_pending = 0;
        send_error_fields(c, "ERROR", "57014", "canceling statement due to user request", 0);
        return -1;
    }
    {
        const char *m;
        m = db_last_error(s->db)->message;
        c->wait_event = strstr(m, "advisory") ? "advisory" : strstr(m, "row") ? "tuple" : "transactionid";
    }
    policy = db_deadlock_policy(s->db);
    if (policy == 1) {
        /* no_wait: as FOR UPDATE NOWAIT, for every row. */
        send_error_fields(c, "ERROR", "55P03", "could not obtain lock on row: another transaction holds it "
                          "(deadlock_policy no_wait)", 0);
        return -1;
    }
    if (policy == 2 || policy == 3) {
        /* Rosenkrantz, Stearns and Lewis: by age, so that no cycle of
         * waits can form. A statement outside a transaction block is the
         * youngest. */
        unsigned long mine, theirs;
        int older;
        mine = db_transaction_stamp(s->db, NULL);
        theirs = db_transaction_stamp(s->db, holder);
        older = mine && theirs && mine < theirs;
        if (policy == 2 && !older) {
            send_error_fields(c, "ERROR", "40P01", "deadlock prevented: a younger transaction does not wait for "
                              "an older one (deadlock_policy wait_die)", 0);
            return -1;
        }
        if (policy == 3 && older && h != s->owner) {
            /* The younger holder is doomed; this statement runs again now. */
            (void)db_session_wound(s->db, holder);
            wake_waiters(s, h);
            c->busy = 1;
            s->woken = 1;
            if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld wounds connection %ld\n", c->pid, h->pid);
            return 1;
        }
    }
    for (count = 0, k = s->clients; k; k = k->next) count++;
    /* Waits for one that waits, at the end, for this one: a deadlock. */
    for (k = h, steps = 0; k && steps <= count; k = k->waits_for, steps++)
        if (k == c) {
            send_error_fields(c, "ERROR", "40P01", "deadlock detected", 0);
            return -1;
        }
    if (s->owner == c) {
        /* It holds the database: the other transaction cannot run. */
        send_error_fields(c, "ERROR", "40P01", "deadlock detected", 0);
        return -1;
    }
    /* lock_timeout: the wait's deadline is set when it starts, and kept
     * while the statement runs again and waits again. */
    if (c->wait_deadline && now_ms() >= c->wait_deadline) {
        c->wait_deadline = 0;
        send_error_fields(c, "ERROR", "55P03", "canceling statement due to lock timeout", 0);
        return -1;
    }
    if (!c->wait_deadline && db_lock_timeout(s->db) > 0) c->wait_deadline = now_ms() + db_lock_timeout(s->db);
    c->waits_for = h;
    c->busy = 1;
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld waits for connection %ld\n", c->pid, h->pid);
    return 1;
}

static int suspended_portal(client_t *c)
{
    portal_t *p;
    for (p = c->portals; p; p = p->next)
        if (p->suspended) return 1;
    return 0;
}

/* After a client's statement: it holds the database while a transaction
 * or a suspended result of its own is open. */
static void end_notifies(server_t *s, client_t *c, int committed);

static void settle_owner(server_t *s, client_t *c)
{
    /* An advisory lock let go: who waited for this connection runs. */
    if (db_advisory_releases(s->db) != s->advisory_seen) {
        s->advisory_seen = db_advisory_releases(s->db);
        wake_waiters(s, c);
    }
    c->in_transaction = db_in_transaction(s->db);
    if ((c->in_transaction && db_session_pinned(s->db)) || suspended_portal(c) || c->copy) {
        s->owner = c;
        return;
    }
    if (s->owner == c) s->owner = NULL;
    /* An open transaction that parks: others run beside it. */
    if (c->in_transaction) return;
    wake_waiters(s, c);
    /* The block ended: committed unless it had failed or rolled back. */
    if (c->pending.used) end_notifies(s, c, !c->failed && !c->rolled_back);
    c->failed = 0;
    c->rolled_back = 0;
}

/* An error in a transaction block fails it, as PostgreSQL's do. */
static void statement_failed(server_t *s, client_t *c)
{
    if (db_in_transaction(s->db)) c->failed = 1;
}

/* ---- LISTEN and NOTIFY ------------------------------------------------- */

static int is_notify_word(const char *w)
{
    return !strcmp(w, "listen") || !strcmp(w, "unlisten") || !strcmp(w, "notify");
}

/* An identifier at i (bare, lower case, or quoted) into out (64 bytes). */
static size_t channel_name(const char *sql, size_t n, size_t i, char *out)
{
    size_t k;
    k = 0;
    i = skip_space(sql, n, i);
    if (i < n && sql[i] == '"') {
        for (i++; i < n; i++) {
            if (sql[i] == '"') {
                if (i + 1 < n && sql[i + 1] == '"') i++;
                else { i++; break; }
            }
            if (k < 63) out[k++] = sql[i];
        }
    } else if (i < n && sql[i] == '*') {
        out[k++] = '*';
        i++;
    } else {
        while (i < n && ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') || sql[i] == '_' ||
                         (sql[i] >= '0' && sql[i] <= '9') || sql[i] == '$'))
            if (k < 63) out[k++] = (char)(sql[i] >= 'A' && sql[i] <= 'Z' ? sql[i++] + 32 : sql[i++]);
            else i++;
    }
    out[k] = '\0';
    return i;
}

static void deliver(server_t *s, client_t *from, const char *channel, const char *payload)
{
    client_t *c;
    size_t k, at;
    for (c = s->clients; c; c = c->next)
        for (k = 0; k < c->channel_count; k++)
            if (!strcmp(c->channels[k], channel)) {
                at = begin(&c->held, 'A');
                put_int32(&c->held, from->pid);
                put_string(&c->held, channel);
                put_string(&c->held, payload);
                finish(&c->held, at);
                break;
            }
}

/* The transaction ended: its NOTIFYs go out after a commit. */
static void end_notifies(server_t *s, client_t *c, int committed)
{
    size_t i;
    if (committed)
        for (i = 0; i < c->pending.used; ) {
            const char *channel, *payload;
            channel = (const char *)c->pending.data + i;
            payload = channel + strlen(channel) + 1;
            deliver(s, c, channel, payload);
            i = (size_t)(payload + strlen(payload) + 1 - (const char *)c->pending.data);
        }
    c->pending.used = 0;
}

/* LISTEN channel, UNLISTEN channel | *, NOTIFY channel [, 'payload']. */
static void notify_statement(server_t *s, client_t *c, const char *sql)
{
    char w[32], channel[64];
    size_t n, i, k;
    n = strlen(sql);
    i = word_at(sql, n, skip_space(sql, n, 0), w);
    i = channel_name(sql, n, i, channel);
    if (!channel[0]) {
        send_error_fields(c, "ERROR", "42601", "a channel name is expected", 0);
        statement_failed(s, c);
        return;
    }
    if (!strcmp(w, "listen")) {
        for (k = 0; k < c->channel_count && strcmp(c->channels[k], channel); k++) {}
        if (k == c->channel_count) {
            char **grown;
            grown = (char **)realloc(c->channels, (c->channel_count + 1) * sizeof(char *));
            if (grown) {
                c->channels = grown;
                c->channels[c->channel_count] = copy_text(channel, strlen(channel));
                if (c->channels[c->channel_count]) c->channel_count++;
            }
        }
        command_complete(c, "LISTEN");
        return;
    }
    if (!strcmp(w, "unlisten")) {
        for (k = 0; k < c->channel_count; ) {
            if (!strcmp(channel, "*") || !strcmp(c->channels[k], channel)) {
                free(c->channels[k]);
                c->channels[k] = c->channels[--c->channel_count];
            } else k++;
        }
        command_complete(c, "UNLISTEN");
        return;
    }
    {
        /* The payload: a string literal after a comma. */
        char *payload;
        size_t o;
        payload = (char *)malloc(n + 1);
        if (!payload) return;
        o = 0;
        i = skip_space(sql, n, i);
        if (i < n && sql[i] == ',') {
            i = skip_space(sql, n, i + 1);
            if (i < n && sql[i] == '\'') {
                for (i++; i < n; i++) {
                    if (sql[i] == '\'') {
                        if (i + 1 < n && sql[i + 1] == '\'') i++;
                        else break;
                    }
                    payload[o++] = sql[i];
                }
            }
        }
        payload[o] = '\0';
        if (db_in_transaction(s->db)) {
            put_bytes(&c->pending, channel, strlen(channel) + 1);
            put_bytes(&c->pending, payload, o + 1);
        } else deliver(s, c, channel, payload);
        free(payload);
        command_complete(c, "NOTIFY");
    }
}

/* ---- running statements ------------------------------------------------ */

static void free_statement(server_t *s, statement_t *st)
{
    (void)s;
    if (st->stmt) db_finalize(st->stmt);
    free(st->name);
    free(st->sql);
    free(st->text);
    free(st->occurrence);
    free(st->oids);
    free(st);
}

static void close_portal(portal_t *p)
{
    if (p->stmt && p->own) db_finalize(p->stmt);
    else if (p->stmt && (p->started && !p->done)) db_reset(p->stmt);
    if (p->source && p->suspended) p->source->busy = 0;
    free(p->name);
    free(p->formats);
    free(p);
}

static void drop_portal(client_t *c, const char *name)
{
    portal_t **at, *p;
    for (at = &c->portals; *at; at = &(*at)->next)
        if (!strcmp((*at)->name, name)) {
            p = *at;
            *at = p->next;
            close_portal(p);
            return;
        }
}

static void drop_portals_of(client_t *c, statement_t *st)
{
    portal_t **at, *p;
    for (at = &c->portals; *at; ) {
        if ((*at)->source == st) {
            p = *at;
            *at = p->next;
            close_portal(p);
        } else at = &(*at)->next;
    }
}

/* Outside a transaction block, results end at Sync: the portals close. */
static void close_open_portals(client_t *c)
{
    portal_t **at, *p;
    for (at = &c->portals; *at; ) {
        if ((*at)->started && !(*at)->done) {
            p = *at;
            *at = p->next;
            close_portal(p);
        } else at = &(*at)->next;
    }
}

static statement_t *find_statement(client_t *c, const char *name)
{
    statement_t *st;
    for (st = c->statements; st; st = st->next)
        if (!strcmp(st->name, name)) return st;
    return NULL;
}

static void drop_statement(server_t *s, client_t *c, const char *name)
{
    statement_t **at, *st;
    for (at = &c->statements; *at; at = &(*at)->next)
        if (!strcmp((*at)->name, name)) {
            st = *at;
            *at = st->next;
            drop_portals_of(c, st);
            free_statement(s, st);
            return;
        }
}

/* PostgreSQL's DECLARE opens its cursor; the engine's waits for OPEN,
 * which follows a DECLARE here. */
static void open_declared(server_t *s, const char *sql)
{
    char w[32], open_sql[160];
    size_t i, n, k;
    db_stmt_t *stmt;
    n = strlen(sql);
    i = skip_space(sql, n, 0);
    i = word_at(sql, n, i, w);
    if (strcmp(w, "declare")) return;
    i = skip_space(sql, n, i);
    k = 0;
    strcpy(open_sql, "OPEN ");
    k = strlen(open_sql);
    if (i < n && sql[i] == '"') {
        open_sql[k++] = '"';
        for (i++; i < n && k < sizeof(open_sql) - 3; i++) {
            if (sql[i] == '"') {
                if (i + 1 < n && sql[i + 1] == '"') { open_sql[k++] = '"'; open_sql[k++] = '"'; i++; continue; }
                break;
            }
            open_sql[k++] = sql[i];
        }
        open_sql[k++] = '"';
    } else {
        while (i < n && k < sizeof(open_sql) - 2 &&
               ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') || sql[i] == '_' ||
                (sql[i] >= '0' && sql[i] <= '9')))
            open_sql[k++] = sql[i++];
    }
    open_sql[k] = '\0';
    if (db_prepare(s->db, open_sql, &stmt) == DB_OK) {
        (void)db_execute(stmt);
        db_finalize(stmt);
    }
}

/* Prepare again after a change of the catalog made the statement stale. */
static int stale(db_t *db)
{
    const db_error_t *e;
    e = db_last_error(db);
    return e->code == DB_STATE && strstr(e->message, "prepare again") != NULL;
}

/* COPY ... FROM STDIN or TO STDOUT: where STDIN/STDOUT is, or 0. */
static int copy_target(const char *sql, size_t n, size_t *at, int *in)
{
    char w[32];
    size_t i;
    int quote, words, from;
    i = skip_space(sql, n, 0);
    i = word_at(sql, n, i, w);
    if (strcmp(w, "copy")) return 0;
    words = from = 0;
    quote = 0;
    while (i < n) {
        if (quote) { if (sql[i] == quote) quote = 0; i++; continue; }
        if (sql[i] == '\'' || sql[i] == '"') { quote = sql[i++]; continue; }
        if ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z')) {
            size_t start;
            start = i;
            i = word_at(sql, n, i, w);
            words++;
            if (from == 1 && !strcmp(w, "stdin")) { *at = start; *in = 1; return 1; }
            if (from == 2 && !strcmp(w, "stdout")) { *at = start; *in = 0; return 1; }
            from = !strcmp(w, "from") ? 1 : !strcmp(w, "to") ? 2 : 0;
            continue;
        }
        i++;
    }
    (void)words;
    return 0;
}

/* The COPY statement with the file's path in place of STDIN or STDOUT. */
static char *copy_statement(const char *sql, size_t at, int in, const char *path)
{
    char *t;
    size_t n, word;
    n = strlen(sql);
    word = in ? 5 : 6;
    t = (char *)malloc(n + strlen(path) + 4);
    if (!t) return NULL;
    memcpy(t, sql, at);
    sprintf(t + at, "'%s'%s", path, sql + at + word);
    return t;
}

static int run_sql_text(server_t *s, client_t *c, const char *sql);

/* The fields of the first line COPY wrote: tabs, or commas outside
 * quotes for CSV. */
static int copy_csv(const char *sql)
{
    char w[32];
    size_t i, n;
    n = strlen(sql);
    for (i = 0; i < n; ) {
        if ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z')) {
            i = word_at(sql, n, i, w);
            if (!strcmp(w, "csv")) return 1;
        } else i++;
    }
    return 0;
}

static int copy_columns(const char *path, const char *sql)
{
    FILE *f;
    int ch, fields, quote, csv;
    csv = copy_csv(sql);
    f = fopen(path, "rb");
    if (!f) return 0;
    fields = 0;
    quote = 0;
    while ((ch = fgetc(f)) != EOF) {
        if (!fields) fields = 1;
        if (csv && ch == '"') quote = !quote;
        else if (!quote && ch == (csv ? ',' : '\t')) fields++;
        else if (!quote && ch == '\n') break;
    }
    fclose(f);
    return fields;
}

/* COPY TO STDOUT: the statement writes a file, which goes out as CopyData. */
static int copy_out(server_t *s, client_t *c, const char *sql, size_t at)
{
    char path[] = "/tmp/dsadb-copy-XXXXXX";
    char *statement;
    int fd, ok;
    db_stmt_t *stmt;
    FILE *f;
    unsigned long rows;
    fd = mkstemp(path);
    if (fd < 0) {
        send_error_fields(c, "ERROR", "58030", "cannot make a temporary file for COPY", 0);
        return 0;
    }
    close(fd);
    statement = copy_statement(sql, at, 0, path);
    ok = 0;
    if (statement && db_prepare(s->db, statement, &stmt) == DB_OK) {
        if (db_execute(stmt) == DB_OK) {
            size_t mark;
            char chunk[65536];
            size_t got;
            int columns;
            ok = 1;
            rows = (unsigned long)db_changes(stmt);
            columns = copy_columns(path, sql);
            mark = begin(&c->held, 'H');
            put_byte(&c->held, 0);
            put_int16(&c->held, columns);
            {
                int k;
                for (k = 0; k < columns; k++) put_int16(&c->held, 0);
            }
            finish(&c->held, mark);
            /* A CopyData message a row, as PostgreSQL sends them. */
            f = fopen(path, "rb");
            {
                int csv, quote;
                size_t open_at;
                csv = copy_csv(sql);
                quote = 0;
                open_at = 0;
                while (f && (got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
                    size_t k;
                    for (k = 0; k < got; k++) {
                        if (!open_at) open_at = begin(&c->held, 'd');
                        put_byte(&c->held, chunk[k]);
                        if (csv && chunk[k] == '"') quote = !quote;
                        else if (chunk[k] == '\n' && !quote) {
                            finish(&c->held, open_at);
                            open_at = 0;
                        }
                    }
                }
                if (open_at) finish(&c->held, open_at);
            }
            if (f) fclose(f);
            simple_message(c, 'c');
            {
                char tag[48];
                sprintf(tag, "COPY %lu", rows);
                command_complete(c, tag);
            }
        } else {
            send_db_error(s, c, statement);
            statement_failed(s, c);
        }
        db_finalize(stmt);
    } else if (statement) {
        send_db_error(s, c, statement);
        statement_failed(s, c);
    }
    free(statement);
    unlink(path);
    return ok;
}

/* COPY FROM STDIN: CopyInResponse; the data then comes as CopyData. */
static int copy_in_start(server_t *s, client_t *c, const char *sql, size_t at, int simple, const char *rest)
{
    int fd;
    size_t mark;
    (void)s;
    strcpy(c->copy_path, "/tmp/dsadb-copy-XXXXXX");
    fd = mkstemp(c->copy_path);
    if (fd < 0) {
        send_error_fields(c, "ERROR", "58030", "cannot make a temporary file for COPY", 0);
        return 0;
    }
    c->copy = fdopen(fd, "wb");
    if (!c->copy) {
        close(fd);
        unlink(c->copy_path);
        send_error_fields(c, "ERROR", "58030", "cannot write COPY data", 0);
        return 0;
    }
    c->copy_sql = copy_text(sql, strlen(sql));
    c->copy_at = at;
    c->copy_simple = simple;
    c->rest = rest ? copy_text(rest, strlen(rest)) : NULL;
    mark = begin(&c->held, 'G');
    put_byte(&c->held, 0);
    put_int16(&c->held, 0);
    finish(&c->held, mark);
    s->owner = c;
    return 1;
}

static void copy_in_end(server_t *s, client_t *c, int done, const char *failure)
{
    char *statement;
    int ok;
    ok = c->copy && fclose(c->copy) == 0;
    c->copy = NULL;
    c->copy_error = 0;
    statement = NULL;
    if (!done) send_error_fields(c, "ERROR", "57014", failure ? failure : "COPY from stdin failed", 0);
    else if (!ok) send_error_fields(c, "ERROR", "58030", "cannot write COPY data", 0);
    else {
        db_stmt_t *stmt;
        statement = copy_statement(c->copy_sql, c->copy_at, 1, c->copy_path);
        if (statement && db_prepare(s->db, statement, &stmt) == DB_OK) {
            if (db_execute(stmt) == DB_OK) {
                char tag[48];
                sprintf(tag, "COPY %lu", (unsigned long)db_changes(stmt));
                command_complete(c, tag);
            } else {
                send_db_error(s, c, statement);
                statement_failed(s, c);
                done = 0;
            }
            db_finalize(stmt);
        } else {
            send_db_error(s, c, statement);
            statement_failed(s, c);
            done = 0;
        }
    }
    if (!done) statement_failed(s, c);
    free(statement);
    unlink(c->copy_path);
    free(c->copy_sql);
    c->copy_sql = NULL;
    settle_owner(s, c);
    if (c->copy_simple) {
        char *rest;
        rest = c->rest;
        c->rest = NULL;
        if (done && rest && *rest) {
            if (run_sql_text(s, c, rest)) {
                free(rest);
                return;     /* Another COPY: it ends the query later. */
            }
        }
        free(rest);
        ready(s, c);
    } else if (!done) c->skipping = 1;
}

/* One statement of a simple query; 1 when it succeeded. *copying when it
 * started a COPY FROM STDIN, which ends the query later. -1 when it must
 * wait for another transaction (resumable: the query can run again from
 * it), having changed nothing. */
static int simple_statement(server_t *s, client_t *c, const char *sql, const char *rest, int *copying,
                            int resumable)
{
    shape_entry_t *shaped;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_status_t status;
    char words[3][32];
    unsigned long rows;
    size_t at;
    int in, retried;
    *copying = 0;
    first_words(sql, strlen(sql), words);
    if (c->cancel_pending) {
        /* Cancelled while it waited, or before it was read. */
        c->cancel_pending = 0;
        send_error_fields(c, "ERROR", "57014", "canceling statement due to user request", 0);
        statement_failed(s, c);
        settle_owner(s, c);
        return 0;
    }
    if (c->failed) {
        if (!ends_failed_block(words)) {
            send_error_fields(c, "ERROR", "25P02",
                              "current transaction is aborted, commands ignored until end of transaction block", 0);
            return 0;
        }
        if (!strcmp(words[0], "commit") || !strcmp(words[0], "end")) {
            /* COMMIT of a failed block rolls it back. */
            if (db_prepare(s->db, "ROLLBACK", &stmt) == DB_OK) {
                (void)db_execute(stmt);
                db_finalize(stmt);
            }
            c->failed = 0;
            c->rolled_back = 1;
            command_complete(c, "ROLLBACK");
            settle_owner(s, c);
            return 1;
        }
    }
    if (is_notify_word(words[0])) {
        notify_statement(s, c, sql);
        return 1;
    }
    if (copy_target(sql, strlen(sql), &at, &in)) {
        int ok;
        if (!in) {
            ok = copy_out(s, c, sql, at);
            settle_owner(s, c);
            return ok;
        }
        ok = copy_in_start(s, c, sql, at, 1, rest);
        if (ok) *copying = 1;
        else statement_failed(s, c);
        return ok;
    }
    retried = 0;
    shaped = NULL;
    /* A query like an earlier one but for its literals: its statement. */
    stmt = s->options.shapes && !c->failed ? shape_statement(s, c, sql, &shaped) : NULL;
again:
    if (!stmt) {
        status = db_prepare(s->db, sql, &stmt);
        if (status != DB_OK) {
            send_db_error(s, c, sql);
            statement_failed(s, c);
            settle_owner(s, c);
            return 0;
        }
    }
    status = db_execute(stmt);
    if (status != DB_OK) {
        int wait;
        if (shaped) {
            wait = status == DB_BUSY && resumable ? must_wait(s, c) : 0;
            db_reset(stmt);
            if (wait > 0) return -1;
            if (wait < 0) {
                statement_failed(s, c);
                settle_owner(s, c);
                return 0;
            }
            /* Any other failure: the text runs as it is, which reports it
             * as it would have (the statement changed nothing). */
            shape_drop(shaped);
            shaped = NULL;
            stmt = NULL;
            goto again;
        }
        if (!retried && stale(s->db)) {
            db_finalize(stmt);
            stmt = NULL;
            retried = 1;
            goto again;
        }
        wait = status == DB_BUSY && resumable ? must_wait(s, c) : 0;
        db_finalize(stmt);
        if (wait > 0) return -1;
        if (!wait) send_db_error(s, c, sql);
        statement_failed(s, c);
        settle_owner(s, c);
        return 0;
    }
    rows = 0;
    do {
        if (!db_column_count(stmt)) continue;
        row_description(c, stmt, NULL, 0);
        while ((status = db_next(stmt, &batch)) == DB_ROW) {
            size_t r;
            for (r = 0; r < batch->row_count; r++) data_row(c, batch, r, NULL, 0);
            rows += (unsigned long)batch->row_count;
        }
        if (status != DB_DONE) {
            send_db_error(s, c, sql);
            if (shaped) {
                db_reset(stmt);
                shape_drop(shaped);
            } else db_finalize(stmt);
            statement_failed(s, c);
            settle_owner(s, c);
            return 0;
        }
    } while (db_next_result(stmt) == DB_OK);
    complete_tag(c, stmt, sql, rows);
    if (shaped) db_reset(stmt);
    else db_finalize(stmt);
    if (!strcmp(words[0], "rollback") || !strcmp(words[0], "abort")) {
        c->failed = 0;
        c->rolled_back = strcmp(words[1], "to") && strcmp(words[2], "to");
    }
    if (!strcmp(words[0], "declare")) open_declared(s, sql);
    settle_owner(s, c);
    return 1;
}

/* A simple query's statements from text. 1 when a COPY FROM STDIN is
 * waiting for data (ReadyForQuery then comes when it ends). */
static int run_sql_text_from(server_t *s, client_t *c, const char *sql, int resumable);

/* One statement for certain: no semicolon but, perhaps, a last one. A
 * semicolon in a literal, a comment or a routine's body takes the full
 * splitter, which knows them. */
static int one_statement(const char *sql, size_t n)
{
    const char *semi;
    semi = (const char *)memchr(sql, ';', n);
    if (!semi) return 1;
    for (semi++; semi < sql + n; semi++)
        if (*semi != ' ' && *semi != '\t' && *semi != '\n' && *semi != '\r') return 0;
    return 1;
}

static int run_sql_text(server_t *s, client_t *c, const char *sql)
{
    return run_sql_text_from(s, c, sql, 0);
}

/* resumable: the query is a message that can be read again: a statement
 * that must wait ends the handling (busy, no ReadyForQuery yet), and the
 * message comes back to resume at that statement (c->resume). */
static int run_sql_text_from(server_t *s, client_t *c, const char *sql, int resumable)
{
    size_t n, i, end, next, start;
    int ok, copying, any, implicit, count, resuming;
    char words[3][32];
    n = strlen(sql);
    /* c->resume: the statement's offset + 1, 0 for a new query. */
    resuming = resumable && c->resume;
    start = resuming ? c->resume - 1 : 0;
    c->resume = 0;
    if (resuming) implicit = c->implicit_open;
    else if (one_statement(sql, n)) implicit = 0;
    else {
        /* Several statements outside a block: one implicit transaction,
         * unless one of them is transaction control. */
        count = 0;
        implicit = 1;
        for (i = 0; i < n; i = next) {
            next = statement_end(sql, n, i, &end);
            if (skip_space(sql, end, i) == end) continue;
            count++;
            first_words(sql + i, end - i, words);
            {
                size_t where;
                int direction;
                if (controls_transaction(words) || copy_target(sql + i, end - i, &where, &direction)) implicit = 0;
            }
        }
        implicit = implicit && count > 1 && !db_in_transaction(s->db);
        if (implicit) {
            db_stmt_t *begin_stmt;
            if (db_prepare(s->db, "BEGIN", &begin_stmt) == DB_OK) {
                (void)db_execute(begin_stmt);
                db_finalize(begin_stmt);
            }
        }
    }
    any = resuming;
    ok = 1;
    for (i = start; i < n && ok; i = next) {
        char *one;
        next = statement_end(sql, n, i, &end);
        if (skip_space(sql, end, i) == end) continue;
        any = 1;
        one = copy_text(sql + i, end - i);
        if (!one) {
            send_error_fields(c, "FATAL", "53200", "out of memory", 0);
            c->closing = 1;
            return 0;
        }
        ok = simple_statement(s, c, one, sql + next, &copying, resumable);
        free(one);
        if (ok < 0) {
            /* Waits for another transaction: again from here, later. */
            c->resume = i + 1;
            c->implicit_open = implicit;
            settle_owner(s, c);
            return 1;
        }
        if (copying) return 1;
    }
    if (implicit) {
        db_stmt_t *end_stmt;
        if (db_prepare(s->db, ok ? "COMMIT" : "ROLLBACK", &end_stmt) == DB_OK) {
            if (db_execute(end_stmt) != DB_OK && ok) {
                send_db_error(s, c, "COMMIT");
                ok = 0;
            }
            db_finalize(end_stmt);
        }
        c->failed = 0;
        c->rolled_back = !ok;
        settle_owner(s, c);
    }
    if (!any) simple_message(c, 'I');
    return 0;
}

/* ---- the extended protocol --------------------------------------------- */

static int prepare_statement(server_t *s, client_t *c, statement_t *st)
{
    db_status_t status;
    status = db_prepare(s->db, st->sql, &st->stmt);
    if (status != DB_OK) {
        st->stmt = NULL;
        send_db_error(s, c, st->sql);
        statement_failed(s, c);
        return 0;
    }
    return 1;
}

static void parse_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const char *name, *query;
    size_t i, end, next, n;
    int count, k;
    statement_t *st;
    char words[3][32];
    name = (const char *)body;
    i = strlen(name) + 1;
    if (i >= size) goto malformed;
    query = (const char *)body + i;
    i += strlen(query) + 1;
    if (i + 2 > size) goto malformed;
    count = get_int16(body + i);
    i += 2;
    if (count < 0 || i + 4 * (size_t)count > size) goto malformed;
    n = strlen(query);
    first_words(query, n, words);
    if (c->failed && !ends_failed_block(words)) {
        send_error_fields(c, "ERROR", "25P02",
                          "current transaction is aborted, commands ignored until end of transaction block", 0);
        c->skipping = 1;
        return;
    }
    next = statement_end(query, n, 0, &end);
    if (skip_space(query, n, next) != n && next < n) {
        send_error_fields(c, "ERROR", "42601", "cannot insert multiple commands into a prepared statement", 0);
        c->skipping = 1;
        return;
    }
    if (name[0] && find_statement(c, name)) {
        char message[128];
        sprintf(message, "prepared statement \"%.60s\" already exists", name);
        send_error_fields(c, "ERROR", "42P05", message, 0);
        c->skipping = 1;
        return;
    }
    if (!name[0]) drop_statement(s, c, "");
    st = (statement_t *)calloc(1, sizeof(*st));
    if (!st) goto memory;
    st->name = copy_text(name, strlen(name));
    st->sql = rewrite_parameters(query, end, &st->occurrence, &st->occurrences, &st->params);
    st->text = copy_text(query, end);
    if (!st->name || !st->sql || !st->text) { free_statement(s, st); goto memory; }
    if (count > st->params) st->params = count;
    if (st->params) {
        st->oids = (unsigned long *)calloc((size_t)st->params, sizeof(unsigned long));
        if (!st->oids) { free_statement(s, st); goto memory; }
        for (k = 0; k < count; k++) st->oids[k] = get_int32(body + i + 4 * (size_t)k);
    }
    st->notify = is_notify_word(words[0]);
    if (!st->notify && skip_space(st->sql, strlen(st->sql), 0) != strlen(st->sql) && !prepare_statement(s, c, st)) {
        free_statement(s, st);
        c->skipping = 1;
        settle_owner(s, c);
        return;
    }
    st->next = c->statements;
    c->statements = st;
    simple_message(c, '1');
    return;
malformed:
    send_error_fields(c, "ERROR", "08P01", "malformed Parse message", 0);
    c->skipping = 1;
    return;
memory:
    send_error_fields(c, "ERROR", "53200", "out of memory", 0);
    c->skipping = 1;
}

/* A binary value of a number, BOOLEAN or text type as text into out (64
 * bytes); 0 for other types. */
static int binary_text(unsigned long oid, const unsigned char *data, long length, char *out)
{
    switch (oid) {
    case 16: if (length != 1) return 0; strcpy(out, data[0] ? "true" : "false"); return 1;
    case 21: if (length != 2) return 0; sprintf(out, "%d", get_int16(data)); return 1;
    case 23: if (length != 4) return 0; sprintf(out, "%ld", get_int32_signed(data)); return 1;
    case 20: if (length != 8) return 0; be64_text(data, out); return 1;
    case 701: {
        unsigned char raw[8];
        double d;
        int i;
        if (length != 8) return 0;
        for (i = 0; i < 8; i++) raw[i] = data[little_endian() ? 7 - i : i];
        memcpy(&d, raw, 8);
        sprintf(out, "%.17g", d);
        return 1;
    }
    default: return 0;
    }
}

/* A DECLARE's query keeps its text for OPEN: the values go into it as
 * quoted strings, read as their uses ask (NULL as NULL). */
static char *literal_statement(const statement_t *st, const unsigned char **data, const long *lengths,
                               const int *binary)
{
    buffer_t b;
    const char *sql;
    size_t i, n;
    int k;
    memset(&b, 0, sizeof(b));
    sql = st->sql;
    n = strlen(sql);
    k = 0;
    for (i = 0; i < n; ) {
        char ch;
        ch = sql[i];
        if (ch == '\'' || ch == '"') {
            size_t start;
            start = i;
            for (i++; i < n; i++)
                if (sql[i] == ch) {
                    if (i + 1 < n && sql[i + 1] == ch) { i++; continue; }
                    break;
                }
            if (i < n) i++;
            put_bytes(&b, sql + start, i - start);
            continue;
        }
        if ((ch == '-' && i + 1 < n && sql[i + 1] == '-') || (ch == '/' && i + 1 < n && sql[i + 1] == '*')) {
            size_t end;
            end = skip_space(sql, n, i);
            put_bytes(&b, sql + i, end - i);
            i = end;
            continue;
        }
        if (ch == '?' && k < st->occurrences) {
            int number;
            number = st->occurrence[k++];
            if (lengths[number - 1] < 0) put_bytes(&b, "NULL", 4);
            else if (binary[number - 1]) {
                char text[64];
                if (!binary_text(wanted_oid((statement_t *)st, number), data[number - 1], lengths[number - 1], text)) {
                    free(b.data);
                    return NULL;
                }
                put_byte(&b, '\'');
                put_bytes(&b, text, strlen(text));
                put_byte(&b, '\'');
            } else {
                long j;
                put_byte(&b, '\'');
                for (j = 0; j < lengths[number - 1]; j++) {
                    if (data[number - 1][j] == '\'') put_byte(&b, '\'');
                    put_byte(&b, data[number - 1][j]);
                }
                put_byte(&b, '\'');
            }
            i++;
            continue;
        }
        put_byte(&b, ch);
        i++;
    }
    put_byte(&b, 0);
    if (b.failed) {
        free(b.data);
        return NULL;
    }
    return (char *)b.data;
}

static void bind_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const char *portal_name, *statement_name;
    size_t i;
    int formats, values, results, k;
    const unsigned char *format_at;
    statement_t *st;
    portal_t *p;
    db_status_t status;
    portal_name = (const char *)body;
    i = strlen(portal_name) + 1;
    if (i >= size) goto malformed;
    statement_name = (const char *)body + i;
    i += strlen(statement_name) + 1;
    if (i + 2 > size) goto malformed;
    st = find_statement(c, statement_name);
    if (!st) {
        char message[128];
        sprintf(message, "prepared statement \"%.60s\" does not exist", statement_name);
        send_error_fields(c, "ERROR", "26000", message, 0);
        c->skipping = 1;
        return;
    }
    formats = get_int16(body + i);
    i += 2;
    if (formats < 0 || i + 2 * (size_t)formats + 2 > size) goto malformed;
    format_at = body + i;
    i += 2 * (size_t)formats;
    values = get_int16(body + i);
    i += 2;
    if (values != st->params) {
        char message[160];
        sprintf(message, "bind message supplies %d parameters, but prepared statement \"%.60s\" requires %d", values,
                statement_name, st->params);
        send_error_fields(c, "ERROR", "08P01", message, 0);
        c->skipping = 1;
        return;
    }
    if (portal_name[0] == '\0') drop_portal(c, "");
    else {
        for (p = c->portals; p; p = p->next)
            if (!strcmp(p->name, portal_name)) {
                send_error_fields(c, "ERROR", "42P03", "portal already exists", 0);
                c->skipping = 1;
                return;
            }
    }
    p = (portal_t *)calloc(1, sizeof(*p));
    if (!p) goto memory;
    p->name = copy_text(portal_name, strlen(portal_name));
    p->source = st;
    if (!p->name) { free(p); goto memory; }
    if (st->stmt && st->busy) {
        /* Its statement is reading a suspended result: a copy of its own. */
        if (db_prepare(s->db, st->sql, &p->stmt) != DB_OK) {
            send_db_error(s, c, st->sql);
            close_portal(p);
            c->skipping = 1;
            return;
        }
        p->own = 1;
    } else {
        p->stmt = st->stmt;
        if (p->stmt) db_reset(p->stmt);
    }
    /* The values: each $n to every ? it became. */
    {
        const unsigned char **data;
        long *lengths;
        data = (const unsigned char **)calloc((size_t)values + 1, sizeof(*data));
        lengths = (long *)calloc((size_t)values + 1, sizeof(*lengths));
        if (!data || !lengths) { free(data); free(lengths); close_portal(p); goto memory; }
        for (k = 0; k < values; k++) {
            if (i + 4 > size) { free(data); free(lengths); close_portal(p); goto malformed; }
            lengths[k] = get_int32_signed(body + i);
            i += 4;
            data[k] = body + i;
            if (lengths[k] > 0) {
                if (i + (size_t)lengths[k] > size) { free(data); free(lengths); close_portal(p); goto malformed; }
                i += (size_t)lengths[k];
            }
        }
        status = DB_OK;
        {
            char words[3][32];
            first_words(st->sql, strlen(st->sql), words);
            if (!strcmp(words[0], "declare") && st->occurrences) {
                /* OPEN reads the text again. */
                char *text;
                int *binary;
                binary = (int *)calloc((size_t)values + 1, sizeof(int));
                for (k = 0; binary && k < values; k++)
                    binary[k] = formats == 0 ? 0 : formats == 1 ? get_int16(format_at) : get_int16(format_at + 2 * k);
                text = binary ? literal_statement(st, data, lengths, binary) : NULL;
                free(binary);
                if (!text) status = DB_TYPE;
                if (text) {
                    if (!p->own && p->stmt) db_reset(p->stmt);
                    p->stmt = NULL;
                    status = db_prepare(s->db, text, &p->stmt);
                    p->own = p->stmt != NULL;
                    free(text);
                }
                k = st->occurrences;
            }
        }
        for (k = 0; p->stmt && !p->own && k < st->occurrences && status == DB_OK; k++) {
            int number, format;
            number = st->occurrence[k];
            if (number < 1 || number > values) {
                status = DB_RANGE;
                break;
            }
            format = formats == 0 ? 0 : formats == 1 ? get_int16(format_at) : get_int16(format_at + 2 * (number - 1));
            status = bind_one(p->stmt, (size_t)k + 1, wanted_oid(st, number), format, data[number - 1],
                              lengths[number - 1]);
        }
        free(data);
        free(lengths);
        if (status != DB_OK) {
            if (db_last_error(s->db)->code != DB_OK) send_db_error(s, c, st->sql);
            else send_error_fields(c, "ERROR", "22P02", "invalid parameter value", 0);
            statement_failed(s, c);
            close_portal(p);
            c->skipping = 1;
            return;
        }
    }
    if (i + 2 > size) { close_portal(p); goto malformed; }
    results = get_int16(body + i);
    i += 2;
    if (results < 0 || i + 2 * (size_t)results > size) { close_portal(p); goto malformed; }
    if (results) {
        p->formats = (short *)malloc((size_t)results * sizeof(short));
        if (!p->formats) { close_portal(p); goto memory; }
        for (k = 0; k < results; k++) p->formats[k] = (short)get_int16(body + i + 2 * (size_t)k);
        p->format_count = results;
    }
    p->next = c->portals;
    c->portals = p;
    simple_message(c, '2');
    return;
malformed:
    send_error_fields(c, "ERROR", "08P01", "malformed Bind message", 0);
    c->skipping = 1;
    return;
memory:
    send_error_fields(c, "ERROR", "53200", "out of memory", 0);
    c->skipping = 1;
}

static portal_t *find_portal(client_t *c, const char *name)
{
    portal_t *p;
    for (p = c->portals; p; p = p->next)
        if (!strcmp(p->name, name)) return p;
    return NULL;
}

static void describe_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const char *name;
    (void)s;
    if (size < 2) {
        send_error_fields(c, "ERROR", "08P01", "malformed Describe message", 0);
        c->skipping = 1;
        return;
    }
    name = (const char *)body + 1;
    if (body[0] == 'S') {
        statement_t *st;
        size_t at;
        int k;
        st = find_statement(c, name);
        if (!st) {
            send_error_fields(c, "ERROR", "26000", "prepared statement does not exist", 0);
            c->skipping = 1;
            return;
        }
        at = begin(&c->held, 't');
        put_int16(&c->held, st->params);
        for (k = 1; k <= st->params; k++) put_int32(&c->held, (long)wanted_oid(st, k));
        finish(&c->held, at);
        if (st->stmt && db_column_count(st->stmt)) row_description(c, st->stmt, NULL, 0);
        else simple_message(c, 'n');
    } else {
        portal_t *p;
        p = find_portal(c, name);
        if (!p) {
            /* A cursor DECLAREd in SQL is a portal too: its columns. */
            char sql[160];
            db_stmt_t *fetch;
            size_t k, o;
            strcpy(sql, "FETCH FORWARD 0 FROM \"");
            o = strlen(sql);
            for (k = 0; name[k] && o < sizeof(sql) - 4; k++) {
                if (name[k] == '"') sql[o++] = '"';
                sql[o++] = name[k];
            }
            sql[o++] = '"';
            sql[o] = '\0';
            if (name[0] && db_prepare(s->db, sql, &fetch) == DB_OK) {
                if (db_column_count(fetch)) row_description(c, fetch, NULL, 0);
                else simple_message(c, 'n');
                db_finalize(fetch);
                return;
            }
            send_error_fields(c, "ERROR", "34000", "portal does not exist", 0);
            c->skipping = 1;
            return;
        }
        if (p->stmt && db_column_count(p->stmt)) {
            if (!p->started) (void)db_describe(p->stmt);
            row_description(c, p->stmt, p->formats, p->format_count);
        } else simple_message(c, 'n');
    }
}

static void execute_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const char *name;
    portal_t *p;
    long limit;
    db_status_t status;
    const char *sql;
    char words[3][32];
    name = (const char *)body;
    if (strlen(name) + 5 > size) {
        send_error_fields(c, "ERROR", "08P01", "malformed Execute message", 0);
        c->skipping = 1;
        return;
    }
    limit = get_int32_signed(body + strlen(name) + 1);
    p = find_portal(c, name);
    if (!p) {
        send_error_fields(c, "ERROR", "34000", "portal does not exist", 0);
        c->skipping = 1;
        return;
    }
    if (p->source->notify) {
        notify_statement(s, c, p->source->sql);
        return;
    }
    if (!p->stmt) {
        simple_message(c, 'I');
        return;
    }
    sql = p->source->sql;
    if (!p->started && p->source->text) activity_start(s, c, 'E', p->source->text, strlen(p->source->text));
    if (c->cancel_pending) {
        c->cancel_pending = 0;
        send_error_fields(c, "ERROR", "57014", "canceling statement due to user request", 0);
        statement_failed(s, c);
        c->skipping = 1;
        return;
    }
    first_words(sql, strlen(sql), words);
    if (c->failed && !ends_failed_block(words)) {
        send_error_fields(c, "ERROR", "25P02",
                          "current transaction is aborted, commands ignored until end of transaction block", 0);
        c->skipping = 1;
        return;
    }
    if (c->failed && (!strcmp(words[0], "commit") || !strcmp(words[0], "end"))) {
        db_stmt_t *rollback;
        if (db_prepare(s->db, "ROLLBACK", &rollback) == DB_OK) {
            (void)db_execute(rollback);
            db_finalize(rollback);
        }
        c->failed = 0;
        c->rolled_back = 1;
        command_complete(c, "ROLLBACK");
        settle_owner(s, c);
        return;
    }
    if (p->done) {
        /* Its rows were all sent: PostgreSQL completes it again, empty. */
        complete_tag(c, p->stmt, sql, 0);
        return;
    }
    if (!p->started) {
        status = db_execute(p->stmt);
        if (status == DB_BUSY) {
            int wait;
            /* Another transaction holds a row it needs: the Execute runs
             * again once that one ends; a deadlock fails it. */
            wait = must_wait(s, c);
            if (wait > 0) {
                settle_owner(s, c);
                return;
            }
            if (wait < 0) {
                statement_failed(s, c);
                c->skipping = 1;
                p->done = 1;
                settle_owner(s, c);
                return;
            }
        }
        if (status != DB_OK && stale(s->db) && !p->own) {
            /* The catalog changed under it: prepare again and rebind. */
            send_db_error(s, c, sql);
            statement_failed(s, c);
            c->skipping = 1;
            if (p->source->stmt) {
                db_finalize(p->source->stmt);
                p->source->stmt = NULL;
                (void)db_prepare(s->db, p->source->sql, &p->source->stmt);
                p->stmt = NULL;
            }
            settle_owner(s, c);
            return;
        }
        if (status != DB_OK) {
            send_db_error(s, c, sql);
            statement_failed(s, c);
            c->skipping = 1;
            p->done = 1;
            settle_owner(s, c);
            return;
        }
        p->started = 1;
    }
    if (db_column_count(p->stmt)) {
        unsigned long sent;
        sent = 0;
        for (;;) {
            if (!p->batch || p->row >= p->batch->row_count) {
                status = db_next(p->stmt, &p->batch);
                p->row = 0;
                if (status == DB_DONE) {
                    p->batch = NULL;
                    break;
                }
                if (status != DB_ROW) {
                    p->batch = NULL;
                    send_db_error(s, c, sql);
                    statement_failed(s, c);
                    c->skipping = 1;
                    p->done = 1;
                    p->suspended = 0;
                    p->source->busy = 0;
                    settle_owner(s, c);
                    return;
                }
            }
            if (limit > 0 && sent == (unsigned long)limit) {
                simple_message(c, 's');
                p->suspended = 1;
                if (!p->own) p->source->busy = 1;
                settle_owner(s, c);
                return;
            }
            if (!data_row(c, p->batch, p->row, p->formats, p->format_count)) {
                send_error_fields(c, "ERROR", "0A000", "binary format is not supported for this column type", 0);
                c->skipping = 1;
                p->done = 1;
                db_reset(p->stmt);
                settle_owner(s, c);
                return;
            }
            p->row++;
            sent++;
            p->rows++;
        }
    }
    p->done = 1;
    p->suspended = 0;
    if (!p->own) p->source->busy = 0;
    complete_tag(c, p->stmt, sql, p->rows);
    if (!strcmp(words[0], "rollback") || !strcmp(words[0], "abort")) {
        c->failed = 0;
        c->rolled_back = strcmp(words[1], "to") && strcmp(words[2], "to");
    }
    if (!strcmp(words[0], "declare")) open_declared(s, sql);
    settle_owner(s, c);
}

static void close_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    if (size < 2) {
        send_error_fields(c, "ERROR", "08P01", "malformed Close message", 0);
        c->skipping = 1;
        return;
    }
    if (body[0] == 'S') drop_statement(s, c, (const char *)body + 1);
    else drop_portal(c, (const char *)body + 1);
    settle_owner(s, c);
    simple_message(c, '3');
}

/* ---- startup ----------------------------------------------------------- */

static void parameter_status(client_t *c, const char *name, const char *value)
{
    size_t at;
    at = begin(&c->held, 'S');
    put_string(&c->held, name);
    put_string(&c->held, value);
    finish(&c->held, at);
}

int db_server_auth_method(const char *name)
{
    if (!strcmp(name, "trust")) return DB_AUTH_TRUST;
    if (!strcmp(name, "password")) return DB_AUTH_PASSWORD;
    if (!strcmp(name, "md5") || !strcmp(name, "scram-sha-256")) return DB_AUTH_SCRAM;
    return -1;
}

/* A startup parameter that sets something, kept for the login: a name
 * SET takes (letters, digits, _ and ., a - read as _), and its value;
 * strict, one whose error ends the connection (options'). */
static void startup_set(client_t *c, int strict, const char *name, size_t name_size, const char *value,
                        size_t value_size)
{
    char text[64];
    size_t i;
    if (!name_size || name_size >= sizeof(text)) return;
    for (i = 0; i < name_size; i++) {
        char ch;
        ch = name[i] == '-' ? '_' : name[i];
        if (!isalnum((unsigned char)ch) && ch != '_' && ch != '.') return;
        text[i] = ch;
    }
    text[i] = '\0';
    put_byte(&c->sets, strict);
    put_string(&c->sets, text);
    put_bytes(&c->sets, value, value_size);
    put_byte(&c->sets, 0);
}

/* libpq's options: -c name=value, -cname=value and --name=value, spaces
 * apart (a backslash keeps the next character in its word). */
static void startup_options(client_t *c, const char *options)
{
    char word[512];
    size_t n;
    int take_next;
    take_next = 0;
    while (*options) {
        while (*options == ' ') options++;
        if (!*options) break;
        n = 0;
        while (*options && *options != ' ') {
            if (*options == '\\' && options[1]) options++;
            if (n + 1 < sizeof(word)) word[n++] = *options;
            options++;
        }
        word[n] = '\0';
        {
            const char *setting, *equals;
            setting = NULL;
            if (take_next) setting = word;
            else if (!strcmp(word, "-c")) {
                take_next = 1;
                continue;
            } else if (!strncmp(word, "-c", 2)) setting = word + 2;
            else if (!strncmp(word, "--", 2)) setting = word + 2;
            take_next = 0;
            if (!setting) continue;
            equals = strchr(setting, '=');
            if (equals) startup_set(c, 1, setting, (size_t)(equals - setting), equals + 1, strlen(equals + 1));
        }
    }
}

/* The startup settings, each as SET in the new session. An error of
 * one options named ends the connection, as PostgreSQL's does; one the
 * startup named directly is passed over (drivers send what their
 * platform uses, a named time zone, say). 1 when the session goes on. */
static int apply_startup_settings(server_t *s, client_t *c)
{
    size_t at;
    at = 0;
    while (at < c->sets.used) {
        const char *name, *value, *v;
        char *sql;
        size_t size;
        db_stmt_t *stmt;
        db_status_t status;
        int strict;
        strict = c->sets.data[at++];
        name = (const char *)c->sets.data + at;
        at += strlen(name) + 1;
        value = (const char *)c->sets.data + at;
        at += strlen(value) + 1;
        size = strlen(name) + 2 * strlen(value) + 16;
        sql = (char *)malloc(size);
        if (!sql) {
            send_error_fields(c, "FATAL", "53200", "out of memory", 0);
            c->closing = 1;
            return 0;
        }
        strcpy(sql, "SET ");
        strcat(sql, name);
        strcat(sql, " TO '");
        size = strlen(sql);
        for (v = value; *v; v++) {
            if (*v == '\'') sql[size++] = '\'';
            sql[size++] = *v;
        }
        sql[size++] = '\'';
        sql[size] = '\0';
        stmt = NULL;
        status = db_prepare(s->db, sql, &stmt);
        if (status == DB_OK) status = db_execute(stmt);
        if (stmt) db_finalize(stmt);
        free(sql);
        if (status != DB_OK && strict) {
            const db_error_t *e;
            e = db_last_error(s->db);
            send_error_fields(c, "FATAL", e->sqlstate[0] ? e->sqlstate : "22023", e->message, 0);
            c->closing = 1;
            return 0;
        }
    }
    return 1;
}

/* The connection's session logs in as its user, and the startup ends:
 * AuthenticationOk, the parameters, the key, ReadyForQuery. With trust
 * (not strict), a user who is no role runs as the owner, as before 1.7.
 * Settings the startup named (options, or a setting's name) are SET. */
static void finish_startup(server_t *s, client_t *c)
{
    size_t at;
    db_status_t status;
    int superuser;
    c->login_pending = 0;
    superuser = 1;
    status = db_session_login(s->db, c->user);
    strcpy(c->role, "dsadb");
    if (status == DB_OK) {
        superuser = !strcmp(c->user, "dsadb");
        strcpy(c->role, c->user);
    }
    else if (status != DB_NOT_FOUND || c->strict_login) {
        const db_error_t *e;
        e = db_last_error(s->db);
        send_error_fields(c, "FATAL", e->sqlstate[0] ? e->sqlstate : "28000", e->message, 0);
        c->closing = 1;
        return;
    }
    if (!apply_startup_settings(s, c)) return;
    at = begin(&c->held, 'R');
    put_int32(&c->held, 0);
    finish(&c->held, at);
    parameter_status(c, "server_version", "16.0 (DSA DB " DB_VERSION ")");
    parameter_status(c, "server_encoding", "UTF8");
    parameter_status(c, "client_encoding", "UTF8");
    parameter_status(c, "DateStyle", "ISO, MDY");
    parameter_status(c, "IntervalStyle", "postgres");
    strncpy(c->zone_reported, db_current_time_zone(s->db), sizeof(c->zone_reported) - 1);
    parameter_status(c, "TimeZone", c->zone_reported);
    parameter_status(c, "integer_datetimes", "on");
    parameter_status(c, "standard_conforming_strings", "on");
    parameter_status(c, "is_superuser", superuser ? "on" : "off");
    parameter_status(c, "session_authorization", c->user);
    parameter_status(c, "application_name", c->application);
    parameter_status(c, "default_transaction_read_only", "off");
    parameter_status(c, "in_hot_standby", "off");
    at = begin(&c->held, 'K');
    put_int32(&c->held, c->pid);
    put_int32(&c->held, c->secret);
    finish(&c->held, at);
    ready(s, c);
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: user %s\n", c->pid, c->user);
}

static void auth_failed(server_t *s, client_t *c)
{
    const db_error_t *e;
    e = db_last_error(s->db);
    if (e->code == DB_SYNTAX) send_error_fields(c, "FATAL", "08P01", e->message, 0);
    else {
        char message[120];
        sprintf(message, "password authentication failed for user \"%.60s\"", c->user);
        send_error_fields(c, "FATAL", "28P01", message, 0);
    }
    if (s->options.verbose)
        fprintf(stderr, "dsadb: connection %ld: authentication of %s failed: %s\n", c->pid, c->user, e->message);
    c->closing = 1;
}

/* A PasswordMessage, SASLInitialResponse or SASLResponse ('p'). */
static void auth_message(server_t *s, client_t *c, unsigned char *body, size_t size)
{
    char reply[600];
    size_t at, n;
    int done;
    db_status_t status;
    if (!c->login && db_login_start(s->db, c->user, &c->login) != DB_OK) {
        send_error_fields(c, "FATAL", "XX000", db_last_error(s->db)->message, 0);
        c->closing = 1;
        return;
    }
    done = 0;
    if (c->auth == DB_AUTH_PASSWORD) {
        if (!size || body[size - 1]) {
            send_error_fields(c, "FATAL", "08P01", "invalid password packet", 0);
            c->closing = 1;
            return;
        }
        status = db_login_password(c->login, (const char *)body);
        memset(body, 0, size);
        if (status != DB_OK) {
            auth_failed(s, c);
            return;
        }
        done = 1;
    } else if (c->scram_step == 0) {
        /* The mechanism, the length of the client's first message, it. */
        long length;
        for (n = 0; n < size && body[n]; n++) continue;
        if (n >= size || size - n - 1 < 4) {
            send_error_fields(c, "FATAL", "08P01", "invalid SASL packet", 0);
            c->closing = 1;
            return;
        }
        if (strcmp((const char *)body, "SCRAM-SHA-256")) {
            send_error_fields(c, "FATAL", "28000", "client selected an invalid SASL authentication mechanism", 0);
            c->closing = 1;
            return;
        }
        length = (long)get_int32(body + n + 1);
        if (length < 0 || (size_t)length != size - n - 5) {
            send_error_fields(c, "FATAL", "08P01", "invalid SASL packet", 0);
            c->closing = 1;
            return;
        }
        status = db_login_scram(c->login, (const char *)body + n + 5, (size_t)length, reply, sizeof(reply), &done);
        if (status != DB_OK) {
            auth_failed(s, c);
            return;
        }
        at = begin(&c->held, 'R');
        put_int32(&c->held, 11);
        put_bytes(&c->held, reply, strlen(reply));
        finish(&c->held, at);
        c->scram_step = 1;
        return;
    } else {
        status = db_login_scram(c->login, (const char *)body, size, reply, sizeof(reply), &done);
        if (status != DB_OK || !done) {
            auth_failed(s, c);
            return;
        }
        at = begin(&c->held, 'R');
        put_int32(&c->held, 12);
        put_bytes(&c->held, reply, strlen(reply));
        finish(&c->held, at);
    }
    db_login_free(c->login);
    c->login = NULL;
    c->auth = 0;
    c->strict_login = 1;
    finish_startup(s, c);
}

/* The startup packet; 0 to close the connection. */
static int startup_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    int method;
    unsigned long code;
    size_t i, at;
    if (size < 4) return 0;
    code = get_int32(body);
    if (code == 80877103UL && !c->tls && !c->tls_start) {
#ifdef DSADB_TLS
        if (s->tls) {
            /* S in the clear, then the handshake (flush_client). */
            ERR_clear_error();
            c->ssl = SSL_new(s->tls);
            if (c->ssl && SSL_set_fd(c->ssl, c->fd) == 1) {
                SSL_set_accept_state(c->ssl);
                put_byte(&c->held, 'S');
                c->tls_start = 1;
                return 1;
            }
            if (c->ssl) SSL_free(c->ssl);
            c->ssl = NULL;
        }
#endif
        put_byte(&c->held, 'N');
        return 1;
    }
    if (code == 80877104UL) {
        /* GSSENCRequest: not here. */
        put_byte(&c->held, 'N');
        return 1;
    }
    if (code == 80877102UL) {
        /* CancelRequest (pid, key): what that connection waits for is
         * cancelled; this connection ends with no reply. */
        if (size >= 12) (void)cancel_backend(s, (long)get_int32(body + 4), get_int32(body + 8), 1);
        return 0;
    }
    if (code >> 16 != 3) {
        send_error_fields(c, "FATAL", "08P01", "unsupported frontend protocol", 0);
        c->closing = 1;
        return 1;
    }
    if (s->options.require_tls && !c->tls && !c->local) {
        send_error_fields(c, "FATAL", "28000", "the server requires TLS for TCP connections (--require-tls)", 0);
        c->closing = 1;
        return 1;
    }
    strcpy(c->user, "dsadb");
    c->application[0] = '\0';
    for (i = 4; i < size && body[i]; ) {
        const char *key, *value;
        key = (const char *)body + i;
        i += strlen(key) + 1;
        if (i >= size) break;
        value = (const char *)body + i;
        i += strlen(value) + 1;
        if (!strcmp(key, "user")) {
            strncpy(c->user, value, sizeof(c->user) - 1);
            c->user[sizeof(c->user) - 1] = '\0';
        } else if (!strcmp(key, "application_name")) {
            strncpy(c->application, value, sizeof(c->application) - 1);
            c->application[sizeof(c->application) - 1] = '\0';
        } else if (!strcmp(key, "options")) startup_options(c, value);
        else if (strcmp(key, "database") && strcmp(key, "replication") && strcmp(key, "client_encoding"))
            startup_set(c, 0, key, strlen(key), value, strlen(value));
    }
    if ((code & 0xFFFF) != 0) {
        /* A newer minor version: offer 3.0. */
        at = begin(&c->held, 'v');
        put_int32(&c->held, 0);
        put_int32(&c->held, 0);
        finish(&c->held, at);
    }
    if (db_session_new(s->db, &c->session) != DB_OK) {
        send_error_fields(c, "FATAL", "53200", "out of memory", 0);
        c->closing = 1;
        return 1;
    }
    (void)db_session_set_pid(c->session, c->pid);
    c->startup = 0;
    method = c->local && s->options.auth_local >= 0 ? s->options.auth_local : s->options.auth;
    if (method == DB_AUTH_TRUST) {
        /* The session logs in once the database is free (handle_messages). */
        c->login_pending = 1;
        return 1;
    }
    c->auth = method;
    at = begin(&c->held, 'R');
    if (method == DB_AUTH_SCRAM) {
        put_int32(&c->held, 10);
        put_string(&c->held, "SCRAM-SHA-256");
        put_byte(&c->held, 0);
    } else put_int32(&c->held, 3);
    finish(&c->held, at);
    return 1;
}

/* ---- one connection's messages ----------------------------------------- */

static void release_held(client_t *c)
{
    if (!c->held.used) return;
    put_bytes(&c->out, c->held.data, c->held.used);
    c->held.used = 0;
}

/* Handles the complete messages read; 0 when the connection is to close. */
static int handle_messages(server_t *s, client_t *c, int *budget)
{
    while (*budget > 0 && !c->closing) {
        size_t available, length, header, start;
        const unsigned char *p;
        int type;
        /* Another connection holds the database, or a transaction this one
         * waits for is open, or the store is being rewritten and this one
         * would start a transaction: only startup goes on. */
        if (!c->startup && ((s->owner && s->owner != c) || c->waits_for || (s->draining && !c->in_transaction)))
            return 1;
        if (c->login_pending) {
            if (!use_session(s, c)) return 1;
            finish_startup(s, c);
            continue;
        }
        available = c->in.used - c->consumed;
        p = c->in.data + c->consumed;
        header = c->startup ? 4 : 5;
        if (available < header) return 1;
        length = get_int32(c->startup ? p : p + 1);
        if (length < 4 || length > MAX_MESSAGE) {
            send_error_fields(c, "FATAL", "08P01", "invalid message length", 0);
            c->closing = 1;
            return 1;
        }
        if (available < length + header - 4) return 1;
        type = c->startup ? 0 : p[0];
        (*budget)--;
        c->active = time(NULL);
        if (c->startup) {
            if (!startup_message(s, c, p + 4, length - 4)) return 0;
            c->consumed += length;
            continue;
        }
        start = c->consumed;
        c->consumed += length + 1;
        p += 5;
        length -= 4;
        if (!use_session(s, c)) {
            /* Its transaction could not come back (memory): later. */
            c->consumed = start;
            return 1;
        }
        if (c->auth) {
            if (type == 'p') auth_message(s, c, (unsigned char *)p, length);
            else if (type == 'X') c->closing = 1;
            else {
                send_error_fields(c, "FATAL", "08P01", "expected a password response", 0);
                c->closing = 1;
            }
            continue;
        }
        if (c->copy) {
            /* COPY FROM STDIN: its data, its end or its failure. */
            if (type == 'd') {
                if (!c->copy_error && fwrite(p, 1, length, c->copy) != length) c->copy_error = 1;
            } else if (type == 'c') copy_in_end(s, c, !c->copy_error, c->copy_error ? "cannot write COPY data" : NULL);
            else if (type == 'f') copy_in_end(s, c, 0, (const char *)p);
            else if (type == 'X') return 0;
            else if (type != 'H' && type != 'S') {
                copy_in_end(s, c, 0, "unexpected message during COPY");
            }
            continue;
        }
        if (type == 'X') return 0;
        if (c->skipping && type != 'S') continue;
        switch (type) {
        case 'Q': {
            char *sql;
            activity_start(s, c, 'Q', (const char *)p, length ? strlen((const char *)p) : 0);
            sql = copy_text((const char *)p, length ? strlen((const char *)p) : 0);
            if (!sql) {
                send_error_fields(c, "FATAL", "53200", "out of memory", 0);
                c->closing = 1;
                break;
            }
            close_open_portals(c);
            if (!run_sql_text_from(s, c, sql, 1)) ready(s, c);
            free(sql);
            break;
        }
        case 'P': parse_message(s, c, p, length); break;
        case 'B': bind_message(s, c, p, length); break;
        case 'D': describe_message(s, c, p, length); break;
        case 'E': execute_message(s, c, p, length); break;
        case 'C': close_message(s, c, p, length); break;
        case 'H': break;
        case 'S':
            c->skipping = 0;
            if (!db_in_transaction(s->db)) close_open_portals(c);
            settle_owner(s, c);
            ready(s, c);
            break;
        case 'F':
            send_error_fields(c, "ERROR", "0A000", "function calls by the protocol are not supported", 0);
            break;
        default:
            send_error_fields(c, "FATAL", "08P01", "invalid frontend message type", 0);
            c->closing = 1;
            break;
        }
        drain_signals(s, c);
        if (c->busy) {
            /* A statement waits for another transaction: the message is
             * read again when that one ends. */
            c->busy = 0;
            c->consumed = start;
            c->rerun = 1;
            if (!db_sync_owed(s->db)) release_held(c);
            return 1;
        }
        activity_end(s, c, type);
        c->wait_deadline = 0;
        /* With no sync owed, a reply needs no wait. */
        if (!db_sync_owed(s->db)) release_held(c);
    }
    return 1;
}

/* ---- the loop ---------------------------------------------------------- */

static int listen_tcp(server_t *s)
{
    struct addrinfo hints, *found, *a;
    char port[16];
    int fd, one;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    sprintf(port, "%d", s->options.port);
    if (getaddrinfo(s->options.host, port, &hints, &found) != 0) return -1;
    fd = -1;
    for (a = found; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, a->ai_addr, a->ai_addrlen) == 0 && listen(fd, 128) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(found);
    return fd;
}

static int listen_unix(server_t *s)
{
    struct sockaddr_un address;
    int fd;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    if (strlen(s->options.socket_directory) + 24 >= sizeof(address.sun_path)) return -1;
    sprintf(s->socket_path, "%s/.s.PGSQL.%d", s->options.socket_directory, s->options.port);
    strcpy(address.sun_path, s->socket_path);
    (void)unlink(s->socket_path);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 128) != 0) {
        close(fd);
        return -1;
    }
    (void)chmod(s->socket_path, 0777);
    return fd;
}

static void set_nonblocking(int fd)
{
    int flags;
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void accept_client(server_t *s, int listener, int local)
{
    int fd, one, count;
    client_t *c;
    struct sockaddr_storage peer;
    socklen_t peer_size;
    peer_size = sizeof(peer);
    memset(&peer, 0, sizeof(peer));
    fd = accept(listener, (struct sockaddr *)&peer, &peer_size);
    if (fd < 0) return;
    for (count = 0, c = s->clients; c; c = c->next) count++;
    if (count >= s->options.max_connections) {
        close(fd);
        return;
    }
    set_nonblocking(fd);
    one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    c = (client_t *)calloc(1, sizeof(*c));
    if (!c) {
        close(fd);
        return;
    }
    c->fd = fd;
    c->startup = 1;
    c->local = local;
    c->pid = ++s->next_pid;
    c->secret = cancel_key(s);
    c->active = time(NULL);
    c->backend_start = c->state_change = now_seconds();
    if (!local && peer.ss_family == AF_INET) {
        const struct sockaddr_in *in4;
        in4 = (const struct sockaddr_in *)&peer;
        if (inet_ntop(AF_INET, &in4->sin_addr, c->addr, sizeof(c->addr))) c->port = ntohs(in4->sin_port);
    } else if (!local && peer.ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6;
        in6 = (const struct sockaddr_in6 *)&peer;
        if (inet_ntop(AF_INET6, &in6->sin6_addr, c->addr, sizeof(c->addr))) c->port = ntohs(in6->sin6_port);
    }
    c->next = s->clients;
    s->clients = c;
}

static void free_client(server_t *s, client_t *c)
{
    statement_t *st;
    portal_t *p;
    shapes_free(c);
    if (c->login) {
        db_login_free(c->login);
        c->login = NULL;
    }
    if (s->owner == c) {
        /* Its transaction ends with it. */
        db_stmt_t *rollback;
        if (c->copy) {
            fclose(c->copy);
            c->copy = NULL;
            unlink(c->copy_path);
        }
        while ((p = c->portals)) {
            c->portals = p->next;
            close_portal(p);
        }
        if (db_in_transaction(s->db) && db_prepare(s->db, "ROLLBACK", &rollback) == DB_OK) {
            (void)db_execute(rollback);
            db_finalize(rollback);
        }
        s->owner = NULL;
    }
    while ((p = c->portals)) {
        c->portals = p->next;
        close_portal(p);
    }
    while ((st = c->statements)) {
        c->statements = st->next;
        free_statement(s, st);
    }
    if (c->session) {
        /* Away from its session (its transaction parks there), which then
         * goes with its transaction. */
        if (s->owner == NULL) (void)db_session_use(s->db, NULL);
        if (db_session_free(s->db, c->session) != DB_OK && s->options.verbose)
            fprintf(stderr, "dsadb: connection %ld: session still in use\n", c->pid);
    }
    wake_waiters(s, c);
    while (c->channel_count) free(c->channels[--c->channel_count]);
    free(c->channels);
    free(c->pending.data);
    free(c->copy_sql);
    free(c->rest);
    free(c->in.data);
    free(c->out.data);
    free(c->held.data);
    free(c->sets.data);
    free(c->query);
    if (s->activity_at == c) s->activity_at = NULL;
#ifdef DSADB_TLS
    if (c->ssl) {
        if (c->tls) (void)SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
        ERR_clear_error();
    }
#endif
    close(c->fd);
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld closed\n", c->pid);
    free(c);
}

#ifdef DSADB_TLS
/* The handshake a step on; 0 when it failed. */
static int tls_step(client_t *c)
{
    int r, e;
    ERR_clear_error();
    r = SSL_do_handshake(c->ssl);
    if (r == 1) {
        c->tls_handshake = c->tls_want_write = 0;
        c->tls = 1;
        return 1;
    }
    e = SSL_get_error(c->ssl, r);
    c->tls_want_write = e == SSL_ERROR_WANT_WRITE;
    return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE;
}

static int flush_tls(client_t *c)
{
    if (c->tls_handshake) return tls_step(c);
    c->tls_want_write = 0;
    while (c->sent < c->out.used) {
        size_t left;
        int n, e;
        left = c->out.used - c->sent;
        if (left > (size_t)INT_MAX) left = (size_t)INT_MAX;
        ERR_clear_error();
        n = SSL_write(c->ssl, c->out.data + c->sent, (int)left);
        if (n > 0) {
            c->sent += (size_t)n;
            continue;
        }
        e = SSL_get_error(c->ssl, n);
        if (e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) {
            c->tls_want_write = e == SSL_ERROR_WANT_WRITE;
            return 1;
        }
        return 0;
    }
    c->out.used = c->sent = 0;
    return 1;
}

/* Decrypted input until the socket has no more: buffered records would
 * not wake the poll. */
static int read_tls(client_t *c)
{
    if (c->tls_start) return 1;
    if (c->tls_handshake) {
        if (!tls_step(c)) return 0;
        if (c->tls_handshake) return 1;
    }
    for (;;) {
        size_t room;
        int n, e;
        if (c->consumed && c->consumed == c->in.used) c->in.used = c->consumed = 0;
        else if (c->consumed > 1048576) {
            memmove(c->in.data, c->in.data + c->consumed, c->in.used - c->consumed);
            c->in.used -= c->consumed;
            c->consumed = 0;
        }
        if (!reserve(&c->in, READ_CHUNK)) return 0;
        room = c->in.capacity - c->in.used;
        if (room > (size_t)INT_MAX) room = (size_t)INT_MAX;
        ERR_clear_error();
        n = SSL_read(c->ssl, c->in.data + c->in.used, (int)room);
        if (n > 0) {
            c->in.used += (size_t)n;
            continue;
        }
        e = SSL_get_error(c->ssl, n);
        if (e == SSL_ERROR_WANT_READ) return 1;
        if (e == SSL_ERROR_WANT_WRITE) {
            c->tls_want_write = 1;
            return 1;
        }
        return 0;
    }
}
#endif

int db_server_tls_available(void)
{
#ifdef DSADB_TLS
    return 1;
#else
    return 0;
#endif
}

/* Writes what it can; 0 on a broken connection. */
static int flush_client(client_t *c)
{
#ifdef DSADB_TLS
    if (c->ssl && !c->tls_start) return flush_tls(c);
#endif
    while (c->sent < c->out.used) {
        ssize_t n;
        n = write(c->fd, c->out.data + c->sent, c->out.used - c->sent);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (n <= 0) return 0;
        c->sent += (size_t)n;
    }
    c->out.used = c->sent = 0;
    if (c->tls_start) {
        /* S is out: the handshake comes next. */
        c->tls_start = 0;
        c->tls_handshake = 1;
    }
    return 1;
}

/* Reads what is there; 0 when the peer closed or failed. */
static int read_client(client_t *c)
{
#ifdef DSADB_TLS
    if (c->ssl) return read_tls(c);
#endif
    for (;;) {
        ssize_t n;
        if (c->consumed && c->consumed == c->in.used) c->in.used = c->consumed = 0;
        else if (c->consumed > 1048576) {
            memmove(c->in.data, c->in.data + c->consumed, c->in.used - c->consumed);
            c->in.used -= c->consumed;
            c->consumed = 0;
        }
        if (!reserve(&c->in, READ_CHUNK)) return 0;
        n = read(c->fd, c->in.data + c->in.used, c->in.capacity - c->in.used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (n <= 0) return 0;
        c->in.used += (size_t)n;
        if ((size_t)n < READ_CHUNK) return 1;
    }
}

void db_server_options_init(db_server_options_t *options)
{
    memset(options, 0, sizeof(*options));
    options->host = "127.0.0.1";
    options->port = 5432;
    options->socket_directory = "/tmp";
    options->max_connections = 1000;
    options->idle_transaction_ms = 0;
    options->shapes = 1;
    options->auth = DB_AUTH_TRUST;
    options->auth_local = -1;
}

int db_serve(db_t *db, const db_server_options_t *options)
{
    server_t server;
    struct pollfd *fds;
    size_t capacity;
    int k;
    memset(&server, 0, sizeof(server));
    server.db = db;
    server.options = *options;
    if (server.options.max_connections <= 0) server.options.max_connections = 1000;
    if (server.options.tls_cert || server.options.tls_key) {
#ifdef DSADB_TLS
        /* TLS 1.2 or later; partial writes, retried from where they stopped. */
        unsigned long e;
        ERR_clear_error();
        server.tls = SSL_CTX_new(TLS_server_method());
        if (!server.tls || !server.options.tls_cert || !server.options.tls_key ||
            SSL_CTX_set_min_proto_version(server.tls, TLS1_2_VERSION) != 1 ||
            SSL_CTX_use_certificate_chain_file(server.tls, server.options.tls_cert) != 1 ||
            SSL_CTX_use_PrivateKey_file(server.tls, server.options.tls_key, SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(server.tls) != 1) {
            char text[256];
            e = ERR_get_error();
            ERR_error_string_n(e, text, sizeof(text));
            fprintf(stderr, "dsadb: TLS: %s\n", e ? text : "--tls-cert and --tls-key go together");
            if (server.tls) SSL_CTX_free(server.tls);
            return 1;
        }
        SSL_CTX_set_mode(server.tls, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#else
        fputs("dsadb: TLS: this build has none (make TLS=1, with OpenSSL)\n", stderr);
        return 1;
#endif
    }
    if (server.options.host) {
        int fd;
        fd = listen_tcp(&server);
        if (fd < 0) {
            fprintf(stderr, "dsadb: cannot listen on %s:%d: %s\n", server.options.host, server.options.port,
                    strerror(errno));
            return 1;
        }
        server.listener_local[server.listener_count] = 0;
        server.listeners[server.listener_count++] = fd;
    }
    if (server.options.socket_directory) {
        int fd;
        fd = listen_unix(&server);
        if (fd < 0) {
            fprintf(stderr, "dsadb: cannot listen on %s/.s.PGSQL.%d: %s\n", server.options.socket_directory,
                    server.options.port, strerror(errno));
            for (k = 0; k < server.listener_count; k++) close(server.listeners[k]);
            return 1;
        }
        server.listener_local[server.listener_count] = 1;
        server.listeners[server.listener_count++] = fd;
    }
    if (!server.listener_count) {
        fputs("dsadb: nothing to listen on\n", stderr);
        return 1;
    }
    for (k = 0; k < server.listener_count; k++) set_nonblocking(server.listeners[k]);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    server.random_fd = open("/dev/urandom", O_RDONLY);
    db_set_group_commit(db, 1);
    db_set_activity_source(db, activity_of, &server);
    /* Every 16384 steps of a statement: a CancelRequest stops it. */
    db_set_progress_handler(db, 16384, server_progress, &server);
    {
        int tcp;
        tcp = server.options.host && *server.options.host;
        fprintf(stderr, "dsadb: serving %s%s%s%s on port %d\n", tcp ? server.options.host : "",
                tcp && server.options.socket_directory ? " and " : "",
                server.options.socket_directory ? "a Unix socket in " : "",
                server.options.socket_directory ? server.options.socket_directory : "", server.options.port);
        if (tcp && server.options.auth == DB_AUTH_TRUST && strcmp(server.options.host, "127.0.0.1") &&
            strcmp(server.options.host, "localhost") && strcmp(server.options.host, "::1"))
            fprintf(stderr, "dsadb: warning: trust authentication on %s: whoever reaches the port connects as "
                    "any user (--auth scram-sha-256 asks for passwords)\n", server.options.host);
    }
    capacity = 0;
    fds = NULL;
    while (!stopping) {
        client_t *c, **at;
        size_t n;
        int pending, budget, wait_ms;
        /* The round: every connection's complete messages, the database's
         * holder alone while there is one. */
        pending = 0;
        for (c = server.clients; c; c = c->next) {
            budget = ROUND_MESSAGES;
            server.running = c;
            if (!c->closing && !handle_messages(&server, c, &budget)) c->closing = 2;
            server.running = NULL;
            if (budget == 0) pending = 1;
        }
        if (db_sync_owed(db)) {
            /* One sync for the commits of the round; then their replies. */
            if (db_sync(db) != DB_OK) {
                for (c = server.clients; c; c = c->next)
                    if (c->held.used) {
                        c->held.used = 0;
                        send_error_fields(c, "PANIC", "58030", "could not sync the log; the database stopped", 0);
                        c->closing = 1;
                    }
                stopping = 1;
            }
        }
        for (c = server.clients; c; c = c->next) {
            release_held(c);
            if (c->out.failed || c->in.failed) c->closing = 2;
            if (c->out.used && !flush_client(c)) c->closing = 2;
        }
        /* A connection that has not authenticated within a minute is
         * closed (PostgreSQL's authentication_timeout). */
        for (c = server.clients; c; c = c->next)
            if ((c->startup || c->auth) && !c->closing && time(NULL) - c->active >= 60) {
                send_error_fields(c, "FATAL", "08006", "canceling authentication due to timeout", 0);
                release_held(c);
                (void)flush_client(c);
                c->closing = 2;
            }
        /* Idle in a transaction block too long: rolled back and closed. */
        if (server.options.idle_transaction_ms > 0)
            for (c = server.clients; c; c = c->next) {
                if ((c != server.owner && !c->in_transaction) || c->waits_for || c->closing) continue;
                if ((time(NULL) - c->active) * 1000L < server.options.idle_transaction_ms) continue;
                send_error_fields(c, "FATAL", "25P03", "terminating connection due to idle-in-transaction timeout", 0);
                release_held(c);
                (void)flush_client(c);
                c->closing = 2;
            }
        for (at = &server.clients; *at; ) {
            c = *at;
            if (c->closing == 2 || (c->closing == 1 && !c->out.used)) {
                *at = c->next;
                free_client(&server, c);
            } else at = &c->next;
        }
        n = (size_t)server.listener_count;
        for (c = server.clients; c; c = c->next) n++;
        if (n > capacity) {
            struct pollfd *grown;
            grown = (struct pollfd *)realloc(fds, n * 2 * sizeof(*fds));
            if (!grown) break;
            fds = grown;
            capacity = n * 2;
        }
        for (k = 0; k < server.listener_count; k++) {
            fds[k].fd = server.listeners[k];
            fds[k].events = POLLIN;
            fds[k].revents = 0;
        }
        n = (size_t)server.listener_count;
        for (c = server.clients; c; c = c->next, n++) {
            fds[n].fd = c->fd;
            fds[n].events = (short)((c->closing ? 0 : POLLIN) | (c->out.used || c->tls_want_write ? POLLOUT : 0));
            fds[n].revents = 0;
        }
        /* A rewrite of the store at a moment with no transaction open. */
        if (!server.draining && time(NULL) >= server.drain_retry && db_compaction_due(db)) {
            server.draining = 1;
            server.drain_started = time(NULL);
        }
        if (server.draining) {
            int open;
            open = server.owner != NULL;
            for (c = server.clients; c && !open; c = c->next) open = c->in_transaction;
            if (!open) {
                if (server.options.verbose) fprintf(stderr, "dsadb: rewriting the store\n");
                (void)db_session_use(db, NULL);
                if (db_compact(db) != DB_OK) {
                    if (server.options.verbose)
                        fprintf(stderr, "dsadb: rewriting the store failed: %s\n", db_last_error(db)->message);
                    server.drain_retry = time(NULL) + 10;
                }
                server.draining = 0;
                pending = 1;
            } else if (time(NULL) - server.drain_started >= 2) {
                /* A block stays open (idle in it): another time. */
                server.draining = 0;
                server.drain_retry = time(NULL) + 10;
                pending = 1;
            }
        }
        /* A trusted connection that logs in once the database is free. */
        for (c = server.clients; c && !pending; c = c->next)
            if (c->login_pending && !c->closing && !(server.owner && server.owner != c) && !server.draining)
                pending = 1;
        /* lock_timeout: a wait past its deadline runs its statement
         * again, which fails; the poll wakes for the next deadline. */
        wait_ms = 1000;
        for (c = server.clients; c; c = c->next)
            if (c->waits_for && c->wait_deadline) {
                long left;
                left = c->wait_deadline - now_ms();
                if (left <= 0) {
                    c->waits_for = NULL;
                    server.woken = 1;
                } else if (left < wait_ms) wait_ms = (int)left;
            }
        if (server.woken) pending = 1;
        server.woken = 0;
        if (poll(fds, (nfds_t)n, pending ? 0 : wait_ms) < 0 && errno != EINTR) break;
        n = (size_t)server.listener_count;
        for (c = server.clients; c; c = c->next, n++) {
            if (fds[n].revents & (POLLIN | POLLHUP | POLLERR))
                if (!read_client(c)) c->closing = c->out.used ? 1 : 2;
            if ((fds[n].revents & POLLOUT) && !flush_client(c)) c->closing = 2;
        }
        for (k = 0; k < server.listener_count; k++)
            if (fds[k].revents & POLLIN) accept_client(&server, server.listeners[k], server.listener_local[k]);
    }
    while (server.clients) {
        client_t *c;
        c = server.clients;
        server.clients = c->next;
        free_client(&server, c);
    }
    (void)db_session_use(db, NULL);
    (void)db_sync(db);
    db_set_group_commit(db, 0);
    db_set_activity_source(db, NULL, NULL);
    db_set_progress_handler(db, 0, NULL, NULL);
    if (server.random_fd >= 0) close(server.random_fd);
    for (k = 0; k < server.listener_count; k++) close(server.listeners[k]);
    if (server.socket_path[0]) (void)unlink(server.socket_path);
    free(fds);
#ifdef DSADB_TLS
    if (server.tls) SSL_CTX_free(server.tls);
#endif
    fputs("dsadb: stopped\n", stderr);
    return 0;
}
