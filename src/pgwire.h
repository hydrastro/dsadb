/* PostgreSQL's protocol from the client's side, for the shell: one
 * blocking connection to a dsadb server or to PostgreSQL itself. */
#ifndef DSADB_PGWIRE_H
#define DSADB_PGWIRE_H

#include <signal.h>
#include <stddef.h>

/* Where to connect, as libpq names it. */
typedef struct pgwire_params {
    char host[256];                 /* A name or address; a directory (from /) for a Unix socket. */
    char port[16];
    char user[128];
    char password[256];
    char dbname[128];
    char sslmode[16];               /* disable, allow, prefer, require, verify-ca, verify-full */
    char sslrootcert[256];
    char application[64];
    char options[256];
    int connect_timeout;            /* Seconds; 0: no limit. */
} pgwire_params_t;

/* A postgresql:// URL or key=value pairs over p (what they name). 1, or
 * 0 with an error. */
int pgwire_parse(const char *conninfo, pgwire_params_t *p, char *error, size_t room);
/* What is still empty from PGHOST, PGPORT, PGUSER, PGDATABASE,
 * PGPASSWORD, PGSSLMODE, PGAPPNAME, PGCONNECT_TIMEOUT and the defaults:
 * a Unix socket where one listens (else localhost), port 5432, the
 * login name, a database named as the user. */
void pgwire_defaults(pgwire_params_t *p);
/* The password from ~/.pgpass (PGPASSFILE) when none is set: 1 if found. */
int pgwire_pgpass(pgwire_params_t *p);

typedef struct pgwire pgwire_t;

/* An ErrorResponse's or NoticeResponse's fields (NULL: not sent). */
typedef struct pgwire_fields {
    const char *severity, *sqlstate, *message, *detail, *hint, *position, *context;
} pgwire_fields_t;

/* What a query brings, as it comes. */
typedef struct pgwire_events {
    void *user;
    void (*columns)(void *user, int count, const char *const *names, const unsigned long *types);
    /* A row: NULL values are NULL. */
    void (*row)(void *user, int count, const char *const *values, const size_t *lengths);
    void (*complete)(void *user, const char *tag);
    void (*error)(void *user, const pgwire_fields_t *fields);
    void (*notice)(void *user, const pgwire_fields_t *fields);
    void (*notify)(void *user, long pid, const char *channel, const char *payload);
    /* COPY FROM STDIN: the next block of data, 0 at the end, -1 to fail it. */
    long (*copy_in)(void *user, char *buffer, size_t size);
    /* COPY TO STDOUT: each block. */
    void (*copy_out)(void *user, const char *data, size_t size);
} pgwire_events_t;

#define PGWIRE_OK 0
#define PGWIRE_PASSWORD 1           /* The server asks for a password, and none was given. */
#define PGWIRE_FAILED (-1)

/* A connection, logged in and ready; interrupt (may be NULL) set by a
 * signal handler cancels the query running (a CancelRequest). */
int pgwire_connect(const pgwire_params_t *p, volatile sig_atomic_t *interrupt, pgwire_t **out, char *error,
                   size_t room);
/* The SQL text through the simple query protocol, its results through
 * events. 1 while the connection lives; 0 when it was lost (error says
 * why). */
int pgwire_query(pgwire_t *c, const char *sql, const pgwire_events_t *events, char *error, size_t room);
/* The transaction's state at the last ReadyForQuery: I, T or E. */
int pgwire_status(const pgwire_t *c);
/* A ParameterStatus the server reported (server_version, is_superuser,
 * ...), or NULL. */
const char *pgwire_parameter(const pgwire_t *c, const char *name);
const pgwire_params_t *pgwire_params(const pgwire_t *c);
/* The TLS protocol and cipher in use, or NULL. */
const char *pgwire_tls(const pgwire_t *c);
long pgwire_backend_pid(const pgwire_t *c);
/* A CancelRequest for the running query, on a connection of its own. */
void pgwire_cancel(pgwire_t *c);
void pgwire_close(pgwire_t *c);

#endif
