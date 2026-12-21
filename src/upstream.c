/* A replica's connection to its primary, as libpq would make it: a
 * startup message with replication=dsadb, authentication (trust, a
 * cleartext password, or SCRAM-SHA-256), IDENTIFY_SYSTEM (the primary's
 * history must be the replica's), then BASE_BACKUP (a new replica's
 * pages) or START_REPLICATION SERIAL n (the change stream from serial n,
 * in CopyBoth mode: 'w' frames of records from the primary, 'k'
 * keepalives; 'r' status updates from the replica).
 *
 * The connection is non-blocking, a state machine stepped as its socket
 * is ready, so the replica's server polls it beside its clients; a base
 * backup runs the same machine in a blocking loop.
 *
 * Frames (in CopyData; integers big-endian):
 *   'w' serial(8) seconds(8) micros(4) kind(1) bytes    a change record
 *   'k' serial(8) seconds(8) reply(1)                   a keepalive
 *   'p' page(4) data(4096)                              a base backup's page
 *   'r' written(8) flushed(8) applied(8) seconds(8) reply(1)   status */
#define _POSIX_C_SOURCE 200809L
#include "upstream.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PAGE_BYTES 4096
#define MESSAGE_LIMIT (64UL * 1024UL * 1024UL)
/* What is read ahead of the parsing: 16 MiB, or one message larger. */
#define READ_AHEAD (16UL * 1024UL * 1024UL)

enum { UP_CONNECTING, UP_AUTH, UP_IDENTIFY, UP_START, UP_STREAMING, UP_BACKUP, UP_DONE, UP_FAILED, UP_COMMAND };

#define COMMAND_COLUMNS 8

struct upstream {
    int fd, state, backup;
    upstream_conninfo_t ci;
    unsigned long from, received;
    char expected[17], primary[17];
    char history[4096];             /* The primary's ancestors (IDENTIFY_SYSTEM's history). */
    int switched;                   /* Its history began from this replica's: followed. */
    unsigned char *in;
    size_t in_used, in_capacity;
    unsigned char *out;
    size_t out_used, out_sent, out_capacity;
    db_scram_client_t scram;
    double last_receipt, last_feedback, started;
    int pinged;                     /* Asked the primary for a reply since it last spoke. */
    int hold;                       /* The replica's queue is full: nothing read. */
    unsigned long written, flushed, applied;
    char error[256];
    /* A base backup: the store written, the label's serial and pages. */
    db_t *target;
    unsigned long backup_serial, backup_pages, pages_written;
    int copy_done;
    unsigned long primary_serial;   /* IDENTIFY_SYSTEM's xlogpos. */
    /* A refresh: what the label says; the first page the primary sends. */
    char since[17], since_check[9], since_kept[9], backup_instance[17];
    char publication[256];          /* A logical subscription's: START_REPLICATION LOGICAL. */
    unsigned long since_page, backup_first;
    /* upstream_command: the command, and its row's columns. */
    char command[256];
    char cells[COMMAND_COLUMNS][128];
    int got_row;
};

static double now_seconds(void)
{
    struct timeval t;
    if (gettimeofday(&t, NULL) != 0) return (double)time(NULL);
    return (double)t.tv_sec + (double)t.tv_usec / 1e6;
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] << 24 | (unsigned long)p[1] << 16 | (unsigned long)p[2] << 8 | p[3];
}

static unsigned long get64(const unsigned char *p)
{
    return ((get32(p) << 16) << 16) | get32(p + 4);
}

static void put32(unsigned char *p, unsigned long n)
{
    p[0] = (unsigned char)(n >> 24);
    p[1] = (unsigned char)(n >> 16);
    p[2] = (unsigned char)(n >> 8);
    p[3] = (unsigned char)n;
}

static void put64(unsigned char *p, unsigned long n)
{
    put32(p, (n >> 16) >> 16);
    put32(p + 4, n & 0xFFFFFFFFUL);
}

/* ---- conninfo ------------------------------------------------------------ */

static void copy_value(char *to, size_t room, const char *from)
{
    size_t n;
    n = strlen(from);
    if (n >= room) n = room - 1;
    memcpy(to, from, n);
    to[n] = '\0';
}

