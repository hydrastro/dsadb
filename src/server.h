/* dsadb --serve: a database served over PostgreSQL's frontend/backend
 * protocol (server.c). */
#ifndef DSADB_SERVER_H
#define DSADB_SERVER_H

#include "db.h"

#define DB_SERVER_MEMBERS 9

typedef struct db_server_options {
    const char *host;               /* TCP address to listen on; NULL: no TCP. */
    int port;                       /* TCP port, and the Unix socket's number. */
    int cql_port;                   /* CQL's native protocol on this TCP port (cqlwire.inc); 0: none. */
    int mongo_port;                 /* MongoDB's wire protocol on this TCP port (mongowire.inc); 0: none. */
    int redis_port;                 /* Redis's protocol (RESP) on this TCP port (rediswire.inc); 0: none. */
    int redis_fsync;                /* Redis's appendfsync: 0 always (a commit waits for its sync), 1 everysec, 2 no. */
    const char *socket_directory;   /* Where .s.PGSQL.<port> goes; NULL: none. */
    int max_connections;
    /* A connection idle inside a transaction block this long (ms) is
     * rolled back and closed, as it holds the database; 0: never. */
    long idle_transaction_ms;
    int verbose;                    /* Connections and errors on stderr. */
    /* Simple queries that differ in their literals only share a prepared
     * statement (per connection); 0: each is prepared from its text. */
    int shapes;
    /* How connections authenticate (DB_AUTH_*): over TCP, and over the
     * Unix socket (-1: as over TCP). A password is checked against the
     * role's verifier (CREATE or ALTER ROLE ... PASSWORD); trust takes the
     * user named, and a name that is no role runs as the owner. */
    int auth, auth_local;
    /* TLS (built with DSADB_TLS): the certificate chain and private key,
     * PEM files; NULL: SSLRequest is answered N. require_tls refuses TCP
     * connections that did not ask for it (the Unix socket is exempt). */
    const char *tls_cert, *tls_key;
    int require_tls;
    /* Archiving for point-in-time recovery: every change appended to
     * files in this directory (db_set_archive); NULL: none. */
    const char *archive;
    /* Recent change records kept in memory for replicas to catch up
     * from (bytes): 64 MiB by default; 0 keeps none (they read the
     * archive). */
    long wal_keep_bytes;
    /* A replica (hot standby): its primary's conninfo, libpq's key=value
     * form; NULL: a primary. */
    const char *replica_of;
    /* A replica: how long (ms) applying the primary's changes waits for
     * its own clients' transactions before ending them
     * (max_standby_streaming_delay); -1: forever. */
    long standby_delay_ms;
    /* A walsender whose replica sends no status this long (ms) ends
     * (wal_sender_timeout); a replica that hears nothing from its primary
     * this long connects again (wal_receiver_timeout). 0: never. */
    long sender_timeout_ms, receiver_timeout_ms;
    /* A replica applies a change once it is this old (ms): a delayed
     * standby (recovery_min_apply_delay). */
    long apply_delay_ms;
    /* Synchronous replication: the standbys (by application_name) whose
     * confirmation a commit waits for, as PostgreSQL's
     * synchronous_standby_names: FIRST n (a, b, ...), ANY n (a, b, ...),
     * or a, b, ... (FIRST 1); * is any standby. NULL or "": none. */
    const char *synchronous_standby_names;
    /* --database: ALTER SYSTEM keeps its values in DIR/dsadb.auto.conf,
     * read at the next start; NULL: they last until the server stops. */
    const char *directory;
    /* DB_SERVER_GIVEN_*: the settings the command line gave, which the
     * values ALTER SYSTEM kept do not override. */
    unsigned given;
    /* Automatic failover (failover.c): the cluster's members by name and
     * conninfo, this server among them as name. A replica that hears
     * nothing from its primary for failover_timeout_ms (and up to half
     * again, at random) stands for election; a primary that has heard
     * from too few members for half of it refuses writes until it hears
     * from enough. member_count 0: no failover. */
    const char *member_names[DB_SERVER_MEMBERS], *member_conninfos[DB_SERVER_MEMBERS];
    int member_count;
    const char *name;
    long failover_timeout_ms;
    /* A member started with no primary known: a replica that waits for
     * one, or for an election. */
    int failover_standby;
    /* I/O threads: the sockets' reads and writes of a round's ready
     * connections shared among this many threads and the engine's own
     * when io_min_ready connections or more are ready (0: default, two
     * per thread). io_threads: 0 none, -1 one per core but one. A
     * thread done with its slice looks for the next batch io_spin times
     * before it sleeps, and the engine's thread for the slices' end. */
    int io_threads;
    int io_min_ready;
    long io_spin;
    /* Engine threads (engines.inc): this many copies of the database
     * answer reads beside the server's own engine (0: none, the default;
     * -1: one per core but the server's and its I/O threads'), opened
     * with engine_config (NULL: the defaults). They need a live database
     * on a primary. */
    int engine_threads;
    const db_config_t *engine_config;
    /* A read that took less than this many microseconds on an engine
     * thread runs on the server's own (sooner than a hand-over), measured
     * again now and then; 0: every read that can go goes. */
    long engine_min_us;
    /* Writes on the engine threads too (1, the default): an INSERT,
     * UPDATE, DELETE or MERGE outside a block runs on a copy, which hands
     * the rows it changed to the server's engine to apply (writeset.c);
     * one whose rows moved on meanwhile runs on the server's engine. */
    int engine_writes;
    /* The log's sync on a thread of its own (1, the default): the server
     * goes on while the disk syncs a round's commits, each reply waiting
     * for the sync of every commit its statement could have read. */
    int sync_thread;
    /* Write-behind (1, the default): the commits of a round's messages
     * share one write of the log's last page, done before any reply of
     * the round goes out (db_set_write_behind). */
    int write_behind;
} db_server_options_t;
/* db_serve's answer when another member took over: the server stopped,
 * and started again it follows the new primary (rewound if need be). */
#define DB_SERVE_SUPERSEDED 3
#define DB_SERVER_GIVEN_SYNC_NAMES 1u
#define DB_SERVER_GIVEN_SENDER_TIMEOUT 2u
#define DB_SERVER_GIVEN_RECEIVER_TIMEOUT 4u
#define DB_SERVER_GIVEN_STANDBY_DELAY 8u
#define DB_SERVER_GIVEN_APPLY_DELAY 16u
#define DB_SERVER_GIVEN_WAL_KEEP 32u
#define DB_SERVER_GIVEN_PRIMARY 64u
/* 1 when the program was built with TLS. */
int db_server_tls_available(void);

#define DB_AUTH_TRUST 0
#define DB_AUTH_PASSWORD 1          /* The password in the clear (use it over TLS or a socket). */
#define DB_AUTH_SCRAM 2             /* SCRAM-SHA-256; md5 asks for it too, as PostgreSQL's does. */
/* A method's name (trust, password, md5, scram-sha-256); -1 if none. */
int db_server_auth_method(const char *name);

void db_server_options_init(db_server_options_t *options);
/* Serves db until SIGINT or SIGTERM; 0 on a clean stop. */
int db_serve(db_t *db, const db_server_options_t *options);

#endif
