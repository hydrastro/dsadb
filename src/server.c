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
 * connection that committed meanwhile. The sync runs on a thread of its
 * own (--sync-thread) while the loop goes on; each reply waits for the
 * syncs of the commits its statement could have read.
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
#include "bson.h"
#include "compress.h"
#include "failover.h"
#include "pgtext.h"
#include "script.h"
#include "upstream.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#if defined(__linux__) && !defined(DSADB_NO_EPOLL)
/* Linux: connections wait in one epoll set, so a round costs what the
 * connections with something to do cost, not what all of them do. */
#include <sys/epoll.h>
#define SERVER_EPOLL 1
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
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
/* CREATE INDEX CONCURRENTLY: the rows a build links between two rounds
 * at first; then as many as take about a millisecond, within bounds. */
#define BUILD_ROWS 4096
#define BUILD_ROWS_MIN 256
#define BUILD_ROWS_MAX 262144
/* The I/O threads' settings and how they look at what they share (the
 * I/O threads section below). */
#define IO_READ 1
#define IO_WRITE 2
#define IO_MAX_THREADS 64
/* The defaults of --io-threads (-1: auto) and --io-min-ready (0: two per
 * thread), at build time. */
#ifndef DSADB_DEFAULT_ENGINE_THREADS
#define DSADB_DEFAULT_ENGINE_THREADS 0
#endif
#ifndef DSADB_DEFAULT_ENGINE_WRITES
#define DSADB_DEFAULT_ENGINE_WRITES 1
#endif
#ifndef DSADB_DEFAULT_WRITE_BEHIND
#define DSADB_DEFAULT_WRITE_BEHIND 1
#endif
#ifndef DSADB_DEFAULT_SYNC_THREAD
#define DSADB_DEFAULT_SYNC_THREAD 1
#endif
#ifndef DSADB_DEFAULT_ENGINE_MIN_US
#define DSADB_DEFAULT_ENGINE_MIN_US 50
#endif
#ifndef DSADB_DEFAULT_IO_THREADS
#define DSADB_DEFAULT_IO_THREADS 0
#endif
#ifndef DSADB_DEFAULT_IO_MIN_READY
#define DSADB_DEFAULT_IO_MIN_READY 0
#endif
#ifndef DSADB_DEFAULT_IO_SPIN
#define DSADB_DEFAULT_IO_SPIN 10000
#endif
/* With GCC's atomics (GCC, Clang), the threads look for a batch, and the
 * engine's thread for their end, by spinning a while before they sleep;
 * elsewhere, or with DSADB_NO_IO_SPIN, every look is under the lock. */
#if defined(__GNUC__) && !defined(DSADB_NO_IO_SPIN)
#define IO_ATOMICS 1
#define IO_LOAD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define IO_STORE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#else
#define IO_ATOMICS 0
#define IO_LOAD(x) (x)
#define IO_STORE(x, v) ((x) = (v))
#endif

/* ---- buffers ---------------------------------------------------------- */

typedef pgtext_t buffer_t;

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

/* The bytes and integers of every message: written in place, no copy. */
static void put_byte(buffer_t *b, int c)
{
    if (!reserve(b, 1)) return;
    b->data[b->used++] = (unsigned char)c;
}

static void put_int16(buffer_t *b, long v)
{
    unsigned char *x;
    if (!reserve(b, 2)) return;
    x = b->data + b->used;
    x[0] = (unsigned char)((unsigned long)v >> 8);
    x[1] = (unsigned char)v;
    b->used += 2;
}

static void put_int32(buffer_t *b, long v)
{
    unsigned char *x;
    unsigned long u;
    if (!reserve(b, 4)) return;
    x = b->data + b->used;
    u = (unsigned long)v;
    x[0] = (unsigned char)(u >> 24); x[1] = (unsigned char)(u >> 16);
    x[2] = (unsigned char)(u >> 8); x[3] = (unsigned char)u;
    b->used += 4;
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

/* 1 for the text "infinity", -1 for "-infinity", else 0. */
static int infinity_text(const char *s, size_t n)
{
    if (n == 8 && !memcmp(s, "infinity", 8)) return 1;
    if (n == 9 && !memcmp(s, "-infinity", 9)) return -1;
    return 0;
}

/* Whether 8 bytes are an int64's greatest (1) or least (-1). */
static int infinity_micros(const unsigned char *p)
{
    size_t k;
    int top, bottom;
    top = p[0] == 0x7F;
    bottom = p[0] == 0x80;
    for (k = 1; k < 8; k++) {
        if (p[k] != 0xFF) top = 0;
        if (p[k] != 0) bottom = 0;
    }
    return top ? 1 : bottom ? -1 : 0;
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
    { DB_TIME_TZ, 1266, 1270, 12 }, { DB_TIMESTAMP_TZ, 1184, 1185, 8 }, { DB_JSONB, 3802, 3807, -1 },
    { DB_INTERVAL, 1186, 1187, 16 }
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
    db_stmt_t *stmt;                /* NULL for an empty query, or a deferred one. */
    int deferred;                   /* Its Parse went to an engine thread: prepared here when used. */
    unsigned long key;              /* With engine threads, its costs' key: its Parse text's hash. */
    int params;                     /* The largest $n. */
    int *occurrence;                /* Of each ? (engine parameter), its n. */
    int occurrences;
    unsigned long *oids;            /* Declared by Parse, per $n (0: none). */
    int busy;                       /* A portal of it is suspended. */
    int notify;                     /* LISTEN, UNLISTEN, NOTIFY or ALTER SYSTEM: the server's own. */
    char words[3][32];              /* Its first words, lower case (pgtext_first_words). */
    int end_kind;                   /* A plain COMMIT 'C' or ROLLBACK 'R' (plain_end), or 0. */
    double prepared_at;             /* When Parse made it (pg_prepared_statements). */
    unsigned long executions;       /* Executes started. */
    /* Its last RowDescription, sent again while the engine's statement,
     * the result formats and the columns' types (which follow the bound
     * parameters') are those it was made for: a Describe costs a copy. */
    db_stmt_t *described;
    unsigned char *description;
    size_t description_size;
    short *described_formats;
    int described_format_count;
    int *described_types;
    size_t described_columns;
} statement_t;

typedef struct portal {
    struct portal *next;
    char *name;
    statement_t *source;
    db_stmt_t *stmt;                /* The source's, or a copy while it is busy. */
    int own;                        /* stmt is the portal's own copy. */
    short *formats;                 /* Result formats per column (0 text, 1 binary). */
    int format_count;
    short format_inline[4];         /* formats when there are 4 or fewer. */
    int started, done, suspended;
    const db_batch_t *batch;        /* A batch read, and the next row of it. */
    size_t row;
    unsigned long rows;             /* Rows sent so far. */
    unsigned char *widths;          /* Binary columns' kinds (integer_widths), or NULL. */
} portal_t;

/* What the server measures (SHOW server_read_queue and the others): a
 * count, a sum, the largest and a histogram of microseconds, four buckets
 * to each power of two, so that a bucket's values are within a quarter of
 * each other. */
#define HIST_BUCKETS 160

typedef struct wait_hist {
    unsigned long count, buckets[HIST_BUCKETS];
    double total, max;
} wait_hist_t;

/* The server's own: its statements' queues and runs, reads and the
 * others; waits for other transactions; the round's syncs, and what
 * commits waited for them; the engine threads' replies, from done until
 * this thread took them. */
enum {
    PROF_READ_QUEUE, PROF_WRITE_QUEUE, PROF_READ_RUN, PROF_WRITE_RUN, PROF_LOCK, PROF_SYNC, PROF_SYNC_WAIT,
    PROF_ENGINE_REPLY, PROF_COUNT
};

/* Reset with pg_stat_reset() (when db_stats_reset_time moves); the
 * round's commits' ends, whose replies wait for its sync. */
typedef struct server_profile {
    wait_hist_t hist[PROF_COUNT];
    double reset_at;
    double *commit_ends;
    size_t commit_count, commit_capacity;
} server_profile_t;

/* ---- connections ------------------------------------------------------- */

typedef struct client {
    struct client *next;
    struct client *visit_next;      /* The visit list's next connection. */
    int fd;
    int watched;                    /* What the epoll set waits for on it: 1 reading, 2 writing. */
    int listed;                     /* On the visit list. */
    int io_ok;                      /* An I/O thread's read or write of it went well. */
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
    char *copy_path;
    char *copy_sql;
    size_t copy_at;
    int copy_simple;                /* The COPY came in a simple query. */
    char *rest;                     /* A simple query's statements after the COPY. */
    int copy_error;                 /* Writing the data failed: the COPY fails at its end. */
    /* LISTEN's channels (the engine keeps NOTIFY's until they commit). */
    char **channels;
    size_t channel_count;
    /* Concurrent transactions: an open transaction parks in the session
     * while other connections run. A statement that must wait for another
     * transaction (a row it locked) leaves its message unread (busy) until
     * that transaction ends; a simple query resumes at the statement. */
    struct client *waits_for;
    long wait_deadline;             /* lock_timeout: when the waiting statement fails (now_ms); 0 never. */
    int in_transaction, busy, implicit_open;
    /* The extended protocol's implicit transaction: the statements of a
     * pipeline before its Sync, committed or rolled back there. */
    int implicit_block;
    /* Replies of the extended protocol wait for its Sync or Flush (or an
     * error), as PostgreSQL's do: a pipeline's answers go out together. */
    int unsynced;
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
    /* Its CREATE INDEX CONCURRENTLY builds the index between rounds, the
     * statement waiting to run again: the table's and the index's names. */
    int building;
    char build_table[128], build_index[128];
    size_t build_rows;
    /* Its VACUUM waits for a paged writer's compaction in the background
     * (db_vacuum_waits), which goes on between rounds and has ended once
     * the counts of those finished and given up pass vacuum_ends; then the
     * statement runs again (vacuum_ended: 1 finished, 2 given up, 3
     * cancelled). */
    int vacuuming, vacuum_ended;
    unsigned long vacuum_ends, vacuum_finished;
    char zone_reported[64];         /* The TimeZone its ParameterStatus last gave. */
    /* Replication (a replica's connection, replication=dsadb at startup):
     * sending a base backup (WAL_BACKUP: its next page, its pages, the
     * store's compactions when it began, the last page as it was then),
     * or the change stream (WAL_STREAMING: the next serial to send); the
     * replica's status (written, flushed, replayed) and lags. */
    int replication, walsender;
    /* A connection to --cql-port: CQL's native protocol (cqlwire.inc):
     * the stream of the frame it runs (errors answer on it), its prepared
     * statements, results it pages through, the keyspace USE last named,
     * and whether its first byte was looked at for a TLS handshake. */
    int cql, cql_sniffed;
    unsigned cql_stream, cql_login_stream;
    int cql_compression;            /* STARTUP's COMPRESSION: 1 lz4, 2 snappy. */
    int cql_compressing;            /* Past READY or AUTH_SUCCESS: frames out are compressed. */
    struct cql_prepared *cql_prepared;
    struct cql_pages *cql_pages;
    char cql_keyspace[64];
    /* A connection to --mongo-port: MongoDB's wire protocol
     * (mongowire.inc): the request it answers (its id, OP_QUERY's reply
     * or none at all), the database (schema) its session is in, and the
     * results it keeps for getMore. */
    int mongo, mongo_legacy, mongo_quiet, mongo_answered, mongo_db_missing;
    long mongo_request;
    char mongo_db[64];
    struct mongo_cursor *mongo_cursors;
    /* A connection to --redis-port: Redis's protocol (rediswire.inc):
     * RESP's version (2, or 3 after HELLO 3), the database SELECT chose,
     * the name CLIENT SETNAME gave, MULTI's state (1 open, 2 with a
     * command refused) and its queued commands, the keys WATCH watches,
     * QUIT's close, the arguments read and its prepared statements;
     * whether its last writes of hashes' fields found them there (0 to 3,
     * rd_put_field). */
    int redis, redis_proto, redis_db, redis_multi, redis_quit, redis_fields;
    size_t redis_queued;
    char redis_name[64];
    struct rd_queued *redis_queue;
    struct rd_watch *redis_watch;
    struct rd_arg *redis_argv;
    size_t redis_argv_cap;
    struct rd_cache *redis_cache;
    struct rd_name *redis_channels, *redis_patterns;   /* SUBSCRIBE's and PSUBSCRIBE's. */
    size_t redis_channel_count, redis_pattern_count;
    struct rd_block *redis_block;   /* BLPOP's and its kinds' wait. */
    unsigned long redis_fsync_applied;   /* The server's appendfsync generation set, plus one. */
    unsigned long backup_page, backup_pages, backup_generation;
    /* A logical walsender (START_REPLICATION LOGICAL publication): the
     * publication whose changes it sends (logical.c). */
    int logical;
    char publication[512];
    /* PostgreSQL's logical replication (START_REPLICATION SLOT s
     * LOGICAL): pgoutput's messages for the publications listed, from
     * slot s; the serial its consumer has confirmed, and the one written
     * to the slot (with when); a temporary slot of this connection's,
     * gone with it, and its serial. */
    int pgoutput;
    char slot[64], temporary_slot[64];
    /* The snapshot its last CREATE_REPLICATION_SLOT exported: held until
     * its next command, as PostgreSQL holds one (db_snapshot_export). */
    char exported[48];
    unsigned long slot_confirmed, slot_kept, temporary_serial;
    double slot_kept_at;
    unsigned char *backup_tail;
    unsigned long send_next, written, flushed, replayed;
    double reply_time, write_lag, flush_lag, replay_lag, last_send;
    int pinged;                     /* A keepalive asked for a reply not yet given. */
    double asked_at;                /* Failover: when its last keepalive asked for a reply. */
    /* Synchronous replication: its replies wait until the standbys
     * confirm this serial: written (1), flushed (2) or applied (3). */
    unsigned long sync_wait;
    int sync_level;
    /* Its replies wait for the log's sync of this number (disk_note): a
     * statement of it read what commits not yet on disk changed. */
    unsigned long disk_wait;
    /* Its statement runs on an engine thread (engines.inc): nothing more
     * is read until it is done. A write's messages stay unread meanwhile
     * (consumed stops before them): when the copy's rows no longer fit,
     * they are read again and run here, engines_skip keeping them from
     * the engines until the query or the Sync ends. */
    struct engine_job *engine_job;
    int engines_skip;
    /* Its transaction block's statements on the engine threads: every
     * change the block made so far, as the copies capture it (a write
     * set, which the next statement's copy replays first), how many of the
     * open transaction's journal entries that is, and the primary's first
     * slot of each INSERT entry among them ((size_t)-1 for others). The
     * block's statements go to the copies while its journal holds just
     * those entries; anything else in it keeps the rest on the primary. */
    unsigned char *block_set;
    size_t block_set_size, block_entries, block_rows;
    size_t *block_firsts;
    unsigned long block_generation;  /* The store's generation when the set began: its slots are that's. */
    /* What its statement waited for (server_profile_t): when its bytes
     * came (the kernel's time for TCP: stamped), when it began waiting
     * for another transaction (0: it does not), its waits for others so
     * far, its queue before it first ran, when its run began, and whether
     * it reads (read_statement). */
    double arrived_us, blocked_us, lock_us, queue_us, started_us;
    int stamped, reads;
} client_t;

typedef struct server {
#ifdef DSADB_TLS
    SSL_CTX *tls;
#endif
    db_t *db;
    db_server_options_t options;
    int listeners[5];
    int listener_local[5];          /* 0 TCP, 1 the Unix socket, 2 CQL's port, 3 MongoDB's, 4 Redis's. */
    unsigned long cql_page_ids;     /* Numbers the results CQL connections page through. */
    unsigned long mongo_replies, mongo_cursor_ids; /* MongoDB's reply and cursor ids. */
    /* Redis's protocol (rediswire.inc): WATCH's versions, by the slot of a
     * key's hash; which tables of each Redis database are made. */
    unsigned long redis_versions[4096];
    /* WATCH's keys, every client's, chained by their versions' slots
     * (rediswire.inc's rd_watch_t), and how many there are. */
    struct rd_watch *redis_watched[4096];
    size_t redis_watch_count;
    unsigned char redis_made[16];
    size_t redis_blocked;           /* Connections BLPOP and its kinds block. */
    int redis_fsync;                /* appendfsync (server.h's), CONFIG SET's too. */
    unsigned long redis_fsync_generation;
    size_t redis_hll_sparse;        /* hll-sparse-max-bytes: a sparse HyperLogLog's most. */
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
    /* A primary: recent change records for replicas (a ring, oldest at
     * ring_first, at most wal_keep_bytes of bytes). */
    struct ring_record *ring;
    size_t ring_first, ring_count, ring_capacity, ring_bytes;
    /* A replica: its primary's conninfo and connection, when to connect
     * again, records received and not yet applied, since when applying
     * has waited for this server's transactions, why streaming stopped. */
    upstream_conninfo_t primary;
    upstream_t *upstream;
    /* Logical replication's subscriptions this server follows. */
    struct subscriber *subscribers;
    unsigned long subscribers_serial;
    int subscribers_loaded;
    time_t upstream_retry;
    double upstream_since;
    struct ring_record *queue;
    size_t queue_count, queue_capacity, queue_bytes;
    /* The standby's own log (stream.c): records appended since its last
     * sync, and the last one synced, which it confirms as flushed. */
    int received_dirty;
    unsigned long received_synced;
    double apply_blocked_since;
    int replica, apply_broken, promoting;
    char upstream_error[256];
    /* Automatic failover (failover.c): this member's place among the
     * members and its state; when a replica last heard from its primary
     * and when it stands for election next; when a fenced primary asks
     * the members who leads next; a promotion won in an election, under
     * way; another member leads now: the server stops. */
    int failover, self;
    failover_state_t fo;
    double heard_at, stand_at, fenced_check_at;
    int fo_streaming, fo_winning, superseded;
    int fo_leads;                   /* The upstream streaming is the leader (not a replica). */
    /* The store is due for a rewrite (db_compaction_due): new transactions
     * wait until the open ones end and it is done, or a second passes. */
    int draining;
    time_t drain_started, drain_retry;
    /* synchronous_standby_names as given and as read: ANY (a quorum) or
     * FIRST (by priority), how many, which names; the serials the
     * standbys confirmed, by level (1 written, 2 flushed, 3 applied). */
    char *sync_text;
    int sync_any, sync_count;
    char **sync_names;
    size_t sync_name_count;
    unsigned long sync_acked[4];
    /* ALTER SYSTEM's values; the text a report last gave. */
    char *saved[8];                 /* ALTER SYSTEM's texts, by setting; NULL: none. */
    db_server_options_t start;      /* The options at start, RESET's values. */
    char report_text[600];
    /* The connections' epoll set (-1: none, poll() watches them all);
     * the visit list, the connections the rounds look at, and its end;
     * whether a connection may wait for another (wake_waiters looks only
     * then); when every connection was last visited. */
    int epfd;
    client_t *visit;
    client_t **visit_tail;
    int waiting;
    long swept_at;
    /* I/O threads (io_threads): a round's reads, and its writes, shared
     * among io_count threads and this one when io_min or more
     * connections are ready; the batch they work on (io_serial), its
     * jobs and the threads not done with it. */
    struct io_thread *io;
    int io_count, io_min, io_op, io_left, io_stop, io_ready, io_sleepers, io_waiting;
    unsigned long io_serial;
    pthread_mutex_t io_lock;
    pthread_cond_t io_go, io_done;
    client_t **io_jobs;
    size_t io_capacity;
    unsigned long *type_oids;       /* statement_of's types, until its next call. */
    size_t type_capacity;
    struct engines *engines;        /* Engine threads (engines.inc), or NULL. */
    int engines_woken;              /* Their wake pipe was ready: jobs came back. */
    /* The log's sync on its own thread (--sync-thread), or NULL; the syncs
     * begun and done (numbered from 1), the last commit acknowledged
     * before its sync (synchronous_commit off), and its wake pipe ready. */
    struct syncer *syncer;
    unsigned long sync_begun, sync_done, lazy_serial;
    unsigned long sync_wanted;      /* The latest sync a reply waits for (disk_note). */
    int syncer_woken;
    /* The last record the change stream gave out (on_change_record): the
     * senders' end. Commits past it are written, not yet synced. */
    unsigned long stream_synced;
    server_profile_t *profile;      /* What it measures (NULL: nothing). */
} server_t;

static int flush_client(client_t *c);
/* The log's sync (below): what a connection's replies wait for. */
static void disk_note(server_t *s, client_t *c, int wrote);
static int disk_holds(server_t *s, client_t *c);
/* Engine threads (engines.inc, below). */
static void engines_feed(server_t *s, const db_stream_record_t *r);
static void engines_apply(server_t *s);
static int engines_writes(server_t *s);
static int engines_alive(server_t *s);
enum { ENGINE_ANSWERED, ENGINE_SENT_BACK, ENGINE_PARSES, ENGINE_UNSYNCED, ENGINE_WRITES_APPLIED,
       ENGINE_WRITES_RERUN, ENGINE_RANGES };
static unsigned long engines_count(server_t *s, int which);
/* What the engine threads measure: a record's lag from its sync until a
 * copy applied it, the apply itself, a statement's wait from its hand-over
 * until it ran and the part of it spent until a copy had applied its
 * serial, and its run (engines.inc). */
enum { EPROF_COPY_LAG, EPROF_APPLY, EPROF_WAIT, EPROF_CATCH_UP, EPROF_RUN, EPROF_COUNT };
static void engines_profile(server_t *s, int which, wait_hist_t *out);
static void engines_profile_reset(server_t *s);
static void engines_cancel(client_t *c);
static void engines_forget(client_t *c);
static int engines_peek(client_t *c, size_t at, int *type, const unsigned char **body, size_t *size);

/* The rounds visit the connection: input or a reply came for it, a signal,
 * a close. Once on the list; the flush pass takes it off. */
static void visit_client(server_t *s, client_t *c)
{
    if (c->listed) return;
    c->listed = 1;
    c->visit_next = NULL;
    *s->visit_tail = c;
    s->visit_tail = &c->visit_next;
}

/* Replies kept until the pipeline's Sync or Flush: up to 64 KiB, as
 * PostgreSQL keeps them until its buffer fills. */
#define PIPELINE_HOLD 65536

static int holds_pipeline(const client_t *c)
{
    return c->unsynced && !c->copy && c->held.used < PIPELINE_HOLD;
}

/* A connection the next round visits again though nothing comes for it:
 * input not handled yet, a login, a build, a wait, a stream to pump, a
 * transfer, the start of a connection, replies held, a close. */
static int keeps_visit(const client_t *c)
{
    return c->consumed < c->in.used || c->login_pending || c->building || c->vacuuming || c->closing || c->startup ||
           c->auth ||
           c->waits_for || c->walsender || c->copy || (c->held.used && !holds_pipeline(c)) || c->sync_wait;
}

#define WAL_BACKUP 1
#define WAL_STREAMING 2
/* A walsender's buffered output stops growing here until the socket takes it. */
#define WAL_SEND_LIMIT (4UL * 1024UL * 1024UL)

typedef struct ring_record {
    int kind;
    unsigned long serial, seconds, micros;
    unsigned char *bytes;
    size_t size;
} ring_record_t;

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

/* The server's own thread's work buffer for shapes (engine threads have
 * theirs). */
static shape_t shape_work;

/* The prepared statement of the query's shape, its literals bound; NULL
 * when the text must run as it is. */
static db_stmt_t *shape_statement(server_t *s, client_t *c, const char *sql, shape_entry_t **out, shape_t *work)
{
    shape_t sh;
    shape_entry_t *e, *victim;
    unsigned long h;
    size_t i, k;
    *out = NULL;
    /* The work buffer's text is kept from call to call. */
    sh = *work;
    if (!query_shape(sql, strlen(sql), &sh)) {
        work->text = sh.text;
        work->capacity = sh.capacity;
        return NULL;
    }
    work->text = sh.text;
    work->capacity = sh.capacity;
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

static void cql_state_error(client_t *c, const char *sqlstate, const char *message);
static void mongo_state_error(client_t *c, const char *sqlstate, const char *message);
static void redis_state_error(client_t *c, const char *sqlstate, const char *message);

/* An ErrorResponse; db, when given, adds its last error's fields
 * (DETAIL, schema, table, column, constraint), as PostgreSQL sends them. */
static void error_reply(client_t *c, const char *severity, const char *sqlstate, const char *message, long position,
                        const db_t *db)
{
    static const char tags[] = "Dstcn";
    size_t at, i;
    char number[24];
    if (c->mongo) {
        /* A MongoDB connection's: a reply of ok 0 (mongowire.inc). */
        (void)severity;
        (void)position;
        mongo_state_error(c, sqlstate, message);
        return;
    }
    if (c->redis) {
        /* A Redis connection's: an error reply (rediswire.inc). */
        (void)severity;
        (void)position;
        redis_state_error(c, sqlstate, message);
        return;
    }
    if (c->cql) {
        /* A CQL connection's: an ERROR frame (cqlwire.inc). */
        (void)severity;
        (void)position;
        cql_state_error(c, sqlstate, message);
        return;
    }
    at = begin(&c->held, 'E');
    put_byte(&c->held, 'S'); put_string(&c->held, severity);
    put_byte(&c->held, 'V'); put_string(&c->held, severity);
    put_byte(&c->held, 'C'); put_string(&c->held, sqlstate);
    put_byte(&c->held, 'M'); put_string(&c->held, message);
    if (position > 0) {
        sprintf(number, "%ld", position);
        put_byte(&c->held, 'P'); put_string(&c->held, number);
    }
    for (i = 0; db && tags[i]; i++) {
        const char *field;
        field = db_last_error_field(db, tags[i]);
        if (!field) continue;
        put_byte(&c->held, (unsigned char)tags[i]);
        put_string(&c->held, field);
    }
    put_byte(&c->held, 0);
    finish(&c->held, at);
}

static void send_error_fields(client_t *c, const char *severity, const char *sqlstate, const char *message,
                              long position)
{
    error_reply(c, severity, sqlstate, message, position, NULL);
}

static void send_notice(client_t *c, const char *severity, const char *sqlstate, const char *message,
                        const char *detail)
{
    size_t at;
    if (c->cql) return;
    if (c->mongo || c->redis) return;
    at = begin(&c->held, 'N');
    put_byte(&c->held, 'S'); put_string(&c->held, severity);
    put_byte(&c->held, 'V'); put_string(&c->held, severity);
    put_byte(&c->held, 'C'); put_string(&c->held, sqlstate);
    put_byte(&c->held, 'M'); put_string(&c->held, message);
    if (detail) {
        put_byte(&c->held, 'D');
        put_string(&c->held, detail);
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
    error_reply(c, "ERROR", e->sqlstate[0] ? e->sqlstate : db_status_sqlstate(e->code),
                e->message[0] ? e->message : db_status_name(e->code), position, s->db);
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: %s: %s\n", c->pid, e->sqlstate, e->message);
}

static void parameter_status(client_t *c, const char *name, const char *value);

static void ready(server_t *s, client_t *c)
{
    size_t at;
    const char *zone;
    if (c->cql || c->mongo || c->redis) return;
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
            i = pgtext_skip_space(sql, n, i);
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
            end = pgtext_skip_space(sql, n, i);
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

/* COMMIT, END, ROLLBACK or ABORT, with WORK or TRANSACTION and AND NO
 * CHAIN at most: 'C' for a commit, 'R' for a rollback, else 0. */
static int plain_end(const char *sql)
{
    char word[16], last[16];
    const char *p;
    size_t n, count;
    int kind, chain;
    kind = chain = 0;
    last[0] = '\0';
    for (p = sql, count = 0;;) {
        while (*p && !isalpha((unsigned char)*p)) {
            if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != ';') return 0;
            p++;
        }
        if (!*p) break;
        for (n = 0; isalpha((unsigned char)*p); p++)
            if (n < sizeof(word) - 1) word[n++] = (char)tolower((unsigned char)*p);
        word[n] = '\0';
        if (count++ == 0) {
            if (!strcmp(word, "commit") || !strcmp(word, "end")) kind = 'C';
            else if (!strcmp(word, "rollback") || !strcmp(word, "abort")) kind = 'R';
            else return 0;
        } else if (!strcmp(word, "chain")) {
            if (strcmp(last, "no")) chain = 1;
        } else if (strcmp(word, "work") && strcmp(word, "transaction") && strcmp(word, "and") && strcmp(word, "no"))
            return 0;
        strcpy(last, word);
    }
    return chain ? 0 : kind;
}

/* A plain COMMIT or ROLLBACK outside a transaction block warns and
 * completes, as PostgreSQL's do (the library refuses it: 25P01). */
static int ends_no_block_as(server_t *s, client_t *c, int kind)
{
    if (!kind || c->failed || db_in_transaction(s->db)) return 0;
    send_notice(c, "WARNING", "25P01", "there is no transaction in progress", NULL);
    command_complete(c, kind == 'C' ? "COMMIT" : "ROLLBACK");
    return 1;
}

static int ends_no_block(server_t *s, client_t *c, const char *sql)
{
    if (c->failed || db_in_transaction(s->db)) return 0;
    return ends_no_block_as(s, c, plain_end(sql));
}

/* ---- values ------------------------------------------------------------ */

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
    case DB_JSONB: {
        /* PostgreSQL's binary jsonb: its version (1), then the text. */
        char *text;
        size_t length;
        length = db_jsonb_view_text(view, NULL, 0);
        text = (char *)malloc(length + 1);
        if (!text) return 0;
        (void)db_jsonb_view_text(view, text, length);
        put_int32(b, (long)length + 1);
        put_byte(b, 1);
        put_bytes(b, text, length);
        free(text);
        return 1;
    }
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
        if (infinity_text(s, n)) {
            /* PostgreSQL's infinity and -infinity: the int32's ends. */
            put_int32(b, 4);
            put_int32(b, infinity_text(s, n) > 0 ? DB_INTEGER_MAX : DB_INTEGER_MIN);
            return 1;
        }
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
        if (infinity_text(s, n)) {
            /* The int64's ends. */
            memset(x, infinity_text(s, n) > 0 ? 0xFF : 0, 8);
            x[0] = infinity_text(s, n) > 0 ? 0x7F : 0x80;
            put_int32(b, 8);
            put_bytes(b, x, 8);
            return 1;
        }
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
    case DB_INTERVAL: {
        /* PostgreSQL's: microseconds (64 bits), days, months. */
        long months, days, micros;
        int k;
        if (!db_pgi_read(s, n, &months, &days, &micros)) return 0;
        for (k = 0; k < 4; k++) {
            x[3 - k] = (unsigned char)((unsigned long)((micros >> 16) >> 16) >> (8 * k));
            x[7 - k] = (unsigned char)((unsigned long)micros >> (8 * k));
        }
        put_int32(b, 16);
        put_bytes(b, x, 8);
        put_int32(b, days);
        put_int32(b, months);
        return 1;
    }
    case DB_RECORD: {
        /* PostgreSQL's record_send: the count of fields, then each one's
         * type oid and its own binary form, -1 for a NULL. */
        size_t mark, offset;
        int field, valid, size;
        long value;
        db_text_t text;
        char buffer[DB_ELEMENT_BUFFER];
        mark = b->used;
        put_int32(b, 0);
        put_int32(b, (long)db_record_size(view));
        offset = 0;
        while (db_record_next(view, &offset, &field, &valid, &value, &text, buffer)) {
            put_int32(b, (long)(field == DB_RECORD ? 2249UL : type_oid(field, &size)));
            if (!valid) put_int32(b, -1);
            else if (!value_binary(b, field, value, &text)) return 0;
        }
        if (!b->failed) set_int32(b->data + mark, (unsigned long)(b->used - mark - 4));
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
           oid == 3802 || oid == 2950 || oid == 869 || oid == 650 || oid == 829 || oid == 774 || oid == 3904 ||
           oid == 3926 || oid == 3906 || oid == 3912 || oid == 3908 || oid == 3910 || (oid >= 4451 && oid <= 4536 &&
           (oid == 4451 || oid >= 4532));
}

/* The type of $n that Parse did not declare: that of its first ?, as the
 * statement reads it; text when nothing tells. */
static unsigned long parameter_oid(db_stmt_t *stmt, const int *occurrence, int occurrences, int number)
{
    int k, size, type;
    for (k = 0; k < occurrences; k++)
        if (occurrence[k] == number) {
            type = (int)db_parameter_type(stmt, (size_t)k + 1);
            return type == DB_NULL ? 25 : type_oid(type, &size);
        }
    return 25;
}

static unsigned long wanted_oid(statement_t *st, int number)
{
    if (st->oids && number <= st->params && st->oids[number - 1]) return st->oids[number - 1];
    return parameter_oid(st->stmt, st->occurrence, st->occurrences, number);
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
/* A binary numeric's text (malloc'd), NULL with *bad for one that is
 * none (or without memory). */
static char *numeric_text(const unsigned char *data, long length, int *bad)
{
    int count, weight, sign, dscale, k, digit;
    char *t;
    size_t o;
    *bad = 1;
    if (length < 8) return NULL;
    count = get_int16(data);
    weight = get_int16(data + 2);
    sign = get_int16(data + 4) & 0xFFFF;
    dscale = get_int16(data + 6);
    if (count < 0 || length != 8 + 2 * count || dscale < 0 || weight > 1000 || weight < -1000) return NULL;
    *bad = 0;
    t = (char *)malloc((size_t)(count + (weight > 0 ? weight : 0) + 4) * 4 + (size_t)dscale + 16);
    if (!t) return NULL;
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
    return t;
}

/* A binary range's text (malloc'd), PostgreSQL's range_recv read: its
 * flags, then each bounded side's value in the subtype's binary form.
 * NULL with *bad for one that is none. */
static char *range_text(unsigned long oid, const unsigned char *data, long length, int *bad)
{
    char *t, value[96], *number;
    size_t o;
    long at, size;
    int flags, k;
    *bad = 1;
    if (length < 1) return NULL;
    flags = data[0];
    t = (char *)malloc(64 + 2 * (size_t)length * 6);
    if (!t) {
        *bad = 0;
        return NULL;
    }
    if (flags & 1) {
        strcpy(t, "empty");
        return t;
    }
    o = 0;
    t[o++] = (flags & 2) ? '[' : '(';
    at = 1;
    for (k = 0; k < 2; k++) {
        if (k) t[o++] = ',';
        if (flags & (k ? 16 : 8)) continue;
        if (at + 4 > length) { free(t); return NULL; }
        size = get_int32_signed(data + at);
        at += 4;
        if (size < 0 || at + size > length) { free(t); return NULL; }
        value[0] = '\0';
        if (oid == 3904 && size == 4) sprintf(value, "%ld", get_int32_signed(data + at));
        else if (oid == 3926 && size == 8) be64_text(data + at, value);
        else if (oid == 3912 && size == 4 &&
                 (get_int32_signed(data + at) == DB_INTEGER_MAX || get_int32_signed(data + at) == DB_INTEGER_MIN))
            strcpy(value, get_int32_signed(data + at) > 0 ? "infinity" : "-infinity");
        else if (oid == 3912 && size == 4) {
            long y, m, d;
            civil_from_days(get_int32_signed(data + at) + PG_EPOCH_DAYS, &y, &m, &d);
            sprintf(value, "%04ld-%02ld-%02ld", y, m, d);
        } else if ((oid == 3908 || oid == 3910) && size == 8 && infinity_micros(data + at))
            strcpy(value, infinity_micros(data + at) > 0 ? "infinity" : "-infinity");
        else if ((oid == 3908 || oid == 3910) && size == 8) {
            long days, seconds, micros, y, m, d;
            be64_micros(data + at, &days, &seconds, &micros);
            civil_from_days(days + PG_EPOCH_DAYS, &y, &m, &d);
            sprintf(value, "\"%04ld-%02ld-%02ld %02ld:%02ld:%02ld.%06ld%s\"", y, m, d, seconds / 3600,
                    seconds / 60 % 60, seconds % 60, micros, oid == 3910 ? "+00" : "");
        } else if (oid == 3906) {
            int none;
            number = numeric_text(data + at, size, &none);
            if (!number) { free(t); *bad = none; return NULL; }
            if (strlen(number) >= sizeof(value)) { free(number); free(t); return NULL; }
            strcpy(value, number);
            free(number);
        } else {
            free(t);
            return NULL;
        }
        memcpy(t + o, value, strlen(value));
        o += strlen(value);
        at += size;
    }
    t[o++] = (flags & 4) ? ']' : ')';
    t[o] = '\0';
    if (at != length) { free(t); return NULL; }
    return t;
}

/* A binary multirange's text (malloc'd), PostgreSQL's multirange_recv
 * read: a count, then each range's length and range_recv form. */
static char *multirange_text(unsigned long oid, const unsigned char *data, long length, int *bad)
{
    static const unsigned long multis[] = {4451, 4536, 4532, 4535, 4533, 4534};
    static const unsigned long ranges[] = {3904, 3926, 3906, 3912, 3908, 3910};
    char *t, *part, *grown;
    size_t o, room, k;
    long count, at, size, i;
    *bad = 1;
    for (k = 0; k < 6 && multis[k] != oid; k++) {}
    if (k == 6 || length < 4) return NULL;
    count = get_int32_signed(data);
    if (count < 0) return NULL;
    room = 64;
    t = (char *)malloc(room);
    if (!t) { *bad = 0; return NULL; }
    o = 0;
    t[o++] = '{';
    at = 4;
    for (i = 0; i < count; i++) {
        if (at + 4 > length) { free(t); return NULL; }
        size = get_int32_signed(data + at);
        at += 4;
        if (size < 0 || at + size > length) { free(t); return NULL; }
        part = range_text(ranges[k], data + at, size, bad);
        if (!part) { free(t); return NULL; }
        at += size;
        if (o + strlen(part) + 3 > room) {
            room = 2 * (o + strlen(part) + 3);
            grown = (char *)malloc(room);
            if (!grown) { free(part); free(t); *bad = 0; return NULL; }
            memcpy(grown, t, o);
            free(t);
            t = grown;
        }
        if (i) t[o++] = ',';
        memcpy(t + o, part, strlen(part));
        o += strlen(part);
        free(part);
    }
    t[o++] = '}';
    t[o] = '\0';
    if (at != length) { free(t); return NULL; }
    return t;
}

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
            if (get_int32_signed(data) == DB_INTEGER_MAX || get_int32_signed(data) == DB_INTEGER_MIN)
                return db_bind_date(stmt, index, get_int32_signed(data) > 0 ? "infinity" : "-infinity");
            civil_from_days(get_int32_signed(data) + PG_EPOCH_DAYS, &y, &m, &d);
            sprintf(text, "%04ld-%02ld-%02ld", y, m, d);
            return db_bind_date(stmt, index, text);
        }
        case 1114: case 1184: {
            long days, seconds, micros, y, m, d;
            if (length != 8) return DB_TYPE;
            if (infinity_micros(data))
                return db_bind_timestamp(stmt, index, infinity_micros(data) > 0 ? "infinity" : "-infinity");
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
        case 1186: {
            /* Microseconds (64 bits), days, months: as text for the
             * parameter's type to read. */
            char micros[32];
            if (length != 16) return DB_TYPE;
            be64_text(data, micros);
            sprintf(text, "%ld mon %ld day %s usec", get_int32_signed(data + 12), get_int32_signed(data + 8), micros);
            return db_bind_interval(stmt, index, text);
        }
        case 1700: {
            char *t;
            db_status_t status;
            int bad;
            t = numeric_text(data, length, &bad);
            if (!t) return bad ? DB_TYPE : DB_NOMEM;
            status = db_bind_decimal(stmt, index, t);
            free(t);
            return status;
        }
        case 3904: case 3926: case 3906: case 3912: case 3908: case 3910:
        case 4451: case 4536: case 4532: case 4535: case 4533: case 4534: {
            /* A range's or multirange's binary form: its text, the
             * parameter's type to read. */
            char *t;
            db_status_t status;
            int bad;
            t = oid >= 4451 ? multirange_text(oid, data, length, &bad) : range_text(oid, data, length, &bad);
            if (!t) return bad ? DB_TYPE : DB_NOMEM;
            status = db_bind_text(stmt, index, t, strlen(t));
            free(t);
            return status;
        }
        case 25: case 1043: case 1042: case 19: case 705: case 114: case 0:
            return db_bind_text(stmt, index, s, n);
        case 3802:
            /* Binary jsonb: its version (1), then its text. */
            if (!length || data[0] != 1) return DB_TYPE;
            return db_bind_untyped(stmt, index, s + 1, n - 1);
        case 2950:
            if (length != 16) return DB_TYPE;
            sprintf(text, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", data[0], data[1],
                    data[2], data[3], data[4], data[5], data[6], data[7], data[8], data[9], data[10], data[11],
                    data[12], data[13], data[14], data[15]);
            return db_bind_text(stmt, index, text, 36);
        case 869: case 650: case 829: case 774: {
            /* An address's binary form: its text, as PostgreSQL writes it. */
            char written[64];
            size_t size;
            size = db_pg_binary_text(oid, data, n, written);
            if (!size) return DB_TYPE;
            return db_bind_text(stmt, index, written, size);
        }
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
        case 1186: return db_bind_interval(stmt, index, text);
        default: break;
        }
    }
    return db_bind_untyped(stmt, index, s, n);
}

/* ---- results ----------------------------------------------------------- */

/* Result column i's type as PostgreSQL describes it: int2 for SMALLINT,
 * int8 for COUNT, integer SUMs and ranks (INTEGER here), varchar(n) and
 * bpchar(n) for declared lengths, numeric(p,s) for a fixed scale. */
static unsigned long describe_column(db_stmt_t *stmt, size_t i, int *size, long *typmod)
{
    unsigned long oid;
    int type;
    type = (int)db_column_type(stmt, i);
    oid = db_column_pg_type(stmt, i, size, typmod);
    if (oid) return oid;
    *typmod = -1;
    if (type == DB_NULL) {
        *size = -1;
        return 25;
    }
    return type_oid(type, size);
}

/* A binary column's kind beyond its engine type: an INTEGER's bytes (2,
 * 4 or 8) as described, or for a uuid's or an address's text WIDTH_PG
 * and the type's place in text_types, sent in PostgreSQL's binary form
 * (db_pg_binary). */
#define WIDTH_PG 16
static const unsigned long text_types[] = {2950, 869, 650, 829, 774};
/* ... and for a range WIDTH_RANGE and its place in range_types, beside
 * its subtype's in range_subtypes. */
#define WIDTH_RANGE 32
static const unsigned long range_types[] = {3904, 3926, 3906, 3912, 3908, 3910};
/* ... and for a multirange WIDTH_MULTIRANGE and the place of its range. */
#define WIDTH_MULTIRANGE 48
static const unsigned long multirange_types[] = {4451, 4536, 4532, 4535, 4533, 4534};
static const int range_subtypes[] = {DB_INTEGER, DB_BIGINT, DB_DECIMAL, DB_DATE, DB_TIMESTAMP, DB_TIMESTAMP_TZ};
static void integer_widths(db_stmt_t *stmt, unsigned char *widths, size_t count)
{
    size_t i, k;
    int size, type;
    long typmod;
    unsigned long oid;
    for (i = 0; i < count; i++) {
        widths[i] = 4;
        type = (int)db_column_type(stmt, i);
        if (type == DB_INTEGER && describe_column(stmt, i, &size, &typmod) != 23)
            widths[i] = (unsigned char)size;
        if (type != DB_TEXT) continue;
        oid = describe_column(stmt, i, &size, &typmod);
        for (k = 0; k < sizeof(text_types) / sizeof(text_types[0]); k++)
            if (text_types[k] == oid) widths[i] = (unsigned char)(WIDTH_PG + k);
        for (k = 0; k < sizeof(range_types) / sizeof(range_types[0]); k++) {
            if (range_types[k] == oid) widths[i] = (unsigned char)(WIDTH_RANGE + k);
            if (multirange_types[k] == oid) widths[i] = (unsigned char)(WIDTH_MULTIRANGE + k);
        }
    }
}

/* A range's binary form (PostgreSQL's range_send) from its text: a flags
 * byte (empty 1, lower inclusive 2, upper inclusive 4, lower unbounded 8,
 * upper unbounded 16), then each bounded side's value in its subtype's
 * binary form; 0 for text that is no range. */
static int range_binary(buffer_t *b, int subtype, const db_text_t *view)
{
    const char *s;
    size_t n, i, start[2], end[2], mark;
    int flags, k;
    s = view->data;
    n = view->size;
    mark = b->used;
    put_int32(b, 0);
    if (n == 5 && !memcmp(s, "empty", 5)) {
        put_byte(b, 1);
        set_int32(b->data + mark, 1);
        return !b->failed;
    }
    if (n < 3 || (s[0] != '[' && s[0] != '(') || (s[n - 1] != ']' && s[n - 1] != ')')) return 0;
    flags = (s[0] == '[' ? 2 : 0) | (s[n - 1] == ']' ? 4 : 0);
    i = 1;
    for (k = 0; k < 2; k++) {
        if (i < n && s[i] == '"') {
            start[k] = ++i;
            while (i < n && s[i] != '"') i++;
            end[k] = i++;
        } else {
            start[k] = i;
            while (i < n - 1 && s[i] != ',') i++;
            end[k] = i;
            if (end[k] == start[k]) flags |= k ? 16 : 8;
        }
        if (!k && (i >= n || s[i++] != ',')) return 0;
    }
    if (i != n - 1) return 0;
    put_byte(b, flags);
    for (k = 0; k < 2; k++) {
        db_text_t bound;
        long integer;
        if (flags & (k ? 16 : 8)) continue;
        bound.data = s + start[k];
        bound.size = end[k] - start[k];
        integer = 0;
        if (subtype == DB_INTEGER) {
            char digits[24];
            if (bound.size >= sizeof(digits)) return 0;
            memcpy(digits, bound.data, bound.size);
            digits[bound.size] = '\0';
            integer = strtol(digits, NULL, 10);
        }
        if (!value_binary(b, subtype, integer, &bound)) return 0;
    }
    set_int32(b->data + mark, (unsigned long)(b->used - mark - 4));
    return !b->failed;
}

/* A multirange's binary form (PostgreSQL's multirange_send) from its
 * text: the count of its ranges, then each one's length and range_send
 * form; 0 for text that is no multirange. */
static int multirange_binary(buffer_t *b, int subtype, const db_text_t *view)
{
    const char *s;
    size_t n, i, start, mark, count_at;
    long count;
    int quoted;
    db_text_t part;
    s = view->data;
    n = view->size;
    if (n < 2 || s[0] != '{' || s[n - 1] != '}') return 0;
    mark = b->used;
    put_int32(b, 0);
    count_at = b->used;
    put_int32(b, 0);
    count = 0;
    for (i = 1; i < n - 1;) {
        start = i;
        quoted = 0;
        for (; i < n - 1; i++) {
            if (s[i] == '"') quoted = !quoted;
            else if (!quoted && (s[i] == ']' || s[i] == ')')) { i++; break; }
        }
        part.data = s + start;
        part.size = i - start;
        if (!range_binary(b, subtype, &part)) return 0;
        count++;
        if (i < n - 1 && s[i] == ',') i++;
    }
    set_int32(b->data + count_at, (unsigned long)count);
    set_int32(b->data + mark, (unsigned long)(b->used - mark - 4));
    return !b->failed;
}

static void row_description(client_t *c, db_stmt_t *stmt, const short *formats, int format_count)
{
    size_t at, i, columns;
    columns = db_column_count(stmt);
    at = begin(&c->held, 'T');
    put_int16(&c->held, (long)columns);
    for (i = 0; i < columns; i++) {
        int size, format;
        unsigned long oid;
        long typmod;
        oid = describe_column(stmt, i, &size, &typmod);
        format = format_count == 1 ? formats[0] : (int)i < format_count ? formats[i] : 0;
        put_string(&c->held, db_column_name(stmt, i));
        put_int32(&c->held, 0);
        put_int16(&c->held, 0);
        put_int32(&c->held, (long)oid);
        put_int16(&c->held, size);
        put_int32(&c->held, typmod);
        put_int16(&c->held, format);
    }
    finish(&c->held, at);
}

/* A prepared statement's RowDescription: the one it keeps, while the
 * engine's statement, the formats and the columns' types are the same;
 * else made, and kept. */
static void describe_rows(client_t *c, statement_t *st, db_stmt_t *stmt, const short *formats, int format_count)
{
    size_t i, columns, start, size;
    int same;
    columns = db_column_count(stmt);
    same = st->described == stmt && st->described_columns == columns && st->described_format_count == format_count &&
           (!format_count || !memcmp(st->described_formats, formats, (size_t)format_count * sizeof(short)));
    for (i = 0; same && i < columns; i++) same = st->described_types[i] == (int)db_column_type(stmt, i);
    if (same) {
        put_bytes(&c->held, st->description, st->description_size);
        return;
    }
    start = c->held.used;
    row_description(c, stmt, formats, format_count);
    if (c->held.failed) return;
    /* Kept for the next Describe; without the memory, not kept. */
    st->described = NULL;
    size = c->held.used - start;
    free(st->description);
    free(st->described_formats);
    free(st->described_types);
    st->description = (unsigned char *)malloc(size);
    st->described_formats = (short *)malloc((size_t)format_count * sizeof(short) + 1);
    st->described_types = (int *)malloc(columns * sizeof(int) + 1);
    if (!st->description || !st->described_formats || !st->described_types) {
        free(st->description);
        free(st->described_formats);
        free(st->described_types);
        st->description = NULL;
        st->described_formats = NULL;
        st->described_types = NULL;
        return;
    }
    memcpy(st->description, c->held.data + start, size);
    st->description_size = size;
    if (format_count) memcpy(st->described_formats, formats, (size_t)format_count * sizeof(short));
    st->described_format_count = format_count;
    for (i = 0; i < columns; i++) st->described_types[i] = (int)db_column_type(stmt, i);
    st->described_columns = columns;
    st->described = stmt;
}

/* One row of batch as a DataRow; 0 when a binary format is not to be had.
 * widths: each binary column's kind (integer_widths; NULL: 4). */
static int data_row(client_t *c, const db_batch_t *batch, size_t r, const short *formats, int format_count,
                    const unsigned char *widths)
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
        if (format == 1 && v->type == DB_INTEGER && widths && widths[k] != 4) {
            /* As int2 or int8, two's complement and big-endian. */
            unsigned long bits;
            unsigned char x[8];
            int j, n;
            n = widths[k];
            bits = (unsigned long)integer;
            for (j = 0; j < n; j++)
                x[n - 1 - j] = j < (int)sizeof(bits) ? (unsigned char)((bits >> (8 * j)) & 0xFFUL) :
                               (unsigned char)(integer < 0 ? 0xFF : 0);
            put_int32(&c->held, n);
            put_bytes(&c->held, x, (size_t)n);
        } else if (format == 1 && v->type == DB_TEXT && widths && widths[k] >= WIDTH_MULTIRANGE && v->texts) {
            /* A multirange: PostgreSQL's multirange_send. */
            if (!multirange_binary(&c->held, range_subtypes[widths[k] - WIDTH_MULTIRANGE], &v->texts[r])) {
                c->held.used = start;
                return 0;
            }
        } else if (format == 1 && v->type == DB_TEXT && widths && widths[k] >= WIDTH_RANGE && v->texts) {
            /* A range: PostgreSQL's range_send. */
            if (!range_binary(&c->held, range_subtypes[widths[k] - WIDTH_RANGE], &v->texts[r])) {
                c->held.used = start;
                return 0;
            }
        } else if (format == 1 && v->type == DB_TEXT && widths && widths[k] >= WIDTH_PG && v->texts) {
            /* A uuid, inet, cidr or MAC address: PostgreSQL's send. */
            unsigned char x[20];
            size_t n;
            n = db_pg_binary(text_types[widths[k] - WIDTH_PG], v->texts[r].data, v->texts[r].size, x);
            if (!n) {
                c->held.used = start;
                return 0;
            }
            put_int32(&c->held, (long)n);
            put_bytes(&c->held, x, n);
        } else if (format == 1) {
            if (!value_binary(&c->held, (int)v->type, integer, v->texts ? &v->texts[r] : NULL)) {
                c->held.used = start;
                return 0;
            }
        } else {
            size_t mark;
            mark = c->held.used;
            put_int32(&c->held, 0);
            pgtext_value(&c->held, (int)v->type, integer, v->texts ? &v->texts[r] : NULL);
            if (!c->held.failed) set_int32(c->held.data + mark, (unsigned long)(c->held.used - mark - 4));
        }
    }
    finish(&c->held, at);
    return 1;
}