int upstream_parse(const char *conninfo, upstream_conninfo_t *out, char *error, size_t room)
{
    const char *p;
    memset(out, 0, sizeof(*out));
    strcpy(out->host, "localhost");
    strcpy(out->user, "dsadb");
    strcpy(out->dbname, "dsadb");
    strcpy(out->application, "replica");
    out->port = 5432;
    p = conninfo;
    while (*p) {
        char key[64], value[256];
        size_t k, v;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        for (k = 0; *p && *p != '=' && *p != ' ' && k < sizeof(key) - 1; p++) key[k++] = *p;
        key[k] = '\0';
        while (*p == ' ') p++;
        if (*p != '=') {
            sprintf(error, "%.*s", (int)(room > 80 ? 80 : room - 1), "conninfo: expected key=value");
            return 0;
        }
        p++;
        while (*p == ' ') p++;
        v = 0;
        if (*p == '\'') {
            for (p++; *p && *p != '\''; p++) {
                if (*p == '\\' && p[1]) p++;
                if (v < sizeof(value) - 1) value[v++] = *p;
            }
            if (*p == '\'') p++;
        } else
            for (; *p && *p != ' ' && *p != '\t'; p++)
                if (v < sizeof(value) - 1) value[v++] = *p;
        value[v] = '\0';
        if (!strcmp(key, "host") || !strcmp(key, "hostaddr")) {
            copy_value(out->host, sizeof(out->host), value);
        } else if (!strcmp(key, "port")) {
            out->port = atoi(value);
        } else if (!strcmp(key, "user")) {
            copy_value(out->user, sizeof(out->user), value);
        } else if (!strcmp(key, "password")) {
            copy_value(out->password, sizeof(out->password), value);
        } else if (!strcmp(key, "dbname")) {
            copy_value(out->dbname, sizeof(out->dbname), value);
        } else if (!strcmp(key, "application_name")) {
            copy_value(out->application, sizeof(out->application), value);
        } else if (!strcmp(key, "connect_timeout")) {
            out->connect_timeout = atoi(value);
        }
    }
    if (out->port <= 0 || out->port > 65535) {
        sprintf(error, "%.*s", (int)(room > 80 ? 80 : room - 1), "conninfo: invalid port");
        return 0;
    }
    return 1;
}

void upstream_describe(const upstream_conninfo_t *ci, char *out, size_t room)
{
    char text[512];
    sprintf(text, "host=%.200s port=%d user=%.60s dbname=%.60s application_name=%.60s", ci->host, ci->port,
            ci->user, ci->dbname, ci->application);
    strncpy(out, text, room - 1);
    out[room - 1] = '\0';
}

/* ---- buffers --------------------------------------------------------------- */

static int out_room(upstream_t *u, size_t n)
{
    if (u->out_sent && u->out_sent == u->out_used) u->out_sent = u->out_used = 0;
    if (u->out_used + n > u->out_capacity) {
        size_t want;
        unsigned char *grown;
        want = u->out_capacity ? u->out_capacity : 1024;
        while (want < u->out_used + n) want *= 2;
        grown = (unsigned char *)realloc(u->out, want);
        if (!grown) return 0;
        u->out = grown;
        u->out_capacity = want;
    }
    return 1;
}

static void fail(upstream_t *u, const char *message)
{
    if (u->state != UP_FAILED) {
        strncpy(u->error, message, sizeof(u->error) - 1);
        u->error[sizeof(u->error) - 1] = '\0';
    }
    u->state = UP_FAILED;
}

/* A message: its type, then its length and body (len counts itself). */
static void send_message(upstream_t *u, int type, const void *body, size_t n)
{
    unsigned char head[5];
    if (!out_room(u, n + 5)) {
        fail(u, "out of memory");
        return;
    }
    head[0] = (unsigned char)type;
    put32(head + 1, (unsigned long)(n + 4));
    memcpy(u->out + u->out_used, head, 5);
    if (n) memcpy(u->out + u->out_used + 5, body, n);
    u->out_used += n + 5;
}

static void send_query(upstream_t *u, const char *sql)
{
    send_message(u, 'Q', sql, strlen(sql) + 1);
}

static void send_startup(upstream_t *u)
{
    unsigned char body[1024];
    size_t n;
    const char *pairs[8];
    int i;
    pairs[0] = "user"; pairs[1] = u->ci.user;
    pairs[2] = "database"; pairs[3] = u->ci.dbname;
    pairs[4] = "replication"; pairs[5] = "dsadb";
    pairs[6] = "application_name"; pairs[7] = u->ci.application;
    n = 8;
    put32(body + 4, 196608UL);
    for (i = 0; i < 8; i++) {
        size_t k;
        k = strlen(pairs[i]) + 1;
        memcpy(body + n, pairs[i], k);
        n += k;
    }
    body[n++] = 0;
    put32(body, (unsigned long)n);
    if (!out_room(u, n)) {
        fail(u, "out of memory");
        return;
    }
    memcpy(u->out + u->out_used, body, n);
    u->out_used += n;
}

