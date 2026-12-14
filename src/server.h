/* dsadb --serve: a database served over PostgreSQL's frontend/backend
 * protocol (server.c). */
#ifndef DSADB_SERVER_H
#define DSADB_SERVER_H

#include "db.h"

typedef struct db_server_options {
    const char *host;               /* TCP address to listen on; NULL: no TCP. */
    int port;                       /* TCP port, and the Unix socket's number. */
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
} db_server_options_t;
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