static void complete_tag(client_t *c, db_stmt_t *stmt, const char *sql, unsigned long rows)
{
    char tag[96];
    pgtext_tag(stmt, sql, rows, tag);
    command_complete(c, tag);
}

/* The same for a prepared statement, from the first words it keeps. */
static void complete_tag_of(client_t *c, db_stmt_t *stmt, statement_t *st, unsigned long rows)
{
    char tag[96];
    pgtext_tag_words(stmt, st->words, rows, tag);
    command_complete(c, tag);
}

/* ---- the database's holder -------------------------------------------- */

/* The connection's session in use (its parked transaction back); 0 when
 * the switch failed (memory) and the message must wait. */
static int use_session(server_t *s, client_t *c)
{
    if (db_session_use(s->db, c->session) != DB_OK) return 0;
    return 1;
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

/* ---- what the server measures (server_profile_t) ----------------------- */

/* A monotonic clock in microseconds (any thread reads it). */
static double now_us(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

/* A time's bucket: [0, 1), [1, 2), [2, 3) and [3, 4) microseconds, then
 * four to each power of two: [4, 5) ... [8, 10), [10, 12) ... */
static size_t hist_bucket(double us)
{
    int e;
    size_t i;
    if (us < 4) return us < 1 ? 0 : (size_t)us;
    /* us = m 2^e with m in [0.5, 1): its power of two is 2^(e - 1), and
     * us / 2^(e - 3) in [4, 8) tells the quarter. */
    (void)frexp(us, &e);
    i = 4 * (size_t)(e - 2) + (size_t)(ldexp(us, 3 - e) - 4);
    return i < HIST_BUCKETS ? i : HIST_BUCKETS - 1;
}

/* The end of a bucket's values (not among them). */
static double hist_upper(size_t i)
{
    if (i < 4) return (double)(i + 1);
    return ldexp((double)(5 + i % 4), (int)(i / 4) - 1);
}

static void hist_add(wait_hist_t *h, double us)
{
    if (us < 0) us = 0;
    h->count++;
    h->total += us;
    if (us > h->max) h->max = us;
    h->buckets[hist_bucket(us)]++;
}

/* The q quantile: its bucket's end, or the largest time when that is less,
 * in whole microseconds (never above the largest). */
static double hist_quantile(const wait_hist_t *h, double q)
{
    unsigned long want, seen;
    size_t i;
    double end;
    want = (unsigned long)ceil(q * (double)h->count);
    if (want < 1) want = 1;
    for (i = 0, seen = 0; i + 1 < HIST_BUCKETS; i++) {
        seen += h->buckets[i];
        if (seen >= want) break;
    }
    end = hist_upper(i);
    return floor(end < h->max ? end : h->max);
}

/* SHOW's text of one: count=N mean_us=... p50_us=... p99_us=... max_us=... */
static void hist_text(const wait_hist_t *h, char *out)
{
    if (!h->count) {
        strcpy(out, "count=0");
        return;
    }
    sprintf(out, "count=%lu mean_us=%.1f p50_us=%.0f p99_us=%.0f max_us=%.1f", h->count,
            h->total / (double)h->count, hist_quantile(h, 0.5), hist_quantile(h, 0.99), h->max);
}

/* A statement that reads, by its first word: SELECT, WITH, VALUES, TABLE,
 * SHOW, EXPLAIN or FETCH (one that writes after all counts with the
 * others: profile_end). */
static int read_statement(const char *sql, size_t n)
{
    static const char *const reads[] = {"select", "with", "values", "table", "show", "explain", "fetch"};
    char words[3][32];
    size_t i;
    if (!sql) return 0;
    pgtext_first_words(sql, n, words);
    for (i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
        if (!strcmp(words[0], reads[i])) return 1;
    return 0;
}

/* A statement's run begins (activity_start; a run again after a wait for
 * another transaction too): the waits before it. Its queue is the time
 * from its bytes' arrival less those waits. */
static void profile_start(client_t *c, const char *sql, size_t n)
{
    double now;
    now = now_us();
    if (!c->rerun) c->lock_us = 0;
    if (c->blocked_us) {
        if (now > c->blocked_us) c->lock_us += now - c->blocked_us;
        c->blocked_us = 0;
    }
    if (!c->rerun) {
        c->queue_us = c->arrived_us && now - c->arrived_us > c->lock_us ? now - c->arrived_us - c->lock_us : 0;
        c->reads = read_statement(sql, n);
    }
    c->started_us = now;
}

/* A statement ended (wrote: it committed a change, whose reply waits for
 * the round's sync): its queue, its waits for others and its run (none
 * here when an engine thread ran it: elsewhere). */
static void profile_end(server_t *s, client_t *c, int wrote, int elsewhere)
{
    server_profile_t *p;
    double now;
    int other;
    p = s->profile;
    if (!c->started_us) return;
    now = now_us();
    other = wrote || !c->reads;
    if (p) {
        hist_add(&p->hist[other ? PROF_WRITE_QUEUE : PROF_READ_QUEUE], c->queue_us);
        if (c->lock_us > 0) hist_add(&p->hist[PROF_LOCK], c->lock_us);
        if (!elsewhere) hist_add(&p->hist[other ? PROF_WRITE_RUN : PROF_READ_RUN], now - c->started_us);
        if (wrote && db_sync_owed(s->db)) {
            if (p->commit_count == p->commit_capacity) {
                size_t room;
                double *grown;
                room = p->commit_capacity ? 2 * p->commit_capacity : 64;
                grown = (double *)realloc(p->commit_ends, room * sizeof(*grown));
                if (grown) {
                    p->commit_ends = grown;
                    p->commit_capacity = room;
                }
            }
            if (p->commit_count < p->commit_capacity) p->commit_ends[p->commit_count++] = now;
        }
    }
    c->started_us = c->lock_us = c->queue_us = 0;
}

/* The round's sync, begun at from, is done: the commits that waited. */
static void profile_synced(server_t *s, double from)
{
    server_profile_t *p;
    double now;
    size_t i;
    p = s->profile;
    if (!p) return;
    now = now_us();
    hist_add(&p->hist[PROF_SYNC], now - from);
    for (i = 0; i < p->commit_count; i++) hist_add(&p->hist[PROF_SYNC_WAIT], now - p->commit_ends[i]);
    p->commit_count = 0;
}

/* pg_stat_reset() ran: every count starts again, the engine threads' too. */
static void profile_reset(server_t *s)
{
    server_profile_t *p;
    p = s->profile;
    p->reset_at = db_stats_reset_time(s->db);
    memset(p->hist, 0, sizeof(p->hist));
    p->commit_count = 0;
    engines_profile_reset(s);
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
    pgtext_first_words(sql, n, w);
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
            if (pgtext_skip_space(sql, end, i) == end) continue;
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
    profile_start(c, sql, n);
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
    if (c->replication) {
        /* A replica's connection: PostgreSQL's walsender. */
        out->backend_type = "walsender";
        if (c->walsender) {
            out->state = "active";
            out->query = c->walsender == WAL_BACKUP ? "BASE_BACKUP" : "START_REPLICATION";
            out->wait_event_type = c->walsender == WAL_BACKUP ? "IO" : "Activity";
            out->wait_event = c->walsender == WAL_BACKUP ? "BaseBackupRead" : "WalSenderMain";
            return 1;
        }
    }
    if (c == s->running || c->building || c->vacuuming || c->engine_job) {
        /* Running (here or on an engine thread), or building its index or
         * compacting between the rounds. */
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
    if (t->engine_job) {
        engines_cancel(t);
        return 0;
    }
    visit_client(s, t);
    if (t->sync_wait) {
        /* As PostgreSQL's: the commit stands, its wait for the
         * synchronous standbys ends with a warning. */
        send_notice(t, "WARNING", "01000", "canceling wait for synchronous replication due to user request",
                    "The transaction has already committed locally, but might not have been replicated to the "
                    "standby.");
        t->sync_wait = 0;
        t->sync_level = 0;
        return 0;
    }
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

/* pg_prepared_statements' protocol rows: the running connection's named
 * statements, their parameters' and columns' types. */
static int statement_of(void *user, size_t index, db_statement_info_t *out)
{
    server_t *s;
    statement_t *st;
    size_t k, params, columns;
    s = (server_t *)user;
    if (!s->running) return 0;
    for (st = s->running->statements, k = 0; st; st = st->next) {
        if (!st->name[0]) continue;
        if (k++ == index) break;
    }
    if (!st) return 0;
    params = st->params > 0 ? (size_t)st->params : 0;
    columns = st->stmt && !st->notify ? db_column_count(st->stmt) : 0;
    if (params + columns > s->type_capacity) {
        unsigned long *grown;
        grown = (unsigned long *)realloc(s->type_oids, (params + columns) * sizeof(*grown));
        if (!grown) return 0;
        s->type_oids = grown;
        s->type_capacity = params + columns;
    }
    memset(out, 0, sizeof(*out));
    out->name = st->name;
    out->text = st->text;
    out->prepared_at = st->prepared_at;
    out->executions = st->executions;
    for (k = 0; k < params; k++) s->type_oids[k] = wanted_oid(st, (int)k + 1);
    for (k = 0; k < columns; k++) {
        int size;
        long typmod;
        s->type_oids[params + k] = describe_column(st->stmt, k, &size, &typmod);
    }
    out->params = params;
    out->results = columns;
    out->param_oids = s->type_oids;
    out->result_oids = s->type_oids + params;
    return 1;
}

/* The progress handler, every so many steps of a running statement: new
 * connections are taken, and a CancelRequest on one stops the statement
 * if it is the one it names. Other startup messages wait for the loop. */
static int server_progress(void *user)
{
    server_t *s;
    struct pollfd fds[5];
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
        if (!c->startup || c->closing || c->tls || c->tls_start || c->cql || c->mongo || c->redis) continue;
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
        db_note_event(s->db, DB_EVENT_KILLED);
        t->closing = 1;
        visit_client(s, t);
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
    int left;
    /* Nobody waits for anybody (the usual case): nothing to look at. */
    if (!s->waiting) return;
    left = 0;
    for (w = s->clients; w; w = w->next)
        if (w->waits_for == c) {
            w->waits_for = NULL;
            s->woken = 1;
            visit_client(s, w);
        } else if (w->waits_for) left = 1;
    s->waiting = left;
}

/* VACUUM of a paged writer, its compaction in the background
 * (db_vacuum_waits): the connection waits, the compaction going on
 * between the rounds, until it ends. */
static int vacuum_waits(server_t *s, client_t *c, db_stmt_t *stmt)
{
    db_compaction_stats_t stats;
    if (!db_vacuum_waits(stmt)) return 0;
    (void)db_compaction_stats(s->db, &stats);
    c->vacuum_ends = stats.finished + stats.abandoned;
    c->vacuum_finished = stats.finished;
    c->vacuuming = 1;
    c->busy = 1;
    return 1;
}

/* The VACUUM again, its compaction ended: done, or the ordinary way;
 * kept for its next run should this one wait (vacuum_taken). */
static void vacuum_again(client_t *c, db_stmt_t *stmt)
{
    if (c->vacuum_ended) db_vacuum_resume(stmt, c->vacuum_ended == 1 ? 1 : c->vacuum_ended == 3 ? -1 : 0);
}

static void vacuum_taken(client_t *c, db_stmt_t *stmt)
{
    if (c->vacuum_ended && stmt && !db_vacuum_resumes(stmt)) c->vacuum_ended = 0;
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
            db_note_event(s->db, DB_EVENT_DEADLOCK);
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
            db_note_event(s->db, DB_EVENT_DEADLOCK);
            return -1;
        }
    if (s->owner == c) {
        /* It holds the database: the other transaction cannot run. */
        send_error_fields(c, "ERROR", "40P01", "deadlock detected", 0);
        db_note_event(s->db, DB_EVENT_DEADLOCK);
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
    s->waiting = 1;
    c->busy = 1;
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld waits for connection %ld\n", c->pid, h->pid);
    return 1;
}

/* A COMMIT whose foreign key checks waited and gave up (a deadlock, a
 * lock timeout, a cancel) fails as PostgreSQL's does: the transaction
 * rolls back. */
static void commit_abandoned(server_t *s, db_stmt_t *stmt)
{
    const char *tag;
    db_stmt_t *end;
    tag = db_command_tag(stmt);
    if (!db_in_transaction(s->db) || !tag || (strcmp(tag, "COMMIT") && strcmp(tag, "PREPARE TRANSACTION")))
        return;
    if (db_prepare(s->db, "ROLLBACK", &end) != DB_OK) return;
    (void)db_execute(end);
    db_finalize(end);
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
static void deliver_notifications(server_t *s);

/* A block's state on the engine threads let go: its block ended. */
static void block_reset(client_t *c)
{
    free(c->block_set);
    free(c->block_firsts);
    c->block_set = NULL;
    c->block_firsts = NULL;
    c->block_set_size = c->block_entries = c->block_rows = 0;
}

static void settle_owner(server_t *s, client_t *c)
{
    /* What its commit sent goes out before its ReadyForQuery. */
    deliver_notifications(s);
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
    block_reset(c);
    wake_waiters(s, c);
    c->failed = 0;
}

/* An error in a transaction block fails it, as PostgreSQL's do. */
static void statement_failed(server_t *s, client_t *c)
{
    if (db_in_transaction(s->db)) c->failed = 1;
}

/* ---- LISTEN and NOTIFY ------------------------------------------------- */

static int is_notify_word(const char *w)
{
    return !strcmp(w, "listen") || !strcmp(w, "unlisten");
}

/* An identifier at i (bare, lower case, or quoted) into out (64 bytes). */
static size_t channel_name(const char *sql, size_t n, size_t i, char *out)
{
    size_t k;
    k = 0;
    i = pgtext_skip_space(sql, n, i);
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

static long redis_deliver(server_t *s, const char *channel, size_t cn, const char *message, size_t mn);

static void deliver(server_t *s, long pid, const char *channel, const char *payload)
{
    client_t *c;
    size_t k, at;
    for (c = s->clients; c; c = c->next)
        for (k = 0; k < c->channel_count; k++)
            if (!strcmp(c->channels[k], channel)) {
                at = begin(&c->held, 'A');
                put_int32(&c->held, pid);
                put_string(&c->held, channel);
                put_string(&c->held, payload);
                finish(&c->held, at);
                visit_client(s, c);
                break;
            }
    /* And to Redis's subscribers of the channel (rediswire.inc). */
    (void)redis_deliver(s, channel, strlen(channel), payload, strlen(payload));
}

/* The engine's notifications that commits sent (NOTIFY, pg_notify, in
 * SQL, functions and triggers): to the connections that LISTEN, and to
 * Redis's subscribers of the channel. */
static void deliver_notifications(server_t *s)
{
    const char *channel, *payload;
    long pid;
    while (db_notification_ready(s->db) && db_notification_take(s->db, &channel, &payload, &pid, NULL))
        deliver(s, pid, channel, payload);
}

/* LISTEN channel, UNLISTEN channel | *. */
static void notify_statement(server_t *s, client_t *c, const char *sql)
{
    char w[32], channel[64];
    size_t n, i, k;
    n = strlen(sql);
    i = pgtext_word_at(sql, n, pgtext_skip_space(sql, n, 0), w);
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
}

/* The server's own statements: LISTEN, UNLISTEN, ALTER SYSTEM. */
static void alter_system(server_t *s, client_t *c, const char *sql);

static int is_server_command(char words[3][32])
{
    return is_notify_word(words[0]) || (!strcmp(words[0], "alter") && !strcmp(words[1], "system"));
}

static void server_statement(server_t *s, client_t *c, const char *sql)
{
    char words[3][32];
    pgtext_first_words(sql, strlen(sql), words);
    if (!strcmp(words[0], "alter")) {
        alter_system(s, c, sql);
        return;
    }
    if (db_is_standby(s->db) && strcmp(words[0], "unlisten")) {
        /* As PostgreSQL's hot standby: no notifications. */
        send_error_fields(c, "ERROR", "25006", "cannot execute LISTEN during recovery", 0);
        statement_failed(s, c);
        return;
    }
    notify_statement(s, c, sql);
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
    free(st->description);
    free(st->described_formats);
    free(st->described_types);
    free(st);
}

/* The unnamed portal's name: one string, not one each Bind. */
static char unnamed[1];

static void close_portal(portal_t *p)
{
    if (p->stmt && p->own) db_finalize(p->stmt);
    else if (p->stmt && (p->started && !p->done)) db_reset(p->stmt);
    if (p->source && p->suspended) p->source->busy = 0;
    if (p->name != unnamed) free(p->name);
    if (p->formats != p->format_inline) free(p->formats);
    free(p->widths);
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

/* DEALLOCATE [PREPARE] name, or ALL: 1 with the name (as an identifier
 * reads: folded unless quoted), 2 for ALL, 0 for other text. */
static int deallocate_target(const char *sql, char *name, size_t room)
{
    size_t n, i, k;
    char word[32];
    n = strlen(sql);
    i = pgtext_skip_space(sql, n, 0);
    i = pgtext_word_at(sql, n, i, word);
    if (strcmp(word, "deallocate")) return 0;
    i = pgtext_skip_space(sql, n, i);
    k = pgtext_word_at(sql, n, i, word);
    if (!strcmp(word, "prepare")) {
        i = pgtext_skip_space(sql, n, k);
        k = pgtext_word_at(sql, n, i, word);
    }
    if (!strcmp(word, "all") && (k >= n || sql[k] == ';' || sql[k] == ' ' || sql[k] == '\t' || sql[k] == '\n'))
        return 2;
    k = 0;
    if (i < n && sql[i] == '"') {
        for (i++; i < n && k + 1 < room; i++) {
            if (sql[i] == '"' && i + 1 < n && sql[i + 1] == '"') i++;
            else if (sql[i] == '"') break;
            name[k++] = sql[i];
        }
        if (i >= n) return 0;
    } else
        for (; i < n && k + 1 < room && ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') ||
                                          (sql[i] >= '0' && sql[i] <= '9') || sql[i] == '_' || sql[i] == '$'); i++)
            name[k++] = (char)(sql[i] >= 'A' && sql[i] <= 'Z' ? sql[i] + 32 : sql[i]);
    name[k] = '\0';
    return k > 0;
}

/* PostgreSQL's DEALLOCATE drops the protocol's prepared statements too
 * (they share PREPARE's names): one of this connection's, named, is
 * dropped here, without the engine; 1 when it was. The statement running
 * (self) stays. */
static int deallocate_protocol(server_t *s, client_t *c, const char *sql, const statement_t *self)
{
    char name[128];
    statement_t *st;
    if (deallocate_target(sql, name, sizeof(name)) != 1) return 0;
    st = find_statement(c, name);
    if (!st || st == self) return 0;
    drop_statement(s, c, name);
    command_complete(c, "DEALLOCATE");
    return 1;
}

/* After DEALLOCATE ALL and DISCARD ALL: the connection's named protocol
 * statements go too, the unnamed one and the one running (self) staying,
 * as PostgreSQL's; DISCARD ALL also closes its portals but the one running
 * (current) and listens on no channel. */
static void forget_protocol(server_t *s, client_t *c, char words[3][32], const statement_t *self,
                            const portal_t *current)
{
    statement_t **at, *st;
    int discard;
    discard = !strcmp(words[0], "discard") && !strcmp(words[1], "all");
    if (!discard && !(!strcmp(words[0], "deallocate") &&
                      (!strcmp(words[1], "all") || (!strcmp(words[1], "prepare") && !strcmp(words[2], "all")))))
        return;
    for (at = &c->statements; *at; ) {
        st = *at;
        if (st->name[0] && st != self && !(current && current->source == st)) {
            *at = st->next;
            drop_portals_of(c, st);
            free_statement(s, st);
        } else at = &st->next;
    }
    if (!discard) return;
    {
        portal_t **pa, *p;
        for (pa = &c->portals; *pa; ) {
            p = *pa;
            if (p != current) {
                *pa = p->next;
                close_portal(p);
            } else pa = &p->next;
        }
    }
    while (c->channel_count) free(c->channels[--c->channel_count]);
}

/* PostgreSQL's DECLARE opens its cursor; the engine's waits for OPEN,
 * which follows a DECLARE here. */
static void open_declared(server_t *s, const char *sql)
{
    char w[32], open_sql[160];
    size_t i, n, k;
    db_stmt_t *stmt;
    n = strlen(sql);
    i = pgtext_skip_space(sql, n, 0);
    i = pgtext_word_at(sql, n, i, w);
    if (strcmp(w, "declare")) return;
    i = pgtext_skip_space(sql, n, i);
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
            i = pgtext_word_at(sql, n, i, w);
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
    char *path;
    char *statement;
    int fd, ok;
    db_stmt_t *stmt;
    FILE *f;
    unsigned long rows;
    fd = pgtext_temp_file(&path, 0);
    if (fd < 0) {
        send_error_fields(c, "ERROR", "58030", "cannot make a temporary file for COPY", 0);
        return 0;
    }
    close(fd);
    statement = pgtext_copy_statement(sql, at, 0, path);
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
    pgtext_remove_temp(&path);
    return ok;
}

/* COPY FROM STDIN: CopyInResponse; the data then comes as CopyData. */
static int copy_in_start(server_t *s, client_t *c, const char *sql, size_t at, int simple, const char *rest)
{
    int fd;
    size_t mark;
    (void)s;
    fd = pgtext_temp_file(&c->copy_path, 0);
    if (fd < 0) {
        send_error_fields(c, "ERROR", "58030", "cannot make a temporary file for COPY", 0);
        return 0;
    }
    c->copy = fdopen(fd, "wb");
    if (!c->copy) {
        close(fd);
        pgtext_remove_temp(&c->copy_path);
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
        statement = pgtext_copy_statement(c->copy_sql, c->copy_at, 1, c->copy_path);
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
    pgtext_remove_temp(&c->copy_path);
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
    pgtext_first_words(sql, strlen(sql), words);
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
            command_complete(c, "ROLLBACK");
            settle_owner(s, c);
            return 1;
        }
    }
    if (is_server_command(words)) {
        server_statement(s, c, sql);
        return 1;
    }
    if (!strcmp(words[0], "deallocate") && deallocate_protocol(s, c, sql, NULL)) {
        settle_owner(s, c);
        return 1;
    }
    if (ends_no_block(s, c, sql)) {
        settle_owner(s, c);
        return 1;
    }
    if (pgtext_copy_target(sql, strlen(sql), &at, &in)) {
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
    stmt = s->options.shapes && !c->failed ? shape_statement(s, c, sql, &shaped, &shape_work) : NULL;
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
    vacuum_again(c, stmt);
    status = db_execute(stmt);
    vacuum_taken(c, stmt);
    if (status == DB_BUSY && resumable && vacuum_waits(s, c, stmt)) {
        /* VACUUM of a paged writer: compacted between rounds; the
         * statement runs again once that ends. */
        if (shaped) db_reset(stmt);
        else db_finalize(stmt);
        return -1;
    }
    if (status != DB_OK && status == DB_BUSY && resumable &&
        db_index_build_of(stmt, c->build_table, sizeof(c->build_table), c->build_index, sizeof(c->build_index))) {
        /* CREATE INDEX CONCURRENTLY: the index is built between rounds,
         * and the statement runs again to publish it. */
        if (shaped) db_reset(stmt);
        else db_finalize(stmt);
        c->building = 1;
        c->busy = 1;
        return -1;
    }
    if (status != DB_OK) {
        int wait;
        if (shaped) {
            wait = status == DB_BUSY && resumable ? must_wait(s, c) : 0;
            db_reset(stmt);
            if (wait > 0) return -1;
            if (wait < 0) {
                commit_abandoned(s, stmt);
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
        if (wait > 0) {
            db_finalize(stmt);
            return -1;
        }
        if (!wait) send_db_error(s, c, sql);
        if (status == DB_BUSY) commit_abandoned(s, stmt);
        db_finalize(stmt);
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
            for (r = 0; r < batch->row_count; r++) data_row(c, batch, r, NULL, 0, NULL);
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
    forget_protocol(s, c, words, NULL, NULL);
    if (!strcmp(words[0], "rollback") || !strcmp(words[0], "abort")) {
        c->failed = 0;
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
            if (pgtext_skip_space(sql, end, i) == end) continue;
            count++;
            pgtext_first_words(sql + i, end - i, words);
            {
                size_t where;
                int direction;
                if (controls_transaction(words) || pgtext_copy_target(sql + i, end - i, &where, &direction)) implicit = 0;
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
        if (pgtext_skip_space(sql, end, i) == end) continue;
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

/* A deferred statement prepared (its Parse went to an engine thread with
 * its first run): 0 when it does not prepare now, reported, and it stays
 * deferred, to be prepared again at its next use. */
static int statement_ready(server_t *s, client_t *c, statement_t *st)
{
    if (!st->deferred) return 1;
    if (!prepare_statement(s, c, st)) {
        c->skipping = 1;
        return 0;
    }
    st->deferred = 0;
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
    pgtext_first_words(query, n, words);
    if (c->failed && !ends_failed_block(words)) {
        send_error_fields(c, "ERROR", "25P02",
                          "current transaction is aborted, commands ignored until end of transaction block", 0);
        c->skipping = 1;
        return;
    }
    next = statement_end(query, n, 0, &end);
    if (pgtext_skip_space(query, n, next) != n && next < n) {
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
    /* $n in PREPARE's statement, or in a routine's body, are theirs, not
     * the protocol's parameters: that text goes as a simple query's does. */
    if (!strcmp(words[0], "prepare") ||
        (!strcmp(words[0], "create") && (!strcmp(words[1], "function") || !strcmp(words[1], "procedure") ||
                                         (!strcmp(words[1], "or") && !strcmp(words[2], "replace")))))
        st->sql = copy_text(query, end);
    else st->sql = rewrite_parameters(query, end, &st->occurrence, &st->occurrences, &st->params);
    st->text = copy_text(query, end);
    if (!st->name || !st->sql || !st->text) { free_statement(s, st); goto memory; }
    if (s->engines) {
        st->key = shape_hash(query, n);
        if (!st->key) st->key = 1;
    }
    if (count > st->params) st->params = count;
    if (st->params) {
        st->oids = (unsigned long *)calloc((size_t)st->params, sizeof(unsigned long));
        if (!st->oids) { free_statement(s, st); goto memory; }
        for (k = 0; k < count; k++) st->oids[k] = get_int32(body + i + 4 * (size_t)k);
    }
    st->notify = is_server_command(words);
    pgtext_first_words(st->sql, strlen(st->sql), st->words);
    st->end_kind = plain_end(st->sql);
    st->prepared_at = now_seconds();
    if (!st->notify && pgtext_skip_space(st->sql, strlen(st->sql), 0) != strlen(st->sql) && !prepare_statement(s, c, st)) {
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
            end = pgtext_skip_space(sql, n, i);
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

/* A statement the catalog changed under, prepared again before it is
 * bound, as PostgreSQL plans a cached statement again: an error only when
 * its result's columns are no longer those it had. */
static int again(server_t *s, client_t *c, statement_t *st)
{
    db_stmt_t *fresh;
    size_t i, n;
    if (db_prepare(s->db, st->sql, &fresh) != DB_OK) {
        send_db_error(s, c, st->sql);
        c->skipping = 1;
        return 0;
    }
    n = db_column_count(st->stmt);
    for (i = 0; n == db_column_count(fresh) && i < n; i++)
        if (db_column_type(st->stmt, i) != db_column_type(fresh, i)) break;
    if (n != db_column_count(fresh) || i < n) {
        db_finalize(fresh);
        send_error_fields(c, "ERROR", "0A000", "cached plan must not change result type", 0);
        c->skipping = 1;
        return 0;
    }
    db_finalize(st->stmt);
    st->stmt = fresh;
    st->described = NULL;
    return 1;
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
    if (!statement_ready(s, c, st)) return;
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
    if (st->stmt && !st->busy && db_stale(st->stmt) && !again(s, c, st)) return;
    p = (portal_t *)calloc(1, sizeof(*p));
    if (!p) goto memory;
    p->name = portal_name[0] ? copy_text(portal_name, strlen(portal_name)) : unnamed;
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
    /* The values: each $n to every ? it became (up to 16 on the stack). */
    {
        const unsigned char **data, *data_few[16];
        long *lengths, lengths_few[16];
        if (values <= 16) {
            data = data_few;
            lengths = lengths_few;
        } else {
            data = (const unsigned char **)calloc((size_t)values + 1, sizeof(*data));
            lengths = (long *)calloc((size_t)values + 1, sizeof(*lengths));
            if (!data || !lengths) { free(data); free(lengths); close_portal(p); goto memory; }
        }
        for (k = 0; k < values; k++) {
            if (i + 4 > size) {
                if (data != data_few) { free(data); free(lengths); }
                close_portal(p);
                goto malformed;
            }
            lengths[k] = get_int32_signed(body + i);
            i += 4;
            data[k] = body + i;
            if (lengths[k] > 0) {
                if (i + (size_t)lengths[k] > size) {
                    if (data != data_few) { free(data); free(lengths); }
                    close_portal(p);
                    goto malformed;
                }
                i += (size_t)lengths[k];
            }
        }
        status = DB_OK;
        {
            if (!strcmp(st->words[0], "declare") && st->occurrences) {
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
        if (data != data_few) {
            free(data);
            free(lengths);
        }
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
        p->formats = results <= 4 ? p->format_inline : (short *)malloc((size_t)results * sizeof(short));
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

static int start_portal(server_t *s, client_t *c, portal_t *p, const char *sql);

static void describe_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const char *name;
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
        if (!statement_ready(s, c, st)) return;
        at = begin(&c->held, 't');
        put_int16(&c->held, st->params);
        for (k = 1; k <= st->params; k++) put_int32(&c->held, (long)wanted_oid(st, k));
        finish(&c->held, at);
        if (st->stmt && db_describes_late(st->stmt) && !st->params && !c->failed && !st->busy) {
            /* Columns known once it runs (MDX): run it for them. */
            if (db_execute(st->stmt) == DB_OK && db_column_count(st->stmt)) row_description(c, st->stmt, NULL, 0);
            else simple_message(c, 'n');
            db_reset(st->stmt);
        } else if (st->stmt && db_column_count(st->stmt)) describe_rows(c, st, st->stmt, NULL, 0);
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
        if (p->stmt && !p->started && !p->done && db_describes_late(p->stmt) && !c->failed &&
            !start_portal(s, c, p, p->source->sql))
            return;
        if (p->stmt && db_column_count(p->stmt)) {
            if (!p->started) (void)db_describe(p->stmt);
            /* The statement's own engine statement: its kept description. */
            if (p->stmt == p->source->stmt && !db_describes_late(p->stmt))
                describe_rows(c, p->source, p->stmt, p->formats, p->format_count);
            else row_description(c, p->stmt, p->formats, p->format_count);
        } else simple_message(c, 'n');
    }
}

/* Run a portal's statement, its rows then to read: 0 when it failed or
 * waits (the message runs again once the other transaction ends). */
static int start_portal(server_t *s, client_t *c, portal_t *p, const char *sql)
{
    db_status_t status;
    /* Again after a wait: with the names it began with (another
     * connection's login, say, came meanwhile). */
    if (c->rerun) db_keep_names(p->stmt);
    vacuum_again(c, p->stmt);
    status = db_execute(p->stmt);
    vacuum_taken(c, p->stmt);
    if (status == DB_BUSY && vacuum_waits(s, c, p->stmt)) {
        /* VACUUM of a paged writer: compacted between rounds; the
         * Execute runs again once that ends. */
        settle_owner(s, c);
        return 0;
    }
    if (status == DB_BUSY &&
        db_index_build_of(p->stmt, c->build_table, sizeof(c->build_table), c->build_index, sizeof(c->build_index))) {
        /* CREATE INDEX CONCURRENTLY: built between rounds; the Execute
         * runs again to publish it. */
        c->building = 1;
        c->busy = 1;
        settle_owner(s, c);
        return 0;
    }
    if (status == DB_BUSY) {
        int wait;
        /* Another transaction holds a row it needs: the Execute runs
         * again once that one ends; a deadlock fails it. */
        wait = must_wait(s, c);
        if (wait > 0) {
            settle_owner(s, c);
            return 0;
        }
        if (wait < 0) {
            commit_abandoned(s, p->stmt);
            statement_failed(s, c);
            c->skipping = 1;
            p->done = 1;
            settle_owner(s, c);
            return 0;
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
            p->source->described = NULL;
            (void)db_prepare(s->db, p->source->sql, &p->source->stmt);
            p->stmt = NULL;
        }
        settle_owner(s, c);
        return 0;
    }
    if (status != DB_OK) {
        send_db_error(s, c, sql);
        if (status == DB_BUSY) commit_abandoned(s, p->stmt);
        statement_failed(s, c);
        c->skipping = 1;
        p->done = 1;
        settle_owner(s, c);
        return 0;
    }
    p->started = 1;
    return 1;
}

/* Ends the extended protocol's implicit transaction at Sync: a commit,
 * or a rollback when a statement of it failed. */
static void implicit_block_end(server_t *s, client_t *c)
{
    db_stmt_t *end_stmt;
    int ok;
    ok = !c->failed;
    c->implicit_block = 0;
    if (!db_in_transaction(s->db)) return;
    if (db_prepare(s->db, ok ? "COMMIT" : "ROLLBACK", &end_stmt) == DB_OK) {
        if (db_execute(end_stmt) != DB_OK && ok) {
            send_db_error(s, c, "COMMIT");
            ok = 0;
        }
        db_finalize(end_stmt);
    }
    c->failed = 0;
}

/* As PostgreSQL runs a pipeline: the statements before a Sync are one
 * implicit transaction, so an error rolls back the ones before it too.
 * A statement whose Sync follows it at once runs alone, as before (a
 * Sync not read yet counts as more to come). Transaction control runs
 * as it is: BEGIN makes the transaction a block, COMMIT and ROLLBACK end
 * it, and CHECKPOINT commits it first. 1: the Execute is answered. */
static int implicit_block(server_t *s, client_t *c, char words[3][32])
{
    const unsigned char *next;
    size_t next_size;
    int type;
    if (c->implicit_block && !db_in_transaction(s->db)) c->implicit_block = 0;
    if (c->implicit_block) {
        if (!strcmp(words[0], "begin") || (!strcmp(words[0], "start") && !strcmp(words[1], "transaction"))) {
            c->implicit_block = 0;
            command_complete(c, "BEGIN");
            return 1;
        }
        if (!strcmp(words[0], "savepoint") || !strcmp(words[0], "release") ||
            (!strcmp(words[0], "rollback") && !strcmp(words[1], "to"))) {
            send_error_fields(c, "ERROR", "25P01", !strcmp(words[0], "savepoint") ?
                              "SAVEPOINT can only be used in transaction blocks" : !strcmp(words[0], "release") ?
                              "RELEASE SAVEPOINT can only be used in transaction blocks" :
                              "ROLLBACK TO SAVEPOINT can only be used in transaction blocks", 0);
            statement_failed(s, c);
            c->skipping = 1;
            return 1;
        }
        if (!strcmp(words[0], "checkpoint")) implicit_block_end(s, c);
        return 0;
    }
    if (db_in_transaction(s->db) || c->failed || controls_transaction(words) || !strcmp(words[0], "discard"))
        return 0;
    if (engines_peek(c, c->consumed, &type, &next, &next_size) && type == 'S') return 0;
    {
        db_stmt_t *begin_stmt;
        if (db_prepare(s->db, "BEGIN", &begin_stmt) != DB_OK) return 0;
        if (db_execute(begin_stmt) == DB_OK) c->implicit_block = 1;
        db_finalize(begin_stmt);
    }
    return 0;
}

static void execute_message(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const char *name;
    portal_t *p;
    long limit;
    db_status_t status;
    const char *sql;
    char (*words)[32];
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
        server_statement(s, c, p->source->sql);
        return;
    }
    if (!p->stmt) {
        simple_message(c, 'I');
        return;
    }
    sql = p->source->sql;
    if (!p->started && p->source->text) activity_start(s, c, 'E', p->source->text, strlen(p->source->text));
    if (!p->started) p->source->executions++;
    if (c->cancel_pending) {
        c->cancel_pending = 0;
        send_error_fields(c, "ERROR", "57014", "canceling statement due to user request", 0);
        statement_failed(s, c);
        c->skipping = 1;
        return;
    }
    /* The statement's first words, kept since Parse. */
    words = p->source->words;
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
        command_complete(c, "ROLLBACK");
        settle_owner(s, c);
        return;
    }
    if (!p->started && ends_no_block_as(s, c, p->source->end_kind)) {
        p->done = 1;
        settle_owner(s, c);
        return;
    }
    if (!p->started && !strcmp(words[0], "deallocate") && deallocate_protocol(s, c, sql, p->source)) {
        p->done = 1;
        settle_owner(s, c);
        return;
    }
    if (!p->started && implicit_block(s, c, words)) {
        p->done = 1;
        settle_owner(s, c);
        return;
    }
    if (p->done) {
        /* Its rows were all sent: PostgreSQL completes it again, empty. */
        complete_tag_of(c, p->stmt, p->source, 0);
        return;
    }
    if (!p->started && !start_portal(s, c, p, sql)) return;
    if (db_column_count(p->stmt)) {
        unsigned long sent;
        int k, binary;
        for (k = binary = 0; k < p->format_count; k++) binary |= p->formats[k] == 1;
        if (binary && !p->widths) {
            /* Binary integers take the widths RowDescription gave them. */
            p->widths = (unsigned char *)malloc(db_column_count(p->stmt));
            if (!p->widths) {
                send_error_fields(c, "ERROR", "53200", "out of memory", 0);
                c->skipping = 1;
                return;
            }
            integer_widths(p->stmt, p->widths, db_column_count(p->stmt));
        }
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
            if (!data_row(c, p->batch, p->row, p->formats, p->format_count, p->widths)) {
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
    complete_tag_of(c, p->stmt, p->source, p->rows);
    forget_protocol(s, c, words, p->source, p);
    if (!strcmp(words[0], "rollback") || !strcmp(words[0], "abort")) {
        c->failed = 0;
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
    if (c->replication && strcmp(c->role, "dsadb")) {
        /* As PostgreSQL's: a walsender needs a superuser (or a replication role). */
        send_error_fields(c, "FATAL", "42501", "must be superuser or replication role to start walsender", 0);
        c->closing = 1;
        return;
    }
    if (!apply_startup_settings(s, c)) return;
    at = begin(&c->held, 'R');
    put_int32(&c->held, 0);
    finish(&c->held, at);
    if (!c->replication) db_note_event(s->db, DB_EVENT_SESSION);
    /* A replication connection hears 14: a subscriber then asks for no
     * column lists or row filters, which publications here do not keep. */
    {
        char version[64];
        sprintf(version, "%s (DSA DB %.40s)", c->replication ? "14.0" : "16.0", db_version());
        parameter_status(c, "server_version", version);
    }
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
    parameter_status(c, "default_transaction_read_only", db_is_standby(s->db) ? "on" : "off");
    parameter_status(c, "in_hot_standby", db_is_standby(s->db) ? "on" : "off");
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
        else if (!strcmp(key, "replication"))
            /* 2: replication=database, a logical walsender's. */
            c->replication = !strcmp(value, "database") ? 2 : strcmp(value, "false") && strcmp(value, "off") &&
                             strcmp(value, "0") && strcmp(value, "no");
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
    db_session_set_like_backslash(c->session, 1);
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

/* ---- the server's own settings: ALTER SYSTEM ----------------------------- */

#define SS_TIME 0                   /* Milliseconds: 500ms, 10s, 1min, 1h, 1d; a bare number is ms. */
#define SS_SIZE 1                   /* Bytes: B, kB, MB, GB, TB; a bare number is MB, as wal_keep_size's. */
#define SS_TEXT 2
#define AUTO_CONF "dsadb.auto.conf"

typedef struct server_setting {
    const char *name;
    int kind;
    long minimum;
} server_setting_t;

/* In DB_SERVER_GIVEN_*'s order. */
static const server_setting_t server_settings[] = {
    { "synchronous_standby_names", SS_TEXT, 0 },
    { "wal_sender_timeout", SS_TIME, 0 },
    { "wal_receiver_timeout", SS_TIME, 0 },
    { "max_standby_streaming_delay", SS_TIME, -1 },
    { "recovery_min_apply_delay", SS_TIME, 0 },
    { "wal_keep_size", SS_SIZE, 0 },
    { "primary_conninfo", SS_TEXT, 0 }
};
#define PRIMARY_CONNINFO 6
#define SERVER_SETTING_COUNT (sizeof(server_settings) / sizeof(server_settings[0]))

static long *server_setting_value(db_server_options_t *o, size_t which)
{
    switch (which) {
    case 1: return &o->sender_timeout_ms;
    case 2: return &o->receiver_timeout_ms;
    case 3: return &o->standby_delay_ms;
    case 4: return &o->apply_delay_ms;
    case 5: return &o->wal_keep_bytes;
    }
    return NULL;
}

static int server_setting_named(const char *name, size_t size)
{
    size_t i, k;
    for (i = 0; i < SERVER_SETTING_COUNT; i++) {
        const char *n;
        n = server_settings[i].name;
        for (k = 0; k < size && n[k] && tolower((unsigned char)name[k]) == n[k]; k++) {}
        if (k == size && !n[k]) return (int)i;
    }
    return -1;
}

/* A time or a size with its unit, as PostgreSQL reads them; 0 when the
 * text is none. */
static int parse_quantity(const char *text, int kind, long minimum, long *out)
{
    double value, unit;
    char *end, word[8];
    size_t k;
    while (isspace((unsigned char)*text)) text++;
    if (!isdigit((unsigned char)*text) && !(*text == '-' && isdigit((unsigned char)text[1])) &&
        !(*text == '.' && isdigit((unsigned char)text[1])))
        return 0;
    value = strtod(text, &end);
    while (isspace((unsigned char)*end)) end++;
    for (k = 0; k < sizeof(word) - 1 && isalpha((unsigned char)end[k]); k++)
        word[k] = (char)tolower((unsigned char)end[k]);
    word[k] = '\0';
    end += k;
    while (isspace((unsigned char)*end)) end++;
    if (*end) return 0;
    if (kind == SS_TIME) {
        if (!k || !strcmp(word, "ms")) unit = 1;
        else if (!strcmp(word, "s")) unit = 1000;
        else if (!strcmp(word, "min")) unit = 60000;
        else if (!strcmp(word, "h")) unit = 3600000;
        else if (!strcmp(word, "d")) unit = 86400000;
        else return 0;
    } else {
        if (!strcmp(word, "b")) unit = 1;
        else if (!strcmp(word, "kb")) unit = 1024;
        else if (!k || !strcmp(word, "mb")) unit = 1048576;
        else if (!strcmp(word, "gb")) unit = 1073741824.0;
        else if (!strcmp(word, "tb")) unit = 1099511627776.0;
        else return 0;
    }
    value *= unit;
    if (value < 0 && !(minimum < 0 && value == -1)) return 0;
    if (value > 2147483647.0 * 1024.0 || (kind == SS_TIME && value > 2147483647.0)) return 0;
    *out = (long)(value + (value >= 0 ? 0.5 : -0.5));
    return 1;
}

static void format_quantity(long value, int kind, char *out)
{
    if (value <= 0) sprintf(out, "%ld", value);
    else if (kind == SS_TIME) {
        if (value % 86400000L == 0) sprintf(out, "%ldd", value / 86400000L);
        else if (value % 3600000L == 0) sprintf(out, "%ldh", value / 3600000L);
        else if (value % 60000L == 0) sprintf(out, "%ldmin", value / 60000L);
        else if (value % 1000L == 0) sprintf(out, "%lds", value / 1000L);
        else sprintf(out, "%ldms", value);
    } else if (value % 1073741824L == 0) sprintf(out, "%ldGB", value / 1073741824L);
    else if (value % 1048576L == 0) sprintf(out, "%ldMB", value / 1048576L);
    else if (value % 1024L == 0) sprintf(out, "%ldkB", value / 1024L);
    else sprintf(out, "%ldB", value);
}

static void free_names(char **names, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) free(names[i]);
    free(names);
}

/* synchronous_standby_names: FIRST n (names), ANY n (names), n (names),
 * or names (FIRST 1); a name is an identifier, "quoted", or * (any). */
static int parse_sync_names(const char *text, int *any, int *count, char ***names, size_t *name_count, char *error)
{
    const char *p, *q;
    char word[64];
    size_t k;
    int listed;
    long n;
    *any = 0;
    *count = 0;
    *names = NULL;
    *name_count = 0;
    p = text;
    while (isspace((unsigned char)*p)) p++;
    if (!*p) return 1;
    listed = 0;
    n = 1;
    for (q = p, k = 0; isalpha((unsigned char)*q) && k < sizeof(word) - 1; q++)
        word[k++] = (char)tolower((unsigned char)*q);
    word[k] = '\0';
    while (isspace((unsigned char)*q)) q++;
    if ((!strcmp(word, "first") || !strcmp(word, "any")) && isdigit((unsigned char)*q)) {
        *any = !strcmp(word, "any");
        p = q;
    }
    if (isdigit((unsigned char)*p)) {
        n = strtol(p, (char **)&q, 10);
        while (isspace((unsigned char)*q)) q++;
        if (*q != '(') {
            strcpy(error, "a list of standby names in parentheses was expected after the number");
            return 0;
        }
        p = q + 1;
        listed = 1;
    }
    for (;;) {
        char name[64];
        char **grown;
        k = 0;
        while (isspace((unsigned char)*p)) p++;
        if (*p == '"') {
            for (p++; *p; p++) {
                if (*p == '"') {
                    if (p[1] == '"') p++;
                    else break;
                }
                if (k < sizeof(name) - 1) name[k++] = *p;
            }
            if (*p != '"') {
                strcpy(error, "unterminated quoted standby name");
                free_names(*names, *name_count);
                return 0;
            }
            p++;
        } else if (*p == '*') {
            name[k++] = '*';
            p++;
        } else {
            while (isalnum((unsigned char)*p) || *p == '_' || *p == '$' || *p == '-' || *p == '.')
                if (k < sizeof(name) - 1) name[k++] = (char)tolower((unsigned char)*p++);
                else p++;
        }
        name[k] = '\0';
        if (!k) {
            strcpy(error, "a standby name was expected");
            free_names(*names, *name_count);
            return 0;
        }
        grown = (char **)realloc(*names, (*name_count + 1) * sizeof(char *));
        if (!grown || !(grown[*name_count] = copy_text(name, k))) {
            strcpy(error, "out of memory");
            free_names(grown ? grown : *names, *name_count);
            return 0;
        }
        *names = grown;
        (*name_count)++;
        while (isspace((unsigned char)*p)) p++;
        if (*p != ',') break;
        p++;
    }
    if (listed) {
        if (*p != ')') {
            strcpy(error, "a closing parenthesis was expected after the standby names");
            free_names(*names, *name_count);
            return 0;
        }
        p++;
        while (isspace((unsigned char)*p)) p++;
    }
    if (*p) {
        strcpy(error, "unexpected text after the standby names");
        free_names(*names, *name_count);
        return 0;
    }
    if (n < 1 || n > 64) {
        sprintf(error, "the number of synchronous standbys (%ld) must be between 1 and 64", n);
        free_names(*names, *name_count);
        return 0;
    }
    *count = (int)n;
    return 1;
}

/* A walsender's rank in synchronous_standby_names (1 first), by its
 * application_name; 0 when it is not listed. */
static int sync_priority(const server_t *s, const client_t *c)
{
    size_t i, k;
    if (!s->sync_count || c->walsender != WAL_STREAMING || c->closing) return 0;
    for (i = 0; i < s->sync_name_count; i++) {
        const char *n;
        n = s->sync_names[i];
        if (!strcmp(n, "*")) return (int)i + 1;
        for (k = 0; n[k] && tolower((unsigned char)c->application[k]) == tolower((unsigned char)n[k]); k++) {}
        if (!n[k] && !c->application[k]) return (int)i + 1;
    }
    return 0;
}

static unsigned long confirmed(const client_t *c, int level)
{
    return level == 1 ? c->written : level == 2 ? c->flushed : c->replayed;
}

/* The serials the synchronous standbys confirmed, by level: FIRST n
 * waits for the n listed standbys of highest priority that stream, ANY
 * n for any n of those listed. 0 while too few stream. */
static void sync_compute(server_t *s)
{
    const client_t *chosen[64];
    int ranks[64], level;
    size_t n, i, j;
    const client_t *c;
    for (level = 0; level < 4; level++) s->sync_acked[level] = 0;
    if (!s->sync_count) return;
    n = 0;
    for (c = s->clients; c && n < 64; c = c->next) {
        int rank;
        rank = sync_priority(s, c);
        if (!rank) continue;
        /* By rank, the connections of one rank in their order. */
        for (i = n; i > 0 && ranks[i - 1] > rank; i--) {
            chosen[i] = chosen[i - 1];
            ranks[i] = ranks[i - 1];
        }
        chosen[i] = c;
        ranks[i] = rank;
        n++;
    }
    if (n < (size_t)s->sync_count) return;
    for (level = 1; level <= 3; level++) {
        unsigned long values[64], v;
        if (!s->sync_any) {
            /* The first n: the least of their confirmations. */
            v = confirmed(chosen[0], level);
            for (i = 1; i < (size_t)s->sync_count; i++)
                if (confirmed(chosen[i], level) < v) v = confirmed(chosen[i], level);
            s->sync_acked[level] = v;
            continue;
        }
        /* A quorum: the n-th highest confirmation. */
        for (i = 0; i < n; i++) {
            v = confirmed(chosen[i], level);
            for (j = i; j > 0 && values[j - 1] < v; j--) values[j] = values[j - 1];
            values[j] = v;
        }
        s->sync_acked[level] = values[s->sync_count - 1];
    }
}

/* pg_stat_replication's sync_state and sync_priority. */
static const char *sync_state(const server_t *s, const client_t *c, int *priority)
{
    const client_t *o;
    int ahead;
    *priority = sync_priority(s, c);
    if (!*priority) return "async";
    if (s->sync_any) return "quorum";
    ahead = 0;
    for (o = s->clients; o; o = o->next) {
        int rank;
        if (o == c) continue;
        rank = sync_priority(s, o);
        if (rank && (rank < *priority || (rank == *priority && o->pid < c->pid))) ahead++;
    }
    return ahead < s->sync_count ? "sync" : "potential";
}

/* A connection's replies wait for the synchronous standbys while they
 * have not confirmed its last commit at its synchronous_commit's level. */
static int sync_holds(server_t *s, client_t *c)
{
    if (!c->sync_wait) return 0;
    if (!s->sync_count || c->closing || s->sync_acked[c->sync_level] >= c->sync_wait) {
        c->sync_wait = 0;
        c->sync_level = 0;
        return 0;
    }
    return 1;
}

/* A statement of c wrote: with synchronous standbys and its session's
 * synchronous_commit remote_write, on or remote_apply, its replies wait
 * for them (from the next one on, later ones are behind it). */
static void sync_note(server_t *s, client_t *c)
{
    char level[32];
    int k;
    if (!s->sync_count || db_get_setting(s->db, "synchronous_commit", level, sizeof(level)) != DB_OK) return;
    k = !strcmp(level, "remote_write") ? 1 : !strcmp(level, "on") ? 2 : !strcmp(level, "remote_apply") ? 3 : 0;
    if (!k) return;
    c->sync_wait = db_stream_serial(s->db);
    if (k > c->sync_level) c->sync_level = k;
}

/* Sets a server setting from text, or to its value at start (NULL); 0
 * with an error. */
static void replica_disconnect(server_t *s, const char *why);

static int server_setting_set(server_t *s, size_t which, const char *text, char *error)
{
    db_server_options_t defaults;
    db_server_options_init(&defaults);
    if (which == PRIMARY_CONNINFO) {
        /* A replica's upstream: it connects again, there, at once. */
        upstream_conninfo_t ci;
        char detail[256];
        if (!s->replica) {
            if (!text) return 1;
            strcpy(error, "primary_conninfo is a replica's (dsadb --replica-of)");
            return 0;
        }
        if (!text) text = s->start.replica_of ? s->start.replica_of : "";
        if (!upstream_parse(text, &ci, detail, sizeof(detail))) {
            sprintf(error, "invalid value for parameter \"primary_conninfo\": %.200s", detail);
            return 0;
        }
        s->primary = ci;
        if (s->upstream) replica_disconnect(s, NULL);
        s->upstream_retry = 0;
        s->upstream_error[0] = '\0';
        return 1;
    }
    if (server_settings[which].kind == SS_TEXT) {
        int any, count;
        char **names;
        size_t name_count;
        char *copy;
        if (!text)
            text = s->options.given & DB_SERVER_GIVEN_SYNC_NAMES && s->start.synchronous_standby_names ?
                   s->start.synchronous_standby_names : "";
        if (!parse_sync_names(text, &any, &count, &names, &name_count, error)) {
            char detail[200];
            strcpy(detail, error);
            sprintf(error, "invalid value for parameter \"synchronous_standby_names\": %s", detail);
            return 0;
        }
        copy = copy_text(text, strlen(text));
        if (!copy) {
            free_names(names, name_count);
            strcpy(error, "out of memory");
            return 0;
        }
        free_names(s->sync_names, s->sync_name_count);
        free(s->sync_text);
        s->sync_text = copy;
        s->sync_any = any;
        s->sync_count = count;
        s->sync_names = names;
        s->sync_name_count = name_count;
        sync_compute(s);
        return 1;
    }
    {
        long value;
        if (!text) value = s->options.given & (1u << which) ? *server_setting_value(&s->start, which) :
                           *server_setting_value(&defaults, which);
        else if (!parse_quantity(text, server_settings[which].kind, server_settings[which].minimum, &value)) {
            sprintf(error, "invalid value for parameter \"%s\": \"%.80s\"", server_settings[which].name, text);
            return 0;
        }
        *server_setting_value(&s->options, which) = value;
        return 1;
    }
}

/* SHOW and current_setting of a server setting. */
static const char *server_report(void *user, const char *name, size_t size)
{
    server_t *s;
    int which;
    s = (server_t *)user;
    /* PostgreSQL's tools ask it first (pg_recvlogical, pg_basebackup):
     * the store's directory is made owner-only. */
    if (size == 19 && !strncmp(name, "data_directory_mode", 19)) return "0700";
    if (size == 14 && !strncmp(name, "engine_threads", 14)) {
        sprintf(s->report_text, "%d", engines_alive(s));
        return s->report_text;
    }
    if (size == 13 && !strncmp(name, "engine_min_us", 13)) {
        sprintf(s->report_text, "%ld", s->options.engine_min_us);
        return s->report_text;
    }
    if (size == 13 && !strncmp(name, "engine_writes", 13)) return engines_writes(s) ? "on" : "off";
    if (size == 11 && !strncmp(name, "sync_thread", 11)) return s->syncer ? "on" : "off";
    if (size == 12 && !strncmp(name, "write_behind", 12)) return s->options.write_behind ? "on" : "off";
    {
        /* What the server measures (server_profile_t), then the engine
         * threads' (EPROF_*). */
        static const char *const measured[PROF_COUNT + EPROF_COUNT] = {
            "server_read_queue", "server_write_queue", "server_read_run", "server_write_run", "server_lock_wait",
            "server_sync", "server_sync_wait", "engine_reply", "engine_copy_lag", "engine_apply", "engine_wait",
            "engine_catch_up", "engine_run"
        };
        size_t k;
        for (k = 0; k < PROF_COUNT + EPROF_COUNT; k++)
            if (strlen(measured[k]) == size && !strncmp(name, measured[k], size)) {
                wait_hist_t h;
                memset(&h, 0, sizeof(h));
                if (k >= PROF_COUNT) engines_profile(s, (int)(k - PROF_COUNT), &h);
                else if (s->profile) h = s->profile->hist[k];
                hist_text(&h, s->report_text);
                return s->report_text;
            }
    }
    which = size == 17 && !strncmp(name, "engine_statements", 17) ? ENGINE_ANSWERED :
            size == 16 && !strncmp(name, "engine_fallbacks", 16) ? ENGINE_SENT_BACK :
            size == 13 && !strncmp(name, "engine_parses", 13) ? ENGINE_PARSES :
            size == 15 && !strncmp(name, "engine_unsynced", 15) ? ENGINE_UNSYNCED :
            size == 21 && !strncmp(name, "engine_writes_applied", 21) ? ENGINE_WRITES_APPLIED :
            size == 19 && !strncmp(name, "engine_writes_rerun", 19) ? ENGINE_WRITES_RERUN :
            size == 22 && !strncmp(name, "engine_sequence_ranges", 22) ? ENGINE_RANGES : -1;
    if (which >= 0) {
        /* Statements the engine threads answered, those they sent back to
         * the server's own engine, the Parses they took with theirs, the
         * reads that stayed because a commit waited for its sync, the
         * writes whose rows the server's engine applied, or ran again, and
         * the values the server's engine shared with them. */
        sprintf(s->report_text, "%lu", engines_count(s, which));
        return s->report_text;
    }
    if ((size == 10 && !strncmp(name, "io_threads", 10)) || (size == 12 && !strncmp(name, "io_min_ready", 12))) {
        sprintf(s->report_text, "%d", size == 10 ? s->io_count : s->io_count ? s->io_min : 0);
        return s->report_text;
    }
    if (size == 7 && !strncmp(name, "io_spin", 7)) {
        sprintf(s->report_text, "%ld", IO_ATOMICS ? s->options.io_spin : 0L);
        return s->report_text;
    }
    which = server_setting_named(name, size);
    if (which < 0) return NULL;
    if (which == PRIMARY_CONNINFO) {
        /* Without its password. */
        if (!s->replica) return "";
        upstream_describe(&s->primary, s->report_text, sizeof(s->report_text));
        return s->report_text;
    }
    if (server_settings[which].kind == SS_TEXT) return s->sync_text ? s->sync_text : "";
    format_quantity(*server_setting_value(&s->options, (size_t)which), server_settings[which].kind, s->report_text);
    return s->report_text;
}

/* ALTER SYSTEM's values into DIR/dsadb.auto.conf (written whole, then
 * renamed over the last); 0 with an error. */
static int save_auto_conf(server_t *s, char *error)
{
    char *path, *temp;
    FILE *f;
    size_t i;
    int ok, dir;
    if (!s->options.directory) return 1;
    path = (char *)malloc(strlen(s->options.directory) + 40);
    temp = (char *)malloc(strlen(s->options.directory) + 40);
    if (!path || !temp) {
        free(path);
        free(temp);
        strcpy(error, "out of memory");
        return 0;
    }
    sprintf(path, "%s/" AUTO_CONF, s->options.directory);
    sprintf(temp, "%s/" AUTO_CONF ".tmp", s->options.directory);
    {
        /* Owner-only: primary_conninfo may hold a password. */
        int fd;
        fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        f = fd >= 0 ? fdopen(fd, "w") : NULL;
        if (fd >= 0 && !f) (void)close(fd);
    }
    ok = f != NULL;
    if (ok) {
        fputs("# Written by ALTER SYSTEM; read when the server starts (the command line's settings win).\n", f);
        for (i = 0; i < SERVER_SETTING_COUNT; i++) {
            const char *v;
            if (!s->saved[i]) continue;
            fprintf(f, "%s = '", server_settings[i].name);
            for (v = s->saved[i]; *v; v++) {
                if (*v == '\'') fputc('\'', f);
                fputc(*v, f);
            }
            fputs("'\n", f);
        }
        ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
        ok = fclose(f) == 0 && ok;
    }
    if (ok) ok = rename(temp, path) == 0;
    if (ok && (dir = open(s->options.directory, O_RDONLY)) >= 0) {
        (void)fsync(dir);
        (void)close(dir);
    }
    if (!ok) {
        sprintf(error, "could not write %.200s: %.60s", path, strerror(errno));
        (void)unlink(temp);
    }
    free(path);
    free(temp);
    return ok;
}

/* At start: ALTER SYSTEM's values kept in DIR/dsadb.auto.conf, but for
 * the settings the command line gave. */
static void load_auto_conf(server_t *s)
{
    char *path, line[1024];
    FILE *f;
    if (!s->options.directory) return;
    path = (char *)malloc(strlen(s->options.directory) + 40);
    if (!path) return;
    sprintf(path, "%s/" AUTO_CONF, s->options.directory);
    f = fopen(path, "r");
    free(path);
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *p, *name, value[1024], error[256];
        size_t k;
        int which;
        p = line;
        while (isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#') continue;
        name = p;
        while (*p && !isspace((unsigned char)*p) && *p != '=') p++;
        which = server_setting_named(name, (size_t)(p - name));
        while (isspace((unsigned char)*p)) p++;
        if (which < 0 || *p != '=') {
            fprintf(stderr, "dsadb: " AUTO_CONF ": a line that is no server setting: %.80s", line);
            continue;
        }
        p++;
        while (isspace((unsigned char)*p)) p++;
        k = 0;
        if (*p == '\'') {
            for (p++; *p && k < sizeof(value) - 1; p++) {
                if (*p == '\'') {
                    if (p[1] == '\'') p++;
                    else break;
                }
                value[k++] = *p;
            }
        } else
            while (*p && *p != '\n' && *p != '#' && k < sizeof(value) - 1) value[k++] = *p++;
        while (k && isspace((unsigned char)value[k - 1])) k--;
        value[k] = '\0';
        free(s->saved[which]);
        s->saved[which] = copy_text(value, k);
        if (s->options.given & (1u << which) || (which == PRIMARY_CONNINFO && !s->replica)) continue;
        if (!server_setting_set(s, (size_t)which, value, error))
            fprintf(stderr, "dsadb: " AUTO_CONF ": %s: %s\n", server_settings[which].name, error);
    }
    fclose(f);
}

/* ALTER SYSTEM SET name { TO | = } value | DEFAULT, ALTER SYSTEM RESET
 * name | ALL: the server's settings, at once and from the next start. */
static void alter_system(server_t *s, client_t *c, const char *sql)
{
    char w[32], name[64], error[300];
    char *value;
    size_t n, i, k;
    int which, reset;
    n = strlen(sql);
    i = pgtext_word_at(sql, n, pgtext_skip_space(sql, n, 0), w);
    i = pgtext_word_at(sql, n, pgtext_skip_space(sql, n, i), w);
    i = pgtext_word_at(sql, n, pgtext_skip_space(sql, n, i), w);
    reset = !strcmp(w, "reset");
    if (!reset && strcmp(w, "set")) {
        send_error_fields(c, "ERROR", "42601", "syntax error: ALTER SYSTEM SET or ALTER SYSTEM RESET expected", 0);
        statement_failed(s, c);
        return;
    }
    if (!db_session_is_superuser(s->db)) {
        send_error_fields(c, "ERROR", "42501", "must be superuser to execute ALTER SYSTEM command", 0);
        statement_failed(s, c);
        return;
    }
    if (db_in_transaction(s->db)) {
        send_error_fields(c, "ERROR", "25001", "ALTER SYSTEM cannot run inside a transaction block", 0);
        statement_failed(s, c);
        return;
    }
    i = channel_name(sql, n, i, name);
    if (!name[0]) {
        send_error_fields(c, "ERROR", "42601", "syntax error: a parameter's name was expected", 0);
        statement_failed(s, c);
        return;
    }
    value = (char *)malloc(n + 1);
    if (!value) return;
    value[0] = '\0';
    if (reset && !strcmp(name, "all")) {
        for (k = 0; k < SERVER_SETTING_COUNT; k++)
            if (s->saved[k]) {
                (void)server_setting_set(s, k, NULL, error);
                free(s->saved[k]);
                s->saved[k] = NULL;
            }
        which = -2;
    } else {
        which = server_setting_named(name, strlen(name));
        if (which < 0) {
            char message[400];
            int engine;
            engine = db_get_setting(s->db, name, message, 64) == DB_OK;
            if (engine)
                sprintf(message, "ALTER SYSTEM sets the server's own parameters (synchronous_standby_names, "
                        "wal_sender_timeout, wal_receiver_timeout, max_standby_streaming_delay, "
                        "recovery_min_apply_delay, wal_keep_size, primary_conninfo); \"%.60s\" is a session's "
                        "(SET), or the server's at start with --set", name);
            else sprintf(message, "unrecognized configuration parameter \"%.60s\"", name);
            send_error_fields(c, "ERROR", engine ? "0A000" : "42704", message, 0);
            statement_failed(s, c);
            free(value);
            return;
        }
    }
    if (!reset) {
        int bad, quoted;
        bad = quoted = 0;
        i = pgtext_skip_space(sql, n, i);
        if (i < n && sql[i] == '=') i++;
        else {
            i = pgtext_word_at(sql, n, i, w);
            bad = strcmp(w, "to") != 0;
        }
        i = pgtext_skip_space(sql, n, i);
        k = 0;
        if (!bad && i < n && sql[i] == '\'') {
            quoted = 1;
            for (i++; i < n; i++) {
                if (sql[i] == '\'') {
                    if (i + 1 < n && sql[i + 1] == '\'') i++;
                    else { i++; break; }
                }
                value[k++] = sql[i];
            }
        } else if (!bad) {
            while (i < n && sql[i] != ';') value[k++] = sql[i++];
            while (k && isspace((unsigned char)value[k - 1])) k--;
        }
        value[k] = '\0';
        i = pgtext_skip_space(sql, n, i);
        if (i < n && sql[i] == ';') i = pgtext_skip_space(sql, n, i + 1);
        if (bad || i != n || (!k && !quoted)) {
            send_error_fields(c, "ERROR", "42601", "syntax error: ALTER SYSTEM SET name TO value expected", 0);
            statement_failed(s, c);
            free(value);
            return;
        }
        if (k == 7 && !quoted) {
            char lowered[8];
            for (k = 0; k < 7; k++) lowered[k] = (char)tolower((unsigned char)value[k]);
            lowered[7] = '\0';
            if (!strcmp(lowered, "default")) reset = 1;
        }
    }
    if (which >= 0) {
        if (!server_setting_set(s, (size_t)which, reset ? NULL : value, error)) {
            send_error_fields(c, "ERROR", "22023", error, 0);
            statement_failed(s, c);
            free(value);
            return;
        }
        free(s->saved[which]);
        s->saved[which] = reset ? NULL : copy_text(value, strlen(value));
    }
    free(value);
    if (!save_auto_conf(s, error)) {
        send_error_fields(c, "ERROR", "58030", error, 0);
        statement_failed(s, c);
        return;
    }
    command_complete(c, "ALTER SYSTEM");
}

/* ---- replication: a primary's walsenders, a replica's receiver ----------- */

static void put_int64(buffer_t *b, unsigned long v)
{
    put_int32(b, (long)((v >> 16) >> 16));
    put_int32(b, (long)(v & 0xFFFFFFFFUL));
}

static unsigned long get_int64(const unsigned char *p)
{
    return ((get_int32(p) << 16) << 16) | get_int32(p + 4);
}

static void ready_idle(client_t *c)
{
    size_t at;
    at = begin(&c->held, 'Z');
    put_byte(&c->held, 'I');
    finish(&c->held, at);
}

/* In a transaction block that has not failed (an engine thread ran its
 * statement). */
static void ready_block(client_t *c)
{
    size_t at;
    at = begin(&c->held, 'Z');
    put_byte(&c->held, 'T');
    finish(&c->held, at);
}

static void text_columns(client_t *c, const char *const *names, size_t n)
{
    size_t at, i;
    at = begin(&c->held, 'T');
    put_int16(&c->held, (long)n);
    for (i = 0; i < n; i++) {
        put_string(&c->held, names[i]);
        put_int32(&c->held, 0);
        put_int16(&c->held, 0);
        put_int32(&c->held, 25);
        put_int16(&c->held, -1);
        put_int32(&c->held, -1);
        put_int16(&c->held, 0);
    }
    finish(&c->held, at);
}

static void text_row(client_t *c, const char *const *values, size_t n)
{
    size_t at, i;
    at = begin(&c->held, 'D');
    put_int16(&c->held, (long)n);
    for (i = 0; i < n; i++) {
        if (!values[i]) {
            put_int32(&c->held, -1);
            continue;
        }
        put_int32(&c->held, (long)strlen(values[i]));
        put_bytes(&c->held, values[i], strlen(values[i]));
    }
    finish(&c->held, at);
}

static void free_ring_record(ring_record_t *r)
{
    free(r->bytes);
    r->bytes = NULL;
}

/* The change stream, as the log is synced: into the ring of recent
 * records, the oldest let go past wal_keep_bytes (the newest stays). */
/* The ring emptied (out of memory): its serials stay consecutive, and
 * replicas behind read the archive. */
static void ring_clear(server_t *s)
{
    while (s->ring_count) {
        free_ring_record(&s->ring[s->ring_first++]);
        s->ring_count--;
    }
    s->ring_first = 0;
    s->ring_bytes = 0;
}

/* The senders' end: the last record given out. With the log's sync on
 * its thread, commits after it are written and wait for their sync. */
static unsigned long stream_end(server_t *s)
{
    return s->syncer ? s->stream_synced : db_stream_serial(s->db);
}

static void on_change_record(void *user, const db_stream_record_t *r)
{
    server_t *s;
    ring_record_t *slot;
    s = (server_t *)user;
    if (r->serial > s->stream_synced) s->stream_synced = r->serial;
    engines_feed(s, r);
    if (s->ring_first + s->ring_count == s->ring_capacity) {
        if (s->ring_first && s->ring_first >= s->ring_capacity / 2) {
            memmove(s->ring, s->ring + s->ring_first, s->ring_count * sizeof(ring_record_t));
            s->ring_first = 0;
        } else {
            size_t want;
            ring_record_t *grown;
            want = s->ring_capacity ? s->ring_capacity * 2 : 1024;
            grown = (ring_record_t *)realloc(s->ring, want * sizeof(ring_record_t));
            if (!grown) {
                ring_clear(s);
                return;
            }
            s->ring = grown;
            s->ring_capacity = want;
        }
    }
    slot = &s->ring[s->ring_first + s->ring_count];
    memset(slot, 0, sizeof(*slot));
    slot->kind = r->kind;
    slot->serial = r->serial;
    slot->seconds = r->seconds;
    slot->micros = r->micros;
    if (r->size) {
        slot->bytes = (unsigned char *)malloc(r->size);
        if (!slot->bytes) {
            ring_clear(s);
            return;
        }
        memcpy(slot->bytes, r->bytes, r->size);
        slot->size = r->size;
    }
    s->ring_count++;
    s->ring_bytes += r->size + 64;
    while (s->ring_count > 1 && s->ring_bytes > (size_t)(s->options.wal_keep_bytes > 0 ? s->options.wal_keep_bytes : 0)) {
        ring_record_t *old;
        old = &s->ring[s->ring_first];
        s->ring_bytes -= old->size + 64;
        free_ring_record(old);
        s->ring_first++;
        s->ring_count--;
    }
}

static ring_record_t *ring_find(server_t *s, unsigned long serial)
{
    unsigned long first;
    if (!s->ring_count) return NULL;
    first = s->ring[s->ring_first].serial;
    if (serial < first || serial - first >= s->ring_count) return NULL;
    return &s->ring[s->ring_first + (serial - first)];
}

static void record_frame(client_t *c, int kind, unsigned long serial, unsigned long seconds, unsigned long micros,
                         const unsigned char *bytes, size_t size)
{
    size_t at;
    at = begin(&c->held, 'd');
    put_byte(&c->held, 'w');
    put_int64(&c->held, serial);
    put_int64(&c->held, seconds);
    put_int32(&c->held, (long)micros);
    put_byte(&c->held, kind);
    put_bytes(&c->held, bytes, size);
    finish(&c->held, at);
    c->send_next = serial + 1;
    c->last_send = now_seconds();
}

static void walsender_fails(server_t *s, client_t *c, const char *sqlstate, const char *message);

/* Now as PostgreSQL's timestamps count: microseconds since 2000-01-01,
 * the high and low halves. */
static void put_pg_now(buffer_t *b)
{
    double t, high;
    t = (now_seconds() - 946684800.0) * 1e6;
    if (t < 0) t = 0;
    high = (double)(unsigned long)(t / 4294967296.0);
    put_int32(b, (long)(unsigned long)high);
    put_int32(b, (long)(unsigned long)(t - high * 4294967296.0));
}

/* A commit for a pgoutput consumer: each of its messages in an XLogData
 * frame, at its own LSN: the commit's serial and its place in it from 1;
 * the Commit, the last, at the commit's end, as PostgreSQL writes it. */
static int send_pgoutput(server_t *s, client_t *c, int kind, unsigned long serial, unsigned long seconds,
                         unsigned long micros, const unsigned char *bytes, size_t size)
{
    unsigned char *messages;
    size_t n, i, length, spans;
    unsigned long place, base, last;
    messages = NULL;
    n = 0;
    /* A commit of n spans counts its places from the first of the n - 1
     * empty serials before it (db_logical_spans). */
    spans = kind == 'S' ? db_logical_spans(bytes, size) : 1;
    base = DB_LSN_END(serial - spans);
    last = (unsigned long)spans * (DB_LSN_PLACES + 1UL) - 1UL;
    if (kind == 'S' &&
        db_logical_pgoutput(s->db, c->publication, bytes, size, serial, seconds, micros, &messages, &n) != DB_OK) {
        walsender_fails(s, c, db_last_error(s->db)->sqlstate[0] ? db_last_error(s->db)->sqlstate : "XX000",
                        db_last_error(s->db)->message);
        return 0;
    }
    for (i = 0, place = 0; i + 4 <= n; i += 4 + length) {
        size_t at;
        unsigned long at_place;
        int describes;
        length = (size_t)get_int32(messages + i);
        if (length > n - i - 4) break;
        /* A Relation or Type message rides on the change it describes:
         * PostgreSQL gives it that change's position, so a consumer that
         * reads a commit again (Debezium's restart) sees the same ones. */
        describes = length && (messages[i + 4] == 'R' || messages[i + 4] == 'Y');
        if (!describes) place++;
        at_place = describes ? place + 1 : place;
        if (at_place > last) at_place = last;
        at = begin(&c->held, 'd');
        put_byte(&c->held, 'w');
        put_int64(&c->held, i + 4 + length >= n ? DB_LSN_END(serial) : base + at_place);
        put_int64(&c->held, DB_LSN_END(db_stream_serial(s->db)));
        put_pg_now(&c->held);
        put_bytes(&c->held, messages + i + 4, length);
        finish(&c->held, at);
    }
    if (messages) {
        db_free_bytes(s->db, messages);
        c->last_send = now_seconds();
    }
    c->send_next = serial + 1;
    return 1;
}

/* A record for a walsender: as it is, or for a logical one its
 * publication's changes (kind L), nothing when it has none. 0 when the
 * walsender failed. */
static int send_record(server_t *s, client_t *c, int kind, unsigned long serial, unsigned long seconds,
                       unsigned long micros, const unsigned char *bytes, size_t size)
{
    unsigned char *changes;
    size_t n;
    if (c->pgoutput) return send_pgoutput(s, c, kind, serial, seconds, micros, bytes, size);
    if (!c->logical) {
        /* A background compaction's renumbering ('R') too: the replica
         * applies it (db_stream_apply). */
        record_frame(c, kind, serial, seconds, micros, bytes, size);
        return 1;
    }
    changes = NULL;
    n = 0;
    if (kind == 'S' && db_logical_filter(s->db, c->publication, bytes, size, &changes, &n) != DB_OK) {
        walsender_fails(s, c, db_last_error(s->db)->sqlstate[0] ? db_last_error(s->db)->sqlstate : "XX000",
                        db_last_error(s->db)->message);
        return 0;
    }
    if (changes) {
        record_frame(c, 'L', serial, seconds, micros, changes, n);
        db_free_bytes(s->db, changes);
    } else c->send_next = serial + 1;
    return 1;
}

typedef struct catch_up_state {
    server_t *s;
    client_t *c;
} catch_up_state_t;

/* Catching up from the archive: its records into the replica's frames
 * until the output is full. */
static int catch_up(void *user, const db_stream_record_t *r)
{
    catch_up_state_t *k;
    client_t *c;
    k = (catch_up_state_t *)user;
    c = k->c;
    if (r->serial != c->send_next) return r->serial > c->send_next;
    if (!send_record(k->s, c, r->kind, r->serial, r->seconds, r->micros, r->bytes, r->size)) return 1;
    return c->held.used + c->out.used >= WAL_SEND_LIMIT;
}

static void walsender_fails(server_t *s, client_t *c, const char *sqlstate, const char *message)
{
    (void)s;
    send_error_fields(c, "FATAL", sqlstate, message, 0);
    release_held(c);
    c->walsender = 0;
    c->closing = 1;
}

/* A walsender's next output, as its socket takes it: a base backup's
 * pages, or the records its replica has not been sent. */
static void pump_walsender(server_t *s, client_t *c)
{
    if (c->closing) return;
    if (c->walsender == WAL_BACKUP) {
        unsigned char page[4096];
        if (db_store_generation(s->db) != c->backup_generation) {
            walsender_fails(s, c, "55000", "the store was compacted during the base backup: take it again");
            return;
        }
        while (c->backup_page < c->backup_pages && c->held.used + c->out.used < WAL_SEND_LIMIT) {
            const unsigned char *data;
            size_t at;
            data = page;
            if (c->backup_page + 1 == c->backup_pages) data = c->backup_tail;
            else if (db_store_read(s->db, c->backup_page, page) != DB_OK) {
                walsender_fails(s, c, "58030", "cannot read the store's pages for the base backup");
                return;
            }
            at = begin(&c->held, 'd');
            put_byte(&c->held, 'p');
            put_int32(&c->held, (long)c->backup_page);
            put_bytes(&c->held, data, 4096);
            finish(&c->held, at);
            c->backup_page++;
        }
        if (c->backup_page == c->backup_pages) {
            simple_message(c, 'c');
            command_complete(c, "BASE_BACKUP");
            ready_idle(c);
            c->walsender = 0;
            free(c->backup_tail);
            c->backup_tail = NULL;
        }
        release_held(c);
        return;
    }
    if (c->walsender != WAL_STREAMING) return;
    while (c->held.used + c->out.used < WAL_SEND_LIMIT) {
        ring_record_t *r;
        unsigned long first;
        r = ring_find(s, c->send_next);
        if (r) {
            if (!send_record(s, c, r->kind, r->serial, r->seconds, r->micros, r->bytes, r->size)) return;
            continue;
        }
        first = s->ring_count ? s->ring[s->ring_first].serial : stream_end(s) + 1;
        /* Not written yet, or written and not yet synced: later. */
        if (c->send_next >= first || c->send_next > stream_end(s)) break;
        {
            /* Older than the ring: the history the store keeps for its
             * replication slots, then the archive. */
            unsigned long next, before;
            catch_up_state_t k;
            before = c->send_next;
            k.s = s;
            k.c = c;
            if (db_slot_history_read(s->db, c->send_next, catch_up, &k, &next) == DB_OK && c->send_next != before)
                continue;
            if (c->walsender != WAL_STREAMING) return;
        }
        if (s->options.archive) {
            unsigned long next, before;
            catch_up_state_t k;
            before = c->send_next;
            k.s = s;
            k.c = c;
            if (db_archive_read(s->db, s->options.archive, c->send_next, catch_up, &k, &next) == DB_OK &&
                c->send_next != before)
                continue;
            if (c->walsender != WAL_STREAMING) return;
        }
        {
            char message[200];
            sprintf(message, "requested serial %lu is no longer kept (wal_keep_size, and no --archive holds it): make "
                    "the replica anew", c->send_next);
            walsender_fails(s, c, "58P01", message);
            return;
        }
    }
    {
        double now, quiet;
        int ask;
        now = now_seconds();
        quiet = (now - c->reply_time) * 1000.0;
        if (s->options.sender_timeout_ms > 0 && quiet >= (double)s->options.sender_timeout_ms) {
            /* wal_sender_timeout: the replica is gone. */
            fprintf(stderr, "dsadb: connection %ld: terminating walsender process due to replication timeout\n",
                    c->pid);
            walsender_fails(s, c, "08006", "terminating walsender process due to replication timeout");
            return;
        }
        /* Half the timeout without a word: a keepalive that asks for one. */
        ask = s->options.sender_timeout_ms > 0 && quiet >= (double)s->options.sender_timeout_ms / 2 && !c->pinged;
        /* Failover: a member's reply holds the lease; asked for often. */
        if (s->failover && !c->pgoutput && !c->logical &&
            (now - c->asked_at) * 1000.0 >= (double)s->options.failover_timeout_ms / 8) {
            ask = 1;
            c->asked_at = now;
        }
        if (ask || now - c->last_send >= 10.0) {
            /* A keepalive: the primary's position. */
            size_t at;
            at = begin(&c->held, 'd');
            put_byte(&c->held, 'k');
            put_int64(&c->held, c->pgoutput ? DB_LSN_END(stream_end(s)) : stream_end(s));
            if (c->pgoutput) put_pg_now(&c->held);
            else put_int64(&c->held, (unsigned long)time(NULL));
            put_byte(&c->held, ask);
            finish(&c->held, at);
            c->last_send = now;
            if (ask) c->pinged = 1;
        }
    }
    release_held(c);
}

static void pump_walsenders(server_t *s)
{
    client_t *c;
    /* Streaming connections are on every round's visit list. */
    for (c = s->visit; c; c = c->visit_next)
        if (c->walsender) pump_walsender(s, c);
}

/* A pgoutput consumer's confirmed serial into its slot's row, from the
 * server's own session (not the consumer's transaction); a temporary
 * slot's in memory only. */
static void keep_slot(server_t *s, client_t *c)
{
    c->slot_kept_at = now_seconds();
    if (!c->slot[0] || c->slot_confirmed <= c->slot_kept) return;
    if (!strcmp(c->slot, c->temporary_slot)) {
        c->temporary_serial = c->slot_confirmed;
        c->slot_kept = c->slot_confirmed;
        return;
    }
    if (s->owner && s->owner != c) return;
    if (db_session_use(s->db, NULL) != DB_OK) return;
    if (db_slot_confirm(s->db, c->slot, c->slot_confirmed) == DB_OK) c->slot_kept = c->slot_confirmed;
}

/* A replica's status update: its positions, and the lags they show. */
static void replica_status(server_t *s, client_t *c, const unsigned char *p, size_t n)
{
    unsigned long values[3], *mine[3];
    double *lags[3], now;
    size_t i;
    if (n < 34 || p[0] != 'r') return;
    now = now_seconds();
    values[0] = get_int64(p + 1);
    values[1] = get_int64(p + 9);
    values[2] = get_int64(p + 17);
    /* A pgoutput consumer's are LSNs: the serials they end. */
    if (c->pgoutput)
        for (i = 0; i < 3; i++) values[i] = DB_LSN_SERIAL(values[i]);
    mine[0] = &c->written;
    mine[1] = &c->flushed;
    mine[2] = &c->replayed;
    lags[0] = &c->write_lag;
    lags[1] = &c->flush_lag;
    lags[2] = &c->replay_lag;
    for (i = 0; i < 3; i++) {
        /* A delayed status must not undo progress. Never confirm or
         * prune history beyond the last record this sender emitted. */
        if (values[i] < *mine[i] || values[i] >= c->send_next) continue;
        if (values[i] > *mine[i]) {
            ring_record_t *r;
            r = ring_find(s, values[i]);
            if (r) *lags[i] = now - ((double)r->seconds + (double)r->micros / 1e6);
        } else if (values[i] >= stream_end(s) && now - c->reply_time > 10.0) *lags[i] = -1;
        *mine[i] = values[i];
    }
    c->reply_time = now;
    c->pinged = 0;
    /* A pgoutput consumer's flush confirms its slot. */
    if (c->pgoutput && c->flushed > c->slot_confirmed) {
        c->slot_confirmed = c->flushed;
        if (now - c->slot_kept_at >= 10.0) keep_slot(s, c);
    }
    /* It asks for a reply: a keepalive at once. */
    if (p[33]) c->last_send = 0;
}


/* A word of a replication command: a name (lower case unless in double
 * quotes), into out (size room); where it ends. */
static const char *command_word(const char *p, char *out, size_t room)
{
    size_t k;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    k = 0;
    if (*p == '"') {
        for (p++; *p && !(*p == '"' && p[1] != '"'); p++) {
            if (*p == '"') p++;
            if (k + 1 < room) out[k++] = *p;
        }
        if (*p == '"') p++;
    } else
        for (; *p && (isalnum((unsigned char)*p) || *p == '_' || *p == '/' || *p == '.'); p++)
            if (k + 1 < room) out[k++] = (char)tolower((unsigned char)*p);
    out[k] = '\0';
    return p;
}

/* A slot's serial, whoever holds it: this connection's temporary slot, or
 * the slots' table. 0 when there is no such slot. */
static int slot_serial(server_t *s, client_t *c, const char *name, unsigned long *serial)
{
    char plugin[64];
    if (c->temporary_slot[0] && !strcmp(c->temporary_slot, name)) {
        *serial = c->temporary_serial;
        return 1;
    }
    (void)db_session_use(s->db, NULL);
    return db_slot_find(s->db, name, plugin, serial);
}

/* The connection streaming from a slot, if any. */
static client_t *slot_user(server_t *s, const char *name)
{
    client_t *c;
    for (c = s->clients; c; c = c->next)
        if (c->pgoutput && c->walsender == WAL_STREAMING && !strcmp(c->slot, name)) return c;
    return NULL;
}

/* CREATE_REPLICATION_SLOT name [TEMPORARY] LOGICAL pgoutput [options]:
 * a slot at this serial. USE_SNAPSHOT (or SNAPSHOT 'use') in a
 * transaction that has read nothing takes its snapshot again, now, so
 * that what it reads is what the slot's stream follows. Otherwise, unless
 * NOEXPORT_SNAPSHOT (SNAPSHOT 'nothing'), as PostgreSQL does, the slot's
 * moment is exported: another session's SET TRANSACTION SNAPSHOT reads
 * as of it, until this connection's next command. */
static void create_slot(server_t *s, client_t *c, const char *p)
{
    static const char *const names[4] = { "slot_name", "consistent_point", "snapshot_name", "output_plugin" };
    const char *values[4];
    char name[64], word[64], plugin[64], lsn[40], message[200];
    unsigned long serial;
    int temporary, use, export;
    p = command_word(p, name, sizeof(name));
    p = command_word(p, word, sizeof(word));
    temporary = !strcmp(word, "temporary");
    if (temporary) p = command_word(p, word, sizeof(word));
    if (strcmp(word, "logical")) {
        send_error_fields(c, "ERROR", "0A000", strcmp(word, "physical") ? "CREATE_REPLICATION_SLOT name LOGICAL "
                          "pgoutput" : "physical replication slots are not kept here: a standby follows serials", 0);
        ready_idle(c);
        return;
    }
    p = command_word(p, plugin, sizeof(plugin));
    if (strcmp(plugin, "pgoutput")) {
        sprintf(message, "could not access file \"%.60s\": No such file or directory", plugin);
        send_error_fields(c, "ERROR", "58P01", message, 0);
        ready_idle(c);
        return;
    }
    use = strstr(p, "USE_SNAPSHOT") || strstr(p, "use_snapshot") || strstr(p, "'use'");
    export = !use && !strstr(p, "NOEXPORT_SNAPSHOT") && !strstr(p, "noexport_snapshot") && !strstr(p, "'nothing'");
    if (!db_store_pages(s->db)) {
        send_error_fields(c, "ERROR", "55000", "logical replication needs a live database (--database)", 0);
        ready_idle(c);
        return;
    }
    if (use && c->in_transaction) {
        /* Again from now: the transaction's snapshot and the slot's
         * serial are the same moment. */
        db_stmt_t *again;
        db_status_t status;
        status = db_session_use(s->db, c->session);
        if (status == DB_OK) status = db_prepare(s->db, "ROLLBACK", &again);
        if (status == DB_OK) {
            status = db_execute(again);
            db_finalize(again);
        }
        if (status == DB_OK || status == DB_DONE) status = db_prepare(s->db,
                                                                      "BEGIN READ ONLY ISOLATION LEVEL REPEATABLE READ",
                                                                      &again);
        if (status == DB_OK) {
            status = db_execute(again);
            db_finalize(again);
        }
        /* A transaction's first query takes its snapshot: this one. */
        if (status == DB_OK || status == DB_DONE) status = db_prepare(s->db, "SELECT 1", &again);
        if (status == DB_OK) {
            status = db_execute(again);
            db_finalize(again);
        }
        if (status != DB_OK && status != DB_DONE) {
            send_db_error(s, c, "CREATE_REPLICATION_SLOT");
            ready_idle(c);
            return;
        }
    }
    serial = db_stream_serial(s->db);
    if (temporary) {
        if (c->temporary_slot[0] || slot_serial(s, c, name, &serial)) {
            sprintf(message, "replication slot \"%.63s\" already exists", name);
            send_error_fields(c, "ERROR", "42710", message, 0);
            ready_idle(c);
            return;
        }
        serial = db_stream_serial(s->db);
        sprintf(c->temporary_slot, "%.63s", name);
        c->temporary_serial = serial;
    } else {
        if (db_session_use(s->db, NULL) != DB_OK || db_slot_create(s->db, name, plugin, serial) != DB_OK) {
            send_db_error(s, c, "CREATE_REPLICATION_SLOT");
            ready_idle(c);
            return;
        }
    }
    if (use && c->in_transaction) (void)db_session_use(s->db, c->session);
    c->exported[0] = '\0';
    if (export && db_snapshot_export(s->db, c->exported) != DB_OK) c->exported[0] = '\0';
    sprintf(lsn, "%lX/%lX", (DB_LSN_END(serial) >> 16) >> 16, DB_LSN_END(serial) & 0xFFFFFFFFUL);
    values[0] = name;
    values[1] = lsn;
    values[2] = c->exported[0] ? c->exported : NULL;
    values[3] = plugin;
    text_columns(c, names, 4);
    text_row(c, values, 4);
    command_complete(c, "CREATE_REPLICATION_SLOT");
    ready_idle(c);
}

/* DROP_REPLICATION_SLOT name [WAIT]. */
static void drop_slot(server_t *s, client_t *c, const char *p)
{
    char name[64], message[200];
    client_t *user;
    p = command_word(p, name, sizeof(name));
    user = slot_user(s, name);
    if (user && user != c) {
        sprintf(message, "replication slot \"%.63s\" is active for PID %ld", name, user->pid);
        send_error_fields(c, "ERROR", "55006", message, 0);
    } else if (c->temporary_slot[0] && !strcmp(c->temporary_slot, name)) {
        c->temporary_slot[0] = '\0';
        command_complete(c, "DROP_REPLICATION_SLOT");
    } else if (db_session_use(s->db, NULL) != DB_OK || db_slot_drop(s->db, name) != DB_OK)
        send_db_error(s, c, "DROP_REPLICATION_SLOT");
    else command_complete(c, "DROP_REPLICATION_SLOT");
    ready_idle(c);
}

/* START_REPLICATION SLOT name LOGICAL X/Y [(options)]: pgoutput's
 * messages for publication_names from past the later of X/Y and the
 * slot's serial. */
static void start_pgoutput(server_t *s, client_t *c, const char *name, const char *p)
{
    char lsn[64], message[300], list[512];
    const char *q, *at;
    unsigned long from, kept;
    size_t n, at_byte;
    client_t *user;
    p = command_word(p, lsn, sizeof(lsn));
    from = 0;
    if (strchr(lsn, '/')) {
        /* From the commits that end past X/Y: a place within a commit
         * sends that commit again, as PostgreSQL does. */
        unsigned long high, low;
        high = strtoul(lsn, NULL, 16);
        low = strtoul(strchr(lsn, '/') + 1, NULL, 16);
        from = DB_LSN_SERIAL(((high << 16) << 16) | low);
    }
    if (!slot_serial(s, c, name, &kept)) {
        sprintf(message, "replication slot \"%.63s\" does not exist", name);
        send_error_fields(c, "ERROR", "42704", message, 0);
        ready_idle(c);
        return;
    }
    user = slot_user(s, name);
    if (user && user != c) {
        sprintf(message, "replication slot \"%.63s\" is active for PID %ld", name, user->pid);
        send_error_fields(c, "ERROR", "55006", message, 0);
        ready_idle(c);
        return;
    }
    /* Its options: proto_version 1 to 4 and publication_names, text. */
    at = strstr(p, "proto_version");
    if (at) {
        long version;
        q = strchr(at, '\'');
        version = q ? strtol(q + 1, NULL, 10) : 0;
        if (version < 1 || version > 4) {
            sprintf(message, "client sent proto_version=%ld but server only supports protocol 1 to 4", version);
            send_error_fields(c, "ERROR", "0A000", message, 0);
            ready_idle(c);
            return;
        }
    }
    at = strstr(p, "binary");
    if (at && (q = strchr(at, '\'')) && (q[1] == 't' || q[1] == 'o')) {
        send_error_fields(c, "ERROR", "0A000", "pgoutput's binary format is not sent here: subscribe without binary",
                          0);
        ready_idle(c);
        return;
    }
    list[0] = '\0';
    at = strstr(p, "publication_names");
    q = at ? strchr(at, '\'') : NULL;
    if (q) {
        /* '"a","b"': the names, unquoted, commas between. */
        q++;
        n = 0;
        while (*q && !(*q == '\'' && q[1] != '\'') && n + 2 < sizeof(list)) {
            if (*q == '\'') q++;
            if (*q == '"') {
                for (q++; *q && !(*q == '"' && q[1] != '"') && n + 2 < sizeof(list); q++) {
                    if (*q == '"' || *q == '\'') q++;
                    list[n++] = *q;
                }
                if (*q == '"') q++;
            } else if (*q == ',' || *q == ' ') {
                if (*q == ',' && n) list[n++] = ',';
                q++;
            } else list[n++] = (char)tolower((unsigned char)*q++);
        }
        list[n] = '\0';
    }
    if (!list[0]) {
        send_error_fields(c, "ERROR", "42601", "publication_names parameter missing", 0);
        ready_idle(c);
        return;
    }
    sprintf(c->publication, "%.511s", list);
    sprintf(c->slot, "%.63s", name);
    c->pgoutput = 1;
    c->logical = 0;
    if (from < kept) from = kept;
    if (from > db_stream_serial(s->db)) from = db_stream_serial(s->db);
    c->slot_confirmed = c->slot_kept = from;
    c->slot_kept_at = now_seconds();
    at_byte = begin(&c->held, 'W');
    put_byte(&c->held, 0);
    put_int16(&c->held, 0);
    finish(&c->held, at_byte);
    c->walsender = WAL_STREAMING;
    c->send_next = from + 1;
    c->written = c->flushed = c->replayed = from;
    c->write_lag = c->flush_lag = c->replay_lag = -1;
    c->reply_time = c->last_send = now_seconds();
    if (s->options.verbose)
        fprintf(stderr, "dsadb: connection %ld: pgoutput of %s from slot %s past serial %lu\n", c->pid, list, name,
                from);
    pump_walsender(s, c);
}

static int failover_command(server_t *s, client_t *c, const char *word, const char *rest);

/* IDENTIFY_SYSTEM, BASE_BACKUP and START_REPLICATION on a replication
 * connection; 0 for anything else, which runs as SQL. */
static int replication_command(server_t *s, client_t *c, const char *sql)
{
    char word[32], lsn[40], serial_text[32], pages_text[32];
    const char *p;
    size_t k;
    p = sql;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    for (k = 0; k < sizeof(word) - 1 && (isalpha((unsigned char)*p) || *p == '_'); p++)
        word[k++] = (char)toupper((unsigned char)*p);
    word[k] = '\0';
    if (c->exported[0]) {
        db_snapshot_unexport(s->db, c->exported);
        c->exported[0] = '\0';
    }
    if (!strncmp(word, "FAILOVER_", 9)) return failover_command(s, c, word, p);
    if (!strcmp(word, "IDENTIFY_SYSTEM")) {
        /* PostgreSQL's columns, and the history's ancestors (its
         * timeline: one more than they are). */
        static const char *const names[5] = { "systemid", "timeline", "xlogpos", "dbname", "history" };
        const char *values[5], *h;
        char timeline[24];
        unsigned long serial, count;
        serial = DB_LSN_END(db_stream_serial(s->db));
        sprintf(lsn, "%lX/%lX", (serial >> 16) >> 16, serial & 0xFFFFFFFFUL);
        values[0] = db_identity(s->db);
        for (count = 1, h = db_identity_history(s->db); *h; h++) count += *h == ':';
        sprintf(timeline, "%lu", count);
        values[1] = timeline;
        values[2] = lsn;
        /* A database's replication connection names it (pg_recvlogical
         * asks): the one database, as pg_stat_database names it. */
        values[3] = c->replication == 2 ? "dsadb" : NULL;
        values[4] = db_identity_history(s->db);
        text_columns(c, names, 5);
        text_row(c, values, 5);
        command_complete(c, "IDENTIFY_SYSTEM");
        ready_idle(c);
        return 1;
    }
    if (!strcmp(word, "BASE_BACKUP")) {
        /* BASE_BACKUP [INCREMENTAL instance page check kept]: a refresh
         * of a base backup taken from this store's instance, its label's
         * last page, and the last 4 bytes (hexadecimal) of its page 0 and
         * of the page before that last one: the pages from that one on,
         * when this store is still that instance and both pages end
         * alike here; else all of them. "first" says which. */
        static const char *const names[6] = { "identity", "serial", "pages", "history", "first", "instance" };
        const char *values[6];
        char since[17], check[9], kept[9], first_text[32];
        unsigned long since_page, first;
        size_t at;
        unsigned long serial;
        since[0] = check[0] = kept[0] = '\0';
        since_page = 0;
        while (*p == ' ') p++;
        if (!strncmp(p, "INCREMENTAL ", 12)) {
            const char *q;
            char *end;
            q = p + 12;
            while (*q == ' ') q++;
            for (k = 0; k < 16 && isxdigit((unsigned char)q[k]); k++) since[k] = (char)tolower((unsigned char)q[k]);
            since[k] = '\0';
            q += k;
            since_page = strtoul(q, &end, 10);
            q = end;
            while (*q == ' ') q++;
            for (k = 0; k < 8 && isxdigit((unsigned char)q[k]); k++) check[k] = (char)tolower((unsigned char)q[k]);
            check[k] = '\0';
            q += k;
            while (*q == ' ') q++;
            for (k = 0; k < 8 && isxdigit((unsigned char)q[k]); k++) kept[k] = (char)tolower((unsigned char)q[k]);
            kept[k] = '\0';
            if (strlen(since) != 16 || strlen(check) != 8 || strlen(kept) != 8 || end == p + 12) {
                send_error_fields(c, "ERROR", "42601", "BASE_BACKUP INCREMENTAL needs an instance, a page and two "
                                  "checks", 0);
                ready_idle(c);
                return 1;
            }
        }
        (void)db_session_use(s->db, NULL);
        if (db_sync(s->db) != DB_OK || !db_store_pages(s->db)) {
            send_error_fields(c, "ERROR", "55000", db_store_pages(s->db) ? "cannot sync the store for a base backup" :
                              "a base backup needs a live database (--database)", 0);
            ready_idle(c);
            return 1;
        }
        c->backup_pages = db_store_pages(s->db);
        c->backup_generation = db_store_generation(s->db);
        serial = db_stream_serial(s->db);
        c->backup_tail = (unsigned char *)malloc(4096);
        if (!c->backup_tail || db_store_read(s->db, c->backup_pages - 1, c->backup_tail) != DB_OK) {
            free(c->backup_tail);
            c->backup_tail = NULL;
            send_error_fields(c, "ERROR", "58030", "cannot read the store for a base backup", 0);
            ready_idle(c);
            return 1;
        }
        first = 0;
        if (since[0] && since_page && !strcmp(since, db_store_instance(s->db)) && since_page < c->backup_pages) {
            unsigned char head[4096];
            char ends[9];
            if (db_store_read(s->db, 0, head) == DB_OK) {
                sprintf(ends, "%02x%02x%02x%02x", head[4092], head[4093], head[4094], head[4095]);
                if (!strcmp(ends, check) && db_store_read(s->db, since_page - 1, head) == DB_OK) {
                    sprintf(ends, "%02x%02x%02x%02x", head[4092], head[4093], head[4094], head[4095]);
                    if (!strcmp(ends, kept)) first = since_page;
                }
            }
        }
        sprintf(serial_text, "%lu", serial);
        sprintf(pages_text, "%lu", c->backup_pages);
        sprintf(first_text, "%lu", first);
        values[0] = db_identity(s->db);
        values[1] = serial_text;
        values[2] = pages_text;
        values[3] = db_identity_history(s->db);
        values[4] = first_text;
        values[5] = db_store_instance(s->db);
        text_columns(c, names, 6);
        text_row(c, values, 6);
        at = begin(&c->held, 'H');
        put_byte(&c->held, 0);
        put_int16(&c->held, 0);
        finish(&c->held, at);
        c->walsender = WAL_BACKUP;
        /* The pages it copies: no background compaction while it runs. */
        db_set_stream_renumbering(s->db, 0);
        c->backup_page = first;
        if (s->options.verbose)
            fprintf(stderr, "dsadb: connection %ld: base backup of %lu pages at serial %lu (from page %lu)\n", c->pid,
                    c->backup_pages, serial, first);
        pump_walsender(s, c);
        return 1;
    }
    if (!strcmp(word, "CREATE_REPLICATION_SLOT")) {
        create_slot(s, c, p);
        return 1;
    }
    if (!strcmp(word, "DROP_REPLICATION_SLOT")) {
        drop_slot(s, c, p);
        return 1;
    }
    if (!strcmp(word, "START_REPLICATION")) {
        /* START_REPLICATION SERIAL n, or PostgreSQL's [SLOT s] [PHYSICAL] X/Y;
         * START_REPLICATION LOGICAL publication SERIAL n: its changes
         * (logical.c), a first copy of its tables for serial 0;
         * START_REPLICATION SLOT s LOGICAL X/Y (options): pgoutput's. */
        const char *last, *q;
        unsigned long from;
        size_t at;
        while (*p == ' ') p++;
        if (!strncmp(p, "SLOT ", 5)) {
            char name[64], kind[16];
            q = command_word(p + 5, name, sizeof(name));
            q = command_word(q, kind, sizeof(kind));
            if (!strcmp(kind, "logical")) {
                start_pgoutput(s, c, name, q);
                return 1;
            }
        }
        if (!strncmp(p, "LOGICAL ", 8)) {
            char name[256];
            unsigned char *copy;
            size_t n, k;
            q = p + 8;
            while (*q == ' ') q++;
            for (k = 0; k < sizeof(name) - 1 && *q && *q != ' '; q++) name[k++] = *q;
            name[k] = '\0';
            while (*q == ' ') q++;
            if (!k || strncmp(q, "SERIAL ", 7)) {
                send_error_fields(c, "ERROR", "42601", "START_REPLICATION LOGICAL publication SERIAL n", 0);
                ready_idle(c);
                return 1;
            }
            from = strtoul(q + 7, NULL, 10);
            copy = NULL;
            n = 0;
            (void)db_session_use(s->db, NULL);
            if (from == 0 && db_logical_snapshot(s->db, name, &copy, &n) != DB_OK) {
                send_db_error(s, c, "START_REPLICATION");
                ready_idle(c);
                return 1;
            }
            if (from > db_stream_serial(s->db) + 1) from = db_stream_serial(s->db) + 1;
            at = begin(&c->held, 'W');
            put_byte(&c->held, 0);
            put_int16(&c->held, 0);
            finish(&c->held, at);
            c->logical = 1;
            sprintf(c->publication, "%.255s", name);
            c->walsender = WAL_STREAMING;
            c->send_next = from ? from : stream_end(s) + 1;
            c->written = c->flushed = c->replayed = c->send_next - 1;
            c->write_lag = c->flush_lag = c->replay_lag = -1;
            c->reply_time = c->last_send = now_seconds();
            if (copy) {
                /* The tables as they stand at the serial reached: kind C. */
                unsigned long seconds, micros;
                double t;
                t = now_seconds();
                seconds = (unsigned long)t;
                micros = (unsigned long)((t - (double)seconds) * 1e6);
                record_frame(c, 'C', db_stream_serial(s->db), seconds, micros, copy, n);
                db_free_bytes(s->db, copy);
            }
            if (s->options.verbose)
                fprintf(stderr, "dsadb: connection %ld: logical streaming of %s from serial %lu\n", c->pid, name,
                        c->send_next);
            pump_walsender(s, c);
            return 1;
        }
        last = NULL;
        for (q = p; *q; q++)
            if ((q == p || q[-1] == ' ') && *q != ' ') last = q;
        if (!last) {
            send_error_fields(c, "ERROR", "42601", "START_REPLICATION needs a starting serial", 0);
            ready_idle(c);
            return 1;
        }
        if (strchr(last, '/')) {
            /* An LSN: the first serial past what ends before it. */
            unsigned long high, low;
            high = strtoul(last, NULL, 16);
            low = strtoul(strchr(last, '/') + 1, NULL, 16);
            from = (((high << 16) << 16) | low) >> DB_LSN_SHIFT;
        } else from = strtoul(last, NULL, 10);
        if (from == 0) from = 1;
        if (from > db_stream_serial(s->db) + 1) {
            char message[160];
            sprintf(message, "requested starting serial %lu is ahead of this server's history (%lu)", from,
                    db_stream_serial(s->db));
            send_error_fields(c, "ERROR", "55000", message, 0);
            ready_idle(c);
            return 1;
        }
        at = begin(&c->held, 'W');
        put_byte(&c->held, 0);
        put_int16(&c->held, 0);
        finish(&c->held, at);
        c->walsender = WAL_STREAMING;
        c->send_next = from;
        c->written = c->flushed = c->replayed = from - 1;
        c->write_lag = c->flush_lag = c->replay_lag = -1;
        c->reply_time = c->last_send = now_seconds();
        if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: streaming from serial %lu\n", c->pid, from);
        pump_walsender(s, c);
        return 1;
    }
    return 0;
}

/* pg_stat_replication's rows (walsenders) and pg_stat_wal_receiver's (a replica's). */
static unsigned long replica_flushed(server_t *s);

static int replication_rows(void *user, size_t index, db_replication_t *out)
{
    server_t *s;
    client_t *c;
    size_t k;
    static char conninfo[512];
    s = (server_t *)user;
    k = 0;
    memset(out, 0, sizeof(*out));
    for (c = s->clients; c; c = c->next) {
        if (!c->walsender) continue;
        if (k++ != index) continue;
        out->pid = c->pid;
        out->user = c->role[0] ? c->role : c->user;
        out->application = c->application;
        if (!c->local && c->addr[0]) {
            out->client_addr = c->addr;
            out->client_port = c->port;
        } else out->client_port = -1;
        out->backend_start = c->backend_start;
        out->state = c->walsender == WAL_BACKUP ? "backup" :
                     c->send_next <= stream_end(s) ? "catchup" : "streaming";
        out->sent = c->send_next ? c->send_next - 1 : 0;
        out->written = c->written;
        out->flushed = c->flushed;
        out->replayed = c->replayed;
        out->write_lag = c->write_lag;
        out->flush_lag = c->flush_lag;
        out->replay_lag = c->replay_lag;
        out->reply_time = c->reply_time;
        out->sync_state = sync_state(s, c, &out->sync_priority);
        if (c->pgoutput && c->slot[0]) out->slot = c->slot;
        return 1;
    }
    if (s->replica && k == index) {
        out->receiver = 1;
        out->state = s->upstream ? (upstream_streaming(s->upstream) ? "streaming" : "starting") : "waiting";
        out->sent = s->upstream ? upstream_received(s->upstream) : db_stream_serial(s->db);
        out->flushed = replica_flushed(s);
        out->written = out->sent > out->flushed ? out->sent : out->flushed;
        out->replayed = db_stream_serial(s->db);
        out->backend_start = s->upstream_since;
        out->reply_time = s->upstream ? upstream_last_receipt(s->upstream) : 0;
        out->sender_host = s->primary.host;
        out->sender_port = s->primary.port;
        upstream_describe(&s->primary, conninfo, sizeof(conninfo));
        out->conninfo = conninfo;
        return 1;
    }
    return 0;
}

/* A replica's records from its primary, kept until applied; past 64 MiB
 * the reading waits for the applying. */
static int queue_record(server_t *s, const db_stream_record_t *r)
{
    ring_record_t *slot;
    if (s->queue_count == s->queue_capacity) {
        size_t want;
        ring_record_t *grown;
        want = s->queue_capacity ? s->queue_capacity * 2 : 256;
        grown = (ring_record_t *)realloc(s->queue, want * sizeof(ring_record_t));
        if (!grown) return 1;
        s->queue = grown;
        s->queue_capacity = want;
    }
    slot = &s->queue[s->queue_count];
    memset(slot, 0, sizeof(*slot));
    slot->kind = r->kind;
    slot->serial = r->serial;
    slot->seconds = r->seconds;
    slot->micros = r->micros;
    if (r->size) {
        slot->bytes = (unsigned char *)malloc(r->size);
        if (!slot->bytes) return 1;
        memcpy(slot->bytes, r->bytes, r->size);
        slot->size = r->size;
    }
    s->queue_count++;
    s->queue_bytes += r->size;
    return s->queue_bytes > 64UL * 1024UL * 1024UL;
}

static void clear_queue(server_t *s)
{
    size_t i;
    for (i = 0; i < s->queue_count; i++) free_ring_record(&s->queue[i]);
    s->queue_count = 0;
    s->queue_bytes = 0;
}

/* Received again from the log at start, waiting to be applied. */
static int requeue_record(void *user, const db_stream_record_t *r)
{
    server_t *s;
    s = (server_t *)user;
    if (r->serial > db_stream_serial(s->db)) (void)queue_record(s, r);
    return 0;
}

static int same_record(const ring_record_t *a, const db_stream_record_t *r)
{
    return a->serial == r->serial && a->kind == r->kind && a->size == r->size &&
           (!r->size || !memcmp(a->bytes, r->bytes, r->size));
}

/* A record from the primary: queued, and written to the standby's own
 * log. One received already (the primary sends again from what was
 * applied) is passed over; one that differs from it begins another
 * history from there, which replaces what was received from it on. */
static int enqueue_record(void *user, const db_stream_record_t *r)
{
    server_t *s;
    s = (server_t *)user;
    if (r->serial <= db_stream_serial(s->db)) return 0;
    if (s->queue_count && r->serial <= s->queue[s->queue_count - 1].serial) {
        size_t at, i;
        at = r->serial >= s->queue[0].serial ? (size_t)(r->serial - s->queue[0].serial) : s->queue_count;
        if (at < s->queue_count && same_record(&s->queue[at], r)) return 0;
        for (i = at < s->queue_count ? at : 0; i < s->queue_count; i++) {
            s->queue_bytes -= s->queue[i].size;
            free_ring_record(&s->queue[i]);
        }
        s->queue_count = at < s->queue_count ? at : 0;
        if (db_receiving(s->db)) {
            db_stream_record_t kept;
            (void)db_received_restart(s->db, db_stream_serial(s->db));
            for (i = 0; i < s->queue_count; i++) {
                kept.kind = s->queue[i].kind;
                kept.serial = s->queue[i].serial;
                kept.seconds = s->queue[i].seconds;
                kept.micros = s->queue[i].micros;
                kept.bytes = s->queue[i].bytes;
                kept.size = s->queue[i].size;
                (void)db_received_append(s->db, &kept);
            }
            s->received_synced = db_stream_serial(s->db);
        }
    }
    if (db_receiving(s->db)) {
        if (db_received_append(s->db, r) != DB_OK) return 1;
        s->received_dirty = 1;
    }
    return queue_record(s, r);
}

/* The flush position a replica confirms: its log's synced records, else
 * what it applied. */
static unsigned long replica_flushed(server_t *s)
{
    unsigned long applied;
    applied = db_stream_serial(s->db);
    return db_receiving(s->db) && s->received_synced > applied ? s->received_synced : applied;
}

static void replica_disconnect(server_t *s, const char *why)
{
    if (why && strcmp(why, s->upstream_error)) {
        fprintf(stderr, "dsadb: replication: %s\n", why);
        strncpy(s->upstream_error, why, sizeof(s->upstream_error) - 1);
    }
    upstream_close(s->upstream);
    s->upstream = NULL;
    /* The records received stay queued (and in the standby's log): the
     * primary sends again from what was applied, past what it had. */
    s->upstream_retry = time(NULL) + 2;
}

static void replica_connect(server_t *s)
{
    char error[256];
    if (!s->replica || s->upstream || s->apply_broken || s->promoting || db_promote_requested(s->db) ||
        time(NULL) < s->upstream_retry || !s->primary.host[0])
        return;
    s->upstream = upstream_start(&s->primary, db_stream_serial(s->db) + 1, db_identity(s->db), error, sizeof(error));
    if (!s->upstream) {
        replica_disconnect(s, error);
        return;
    }
    s->upstream_since = now_seconds();
}

/* Received records applied once no transaction of this server's clients
 * is open; one that stays open past max_standby_streaming_delay ends, as
 * PostgreSQL's standby ends queries that conflict with recovery. */
/* The queue's first n records, applied, go. */
static void dequeue(server_t *s, size_t n)
{
    size_t i;
    if (n >= s->queue_count) {
        clear_queue(s);
        return;
    }
    for (i = 0; i < n; i++) {
        s->queue_bytes -= s->queue[i].size;
        free_ring_record(&s->queue[i]);
    }
    memmove(s->queue, s->queue + n, (s->queue_count - n) * sizeof(*s->queue));
    s->queue_count -= n;
}

/* A queued record's age has reached recovery_min_apply_delay. */
static int apply_due(const server_t *s, const ring_record_t *r, double now)
{
    return s->promoting || s->options.apply_delay_ms <= 0 ||
           (double)r->seconds + (double)r->micros / 1e6 + (double)s->options.apply_delay_ms / 1000.0 <= now;
}

/* Milliseconds until the queue's first record may be applied: 0 now, -1
 * never yet (none queued, or replay paused; promotion waits for neither
 * the pause nor the delay). */
static double apply_wait(const server_t *s)
{
    double left;
    if (!s->queue_count) return -1;
    if (s->promoting) return 0;
    if (db_replay_paused(s->db)) return -1;
    if (s->options.apply_delay_ms <= 0) return 0;
    left = (double)s->queue[0].seconds + (double)s->queue[0].micros / 1e6 + (double)s->options.apply_delay_ms / 1000.0 -
           now_seconds();
    return left <= 0 ? 0 : left * 1000.0;
}

static void replica_apply(server_t *s)
{
    client_t *c;
    size_t i;
    int blocked;
    double now;
    if (apply_wait(s) != 0) {
        s->apply_blocked_since = 0;
        return;
    }
    blocked = s->owner != NULL;
    for (c = s->clients; c && !blocked; c = c->next) blocked = c->in_transaction && !c->closing;
    if (blocked) {
        double now;
        now = now_seconds();
        if (!s->apply_blocked_since) s->apply_blocked_since = now;
        else if (s->options.standby_delay_ms >= 0 &&
                 (now - s->apply_blocked_since) * 1000.0 >= (double)s->options.standby_delay_ms)
            for (c = s->clients; c; c = c->next)
                if ((c->in_transaction || s->owner == c) && !c->closing) {
                    send_error_fields(c, "FATAL", "40001", "terminating connection due to conflict with recovery", 0);
                    db_note_event(s->db, DB_EVENT_CONFLICT);
                    c->closing = 1;
                    visit_client(s, c);
                }
        return;
    }
    s->apply_blocked_since = 0;
    (void)db_session_use(s->db, NULL);
    now = now_seconds();
    for (i = 0; i < s->queue_count && apply_due(s, &s->queue[i], now); i++) {
        db_stream_record_t r;
        r.kind = s->queue[i].kind;
        r.serial = s->queue[i].serial;
        r.seconds = s->queue[i].seconds;
        r.micros = s->queue[i].micros;
        r.bytes = s->queue[i].bytes;
        r.size = s->queue[i].size;
        if (db_stream_apply(s->db, &r) != DB_OK) {
            char message[256];
            sprintf(message, "stopped: applying serial %lu failed: %.180s", r.serial, db_last_error(s->db)->message);
            s->apply_broken = 1;
            replica_disconnect(s, message);
            return;
        }
    }
    dequeue(s, i);
    if (i) db_received_prune(s->db, db_stream_serial(s->db));
}

/* Every walsender ends: its replica connects again, and follows this
 * server's new history (a promotion, or its own upstream's). */
static void end_walsenders(server_t *s, const char *why)
{
    client_t *c;
    for (c = s->clients; c; c = c->next)
        if (c->walsender) {
            walsender_fails(s, c, "57P01", why);
            visit_client(s, c);
        }
}

/* The upstream's history began from this replica's: it takes that
 * identity and history, and archives into that history's directory. */
static void follow_history(server_t *s, const char *identity, const char *history)
{
    if (db_adopt_identity(s->db, identity) != DB_OK || db_adopt_history(s->db, history) != DB_OK) {
        char message[256];
        sprintf(message, "cannot follow the primary's history: %.200s", db_last_error(s->db)->message);
        replica_disconnect(s, message);
        return;
    }
    fprintf(stderr, "dsadb: replication: following the primary's history %s from serial %lu\n", identity,
            db_stream_serial(s->db));
    if (s->options.archive && db_set_archive(s->db, s->options.archive) != DB_OK)
        fprintf(stderr, "dsadb: archiving the new history: %s\n", db_last_error(s->db)->message);
    end_walsenders(s, "terminating walsender process to force cascaded standby to update timeline and reconnect");
}

/* pg_promote: the replica stops following its primary and takes writes,
 * its history a new one (another identity, so the old primary's replicas
 * and archive are not mixed with it). */
/* ---- logical replication's subscriptions (logical.c) --------------------- */

typedef struct sub_record {
    int kind;
    unsigned long serial;
    unsigned char *bytes;
    size_t size;
    struct sub_record *next;
} sub_record_t;

typedef struct subscriber {
    char name[256], conninfo[1024], publication[256];
    int copy, seen;
    unsigned long serial;            /* The last serial applied. */
    upstream_t *up;
    db_session_t *session;
    sub_record_t *head, *tail;
    double retry_at;
    char error[256];
    struct subscriber *next;
} subscriber_t;

static void subscriber_drop_queue(subscriber_t *w)
{
    sub_record_t *r;
    while ((r = w->head) != NULL) {
        w->head = r->next;
        free(r->bytes);
        free(r);
    }
    w->tail = NULL;
}

static void subscriber_stop(subscriber_t *w, const char *why)
{
    if (w->up) upstream_close(w->up);
    w->up = NULL;
    subscriber_drop_queue(w);
    if (why) {
        sprintf(w->error, "%.255s", why);
        fprintf(stderr, "dsadb: subscription \"%s\": %s\n", w->name, why);
    }
    w->retry_at = now_seconds() + 5.0;
}

static void subscriber_free(server_t *s, subscriber_t *w)
{
    subscriber_stop(w, NULL);
    if (w->session) db_session_free(s->db, w->session);
    free(w);
}

typedef struct sub_list {
    server_t *s;
} sub_list_t;

static void subscription_seen(void *user, const db_subscription_t *sub)
{
    server_t *s;
    subscriber_t *w;
    s = ((sub_list_t *)user)->s;
    for (w = s->subscribers; w && strcmp(w->name, sub->name); w = w->next) continue;
    if (w && (!sub->enabled || strcmp(w->conninfo, sub->conninfo) || strcmp(w->publication, sub->publication))) {
        /* Disabled or changed: stopped, then started anew below. */
        subscriber_stop(w, NULL);
        w->retry_at = 0;
        sprintf(w->conninfo, "%.1023s", sub->conninfo);
        sprintf(w->publication, "%.255s", sub->publication);
        w->copy = sub->copy;
        w->serial = sub->serial;
    }
    if (!w) {
        w = (subscriber_t *)calloc(1, sizeof(*w));
        if (!w) return;
        sprintf(w->name, "%.255s", sub->name);
        sprintf(w->conninfo, "%.1023s", sub->conninfo);
        sprintf(w->publication, "%.255s", sub->publication);
        w->copy = sub->copy;
        w->serial = sub->serial;
        if (db_session_new(s->db, &w->session) != DB_OK) {
            free(w);
            return;
        }
        w->next = s->subscribers;
        s->subscribers = w;
    }
    w->seen = sub->enabled ? 1 : 2;
}

/* The subscriptions as the catalog has them now. */
static void subscribers_sync(server_t *s)
{
    sub_list_t list;
    subscriber_t **at, *w;
    if (s->replica || (s->subscribers_loaded && s->subscribers_serial == db_subscriptions_serial(s->db))) return;
    for (w = s->subscribers; w; w = w->next) w->seen = 0;
    list.s = s;
    (void)db_session_use(s->db, NULL);
    if (db_subscriptions(s->db, subscription_seen, &list) != DB_OK) return;
    s->subscribers_loaded = 1;
    s->subscribers_serial = db_subscriptions_serial(s->db);
    for (at = &s->subscribers; *at; ) {
        w = *at;
        if (w->seen != 1) {
            /* Dropped or disabled. */
            *at = w->next;
            subscriber_free(s, w);
        } else at = &w->next;
    }
}

static int subscriber_enqueue(void *user, const db_stream_record_t *r)
{
    subscriber_t *w;
    sub_record_t *q;
    w = (subscriber_t *)user;
    q = (sub_record_t *)calloc(1, sizeof(*q));
    if (!q) return 1;
    q->kind = r->kind;
    q->serial = r->serial;
    q->size = r->size;
    q->bytes = (unsigned char *)malloc(r->size ? r->size : 1);
    if (!q->bytes) {
        free(q);
        return 1;
    }
    if (r->size) memcpy(q->bytes, r->bytes, r->size);
    if (w->tail) w->tail->next = q;
    else w->head = q;
    w->tail = q;
    return 0;
}

/* Each subscription: connected (again after a failure, five seconds on),
 * read, and what it received applied, a record a transaction, when no
 * connection holds the database. */
static void subscribers_run(server_t *s)
{
    subscriber_t *w;
    char error[256];
    for (w = s->subscribers; w; w = w->next) {
        if (!w->up && now_seconds() >= w->retry_at) {
            upstream_conninfo_t ci;
            if (!upstream_parse(w->conninfo, &ci, error, sizeof(error))) subscriber_stop(w, error);
            else {
                w->up = upstream_start_logical(&ci, w->publication, w->copy ? 0 : w->serial + 1, error, sizeof(error));
                if (!w->up) subscriber_stop(w, error);
            }
        }
        if (w->up && (!upstream_alive(w->up, s->options.receiver_timeout_ms, error, sizeof(error)) ||
                      !upstream_step(w->up, subscriber_enqueue, w, error, sizeof(error))))
            subscriber_stop(w, error);
        while (w->head && !s->owner) {
            sub_record_t *r;
            db_status_t status;
            r = w->head;
            if (r->kind == 'L' || r->kind == 'C') {
                if (db_session_use(s->db, w->session) != DB_OK) break;
                status = db_logical_apply(s->db, w->name, r->serial, r->kind == 'C', r->bytes, r->size);
                if (status == DB_BUSY) break;
                if (status != DB_OK) {
                    char why[256];
                    sprintf(why, "%.200s", db_last_error(s->db)->message);
                    subscriber_stop(w, why);
                    break;
                }
                if (r->kind == 'C') w->copy = 0;
                w->error[0] = '\0';
            }
            w->serial = r->serial;
            if (w->up) upstream_feedback(w->up, w->serial, w->serial, w->serial);
            w->head = r->next;
            if (!w->head) w->tail = NULL;
            free(r->bytes);
            free(r);
        }
    }
}

static void promote(server_t *s)
{
    client_t *c;
    if (s->replica) {
        /* What was received is applied first, at once (no delay, no
         * pause); a transaction in the way holds it back as it would
         * any change (max_standby_streaming_delay). */
        if (s->upstream) {
            upstream_close(s->upstream);
            s->upstream = NULL;
        }
        s->promoting = 1;
        if (!s->apply_broken) replica_apply(s);
        if (s->queue_count && !s->apply_broken) return;
        clear_queue(s);
        db_received_close(s->db, 1);
        s->promoting = 0;
        s->replica = 0;
    }
    /* Drivers learn it at once (libpq's target_session_attrs). */
    for (c = s->clients; c; c = c->next)
        if (!c->startup && !c->auth && !c->login_pending && !c->replication) {
            parameter_status(c, "in_hot_standby", "off");
            parameter_status(c, "default_transaction_read_only", "off");
            visit_client(s, c);
        }
    if (!db_is_standby(s->db) || (!s->options.replica_of && !s->failover)) {
        db_set_standby(s->db, 0);
        return;
    }
    db_set_standby(s->db, 0);
    if (db_identity_renew(s->db) != DB_OK)
        fprintf(stderr, "dsadb: promotion: %s\n", db_last_error(s->db)->message);
    fprintf(stderr, "dsadb: promoted at serial %lu: this server is a primary now\n", db_stream_serial(s->db));
    end_walsenders(s, "terminating walsender process to force cascaded standby to update timeline and reconnect");
    if (s->options.archive && db_set_archive(s->db, s->options.archive) != DB_OK)
        fprintf(stderr, "dsadb: archiving after the promotion: %s\n", db_last_error(s->db)->message);
}


/* ---- automatic failover (failover.c) -------------------------------------- */

static double fo_seconds(const server_t *s)
{
    return (double)s->options.failover_timeout_ms / 1000.0;
}

/* A question to another member waits a fifth of the timeout at most. */
static long fo_ask_ms(const server_t *s)
{
    long ms;
    ms = s->options.failover_timeout_ms / 5;
    return ms < 50 ? 50 : ms > 1000 ? 1000 : ms;
}

static void fo_save(server_t *s)
{
    char error[256];
    if (!failover_save(s->options.directory, &s->fo, error, sizeof(error)))
        fprintf(stderr, "dsadb: failover: %s\n", error);
}

static const char *fo_name(const server_t *s)
{
    return s->options.name;
}

/* When a replica stands next: the timeout past from, and up to half
 * again at random, so that two seldom stand at once. */
static void fo_stand_later(server_t *s, double from)
{
    s->stand_at = from + fo_seconds(s) * (1.0 + (double)rand() / (double)RAND_MAX / 2.0);
}

/* How far this member's history goes: what it applied or holds received. */
static unsigned long fo_serial(const server_t *s)
{
    unsigned long serial;
    serial = db_stream_serial(s->db);
    if (s->queue_count && s->queue[s->queue_count - 1].serial > serial) serial = s->queue[s->queue_count - 1].serial;
    return serial;
}

/* A primary's commits wait for a quorum of the other members, so that a
 * commit it reports is held by a majority. */
static void fo_quorum(server_t *s)
{
    char text[1200], error[256];
    size_t n;
    int i, first;
    n = (size_t)sprintf(text, "ANY %d (", failover_majority(&s->options) - 1);
    for (i = 0, first = 1; i < s->options.member_count; i++) {
        if (i == s->self) continue;
        n += (size_t)sprintf(text + n, "%s%.60s", first ? "" : ", ", s->options.member_names[i]);
        first = 0;
    }
    strcpy(text + n, ")");
    if (!server_setting_set(s, 0, text, error)) fprintf(stderr, "dsadb: failover: %s\n", error);
}

/* Another member leads a later term: this primary stops (db_serve
 * answers DB_SERVE_SUPERSEDED); started again, it follows that one. */
static void fo_superseded(server_t *s, unsigned long term, const char *leader)
{
    s->fo.term = term;
    sprintf(s->fo.leader, "%.63s", leader);
    s->fo.voted[0] = '\0';
    fo_save(s);
    db_set_fenced(s->db, 1);
    s->superseded = 1;
    fprintf(stderr, "dsadb: failover: %s leads term %lu: this server stops; started again it follows %s\n", leader,
            term, leader);
}

/* A replica follows member i, the leader of term (its own term is kept
 * when later: a candidacy that failed while the leader held its
 * majority). */
static void fo_follow(server_t *s, int i, unsigned long term)
{
    upstream_conninfo_t ci;
    char error[256];
    if (term > s->fo.term) {
        s->fo.voted[0] = '\0';
        s->fo.term = term;
    }
    sprintf(s->fo.leader, "%.63s", s->options.member_names[i]);
    fo_save(s);
    s->heard_at = now_seconds();
    fo_stand_later(s, s->heard_at);
    if (!failover_conninfo(&s->options, i, &ci, error, sizeof(error))) {
        fprintf(stderr, "dsadb: failover: member %s: %s\n", s->options.member_names[i], error);
        return;
    }
    if (!strcmp(ci.host, s->primary.host) && ci.port == s->primary.port && s->upstream) return;
    fprintf(stderr, "dsadb: failover: following %s, the leader of term %lu\n", s->options.member_names[i], term);
    s->primary = ci;
    if (s->upstream) replica_disconnect(s, NULL);
    s->upstream_retry = 0;
    s->upstream_error[0] = '\0';
}

/* This member leads its term: its history, its quorum, fenced until the
 * members answer it, and they are told. */
static void fo_lead(server_t *s, int announce)
{
    int i;
    sprintf(s->fo.leader, "%.63s", fo_name(s));
    s->fo.history_term = s->fo.term;
    fo_save(s);
    fo_quorum(s);
    db_set_fenced(s->db, 1);
    s->fenced_check_at = now_seconds() + fo_seconds(s);
    fprintf(stderr, "dsadb: failover: %s leads term %lu\n", fo_name(s), s->fo.term);
    for (i = 0; announce && i < s->options.member_count; i++)
        if (i != s->self) (void)failover_tell_leader(&s->options, i, s->fo.term, fo_ask_ms(s));
}

/* The primary: its lease while a majority answers within half the
 * timeout; fenced without one, it asks the members once a timeout who
 * leads, and stops when another member leads a later term. */
static void fo_primary(server_t *s)
{
    client_t *c;
    double now;
    int i, heard;
    now = now_seconds();
    for (i = 0, heard = 1; i < s->options.member_count; i++) {
        if (i == s->self) continue;
        for (c = s->clients; c; c = c->next)
            if (c->walsender == WAL_STREAMING && !c->closing && !strcmp(c->application, s->options.member_names[i]) &&
                (now - c->reply_time) * 2.0 <= fo_seconds(s)) {
                heard++;
                break;
            }
    }
    if (heard >= failover_majority(&s->options)) {
        if (db_is_fenced(s->db)) {
            db_set_fenced(s->db, 0);
            fprintf(stderr, "dsadb: failover: %s has its quorum (%d of %d members): it takes writes\n", fo_name(s),
                    heard, s->options.member_count);
        }
        return;
    }
    if (!db_is_fenced(s->db)) {
        db_set_fenced(s->db, 1);
        fprintf(stderr, "dsadb: failover: %s hears from %d of %d members: fenced, it refuses writes\n", fo_name(s),
                heard, s->options.member_count);
    }
    if (now < s->fenced_check_at) return;
    s->fenced_check_at = now + fo_seconds(s);
    for (i = 0; i < s->options.member_count && !s->superseded; i++) {
        failover_member_t m;
        if (i == s->self) continue;
        failover_ask_state(&s->options, i, fo_ask_ms(s), &m);
        if (!m.reached || m.term <= s->fo.term) continue;
        if (!strcmp(m.role, "primary") || !strcmp(m.role, "fenced"))
            fo_superseded(s, m.term, s->options.member_names[i]);
        else if (m.leader[0] && strcmp(m.leader, fo_name(s))) fo_superseded(s, m.term, m.leader);
    }
}

/* Whether a member's answer makes it the one to follow: a primary that
 * holds its majority, or a fenced one of a term as recent as this
 * member's. */
static int fo_leading(const char *role, unsigned long term, unsigned long mine)
{
    return !strcmp(role, "primary") || (!strcmp(role, "fenced") && term >= mine);
}

/* A replica's upstream streams: whether it leads (a member that is a
 * replica itself is no primary to hear from), and if so its term and
 * history learned. */
static int fo_learn(server_t *s)
{
    char cells[6][128], error[256];
    unsigned long term;
    if (!upstream_command(&s->primary, "FAILOVER_STATE", cells, 6, fo_ask_ms(s), error, sizeof(error))) return 0;
    term = strtoul(cells[0], NULL, 10);
    if (!fo_leading(cells[1], term, s->fo.term)) return 0;
    if (term > s->fo.term) {
        s->fo.voted[0] = '\0';
        s->fo.term = term;
    }
    sprintf(s->fo.leader, "%.63s", cells[2]);
    s->fo.history_term = strtoul(cells[3], NULL, 10);
    fo_save(s);
    return 1;
}

/* A replica that heard nothing for the timeout: a member that leads a
 * term as recent as its own is followed; else it stands for the next
 * term, and with a majority of votes it is promoted. */
static void fo_stand(server_t *s)
{
    failover_member_t m;
    unsigned long best, their;
    int i, leader, votes;
    double now;
    for (i = 0, leader = -1, best = 0; i < s->options.member_count; i++) {
        if (i == s->self) continue;
        failover_ask_state(&s->options, i, fo_ask_ms(s), &m);
        if (m.reached && fo_leading(m.role, m.term, s->fo.term) && (leader < 0 || m.term > best)) {
            leader = i;
            best = m.term;
        }
    }
    if (leader >= 0) {
        fo_follow(s, leader, best);
        return;
    }
    /* A pre-vote: would a majority vote for it in the next term? */
    for (i = 0, votes = 1; i < s->options.member_count; i++)
        if (i != s->self && failover_ask_vote(&s->options, i, s->fo.term + 1, s->fo.history_term, fo_serial(s), 1,
                                              fo_ask_ms(s), &their) == 1)
            votes++;
    if (votes < failover_majority(&s->options)) {
        s->stand_at = now_seconds() + fo_seconds(s) * (0.5 + (double)rand() / (double)RAND_MAX / 2.0);
        return;
    }
    s->fo.term++;
    sprintf(s->fo.voted, "%.63s", fo_name(s));
    s->fo.leader[0] = '\0';
    fo_save(s);
    for (i = 0, votes = 1; i < s->options.member_count; i++) {
        int granted;
        if (i == s->self) continue;
        granted = failover_ask_vote(&s->options, i, s->fo.term, s->fo.history_term, fo_serial(s), 0, fo_ask_ms(s),
                                    &their);
        if (their > s->fo.term) {
            /* A later term: this one is lost. */
            s->fo.term = their;
            s->fo.voted[0] = '\0';
            fo_save(s);
            votes = 0;
            break;
        }
        if (granted == 1) votes++;
    }
    now = now_seconds();
    if (votes >= failover_majority(&s->options)) {
        fprintf(stderr, "dsadb: failover: %s won term %lu with %d of %d votes: promoting\n", fo_name(s), s->fo.term,
                votes, s->options.member_count);
        s->fo_winning = 1;
        db_request_promote(s->db);
        return;
    }
    if (votes) fprintf(stderr, "dsadb: failover: %s had %d of %d votes for term %lu\n", fo_name(s), votes,
                       s->options.member_count, s->fo.term);
    s->stand_at = now + fo_seconds(s) * (0.5 + (double)rand() / (double)RAND_MAX / 2.0);
}

static void fo_replica(server_t *s)
{
    if (s->upstream && upstream_streaming(s->upstream)) {
        double last;
        if (!s->fo_streaming) {
            s->fo_streaming = 1;
            s->fo_leads = fo_learn(s);
        }
        last = upstream_last_receipt(s->upstream);
        if (s->fo_leads && last > s->heard_at) {
            s->heard_at = last;
            fo_stand_later(s, last);
        }
    } else s->fo_streaming = s->fo_leads = 0;
    if (s->apply_broken || s->promoting || s->fo_winning || db_promote_requested(s->db)) return;
    if (now_seconds() >= s->stand_at) fo_stand(s);
}

/* FAILOVER_STATE, FAILOVER_VOTE and FAILOVER_LEADER (failover.h). */
static int failover_command(server_t *s, client_t *c, const char *word, const char *rest)
{
    char term_text[24], history_text[24], serial_text[24], name[64], role[16];
    const char *values[6];
    unsigned long term, history, serial;
    int i;
    if (!s->failover) {
        send_error_fields(c, "ERROR", "55000", "this server is no member of a cluster (dsadb --member)", 0);
        ready_idle(c);
        return 1;
    }
    if (!strcmp(word, "FAILOVER_STATE")) {
        static const char *const names[6] = { "term", "role", "leader", "history_term", "serial", "identity" };
        strcpy(role, s->replica ? "replica" : db_is_fenced(s->db) ? "fenced" : "primary");
        sprintf(term_text, "%lu", s->fo.term);
        sprintf(history_text, "%lu", s->fo.history_term);
        sprintf(serial_text, "%lu", fo_serial(s));
        values[0] = term_text;
        values[1] = role;
        values[2] = s->fo.leader;
        values[3] = history_text;
        values[4] = serial_text;
        values[5] = db_identity(s->db);
        text_columns(c, names, 6);
        text_row(c, values, 6);
        command_complete(c, "FAILOVER_STATE");
        ready_idle(c);
        return 1;
    }
    name[0] = '\0';
    term = history = serial = 0;
    if (!strcmp(word, "FAILOVER_VOTE") && sscanf(rest, "%lu %63s %lu %lu", &term, name, &history, &serial) == 4 &&
        (i = failover_member(&s->options, name)) >= 0 && i != s->self) {
        static const char *const names[2] = { "term", "granted" };
        char flag[8];
        int granted, pre;
        double now;
        now = now_seconds();
        granted = 0;
        flag[0] = '\0';
        pre = sscanf(rest, "%*u %*s %*u %*u %7s", flag) == 1 && !strcmp(flag, "PRE");
        if (pre) {
            /* Whether it would vote: the same tests, nothing kept. */
            granted = term > s->fo.term && s->replica && (now - s->heard_at) >= fo_seconds(s) * 0.75 &&
                      (history > s->fo.history_term || (history == s->fo.history_term && serial >= fo_serial(s)));
        }
        /* No vote from a primary, nor from a replica that still hears its
         * own: that would only unseat one that holds its majority. */
        else if (term >= s->fo.term && s->replica && (now - s->heard_at) >= fo_seconds(s) * 0.75) {
            if (term > s->fo.term) {
                s->fo.term = term;
                s->fo.voted[0] = '\0';
                s->fo.leader[0] = '\0';
            }
            if ((!s->fo.voted[0] || !strcmp(s->fo.voted, name)) &&
                (history > s->fo.history_term || (history == s->fo.history_term && serial >= fo_serial(s)))) {
                sprintf(s->fo.voted, "%.63s", name);
                granted = 1;
                /* It does not stand against the one it voted for. */
                fo_stand_later(s, now);
            }
            fo_save(s);
        }
        sprintf(term_text, "%lu", s->fo.term);
        values[0] = term_text;
        values[1] = granted ? "t" : "f";
        text_columns(c, names, 2);
        text_row(c, values, 2);
        command_complete(c, "FAILOVER_VOTE");
        ready_idle(c);
        return 1;
    }
    if (!strcmp(word, "FAILOVER_LEADER") && sscanf(rest, "%lu %63s", &term, name) == 2 &&
        (i = failover_member(&s->options, name)) >= 0 && i != s->self) {
        static const char *const names[1] = { "term" };
        if (term >= s->fo.term) {
            if (!s->replica) {
                if (term > s->fo.term || strcmp(s->fo.leader, name)) fo_superseded(s, term, name);
            } else fo_follow(s, i, term);
        }
        sprintf(term_text, "%lu", s->fo.term);
        values[0] = term_text;
        text_columns(c, names, 1);
        text_row(c, values, 1);
        command_complete(c, "FAILOVER_LEADER");
        ready_idle(c);
        return 1;
    }
    send_error_fields(c, "ERROR", "42601", "FAILOVER_STATE, FAILOVER_VOTE term name history serial, or "
                      "FAILOVER_LEADER term name (of another member)", 0);
    ready_idle(c);
    return 1;
}

/* Handles the complete messages read; 0 when the connection is to close. */
static int cql_messages(server_t *s, client_t *c, int *budget);
static int mongo_messages(server_t *s, client_t *c, int *budget);
static int redis_messages(server_t *s, client_t *c, int *budget);

static int handle_messages(server_t *s, client_t *c, int *budget);
#include "engines.inc"

/* ---- the log's sync on a thread of its own (--sync-thread) -----------------
 *
 * The round's owed sync runs apart (db_sync_begin, db_sync_run on the
 * thread, db_sync_end back here) while the loop goes on with statements,
 * the copies' answers and other connections' replies. One is under way at
 * a time; the commits made meanwhile owe the next, which begins as soon as
 * it ends. A reply waits for every sync covering a commit its statement
 * could have read (disk_note): one run here while a commit was not yet on
 * disk (owed, or in the sync under way) waits for the sync that covers it,
 * so no reply goes out before what it saw is durable, as without the
 * thread. A copy's read waits for none: the copies apply only what a sync
 * made durable. */
typedef struct syncer {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t go;
    db_sync_ticket_t *ticket;       /* The sync under way, or NULL. */
    int done, stop;                 /* It ended; the thread is to stop. */
    int wake[2];                    /* A byte when a sync ends. */
    double began_us;
} syncer_t;

static void *syncer_main(void *argument)
{
    syncer_t *y;
    y = (syncer_t *)argument;
    pthread_mutex_lock(&y->lock);
    while (!y->stop) {
        if (y->ticket && !y->done) {
            db_sync_ticket_t *ticket;
            ticket = y->ticket;
            pthread_mutex_unlock(&y->lock);
            (void)db_sync_run(ticket);
            pthread_mutex_lock(&y->lock);
            y->done = 1;
            if (write(y->wake[1], "s", 1) < 0) {}
            continue;
        }
        pthread_cond_wait(&y->go, &y->lock);
    }
    pthread_mutex_unlock(&y->lock);
    return NULL;
}

/* The thread, with the epoll set to wake the loop (none without one: the
 * loop then syncs in place). */
static void syncer_start(server_t *s)
{
    syncer_t *y;
    struct epoll_event ev;
    if (!s->options.sync_thread || s->epfd < 0 || s->replica) return;
    y = (syncer_t *)calloc(1, sizeof(*y));
    if (!y) return;
    if (pipe(y->wake) != 0) {
        free(y);
        return;
    }
    (void)fcntl(y->wake[0], F_SETFL, fcntl(y->wake[0], F_GETFL) | O_NONBLOCK);
    (void)fcntl(y->wake[1], F_SETFL, fcntl(y->wake[1], F_GETFL) | O_NONBLOCK);
    (void)fcntl(y->wake[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(y->wake[1], F_SETFD, FD_CLOEXEC);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = &y->wake[0];
    pthread_mutex_init(&y->lock, NULL);
    pthread_cond_init(&y->go, NULL);
    if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, y->wake[0], &ev) != 0 ||
        pthread_create(&y->thread, NULL, syncer_main, y) != 0) {
        (void)epoll_ctl(s->epfd, EPOLL_CTL_DEL, y->wake[0], NULL);
        pthread_mutex_destroy(&y->lock);
        pthread_cond_destroy(&y->go);
        close(y->wake[0]);
        close(y->wake[1]);
        free(y);
        return;
    }
    s->syncer = y;
}

/* A sync failed: every reply waiting goes as a PANIC, and the server
 * stops (the commits' outcome is uncertain). */
static void sync_failed(server_t *s)
{
    client_t *c;
    /* No sync is to come: nothing waits for one, and the PANICs go now. */
    s->sync_done = s->sync_begun;
    for (c = s->clients; c; c = c->next) {
        c->disk_wait = 0;
        if (!c->held.used) continue;
        c->held.used = 0;
        send_error_fields(c, "PANIC", "58030", "could not sync the log; the database stopped", 0);
        release_held(c);
        (void)flush_client(c);
        c->closing = 1;
        visit_client(s, c);
    }
    stopping = 1;
}

/* The round's commits could not be written (write-behind): nobody hears
 * of them. Replies not yet gone are dropped, a PANIC in their place, as
 * when a sync fails; the database must open again. */
static void behind_failed(server_t *s)
{
    client_t *c;
    s->sync_done = s->sync_begun;
    for (c = s->clients; c; c = c->next) {
        c->disk_wait = 0;
        if (!c->held.used && !c->out.used) continue;
        c->held.used = 0;
        c->out.used = 0;
        send_error_fields(c, "PANIC", "58030", "could not write the log; the database stopped", 0);
        release_held(c);
        (void)flush_client(c);
        c->closing = 1;
        visit_client(s, c);
    }
    stopping = 1;
}

/* The owed sync begins: on the thread, or here without one. 0 when it
 * failed. */
static int sync_owed_now(server_t *s)
{
    syncer_t *y;
    db_sync_ticket_t *ticket;
    double from;
    y = s->syncer;
    if (y && y->ticket) return 1;
    if (!db_sync_owed(s->db)) {
        /* Nothing owed and none under way, but replies wait for the next
         * sync: what they saw is durable already, the debt paid apart (a
         * background compaction's switch syncs the new log). They go. */
        if (s->sync_wanted > s->sync_done) {
            client_t *c;
            s->sync_begun = s->sync_done = s->sync_wanted;
            for (c = s->clients; c; c = c->next)
                if (c->disk_wait && c->disk_wait <= s->sync_done) visit_client(s, c);
        }
        return 1;
    }
    from = now_us();
    if (y) {
        if (db_sync_begin(s->db, &ticket) != DB_OK) return 0;
        s->sync_begun++;
        if (ticket) {
            pthread_mutex_lock(&y->lock);
            y->ticket = ticket;
            y->done = 0;
            y->began_us = from;
            pthread_cond_signal(&y->go);
            pthread_mutex_unlock(&y->lock);
            return 1;
        }
    } else {
        if (db_sync(s->db) != DB_OK) return 0;
        s->sync_begun++;
    }
    /* Synced in place: its replies go at the round's end. */
    s->sync_done = s->sync_begun;
    profile_synced(s, from);
    return 1;
}

/* The sync under way ended: the replies waiting for it go out at the
 * round's end, and the commits since owe the next, which begins now. 0
 * when a sync failed. */
static int syncer_collect(server_t *s)
{
    syncer_t *y;
    db_sync_ticket_t *ticket;
    client_t *c;
    char drain[16];
    db_status_t status;
    y = s->syncer;
    if (!y || !s->syncer_woken) return 1;
    s->syncer_woken = 0;
    while (read(y->wake[0], drain, sizeof(drain)) > 0) continue;
    pthread_mutex_lock(&y->lock);
    ticket = y->done ? y->ticket : NULL;
    if (ticket) {
        y->ticket = NULL;
        y->done = 0;
    }
    pthread_mutex_unlock(&y->lock);
    if (!ticket) return 1;
    status = db_sync_end(s->db, ticket);
    profile_synced(s, y->began_us);
    if (status != DB_OK) return 0;
    s->sync_done = s->sync_begun;
    for (c = s->clients; c; c = c->next)
        if (c->disk_wait && c->disk_wait <= s->sync_done) visit_client(s, c);
    return sync_owed_now(s);
}

/* The thread stops, after the sync under way: 0 when that failed. */
static int syncer_stop(server_t *s)
{
    syncer_t *y;
    db_sync_ticket_t *ticket;
    db_status_t status;
    y = s->syncer;
    if (!y) return 1;
    pthread_mutex_lock(&y->lock);
    y->stop = 1;
    pthread_cond_signal(&y->go);
    pthread_mutex_unlock(&y->lock);
    pthread_join(y->thread, NULL);
    status = DB_OK;
    ticket = y->ticket;
    if (ticket) {
        /* Begun and not run: run here. */
        if (!y->done) (void)db_sync_run(ticket);
        status = db_sync_end(s->db, ticket);
        s->sync_done = s->sync_begun;
    }
    if (s->epfd >= 0) (void)epoll_ctl(s->epfd, EPOLL_CTL_DEL, y->wake[0], NULL);
    close(y->wake[0]);
    close(y->wake[1]);
    pthread_mutex_destroy(&y->lock);
    pthread_cond_destroy(&y->go);
    free(y);
    s->syncer = NULL;
    return status == DB_OK;
}

/* A statement ran here while commits were not yet on disk: owed, or in
 * the sync under way. It may have read them, so the connection's replies
 * wait for the sync that covers them all. One that committed with no
 * sync owed (synchronous_commit off) was acknowledged before its sync. */
static void disk_note(server_t *s, client_t *c, int wrote)
{
    unsigned long need;
    need = db_sync_owed(s->db) ? s->sync_begun + 1 : s->sync_begun;
    if (need > s->sync_done && need > c->disk_wait) c->disk_wait = need;
    if (need > s->sync_wanted) s->sync_wanted = need;
    if (wrote && !db_sync_owed(s->db)) s->lazy_serial = db_stream_serial(s->db);
}

static int disk_holds(server_t *s, client_t *c)
{
    if (c->disk_wait > s->sync_done) return 1;
    c->disk_wait = 0;
    return 0;
}

/* ---- forks ------------------------------------------------------------------
 *
 * A background compaction forks this process (background.c), its I/O and
 * engine threads running. The child uses the database's memory and files,
 * never the server's queues; what it needs whole of what the threads share
 * is the C library's allocator, which glibc, musl and the BSDs keep usable
 * in the child of a threaded process (compaction_background = off on one
 * that does not). The server holds its own locks across the fork as well
 * (pthread_atfork), so that no thread of it is inside a queue at that
 * instant and the child's copies of the locks are free. Only the loop's
 * thread forks, and it holds none of them then. */
static server_t *forking;

static void fork_hold(void)
{
    if (!forking) return;
    if (forking->engines) pthread_mutex_lock(&forking->engines->lock);
    if (forking->engines) pthread_mutex_lock(&forking->engines->ranges);
    if (forking->io_ready) pthread_mutex_lock(&forking->io_lock);
    if (forking->syncer) pthread_mutex_lock(&forking->syncer->lock);
}

static void fork_release(void)
{
    if (!forking) return;
    if (forking->syncer) pthread_mutex_unlock(&forking->syncer->lock);
    if (forking->io_ready) pthread_mutex_unlock(&forking->io_lock);
    if (forking->engines) pthread_mutex_unlock(&forking->engines->ranges);
    if (forking->engines) pthread_mutex_unlock(&forking->engines->lock);
}

/* Install the process-wide hooks before opening listeners or starting
 * workers. The server pointer belongs to the event loop's stack only
 * while its queues are live. */
static int fork_guard(void)
{
    static int registered;
    int status;
    if (registered) return 1;
    status = pthread_atfork(fork_hold, fork_release, fork_release);
    if (status != 0) {
        fprintf(stderr, "dsadb: cannot start worker threads: pthread_atfork: %s\n", strerror(status));
        return 0;
    }
    registered = 1;
    return 1;
}

static int handle_messages(server_t *s, client_t *c, int *budget)
{
    if (c->cql) return cql_messages(s, c, budget);
    if (c->mongo) return mongo_messages(s, c, budget);
    if (c->redis) return redis_messages(s, c, budget);
    while (*budget > 0 && !c->closing && !c->engine_job) {
        size_t available, length, header, start;
        const unsigned char *p;
        int type;
        unsigned long serial;
        /* Another connection holds the database, or a transaction this one
         * waits for is open, or the store is being rewritten and this one
         * would start a transaction: only startup goes on. */
        if (!c->startup && !c->walsender &&
            ((s->owner && s->owner != c) || c->waits_for || c->building || c->vacuuming ||
             (s->draining && !c->in_transaction))) {
            /* What came waits for another transaction (its own index's
             * build or compaction is none): from now until it runs
             * (profile_start). */
            if (!c->building && !c->vacuuming && !c->blocked_us && c->in.used > c->consumed) c->blocked_us = now_us();
            return 1;
        }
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
        if (c->walsender) {
            /* A replica's status updates while it streams; its end. A
             * pgoutput consumer's CopyDone ends the stream alone: the
             * connection goes on (to drop a slot, say). PostgreSQL's
             * subscriber reads two completions, as its walsender sends. */
            if (type == 'd' && c->walsender == WAL_STREAMING) replica_status(s, c, p, length);
            else if (type == 'c' && c->pgoutput) {
                keep_slot(s, c);
                simple_message(c, 'c');
                command_complete(c, "COPY 0");
                command_complete(c, "START_REPLICATION");
                ready_idle(c);
                c->walsender = 0;
                c->pgoutput = 0;
                c->slot[0] = '\0';
                release_held(c);
            } else if (type == 'X' || type == 'c') return 0;
            continue;
        }
        if (!use_session(s, c)) {
            /* Its transaction could not come back (memory): later. */
            c->consumed = start;
            return 1;
        }
        serial = db_stream_serial(s->db);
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
        c->unsynced = !c->skipping && (type == 'P' || type == 'B' || type == 'D' || type == 'E' || type == 'C');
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
            if (c->replication && replication_command(s, c, sql)) {
                free(sql);
                break;
            }
            if (engines_take_query(s, c, sql, c->consumed - start)) {
                /* An engine thread answers; the reply comes in a later round. */
                free(sql);
                return 1;
            }
            if (!run_sql_text_from(s, c, sql, 1)) ready(s, c);
            free(sql);
            break;
        }
        case 'P':
            if (engines_take_parse(s, c, p, length)) return 1;
            parse_message(s, c, p, length);
            break;
        case 'B':
            if (engines_take_bind(s, c, p, length)) return 1;
            bind_message(s, c, p, length);
            break;
        case 'D': describe_message(s, c, p, length); break;
        case 'E': execute_message(s, c, p, length); break;
        case 'C': close_message(s, c, p, length); break;
        case 'H': break;
        case 'S':
            c->skipping = 0;
            if (c->implicit_block) implicit_block_end(s, c);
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
        if (db_promote_requested(s->db)) promote(s);
        if (c->busy) {
            /* A statement waits for another transaction: the message is
             * read again when that one ends. */
            c->busy = 0;
            c->consumed = start;
            c->rerun = 1;
            c->blocked_us = now_us();
            if (!disk_holds(s, c) && !sync_holds(s, c) && !holds_pipeline(c)) release_held(c);
            return 1;
        }
        /* A write the copies could not apply ran here: the next goes again. */
        if (type == 'Q' || type == 'S') c->engines_skip = 0;
        activity_end(s, c, type);
        if (type == 'Q' || type == 'E') profile_end(s, c, db_stream_serial(s->db) != serial, 0);
        c->wait_deadline = 0;
        /* An error goes out at once, with the answers before it. */
        if (c->skipping) c->unsynced = 0;
        /* It wrote: with synchronous standbys, its replies wait for them. */
        if (db_stream_serial(s->db) != serial) sync_note(s, c);
        /* What it could read is on disk: a reply needs no wait. */
        disk_note(s, c, db_stream_serial(s->db) != serial);
        if (!disk_holds(s, c) && !sync_holds(s, c) && !holds_pipeline(c)) release_held(c);
    }
    return 1;
}

/* ---- the loop ---------------------------------------------------------- */

static int listen_tcp(server_t *s, int number)
{
    struct addrinfo hints, *found, *a;
    char port[16];
    int fd, one;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    sprintf(port, "%d", number);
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
#ifdef SO_TIMESTAMPNS
    /* TCP reads bring the kernel's time of arrival (read_socket). */
    if (local != 1) c->stamped = setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one)) == 0;
#endif
    c->fd = fd;
    c->startup = 1;
    c->local = local == 1;
    c->cql = local == 2;
    c->mongo = local == 3;
    c->redis = local == 4;
    strcpy(c->cql_keyspace, "public");
    c->pid = ++s->next_pid;
    c->secret = cancel_key(s);
    c->active = time(NULL);
    c->backend_start = c->state_change = now_seconds();
    if (local != 1 && peer.ss_family == AF_INET) {
        const struct sockaddr_in *in4;
        in4 = (const struct sockaddr_in *)&peer;
        if (inet_ntop(AF_INET, &in4->sin_addr, c->addr, sizeof(c->addr))) c->port = ntohs(in4->sin_port);
    } else if (local != 1 && peer.ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6;
        in6 = (const struct sockaddr_in6 *)&peer;
        if (inet_ntop(AF_INET6, &in6->sin6_addr, c->addr, sizeof(c->addr))) c->port = ntohs(in6->sin6_port);
    }
#ifdef SERVER_EPOLL
    if (s->epfd >= 0) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = c;
        if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, fd, &ev) == 0) c->watched = 1;
        else {
            /* The set refuses it: poll() watches every connection again. */
            close(s->epfd);
            s->epfd = -1;
        }
    }
#endif
    c->next = s->clients;
    s->clients = c;
    visit_client(s, c);
}

static void cql_client_free(client_t *c);
static void mongo_client_free(client_t *c);
static void redis_client_free(client_t *c);

static void free_client(server_t *s, client_t *c)
{
    statement_t *st;
    portal_t *p;
    engines_forget(c);
    block_reset(c);
    shapes_free(c);
    if (c->exported[0]) db_snapshot_unexport(s->db, c->exported);
    if (c->building) {
        db_index_build_cancel(s->db, c->build_table, c->build_index);
        c->building = 0;
    }
    if (c->pgoutput) keep_slot(s, c);
    if (c->login) {
        db_login_free(c->login);
        c->login = NULL;
    }
    if (!c->startup && !c->auth && !c->replication && (c->in_transaction || s->owner == c) && c->closing == 2)
        db_note_event(s->db, DB_EVENT_ABANDONED);
    if (s->owner == c) {
        /* Its transaction ends with it. */
        db_stmt_t *rollback;
        if (c->copy) {
            fclose(c->copy);
            c->copy = NULL;
            pgtext_remove_temp(&c->copy_path);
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
    cql_client_free(c);
    mongo_client_free(c);
    redis_client_free(c);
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
    free(c->copy_sql);
    free(c->rest);
    free(c->in.data);
    free(c->out.data);
    free(c->held.data);
    free(c->sets.data);
    free(c->query);
    free(c->backup_tail);
    if (s->activity_at == c) s->activity_at = NULL;
#ifdef DSADB_TLS
    if (c->ssl) {
        if (c->tls) (void)SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
        ERR_clear_error();
    }
#endif
#ifdef SERVER_EPOLL
    if (s->epfd >= 0 && c->watched) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        (void)epoll_ctl(s->epfd, EPOLL_CTL_DEL, c->fd, &ev);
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

#include "cqlwire.inc"
#include "mongowire.inc"
#include "rediswire.inc"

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

/* A read of a connection's socket. A TCP connection's (stamped) brings
 * the kernel's time of its last segment, so that what waited in the
 * socket while a round ran counts in its queue: *arrived, on the
 * monotonic clock, when the read had one. */
static ssize_t read_socket(client_t *c, void *into, size_t room, double *arrived)
{
#ifdef SO_TIMESTAMPNS
    if (c->stamped) {
        struct msghdr m;
        struct iovec v;
        union {
            struct cmsghdr header;
            char space[CMSG_SPACE(sizeof(struct timespec))];
        } control;
        struct cmsghdr *cm;
        ssize_t n;
        memset(&m, 0, sizeof(m));
        v.iov_base = into;
        v.iov_len = room;
        m.msg_iov = &v;
        m.msg_iovlen = 1;
        m.msg_control = control.space;
        m.msg_controllen = sizeof(control.space);
        n = recvmsg(c->fd, &m, 0);
        for (cm = n > 0 ? CMSG_FIRSTHDR(&m) : NULL; cm; cm = CMSG_NXTHDR(&m, cm))
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SO_TIMESTAMPNS) {
                struct timespec at;
                struct timeval wall;
                double age;
                memcpy(&at, CMSG_DATA(cm), sizeof(at));
                if (gettimeofday(&wall, NULL) != 0) break;
                age = ((double)wall.tv_sec - (double)at.tv_sec) * 1e6 + (double)wall.tv_usec -
                      (double)at.tv_nsec / 1e3;
                *arrived = now_us() - (age > 0 ? age : 0);
            }
        return n;
    }
#endif
    (void)arrived;
    return read(c->fd, into, room);
}

/* Reads what is there; 0 when the peer closed or failed. */
static int read_bytes(client_t *c)
{
    for (;;) {
        ssize_t n;
        double arrived;
        if (c->consumed && c->consumed == c->in.used) c->in.used = c->consumed = 0;
        else if (c->consumed > 1048576) {
            memmove(c->in.data, c->in.data + c->consumed, c->in.used - c->consumed);
            c->in.used -= c->consumed;
            c->consumed = 0;
        }
        if (!reserve(&c->in, READ_CHUNK)) return 0;
        arrived = 0;
        n = read_socket(c, c->in.data + c->in.used, c->in.capacity - c->in.used, &arrived);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (n <= 0) return 0;
        /* The first bytes after the input was used up: they came then. */
        if (c->in.used == c->consumed) c->arrived_us = arrived ? arrived : now_us();
        c->in.used += (size_t)n;
        if ((size_t)n < READ_CHUNK) return 1;
    }
}

/* Reads what is there, and when it came (arrived_us); 0 when the peer
 * closed or failed. */
static int read_client(client_t *c)
{
#ifdef DSADB_TLS
    if (c->ssl) {
        size_t waiting;
        int ok;
        waiting = c->in.used - c->consumed;
        ok = read_tls(c);
        if (!waiting && c->in.used > c->consumed) c->arrived_us = now_us();
        return ok;
    }
#endif
    return read_bytes(c);
}

/* ---- I/O threads ------------------------------------------------------ */

/* With io_threads, a round's reads (the connections epoll found ready)
 * and its writes (the connections with replies) are shared among the I/O
 * threads and this one, each a slice, when there are io_min or more;
 * the engine waits for every slice before it goes on, so that a
 * connection is in one thread's hands at a time and the engine's state
 * in this one's only. A thread touches only its connections' buffers and
 * sockets (and their TLS sessions); a connection in a TLS handshake or
 * speaking CQL is read here. */

typedef struct io_thread {
    pthread_t thread;
    server_t *server;
    client_t **jobs;
    size_t count;
} io_thread_t;

static void io_job(client_t *c, int op)
{
    c->io_ok = op == IO_READ ? read_client(c) : flush_client(c);
}

static void *io_main(void *argument)
{
    io_thread_t *t;
    server_t *s;
    unsigned long seen;
    t = (io_thread_t *)argument;
    s = t->server;
    seen = 0;
    for (;;) {
        client_t **jobs;
        size_t count, i;
        int op, last;
#if IO_ATOMICS
        long spin;
        for (spin = s->options.io_spin; spin > 0 && IO_LOAD(s->io_serial) == seen && !IO_LOAD(s->io_stop); spin--)
            continue;
#endif
        pthread_mutex_lock(&s->io_lock);
        while (IO_LOAD(s->io_serial) == seen && !IO_LOAD(s->io_stop)) {
            s->io_sleepers++;
            pthread_cond_wait(&s->io_go, &s->io_lock);
            s->io_sleepers--;
        }
        if (IO_LOAD(s->io_stop)) {
            pthread_mutex_unlock(&s->io_lock);
            return NULL;
        }
        seen = IO_LOAD(s->io_serial);
        op = s->io_op;
        jobs = t->jobs;
        count = t->count;
        pthread_mutex_unlock(&s->io_lock);
        for (i = 0; i < count; i++) io_job(jobs[i], op);
        /* The last one done wakes the engine's thread if it sleeps. */
#if IO_ATOMICS
        last = __atomic_sub_fetch(&s->io_left, 1, __ATOMIC_ACQ_REL) == 0;
        if (last) {
            pthread_mutex_lock(&s->io_lock);
            if (s->io_waiting) pthread_cond_signal(&s->io_done);
            pthread_mutex_unlock(&s->io_lock);
        }
#else
        pthread_mutex_lock(&s->io_lock);
        last = --s->io_left == 0;
        if (last && s->io_waiting) pthread_cond_signal(&s->io_done);
        pthread_mutex_unlock(&s->io_lock);
#endif
    }
}

/* The jobs, read or written: below io_min here alone; else this thread
 * takes the first slice and the I/O threads the others, and it returns
 * once all are done. */
static void io_run(server_t *s, client_t **jobs, size_t count, int op)
{
    size_t share, at, i;
    if (!s->io_count || count < (size_t)s->io_min) {
        for (i = 0; i < count; i++) io_job(jobs[i], op);
        return;
    }
    share = (count + (size_t)s->io_count) / ((size_t)s->io_count + 1);
    pthread_mutex_lock(&s->io_lock);
    for (i = 0, at = share; i < (size_t)s->io_count; i++) {
        s->io[i].jobs = jobs + at;
        s->io[i].count = count - at < share ? count - at : share;
        at += s->io[i].count;
    }
    s->io_op = op;
    IO_STORE(s->io_left, s->io_count);
    IO_STORE(s->io_serial, s->io_serial + 1);
    if (s->io_sleepers) pthread_cond_broadcast(&s->io_go);
    pthread_mutex_unlock(&s->io_lock);
    for (i = 0; i < share && i < count; i++) io_job(jobs[i], op);
#if IO_ATOMICS
    {
        long spin;
        for (spin = s->options.io_spin; spin > 0 && IO_LOAD(s->io_left); spin--) continue;
    }
    if (!IO_LOAD(s->io_left)) return;
#endif
    pthread_mutex_lock(&s->io_lock);
    s->io_waiting = 1;
    while (IO_LOAD(s->io_left)) pthread_cond_wait(&s->io_done, &s->io_lock);
    s->io_waiting = 0;
    pthread_mutex_unlock(&s->io_lock);
}

/* Room for n jobs; 0 without the memory (the caller works alone). */
static int io_room(server_t *s, size_t n)
{
    client_t **grown;
    if (n <= s->io_capacity) return 1;
    grown = (client_t **)realloc(s->io_jobs, n * 2 * sizeof(*grown));
    if (!grown) return 0;
    s->io_jobs = grown;
    s->io_capacity = n * 2;
    return 1;
}

/* A connection an I/O thread may read or write: no TLS handshake on the
 * way, no CQL protocol still to recognize. */
static int io_shared(const server_t *s, const client_t *c)
{
    return s->io_count && !c->tls_start && !c->tls_handshake && !(c->cql && !c->cql_sniffed);
}

/* The threads, as many as io_threads asks (one per core but one for -1)
 * and can be started; they block the signals, which this thread takes. */
static void io_start(server_t *s)
{
    long want;
    int i;
    sigset_t all, before;
    want = s->options.io_threads;
#ifdef _SC_NPROCESSORS_ONLN
    if (want < 0) want = sysconf(_SC_NPROCESSORS_ONLN) - 1;
#endif
    if (want > IO_MAX_THREADS) want = IO_MAX_THREADS;
    if (want <= 0) return;
    s->io = (io_thread_t *)calloc((size_t)want, sizeof(*s->io));
    if (!s->io) return;
    if (pthread_mutex_init(&s->io_lock, NULL) != 0) {
        free(s->io);
        s->io = NULL;
        return;
    }
    (void)pthread_cond_init(&s->io_go, NULL);
    (void)pthread_cond_init(&s->io_done, NULL);
    s->io_ready = 1;
    sigfillset(&all);
    (void)pthread_sigmask(SIG_BLOCK, &all, &before);
    for (i = 0; i < want; i++) {
        s->io[i].server = s;
        if (pthread_create(&s->io[i].thread, NULL, io_main, &s->io[i]) != 0) break;
        s->io_count++;
    }
    (void)pthread_sigmask(SIG_SETMASK, &before, NULL);
    s->io_min = s->options.io_min_ready > 0 ? s->options.io_min_ready : 2 * (s->io_count + 1);
    if (s->io_count < want)
        fprintf(stderr, "dsadb: %d I/O threads of %ld started\n", s->io_count, want);
}

static void io_end(server_t *s)
{
    int i;
    if (!s->io_ready) return;
    pthread_mutex_lock(&s->io_lock);
    IO_STORE(s->io_stop, 1);
    pthread_cond_broadcast(&s->io_go);
    pthread_mutex_unlock(&s->io_lock);
    for (i = 0; i < s->io_count; i++) (void)pthread_join(s->io[i].thread, NULL);
    pthread_cond_destroy(&s->io_go);
    pthread_cond_destroy(&s->io_done);
    s->io_ready = 0;
    pthread_mutex_destroy(&s->io_lock);
    free(s->io);
    s->io = NULL;
    s->io_count = 0;
    s->io_ready = 0;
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
    options->wal_keep_bytes = 64L * 1024L * 1024L;
    options->standby_delay_ms = 30000;
    options->sender_timeout_ms = 60000;
    options->receiver_timeout_ms = 60000;
    options->failover_timeout_ms = 3000;
    options->io_threads = DSADB_DEFAULT_IO_THREADS;
    options->io_min_ready = DSADB_DEFAULT_IO_MIN_READY;
    options->io_spin = DSADB_DEFAULT_IO_SPIN;
    options->engine_threads = DSADB_DEFAULT_ENGINE_THREADS;
    options->engine_min_us = DSADB_DEFAULT_ENGINE_MIN_US;
    options->engine_writes = DSADB_DEFAULT_ENGINE_WRITES;
    options->sync_thread = DSADB_DEFAULT_SYNC_THREAD;
    options->write_behind = DSADB_DEFAULT_WRITE_BEHIND;
}

/* What db_serve set up before it stopped short. */
static void server_stop_setup(server_t *s)
{
    size_t i;
    int k;
    db_set_change_stream(s->db, NULL, NULL);
    (void)db_set_commit_watch(s->db, NULL, NULL, NULL);
    db_set_replication_source(s->db, NULL, NULL);
    db_set_report_source(s->db, NULL, NULL);
    db_set_activity_source(s->db, NULL, NULL);
    db_set_statement_source(s->db, NULL, NULL);
    db_notify_consumer(s->db, 0);
    db_set_progress_handler(s->db, 0, NULL, NULL);
    for (k = 0; k < s->listener_count; k++) close(s->listeners[k]);
    if (s->socket_path[0]) (void)unlink(s->socket_path);
    free_names(s->sync_names, s->sync_name_count);
    free(s->sync_text);
    for (i = 0; i < sizeof(s->saved) / sizeof(s->saved[0]); i++) free(s->saved[i]);
}

int db_serve(db_t *db, const db_server_options_t *options)
{
    server_t server;
    struct pollfd *fds;
    size_t capacity;
    int k;
    memset(&server, 0, sizeof(server));
    server.epfd = -1;
    server.visit_tail = &server.visit;
    server.db = db;
    server.options = *options;
    if ((options->io_threads || options->engine_threads || options->sync_thread) && !fork_guard()) return 1;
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
        fd = listen_tcp(&server, server.options.port);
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
    if (server.options.cql_port) {
        /* CQL's native protocol (cqlwire.inc), on the same address. */
        int fd;
        fd = listen_tcp(&server, server.options.cql_port);
        if (fd < 0) {
            fprintf(stderr, "dsadb: cannot listen for CQL on %s:%d: %s\n",
                    server.options.host ? server.options.host : "*", server.options.cql_port, strerror(errno));
            for (k = 0; k < server.listener_count; k++) close(server.listeners[k]);
            return 1;
        }
        server.listener_local[server.listener_count] = 2;
        server.listeners[server.listener_count++] = fd;
    }
    if (server.options.mongo_port) {
        /* MongoDB's wire protocol (mongowire.inc), on the same address. */
        int fd;
        fd = listen_tcp(&server, server.options.mongo_port);
        if (fd < 0) {
            fprintf(stderr, "dsadb: cannot listen for MongoDB's protocol on %s:%d: %s\n",
                    server.options.host ? server.options.host : "*", server.options.mongo_port, strerror(errno));
            for (k = 0; k < server.listener_count; k++) close(server.listeners[k]);
            return 1;
        }
        server.listener_local[server.listener_count] = 3;
        server.listeners[server.listener_count++] = fd;
    }
    server.redis_fsync = server.options.redis_fsync;
    server.redis_hll_sparse = RD_HLL_SPARSE_MAX;
    if (server.options.redis_port) {
        /* Redis's protocol (rediswire.inc), on the same address. */
        int fd;
        fd = listen_tcp(&server, server.options.redis_port);
        if (fd < 0) {
            fprintf(stderr, "dsadb: cannot listen for Redis's protocol on %s:%d: %s\n",
                    server.options.host ? server.options.host : "*", server.options.redis_port, strerror(errno));
            for (k = 0; k < server.listener_count; k++) close(server.listeners[k]);
            return 1;
        }
        server.listener_local[server.listener_count] = 4;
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
    db_set_concurrent_builds(db, 1);
    db_set_activity_source(db, activity_of, &server);
    db_set_statement_source(db, statement_of, &server);
    /* NOTIFY's notifications wait for the connections that LISTEN. */
    db_notify_consumer(db, 1);
    /* Every 16384 steps of a statement: a CancelRequest stops it. */
    db_set_progress_handler(db, 16384, server_progress, &server);
    /* Replication and archiving: the change stream's records into the
     * ring replicas read; a replica follows its primary. */
    db_set_change_stream(db, on_change_record, &server);
    server.stream_synced = db_stream_serial(db);
    db_set_replication_source(db, replication_rows, &server);
    db_set_report_source(db, server_report, &server);
    server.start = server.options;
    {
        /* The settings: the command line's, then ALTER SYSTEM's kept ones. */
        char error[256];
        if (!server_setting_set(&server, 0, server.options.synchronous_standby_names ?
                                server.options.synchronous_standby_names : "", error)) {
            fprintf(stderr, "dsadb: --synchronous-standby-names: %s\n", error);
            server_stop_setup(&server);
            return 1;
        }
        load_auto_conf(&server);
    }
    if (server.options.archive && db_set_archive(db, server.options.archive) != DB_OK) {
        fprintf(stderr, "dsadb: --archive %s: %s\n", server.options.archive, db_last_error(db)->message);
        server_stop_setup(&server);
        return 1;
    }
    if (server.options.member_count) {
        /* Automatic failover: this member's place and state. */
        char error[256];
        server.failover = 1;
        server.self = failover_member(&server.options, server.options.name);
        if (server.self < 0 || !server.options.directory || server.options.member_count < 3 ||
            server.options.failover_timeout_ms < 100) {
            fputs("dsadb: failover needs --database, three members or more (--member NAME=CONNINFO), --name "
                  "one of them, and --failover-timeout of 100 ms or more\n", stderr);
            server_stop_setup(&server);
            return 1;
        }
        if (failover_load(server.options.directory, &server.fo, error, sizeof(error)) < 0) {
            fprintf(stderr, "dsadb: failover: %s\n", error);
            server_stop_setup(&server);
            return 1;
        }
        srand((unsigned)(time(NULL) ^ ((unsigned long)getpid() << 8)));
        server.heard_at = now_seconds();
        fo_stand_later(&server, server.heard_at);
    }
    if (server.failover && server.options.failover_standby && !server.options.replica_of) {
        /* A member with no primary known: a replica that waits for one,
         * or stands for election. */
        server.replica = 1;
        db_set_standby(db, 1);
        if (db_received_open(db, 1) != DB_OK)
            fprintf(stderr, "dsadb: the standby's log: %s\n", db_last_error(db)->message);
        else if (db_receiving(db)) {
            unsigned long next;
            if (db_received_read(db, db_stream_serial(db) + 1, requeue_record, &server, &next) != DB_OK) {
                clear_queue(&server);
                (void)db_received_restart(db, db_stream_serial(db));
            }
            server.received_synced = server.queue_count ? server.queue[server.queue_count - 1].serial : 0;
        }
        fprintf(stderr, "dsadb: failover: %s waits for a primary at serial %lu (term %lu)\n", server.options.name,
                db_stream_serial(db), server.fo.term);
    } else if (server.options.replica_of) {
        char error[256];
        if (!upstream_parse(server.options.replica_of, &server.primary, error, sizeof(error))) {
            fprintf(stderr, "dsadb: --replica-of: %s\n", error);
            server_stop_setup(&server);
            return 1;
        }
        server.replica = 1;
        db_set_standby(db, 1);
        /* Its own log of what it receives: what it had received and not
         * applied waits again, and the primary sends on from there. */
        if (db_received_open(db, 1) != DB_OK)
            fprintf(stderr, "dsadb: the standby's log: %s\n", db_last_error(db)->message);
        else if (db_receiving(db)) {
            unsigned long next;
            if (db_received_read(db, db_stream_serial(db) + 1, requeue_record, &server, &next) != DB_OK) {
                clear_queue(&server);
                (void)db_received_restart(db, db_stream_serial(db));
            }
            server.received_synced = server.queue_count ? server.queue[server.queue_count - 1].serial : 0;
        }
        fprintf(stderr, "dsadb: a replica of %s:%d, from serial %lu\n", server.primary.host, server.primary.port,
                db_stream_serial(db) + 1);
    } else if (db_received_open(db, 0) == DB_OK && db_receiving(db)) {
        /* A replica's store served as a primary: what it received and had
         * not applied is applied first, as PostgreSQL's recovery replays
         * the WAL its standby received; then the log goes. */
        unsigned long next, before;
        size_t i;
        before = db_stream_serial(db);
        (void)db_received_read(db, before + 1, requeue_record, &server, &next);
        (void)db_session_use(db, NULL);
        for (i = 0; i < server.queue_count; i++) {
            db_stream_record_t r;
            r.kind = server.queue[i].kind;
            r.serial = server.queue[i].serial;
            r.seconds = server.queue[i].seconds;
            r.micros = server.queue[i].micros;
            r.bytes = server.queue[i].bytes;
            r.size = server.queue[i].size;
            if (db_stream_apply(db, &r) != DB_OK) {
                fprintf(stderr, "dsadb: applying what the standby received: %s\n", db_last_error(db)->message);
                break;
            }
        }
        clear_queue(&server);
        db_received_close(db, 1);
        if (db_stream_serial(db) != before)
            fprintf(stderr, "dsadb: applied what the standby had received, to serial %lu\n", db_stream_serial(db));
    }
    if (server.failover && !server.replica) {
        /* The cluster's first primary: term 1, fenced until a majority
         * of the members answer it. A new store is written once first,
         * so that the others can copy it (a base backup needs pages). */
        if (!server.fo.term) server.fo.term = 1;
        if (!db_store_pages(db) && db_compact(db) != DB_OK)
            fprintf(stderr, "dsadb: failover: the new store: %s\n", db_last_error(db)->message);
        fo_lead(&server, 0);
    }
    {
        int tcp;
        tcp = server.options.host && *server.options.host;
        fprintf(stderr, "dsadb: serving %s%s%s%s on port %d\n", tcp ? server.options.host : "",
                tcp && server.options.socket_directory ? " and " : "",
                server.options.socket_directory ? "a Unix socket in " : "",
                server.options.socket_directory ? server.options.socket_directory : "", server.options.port);
        if (server.options.cql_port)
            fprintf(stderr, "dsadb: CQL's native protocol on port %d\n", server.options.cql_port);
        if (server.options.mongo_port)
            fprintf(stderr, "dsadb: MongoDB's wire protocol on port %d\n", server.options.mongo_port);
        if (server.options.redis_port)
            fprintf(stderr, "dsadb: Redis's protocol on port %d\n", server.options.redis_port);
        if (tcp && server.options.auth == DB_AUTH_TRUST && strcmp(server.options.host, "127.0.0.1") &&
            strcmp(server.options.host, "localhost") && strcmp(server.options.host, "::1"))
            fprintf(stderr, "dsadb: warning: trust authentication on %s: whoever reaches the port connects as "
                    "any user (--auth scram-sha-256 asks for passwords)\n", server.options.host);
    }
    capacity = 0;
    fds = NULL;
#ifdef SERVER_EPOLL
    /* The epoll set: the listeners, and each connection as it comes. */
    server.epfd = epoll_create(64);
    if (server.epfd >= 0) (void)fcntl(server.epfd, F_SETFD, FD_CLOEXEC);
    for (k = 0; server.epfd >= 0 && k < server.listener_count; k++) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = &server.listeners[k];
        if (epoll_ctl(server.epfd, EPOLL_CTL_ADD, server.listeners[k], &ev) != 0) {
            close(server.epfd);
            server.epfd = -1;
        }
    }
#endif
    if (server.options.redis_port && !redis_start(&server)) {
        fprintf(stderr, "dsadb: %s\n", db_last_error(db)->message);
        server_stop_setup(&server);
        return 1;
    }
    syncer_start(&server);
    if (options->io_threads || options->engine_threads || server.syncer) forking = &server;
    io_start(&server);
    if (!engines_start(&server)) {
        forking = NULL;
        io_end(&server);
        server_stop_setup(&server);
        return 1;
    }
    server.profile = (server_profile_t *)calloc(1, sizeof(*server.profile));
    if (server.profile) server.profile->reset_at = db_stats_reset_time(db);
    while (!stopping) {
        client_t *c, **at;
        size_t n;
        int pending, budget, wait_ms, sweep, closing, vacuums;
        long round_at;
        /* pg_stat_reset() ran: what the server measures starts again. */
        if (server.profile && db_stats_reset_time(db) != server.profile->reset_at) profile_reset(&server);
        /* The log's sync that ended: its replies; the next begins. */
        if (!syncer_collect(&server)) sync_failed(&server);
        /* The engine threads' finished statements: their replies, or the
         * primary runs them. */
        engines_collect(&server);
        /* The round visits the connections on the visit list: those
         * with something to do (keeps_visit), input or a reply come;
         * every connection when no epoll set watches them, and every
         * 100 ms (timeouts). */
        round_at = now_ms();
        sweep = server.epfd < 0 || round_at - server.swept_at >= 100 || round_at < server.swept_at;
        if (sweep) {
            server.swept_at = round_at;
            for (c = server.clients; c; c = c->next) visit_client(&server, c);
        }
        /* The round: every connection's complete messages, the database's
         * holder alone while there is one. */
        pending = 0;
        engines_round(&server);
        /* Write-behind: the round's commits share one write of the log's
         * last page, here after them, before any reply of theirs goes. */
        db_set_write_behind(db, server.options.write_behind);
        for (c = server.visit; c; c = c->visit_next) {
            budget = ROUND_MESSAGES;
            server.running = c;
            if (!c->closing && !handle_messages(&server, c, &budget)) c->closing = 2;
            server.running = NULL;
            if (budget == 0) pending = 1;
        }
        db_set_write_behind(db, 0);
        if (db_write_behind_flush(db) != DB_OK) behind_failed(&server);
        /* CREATE INDEX CONCURRENTLY: each build's next rows, between the
         * rounds, in the database's own session (no transaction): writes
         * of the round go on and keep the rows already linked. While a
         * connection holds the database, builds wait. A cancelled one is
         * dropped; a finished one's statement runs again. */
        for (c = server.visit; c; c = c->visit_next) {
            int done;
            double started, took;
            if (!c->building || c->closing || server.owner) continue;
            done = 1;
            if (!c->build_rows) c->build_rows = BUILD_ROWS;
            if (c->cancel_pending) db_index_build_cancel(db, c->build_table, c->build_index);
            else if (db_session_use(db, NULL) != DB_OK) done = 0;
            else {
                started = now_seconds();
                (void)db_index_build_step(db, c->build_table, c->build_index, c->build_rows, &done);
                took = now_seconds() - started;
                if (took < 0.0005 && c->build_rows < BUILD_ROWS_MAX) c->build_rows *= 2;
                else if (took > 0.002 && c->build_rows > BUILD_ROWS_MIN) c->build_rows /= 2;
            }
            if (done) {
                c->building = 0;
                server.woken = 1;
            } else pending = 1;
        }
        /* VACUUM of a paged writer: its compaction in the background goes
         * on between the rounds, in the database's own session, the
         * commits of the rounds copied over to the new generation, which
         * it switches to once caught up; then the statement runs again. */
        vacuums = 0;
        for (c = server.visit; c; c = c->visit_next) {
            db_compaction_stats_t stats;
            if (!c->vacuuming || c->closing) continue;
            if (c->cancel_pending) {
                c->cancel_pending = 0;
                c->vacuuming = 0;
                c->vacuum_ended = 3;
                server.woken = 1;
                continue;
            }
            if (!vacuums && !server.owner && db_session_use(db, NULL) == DB_OK) db_compaction_poll(db);
            (void)db_compaction_stats(db, &stats);
            if (stats.finished + stats.abandoned != c->vacuum_ends || !stats.running) {
                c->vacuuming = 0;
                c->vacuum_ended = stats.finished != c->vacuum_finished ? 1 : 2;
                server.woken = 1;
            } else vacuums = 1;
        }
        /* Logical replication's subscriptions (logical.c). */
        subscribers_sync(&server);
        if (server.subscribers) subscribers_run(&server);
        /* A replica: its primary's records applied (synced below). */
        if (server.replica) {
            replica_connect(&server);
            if (server.upstream) {
                char error[256];
                /* Past 64 MiB queued (a delayed or paused replay), the
                 * reading waits, and the primary's sending with it. */
                upstream_hold(server.upstream, server.queue_bytes > 64UL * 1024UL * 1024UL);
                if (!upstream_alive(server.upstream, server.options.receiver_timeout_ms, error, sizeof(error)) ||
                    !upstream_step(server.upstream, enqueue_record, &server, error, sizeof(error))) {
                    /* Failover: changes past where the leader's history left
                     * this one's; started again, the server is cut back. */
                    if (server.failover && strstr(error, "rewind it")) {
                        fprintf(stderr, "dsadb: failover: %s holds changes the leader's history does not: it "
                                "stops, and started again it is cut back to follow %s\n", fo_name(&server),
                                server.fo.leader);
                        server.superseded = 1;
                    }
                    replica_disconnect(&server, error);
                }
                else if (server.received_dirty && db_received_sync(db) != DB_OK) {
                    /* What was received is not held: the primary sends it again. */
                    sprintf(error, "the standby's log: %.200s", db_last_error(db)->message);
                    replica_disconnect(&server, error);
                } else {
                    char identity[17];
                    const char *history;
                    if (server.received_dirty) {
                        /* Synced once for the round's records: confirmed as flushed. */
                        server.received_dirty = 0;
                        server.received_synced = db_received_last(db);
                    }
                    if (upstream_switched(server.upstream, identity, &history))
                        follow_history(&server, identity, history);
                }
            }
            replica_apply(&server);
            if (db_promote_requested(db)) promote(&server);
        }
        if (server.failover) {
            /* Automatic failover: the replica's clock and elections, the
             * primary's lease; a promotion won leads its term. */
            if (server.replica) fo_replica(&server);
            else if (server.fo_winning) {
                server.fo_winning = 0;
                fo_lead(&server, 1);
            } else fo_primary(&server);
            if (server.superseded) stopping = 1;
        }
        /* Writes the engine threads ran: their rows applied here, last,
         * so that the round's statements went to the copies before them. */
        engines_apply(&server);
        /* One sync for the commits of the round, here or on its thread;
         * then the replies that waited for it. */
        if (!sync_owed_now(&server)) sync_failed(&server);
        if (server.profile && !server.syncer) server.profile->commit_count = 0;
        if (server.upstream && upstream_streaming(server.upstream) && !db_sync_owed(db))
            upstream_feedback(server.upstream, upstream_received(server.upstream) > replica_flushed(&server) ?
                              upstream_received(server.upstream) : replica_flushed(&server), replica_flushed(&server),
                              db_stream_serial(db));
        pump_walsenders(&server);
        /* Synchronous replication: the replies the standbys' confirmations free. */
        sync_compute(&server);
        /* The visited connections' replies go out, those another's
         * statement gave one (NOTIFY) too: the list is taken, and those
         * that keep something to do go on the next one. */
        closing = 0;
        {
            client_t *list;
            size_t writes;
            list = server.visit;
            server.visit = NULL;
            server.visit_tail = &server.visit;
            /* Released, then written: by the I/O threads too when there
             * are enough. */
            writes = 0;
            for (c = list; c; c = c->visit_next) {
                if (!disk_holds(&server, c) && !sync_holds(&server, c) && !holds_pipeline(c)) release_held(c);
                if (c->out.failed || c->in.failed) c->closing = 2;
                c->io_ok = 1;
                if (!c->out.used) continue;
                if (io_shared(&server, c) && io_room(&server, writes + 1)) server.io_jobs[writes++] = c;
                else c->io_ok = flush_client(c);
            }
            io_run(&server, server.io_jobs, writes, IO_WRITE);
            while ((c = list) != NULL) {
                list = c->visit_next;
                c->listed = 0;
                if (!c->io_ok) c->closing = 2;
                closing |= c->closing;
#ifdef SERVER_EPOLL
                if (server.epfd >= 0 && c->closing != 2) {
                    int want;
                    want = (c->closing ? 0 : 1) | (c->out.used || c->tls_want_write ? 2 : 0);
                    if (want != c->watched) {
                        struct epoll_event ev;
                        memset(&ev, 0, sizeof(ev));
                        ev.events = (want & 1 ? EPOLLIN : 0) | (want & 2 ? EPOLLOUT : 0);
                        ev.data.ptr = c;
                        if (epoll_ctl(server.epfd, EPOLL_CTL_MOD, c->fd, &ev) == 0) c->watched = want;
                    }
                }
#endif
                if (keeps_visit(c)) visit_client(&server, c);
            }
        }
        /* A connection that has not authenticated within a minute is
         * closed (PostgreSQL's authentication_timeout). */
        {
            time_t clock_now;
            clock_now = time(NULL);
            for (c = server.visit; c; c = c->visit_next)
                if ((c->startup || c->auth) && !c->closing && clock_now - c->active >= 60) {
                    send_error_fields(c, "FATAL", "08006", "canceling authentication due to timeout", 0);
                    release_held(c);
                    (void)flush_client(c);
                    c->closing = 2;
                    closing = 1;
                }
        }
        /* Idle in a transaction block too long: rolled back and closed. */
        if (server.options.idle_transaction_ms > 0 && sweep)
            for (c = server.clients; c; c = c->next) {
                if ((c != server.owner && !c->in_transaction) || c->waits_for || c->closing) continue;
                if ((time(NULL) - c->active) * 1000L < server.options.idle_transaction_ms) continue;
                send_error_fields(c, "FATAL", "25P03", "terminating connection due to idle-in-transaction timeout", 0);
                release_held(c);
                (void)flush_client(c);
                c->closing = 2;
                closing = 1;
            }
        if (closing) {
            /* The visit list loses the connections about to go. */
            for (at = &server.visit; *at; ) {
                c = *at;
                if (c->closing == 2 || (c->closing == 1 && !c->out.used)) *at = c->visit_next;
                else at = &c->visit_next;
            }
            server.visit_tail = at;
            for (at = &server.clients; *at; ) {
                c = *at;
                if (c->closing == 2 || (c->closing == 1 && !c->out.used)) {
                    *at = c->next;
                    free_client(&server, c);
                } else at = &c->next;
            }
        }
        /* What the wait watches: the epoll set (the listeners and the
         * connections), or else the listeners and every connection; the
         * upstream, the subscriptions' connections. */
        n = (size_t)server.listener_count + 2;
        if (server.epfd < 0)
            for (c = server.clients; c; c = c->next) n++;
        {
            subscriber_t *w;
            for (w = server.subscribers; w; w = w->next) n++;
        }
        if (n > capacity) {
            struct pollfd *grown;
            grown = (struct pollfd *)realloc(fds, n * 2 * sizeof(*fds));
            if (!grown) break;
            fds = grown;
            capacity = n * 2;
        }
        n = 0;
        if (server.epfd < 0) {
            for (k = 0; k < server.listener_count; k++, n++) {
                fds[n].fd = server.listeners[k];
                fds[n].events = POLLIN;
                fds[n].revents = 0;
            }
            for (c = server.clients; c; c = c->next, n++) {
                fds[n].fd = c->fd;
                fds[n].events = (short)((c->closing ? 0 : POLLIN) | (c->out.used || c->tls_want_write ? POLLOUT : 0));
                fds[n].revents = 0;
            }
        }
        if (server.upstream) {
            /* The replica's connection to its primary. */
            fds[n].fd = upstream_fd(server.upstream);
            fds[n].events = (short)((upstream_wants_read(server.upstream) ? POLLIN : 0) |
                                    (upstream_wants_write(server.upstream) ? POLLOUT : 0));
            fds[n].revents = 0;
            n++;
        }
        {
            /* Subscriptions' connections to their publishers. */
            subscriber_t *w;
            for (w = server.subscribers; w; w = w->next) {
                if (!w->up) continue;
                fds[n].fd = upstream_fd(w->up);
                fds[n].events = (short)((upstream_wants_read(w->up) ? POLLIN : 0) |
                                        (upstream_wants_write(w->up) ? POLLOUT : 0));
                fds[n].revents = 0;
                n++;
                if (w->head && !server.owner) pending = 1;
            }
        }
        /* A background compaction's renumbering goes to the replicas and the
         * engine threads' copies with the change stream (background.c); a
         * base backup, which copies the store's pages, holds it off. */
        {
            int copying;
            for (c = server.clients, copying = 0; c && !copying; c = c->next) copying = c->walsender == WAL_BACKUP;
            if (!copying) db_set_stream_renumbering(db, 1);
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
        for (c = server.visit; c && !pending; c = c->visit_next)
            if (c->login_pending && !c->closing && !(server.owner && server.owner != c) && !server.draining)
                pending = 1;
        /* lock_timeout: a wait past its deadline runs its statement
         * again, which fails; the poll wakes for the next deadline. */
        wait_ms = 1000;
        for (c = server.visit; c; c = c->visit_next)
            if (c->waits_for && c->wait_deadline) {
                long left;
                left = c->wait_deadline - now_ms();
                if (left <= 0) {
                    c->waits_for = NULL;
                    server.woken = 1;
                } else if (left < wait_ms) wait_ms = (int)left;
            }
        /* Notifications other protocols' commits sent (a trigger's). */
        deliver_notifications(&server);
        /* Redis's blocking pops: keys that changed, deadlines passed. */
        redis_timers(&server, &wait_ms);
        if (server.woken) pending = 1;
        server.woken = 0;
        /* A compaction a VACUUM waits for: its child's word, its slices. */
        if (vacuums && wait_ms > 5) wait_ms = 5;
        /* A replica waiting to connect again; records a socket held back. */
        if (server.replica && !server.upstream && wait_ms > 500) wait_ms = 500;
        /* Failover: the lease's keepalives and the election clock. */
        if (server.failover && wait_ms > server.options.failover_timeout_ms / 16)
            wait_ms = (int)(server.options.failover_timeout_ms / 16) + 1;
        if (server.apply_blocked_since && server.options.standby_delay_ms >= 0) {
            /* Wake when max_standby_streaming_delay runs out. */
            double left;
            left = (double)server.options.standby_delay_ms - (now_seconds() - server.apply_blocked_since) * 1000.0;
            if (left < 1) left = 1;
            if (left < (double)wait_ms) wait_ms = (int)left;
        }
        {
            /* Records to apply: now, or when recovery_min_apply_delay lets them. */
            double wait;
            wait = apply_wait(&server);
            if (wait == 0 && !server.apply_blocked_since) pending = 1;
            else if (wait > 0 && wait < (double)wait_ms) wait_ms = (int)wait + 1;
        }
#ifdef SERVER_EPOLL
        if (server.epfd >= 0) {
            /* The epoll set alone: epoll_wait() waits; with the upstream or
             * a subscription's connection, poll() waits on them and the
             * set. A ready listener accepts; a ready connection reads or
             * writes, and the next round visits it. */
            struct epoll_event events[256];
            int got, e, reads;
            if (n) {
                fds[n].fd = server.epfd;
                fds[n].events = POLLIN;
                fds[n].revents = 0;
                if (poll(fds, (nfds_t)(n + 1), pending ? 0 : wait_ms) < 0 && errno != EINTR) break;
                got = (fds[n].revents & POLLIN) ? epoll_wait(server.epfd, events, 256, 0) : 0;
            } else {
                got = epoll_wait(server.epfd, events, 256, pending ? 0 : wait_ms);
                if (got < 0 && errno != EINTR) break;
            }
            reads = 0;
            for (e = 0; e < got; e++) {
                if (server.engines && events[e].data.ptr == (void *)&server.engines->wake[0]) {
                    server.engines_woken = 1;
                    continue;
                }
                if (server.syncer && events[e].data.ptr == (void *)&server.syncer->wake[0]) {
                    server.syncer_woken = 1;
                    continue;
                }
                for (k = 0; k < server.listener_count && events[e].data.ptr != (void *)&server.listeners[k]; k++)
                    continue;
                if (k < server.listener_count) {
                    accept_client(&server, server.listeners[k], server.listener_local[k]);
                    continue;
                }
                c = (client_t *)events[e].data.ptr;
                if ((events[e].events & EPOLLOUT) && !flush_client(c)) c->closing = 2;
                if (events[e].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
                    if (c->cql && !c->cql_sniffed) cql_sniff(&server, c);
                    if (io_shared(&server, c) && io_room(&server, (size_t)reads + 1)) server.io_jobs[reads++] = c;
                    else if (!read_client(c)) c->closing = c->out.used ? 1 : 2;
                }
                visit_client(&server, c);
            }
            /* The ready connections read, by the I/O threads too. */
            io_run(&server, server.io_jobs, (size_t)reads, IO_READ);
            for (e = 0; e < reads; e++) {
                c = server.io_jobs[e];
                if (!c->io_ok) c->closing = c->out.used ? 1 : 2;
            }
            continue;
        }
#endif
        if (poll(fds, (nfds_t)n, pending ? 0 : wait_ms) < 0 && errno != EINTR) break;
        n = (size_t)server.listener_count;
        for (c = server.clients; c; c = c->next, n++) {
            if (fds[n].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (c->cql && !c->cql_sniffed) cql_sniff(&server, c);
                if (!read_client(c)) c->closing = c->out.used ? 1 : 2;
            }
            if ((fds[n].revents & POLLOUT) && !flush_client(c)) c->closing = 2;
        }
        for (k = 0; k < server.listener_count; k++)
            if (fds[k].revents & POLLIN) accept_client(&server, server.listeners[k], server.listener_local[k]);
    }
    forking = NULL;
    engines_stop(&server);
    if (!syncer_stop(&server)) sync_failed(&server);
    io_end(&server);
    while (server.clients) {
        client_t *c;
        c = server.clients;
        server.clients = c->next;
        free_client(&server, c);
    }
    free(server.io_jobs);
    free(server.type_oids);
    if (server.profile) free(server.profile->commit_ends);
    free(server.profile);
    while (server.subscribers) {
        subscriber_t *w;
        w = server.subscribers;
        server.subscribers = w->next;
        subscriber_free(&server, w);
    }
    if (server.epfd >= 0) close(server.epfd);
    (void)db_session_use(db, NULL);
    (void)db_sync(db);
    db_set_group_commit(db, 0);
    db_set_activity_source(db, NULL, NULL);
    db_set_statement_source(db, NULL, NULL);
    db_set_progress_handler(db, 0, NULL, NULL);
    if (server.random_fd >= 0) close(server.random_fd);
    upstream_close(server.upstream);
    clear_queue(&server);
    free(server.queue);
    ring_clear(&server);
    free(server.ring);
    server_stop_setup(&server);
    free(fds);
#ifdef DSADB_TLS
    if (server.tls) SSL_CTX_free(server.tls);
#endif
    fputs("dsadb: stopped\n", stderr);
    return server.superseded ? DB_SERVE_SUPERSEDED : 0;
}