static void flush_out(upstream_t *u)
{
    while (u->out_sent < u->out_used && u->state != UP_FAILED) {
        ssize_t n;
        n = send(u->fd, u->out + u->out_sent, u->out_used - u->out_sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) {
            char text[160];
            sprintf(text, "cannot send to the primary: %.100s", strerror(errno));
            fail(u, text);
            return;
        }
        u->out_sent += (size_t)n;
    }
    if (u->out_sent == u->out_used) u->out_sent = u->out_used = 0;
}

/* ---- the handshake and the stream ------------------------------------------ */

static void send_feedback_now(upstream_t *u, int reply)
{
    unsigned char body[34];
    body[0] = 'r';
    put64(body + 1, u->written);
    put64(body + 9, u->flushed);
    put64(body + 17, u->applied);
    put64(body + 25, (unsigned long)time(NULL));
    body[33] = (unsigned char)reply;
    send_message(u, 'd', body, sizeof(body));
    u->last_feedback = now_seconds();
}

void upstream_feedback(upstream_t *u, unsigned long written, unsigned long flushed, unsigned long applied)
{
    if (!u || u->state != UP_STREAMING) return;
    if (written == u->written && flushed == u->flushed && applied == u->applied &&
        now_seconds() - u->last_feedback < 10.0) return;
    u->written = written;
    u->flushed = flushed;
    u->applied = applied;
    send_feedback_now(u, 0);
    flush_out(u);
}

static void error_message(upstream_t *u, const unsigned char *body, size_t n)
{
    char text[256], code[8];
    size_t i;
    text[0] = code[0] = '\0';
    for (i = 0; i < n && body[i];) {
        int field;
        const char *value;
        field = body[i++];
        value = (const char *)body + i;
        if (field == 'M') sprintf(text, "%.200s", value);
        else if (field == 'C') sprintf(code, "%.5s", value);
        while (i < n && body[i]) i++;
        i++;
    }
    {
        char full[256];
        sprintf(full, "the primary: %.200s%s%s%s", text[0] ? text : "error", code[0] ? " (" : "", code, code[0] ? ")" : "");
        fail(u, full);
    }
}

static void authenticate(upstream_t *u, const unsigned char *body, size_t n)
{
    unsigned long code;
    char out[512];
    size_t k;
    if (n < 4) {
        fail(u, "the primary sent a malformed authentication request");
        return;
    }
    code = get32(body);
    if (code == 0) return;
    if (code == 3) {
        if (!u->ci.password[0]) {
            fail(u, "the primary asks for a password (password= in the conninfo)");
            return;
        }
        send_message(u, 'p', u->ci.password, strlen(u->ci.password) + 1);
        return;
    }
    if (code == 10) {
        unsigned char first[256];
        size_t m;
        if (!u->ci.password[0]) {
            fail(u, "the primary asks for a password (password= in the conninfo)");
            return;
        }
        k = db_scram_client_first(&u->scram, out, sizeof(out));
        if (!k) {
            fail(u, "cannot begin SCRAM");
            return;
        }
        m = strlen("SCRAM-SHA-256") + 1;
        memcpy(first, "SCRAM-SHA-256", m);
        put32(first + m, (unsigned long)k);
        memcpy(first + m + 4, out, k);
        send_message(u, 'p', first, m + 4 + k);
        return;
    }
    if (code == 11) {
        k = db_scram_client_final(&u->scram, u->ci.password, (const char *)body + 4, n - 4, out, sizeof(out));
        if (!k) {
            fail(u, "the primary's SCRAM message is malformed");
            return;
        }
        send_message(u, 'p', out, k);
        return;
    }
    if (code == 12) {
        if (!db_scram_client_verify(&u->scram, (const char *)body + 4, n - 4))
            fail(u, "the primary's SCRAM signature is wrong: it does not know the password");
        return;
    }
    fail(u, "the primary asks for an authentication method this replica lacks");
}

