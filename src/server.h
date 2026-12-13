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
} db_server_options_t;

void db_server_options_init(db_server_options_t *options);
/* Serves db until SIGINT or SIGTERM; 0 on a clean stop. */
int db_serve(db_t *db, const db_server_options_t *options);

#endif