/* A DataRow's first columns, each as text into the outs (NULL: skip). */
static void row_columns(const unsigned char *body, size_t n, char *outs[], size_t count, size_t width)
{
    size_t i, at, columns;
    if (n < 2) return;
    columns = ((size_t)body[0] << 8) | body[1];
    at = 2;
    for (i = 0; i < columns && i < count && at + 4 <= n; i++) {
        unsigned long size;
        size = get32(body + at);
        at += 4;
        if (size == 0xFFFFFFFFUL) continue;
        if (at + size > n) return;
        if (outs[i]) {
            size_t k;
            k = size < width - 1 ? size : width - 1;
            memcpy(outs[i], body + at, k);
            outs[i][k] = '\0';
        }
        at += size;
    }
}

/* Column index of a DataRow, into out (width bytes with its NUL). */
static void row_column(const unsigned char *body, size_t n, size_t index, char *out, size_t width)
{
    size_t i, at, columns;
    out[0] = '\0';
    if (n < 2) return;
    columns = ((size_t)body[0] << 8) | body[1];
    at = 2;
    for (i = 0; i < columns && at + 4 <= n; i++) {
        unsigned long size;
        size = get32(body + at);
        at += 4;
        if (size == 0xFFFFFFFFUL) size = 0;
        if (at + size > n) return;
        if (i == index) {
            size_t k;
            k = size < width - 1 ? size : width - 1;
            memcpy(out, body + at, k);
            out[k] = '\0';
            return;
        }
        at += size;
    }
}

static int on_message(upstream_t *u, int type, const unsigned char *body, size_t n,
                      int (*fn)(void *user, const db_stream_record_t *record), void *user)
{
    char query[96];
    switch (type) {
    case 'E': error_message(u, body, n); return 0;
    case 'N': case 'S': case 'K': case 'T': case 'C': return 0;
    case 'R': authenticate(u, body, n); return 0;
    case 'Z':
        if (u->state == UP_AUTH && u->backup == 3) {
            /* upstream_command: its command, then the answer. */
            send_query(u, u->command);
            u->state = UP_COMMAND;
        } else if (u->state == UP_COMMAND) {
            u->state = UP_DONE;
        } else if (u->state == UP_AUTH) {
            send_query(u, "IDENTIFY_SYSTEM");
            u->state = UP_IDENTIFY;
        } else if (u->state == UP_IDENTIFY) {
            if (!u->primary[0]) {
                fail(u, "the primary did not identify its history");
                return 0;
            }
            if (u->expected[0] && strcmp(u->expected, u->primary)) {
                unsigned long fork;
                char text[220];
                if (!db_history_find(u->history, u->expected, &fork)) {
                    fail(u, "the primary's history is another than this replica's (identity differs): make the "
                            "replica anew");
                    return 0;
                }
                if (u->from > fork + 1) {
                    sprintf(text, "the primary's history left this replica's at serial %lu, and this replica has "
                            "changes past it: rewind it (dsadb --rewind-from) or make it anew", fork);
                    fail(u, text);
                    return 0;
                }
                /* A promoted peer, or the upstream promoted: its history
                 * began from this replica's no further than the replica
                 * has come, so the replica follows it. */
                u->switched = 1;
            }
            if (u->backup == 2) {
                /* upstream_identify: IDENTIFY_SYSTEM was all. */
                u->state = UP_DONE;
                return 0;
            }
            if (u->backup) {
                if (u->since[0]) {
                    sprintf(query, "BASE_BACKUP INCREMENTAL %.16s %lu %.8s %.8s", u->since, u->since_page,
                            u->since_check, u->since_kept);
                    send_query(u, query);
                } else send_query(u, "BASE_BACKUP");
                u->state = UP_BACKUP;
            } else if (u->publication[0]) {
                char logical[400];
                sprintf(logical, "START_REPLICATION LOGICAL %.255s SERIAL %lu", u->publication, u->from);
                send_query(u, logical);
                u->state = UP_START;
            } else {
                sprintf(query, "START_REPLICATION SERIAL %lu", u->from);
                send_query(u, query);
                u->state = UP_START;
            }
        } else if (u->state == UP_BACKUP && u->copy_done) u->state = UP_DONE;
        return 0;
    case 'D':
        if (u->state == UP_COMMAND) {
            char *outs[COMMAND_COLUMNS];
            size_t i;
            for (i = 0; i < COMMAND_COLUMNS; i++) {
                outs[i] = u->cells[i];
                u->cells[i][0] = '\0';
            }
            row_columns(body, n, outs, COMMAND_COLUMNS, sizeof(u->cells[0]));
            u->got_row = 1;
        } else if (u->state == UP_IDENTIFY) {
            char *outs[1];
            outs[0] = u->primary;
            row_columns(body, n, outs, 1, sizeof(u->primary));
            row_column(body, n, 4, u->history, sizeof(u->history));
            {
                char lsn[40], *slash;
                lsn[0] = '\0';
                row_column(body, n, 2, lsn, sizeof(lsn));
                slash = strchr(lsn, '/');
                if (slash)
                    u->primary_serial =
                        DB_LSN_SERIAL(((strtoul(lsn, NULL, 16) << 16) << 16) | strtoul(slash + 1, NULL, 16));
            }
        } else if (u->state == UP_BACKUP) {
            char identity[32], serial[32], pages[32], first[32];
            char *outs[3];
            identity[0] = serial[0] = pages[0] = first[0] = '\0';
            outs[0] = identity;
            outs[1] = serial;
            outs[2] = pages;
            row_columns(body, n, outs, 3, sizeof(identity));
            if (strcmp(identity, u->primary)) {
                fail(u, "the base backup is of another history");
                return 0;
            }
            u->backup_serial = strtoul(serial, NULL, 10);
            u->backup_pages = strtoul(pages, NULL, 10);
            row_column(body, n, 3, u->history, sizeof(u->history));
            row_column(body, n, 4, first, sizeof(first));
            row_column(body, n, 5, u->backup_instance, sizeof(u->backup_instance));
            u->backup_first = strtoul(first, NULL, 10);
            if (u->backup_first && (!u->since[0] || u->backup_first != u->since_page ||
                                    u->backup_first >= u->backup_pages)) {
                fail(u, "the base backup's first page is not the one asked for");
                return 0;
            }
            /* The pages come from the first sent on. */
            u->pages_written = u->backup_first;
        }
        return 0;
    case 'W':
        if (u->state == UP_START) u->state = UP_STREAMING;
        return 0;
    case 'H':
        return 0;
    case 'c':
        if (u->state == UP_BACKUP) {
            if (u->pages_written != u->backup_pages) {
                fail(u, "the base backup ended early");
                return 0;
            }
            u->copy_done = 1;
            return 0;
        }
        fail(u, "the primary ended the change stream");
        return 0;
    case 'd':
        u->last_receipt = now_seconds();
        u->pinged = 0;
        if (u->state == UP_BACKUP && n == 5 + PAGE_BYTES && body[0] == 'p') {
            unsigned long page;
            page = get32(body + 1);
            if (page != u->pages_written || db_store_write(u->target, page, body + 5) != DB_OK) {
                fail(u, page != u->pages_written ? "the base backup's pages came out of order" :
                        "cannot write the base backup's pages");
                return 0;
            }
            u->pages_written++;
            return 0;
        }
        if (u->state == UP_STREAMING && n >= 22 && body[0] == 'w') {
            db_stream_record_t r;
            r.serial = get64(body + 1);
            r.seconds = get64(body + 9);
            r.micros = get32(body + 17);
            r.kind = body[21];
            r.bytes = n > 22 ? body + 22 : NULL;
            r.size = n - 22;
            /* A logical stream skips what its publication does not hold. */
            if (!u->publication[0] && r.serial != u->received + 1 && u->received) {
                fail(u, "the change stream skipped a record");
                return 0;
            }
            u->received = r.serial;
            return fn ? fn(user, &r) : 0;
        }
        if (u->state == UP_STREAMING && n >= 18 && body[0] == 'k') {
            if (body[17]) send_feedback_now(u, 0);
            return 0;
        }
        fail(u, "the primary sent a frame this replica cannot read");
        return 0;
    default:
        fail(u, "the primary sent a message this replica cannot read");
        return 0;
    }
}

/* How far the input may fill: READ_AHEAD, or the message at its head. */
static size_t read_limit(const upstream_t *u)
{
    size_t whole;
    if (u->in_used < 5) return READ_AHEAD;
    whole = (size_t)get32(u->in + 1) + 1;
    return whole > READ_AHEAD ? whole : READ_AHEAD;
}

static int read_in(upstream_t *u)
{
    while (u->in_used < read_limit(u)) {
        ssize_t n;
        if (u->in_used + 65536 > u->in_capacity) {
            size_t want;
            unsigned char *grown;
            want = u->in_capacity ? u->in_capacity * 2 : 131072;
            grown = (unsigned char *)realloc(u->in, want);
            if (!grown) {
                fail(u, "out of memory");
                return 0;
            }
            u->in = grown;
            u->in_capacity = want;
        }
        n = recv(u->fd, u->in + u->in_used, u->in_capacity - u->in_used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (n == 0) {
            fail(u, "the primary closed the connection");
            return 0;
        }
        if (n < 0) {
            char text[160];
            sprintf(text, "cannot read from the primary: %.100s", strerror(errno));
            fail(u, text);
            return 0;
        }
        u->in_used += (size_t)n;
        if (u->in_capacity - u->in_used > 0) return 1;
    }
    return 1;
}

int upstream_step(upstream_t *u, int (*fn)(void *user, const db_stream_record_t *record), void *user, char *error,
                  size_t room)
{
    size_t at;
    if (u->state == UP_CONNECTING) {
        int problem;
        socklen_t size;
        struct pollfd p;
        p.fd = u->fd;
        p.events = POLLOUT;
        p.revents = 0;
        if (poll(&p, 1, 0) <= 0) return 1;
        problem = 0;
        size = sizeof(problem);
        if (getsockopt(u->fd, SOL_SOCKET, SO_ERROR, &problem, &size) != 0 || problem) {
            char text[200];
            sprintf(text, "cannot connect to the primary at %.100s:%d: %.60s", u->ci.host, u->ci.port,
                    strerror(problem ? problem : errno));
            fail(u, text);
        } else {
            send_startup(u);
            u->state = UP_AUTH;
        }
    }
    if (u->state != UP_FAILED) flush_out(u);
    if (u->state != UP_FAILED && u->state != UP_CONNECTING && !u->hold) (void)read_in(u);
    at = 0;
    while (u->state != UP_FAILED && !u->hold && u->in_used - at >= 5) {
        unsigned long length;
        int type, stop;
        type = u->in[at];
        length = get32(u->in + at + 1);
        if (length < 4 || length > MESSAGE_LIMIT) {
            fail(u, "the primary sent a message of a wrong length");
            break;
        }
        if (u->in_used - at < length + 1) break;
        stop = on_message(u, type, u->in + at + 5, length - 4, fn, user);
        at += length + 1;
        if (stop) break;
    }
    if (at) {
        memmove(u->in, u->in + at, u->in_used - at);
        u->in_used -= at;
    }
    if (u->state != UP_FAILED) flush_out(u);
    if (u->state == UP_FAILED) {
        sprintf(error, "%.*s", (int)(room - 1), u->error);
        return 0;
    }
    return 1;
}

/* ---- connecting ---------------------------------------------------------- */

static int connect_socket(const upstream_conninfo_t *ci, char *error, size_t room)
{
    int fd;
    if (ci->host[0] == '/') {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (strlen(ci->host) > 80) {
            sprintf(error, "%.*s", (int)(room - 1), "the primary's socket path is too long");
            return -1;
        }
        sprintf(addr.sun_path, "%.80s/.s.PGSQL.%d", ci->host, ci->port);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 && errno != EINPROGRESS && errno != EAGAIN) {
            char text[200];
            sprintf(text, "cannot connect to the primary at %.100s: %.60s", addr.sun_path, strerror(errno));
            sprintf(error, "%.*s", (int)(room - 1), text);
            (void)close(fd);
            return -1;
        }
        return fd;
    } else {
        struct addrinfo hints, *found, *a;
        char port[16];
        int rc;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        sprintf(port, "%d", ci->port);
        rc = getaddrinfo(ci->host, port, &hints, &found);
        if (rc != 0) {
            char text[200];
            sprintf(text, "cannot resolve the primary's host %.100s: %.60s", ci->host, gai_strerror(rc));
            sprintf(error, "%.*s", (int)(room - 1), text);
            return -1;
        }
        fd = -1;
        for (a = found; a; a = a->ai_next) {
            int one;
            fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (fd < 0) continue;
            one = 1;
            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 || errno == EINPROGRESS) break;
            (void)close(fd);
            fd = -1;
        }
        freeaddrinfo(found);
        if (fd < 0) {
            char text[200];
            sprintf(text, "cannot connect to the primary at %.100s:%d", ci->host, ci->port);
            sprintf(error, "%.*s", (int)(room - 1), text);
        }
        return fd;
    }
}

static upstream_t *make(const upstream_conninfo_t *ci, unsigned long from, const char *identity, int backup,
                        char *error, size_t room)
{
    upstream_t *u;
    u = (upstream_t *)calloc(1, sizeof(*u));
    if (!u) {
        sprintf(error, "%.*s", (int)(room - 1), "out of memory");
        return NULL;
    }
    u->ci = *ci;
    u->from = from;
    u->received = from ? from - 1 : 0;
    u->backup = backup;
    if (identity) {
        strncpy(u->expected, identity, 16);
        u->expected[16] = '\0';
    }
    u->fd = connect_socket(ci, error, room);
    if (u->fd < 0) {
        free(u);
        return NULL;
    }
    u->state = UP_CONNECTING;
    u->last_receipt = u->last_feedback = u->started = now_seconds();
    return u;
}

upstream_t *upstream_start(const upstream_conninfo_t *ci, unsigned long from, const char *identity, char *error,
                           size_t room)
{
    return make(ci, from, identity, 0, error, room);
}

upstream_t *upstream_start_logical(const upstream_conninfo_t *ci, const char *publication, unsigned long from,
                                   char *error, size_t room)
{
    upstream_t *u;
    u = make(ci, from, NULL, 0, error, room);
    if (u) sprintf(u->publication, "%.255s", publication);
    if (u && !from) u->received = 0;
    return u;
}

int upstream_fd(const upstream_t *u)
{
    return u ? u->fd : -1;
}

int upstream_wants_write(const upstream_t *u)
{
    return u && (u->state == UP_CONNECTING || u->out_sent < u->out_used);
}

int upstream_wants_read(const upstream_t *u)
{
    return u && u->state != UP_CONNECTING && !u->hold && u->in_used < read_limit(u);
}

void upstream_hold(upstream_t *u, int hold)
{
    if (u) u->hold = hold != 0;
}

int upstream_streaming(const upstream_t *u)
{
    return u && u->state == UP_STREAMING;
}

double upstream_last_receipt(const upstream_t *u)
{
    return u ? u->last_receipt : 0;
}

int upstream_alive(upstream_t *u, long receiver_timeout_ms, char *error, size_t room)
{
    double now, quiet;
    char text[200];
    if (!u) return 1;
    now = now_seconds();
    if (u->state != UP_STREAMING) {
        int limit;
        limit = u->ci.connect_timeout > 0 ? u->ci.connect_timeout : 10;
        if (u->state == UP_FAILED || now - u->started < (double)limit) return 1;
        sprintf(text, "timeout expired connecting to the primary at %.100s:%d", u->ci.host, u->ci.port);
        sprintf(error, "%.*s", (int)(room - 1), text);
        return 0;
    }
    if (receiver_timeout_ms <= 0) return 1;
    quiet = (now - u->last_receipt) * 1000.0;
    if (quiet >= (double)receiver_timeout_ms) {
        sprintf(error, "%.*s", (int)(room - 1), "terminating walreceiver due to timeout");
        return 0;
    }
    if (quiet >= (double)receiver_timeout_ms / 2 && !u->pinged) {
        /* As PostgreSQL's walreceiver: a status that asks for a reply. */
        send_feedback_now(u, 1);
        flush_out(u);
        u->pinged = 1;
    }
    return 1;
}

unsigned long upstream_received(const upstream_t *u)
{
    return u ? u->received : 0;
}

int upstream_switched(upstream_t *u, char identity[17], const char **history)
{
    if (!u || !u->switched) return 0;
    u->switched = 0;
    memcpy(identity, u->primary, 17);
    *history = u->history;
    return 1;
}

void upstream_close(upstream_t *u)
{
    if (!u) return;
    if (u->fd >= 0) {
        if (u->state != UP_FAILED && u->state != UP_CONNECTING) {
            send_message(u, 'X', NULL, 0);
            flush_out(u);
        }
        (void)close(u->fd);
    }
    free(u->in);
    free(u->out);
    free(u);
}

/* The connection driven, blocking, until its state is done: 1, or 0 with
 * an error. A base backup's pages count as hearing from the primary. */
static int run_blocking(upstream_t *u, const char *what, char *error, size_t room)
{
    double quiet;
    quiet = now_seconds();
    while (u->state != UP_DONE) {
        struct pollfd p;
        unsigned long before;
        p.fd = u->fd;
        p.events = (short)(POLLIN | (upstream_wants_write(u) ? POLLOUT : 0));
        p.revents = 0;
        if (poll(&p, 1, 1000) < 0 && errno != EINTR) {
            sprintf(error, "poll failed during %.*s", (int)(room > 40 ? room - 40 : 1), what);
            return 0;
        }
        before = u->pages_written;
        if (!upstream_step(u, NULL, NULL, error, room)) return 0;
        if (u->pages_written != before || u->state == UP_DONE) quiet = now_seconds();
        else if (now_seconds() - quiet > 60.0) {
            sprintf(error, "the primary sent nothing for a minute during %.*s", (int)(room > 60 ? room - 60 : 1), what);
            return 0;
        }
    }
    return 1;
}

int upstream_identify(const upstream_conninfo_t *ci, char identity[17], unsigned long *serial, char *history,
                      size_t history_room, char *error, size_t room)
{
    upstream_t *u;
    int ok;
    u = make(ci, 0, NULL, 2, error, room);
    if (!u) return 0;
    ok = run_blocking(u, "IDENTIFY_SYSTEM", error, room);
    if (ok && strlen(u->history) >= history_room) {
        sprintf(error, "%.*s", (int)(room - 1), "the server's history is too long");
        ok = 0;
    }
    if (ok) {
        memcpy(identity, u->primary, 17);
        *serial = u->primary_serial;
        memcpy(history, u->history, strlen(u->history) + 1);
    }
    upstream_close(u);
    return ok;
}

int upstream_command(const upstream_conninfo_t *ci, const char *command, char cells[][128], size_t columns,
                     long timeout_ms, char *error, size_t room)
{
    upstream_t *u;
    double deadline;
    size_t i;
    int ok;
    if (strlen(command) >= sizeof(u->command)) {
        sprintf(error, "%.*s", (int)(room - 1), "the command is too long");
        return 0;
    }
    u = make(ci, 0, NULL, 3, error, room);
    if (!u) return 0;
    strcpy(u->command, command);
    deadline = now_seconds() + (double)timeout_ms / 1000.0;
    ok = 1;
    while (ok && u->state != UP_DONE) {
        struct pollfd p;
        double left;
        left = deadline - now_seconds();
        if (left <= 0) {
            sprintf(error, "%.*s", (int)(room - 1), "no answer in time");
            ok = 0;
            break;
        }
        p.fd = u->fd;
        p.events = (short)(POLLIN | (upstream_wants_write(u) ? POLLOUT : 0));
        p.revents = 0;
        if (poll(&p, 1, (int)(left * 1000.0) + 1) < 0 && errno != EINTR) {
            sprintf(error, "%.*s", (int)(room - 1), "poll failed");
            ok = 0;
            break;
        }
        if (!upstream_step(u, NULL, NULL, error, room)) ok = 0;
    }
    if (ok && !u->got_row) {
        sprintf(error, "%.*s", (int)(room - 1), "the command returned no row");
        ok = 0;
    }
    for (i = 0; ok && i < columns && i < COMMAND_COLUMNS; i++) memcpy(cells[i], u->cells[i], sizeof(u->cells[i]));
    upstream_close(u);
    return ok;
}

int upstream_base_backup(const upstream_conninfo_t *ci, db_t *db, upstream_backup_t *b, char *error, size_t room)
{
    upstream_t *u;
    int ok;
    u = make(ci, 0, NULL, 1, error, room);
    if (!u) return 0;
    u->target = db;
    if (b->since && strlen(b->since) == 16 && b->since_check && strlen(b->since_check) == 8 && b->since_kept &&
        strlen(b->since_kept) == 8 && b->since_page) {
        memcpy(u->since, b->since, 17);
        memcpy(u->since_check, b->since_check, 9);
        memcpy(u->since_kept, b->since_kept, 9);
        u->since_page = b->since_page;
    }
    ok = run_blocking(u, "the base backup", error, room);
    if (ok && db_store_truncate(db, u->backup_pages) != DB_OK) {
        sprintf(error, "%.*s", (int)(room - 1), "cannot cut the base backup's store to the primary's pages");
        ok = 0;
    }
    if (ok && db_store_written(db) != DB_OK) {
        sprintf(error, "%.*s", (int)(room - 1), "cannot sync the base backup's pages");
        ok = 0;
    }
    if (ok && db_adopt_history(db, u->history) != DB_OK) {
        sprintf(error, "%.*s", (int)(room - 1), "cannot write the base backup's history");
        ok = 0;
    }
    if (ok) {
        memcpy(b->identity, u->primary, 17);
        memcpy(b->instance, u->backup_instance, 17);
        b->serial = u->backup_serial;
        b->pages = u->backup_pages;
        b->first = u->backup_first;
    }
    upstream_close(u);
    return ok;
}
