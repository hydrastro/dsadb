#ifndef DSADB_UPSTREAM_H
#define DSADB_UPSTREAM_H

#include "db.h"

/* A replica's connection to its primary: PostgreSQL's protocol, with the
 * replication commands of server.c (IDENTIFY_SYSTEM, BASE_BACKUP,
 * START_REPLICATION). See upstream.c. */
typedef struct upstream_conninfo {
    char host[256], user[64], password[256], dbname[64], application[64];
    int port;
    int connect_timeout;            /* Seconds a connection may take to start streaming; 0: 10. */
} upstream_conninfo_t;

/* libpq's key=value form: host, port, user, password, dbname,
 * application_name, connect_timeout (others are passed over). 1, or 0
 * with an error. */
int upstream_parse(const char *conninfo, upstream_conninfo_t *out, char *error, size_t room);
/* The conninfo without its password, for pg_stat_wal_receiver. */
void upstream_describe(const upstream_conninfo_t *ci, char *out, size_t room);

/* A base backup's request and outcome. since (NULL: a new one) asks for a
 * refresh: the source instance in the backup's label, its last page,
 * and the last 4 bytes (hexadecimal) of the backup's page 0 and of the
 * page before that last one. */
typedef struct upstream_backup {
    const char *since, *since_check, *since_kept;
    unsigned long since_page;
    char identity[17], instance[17]; /* The primary's history and store instance. */
    unsigned long serial, pages;
    unsigned long first;            /* The first page sent: 0 for all of them. */
} upstream_backup_t;
/* A base backup into db, a live store: an empty one, or a backup being
 * refreshed (db_store_refresh_begin); its pages written, cut to the
 * primary's count and synced, its history adopted. Blocking. 1, or 0 with
 * an error. */
int upstream_base_backup(const upstream_conninfo_t *ci, db_t *db, upstream_backup_t *backup, char *error,
                         size_t room);

/* IDENTIFY_SYSTEM alone (dsadb --rewind-from): the server's identity, its
 * serial and its history text. Blocking. 1, or 0 with an error. */
int upstream_identify(const upstream_conninfo_t *ci, char identity[17], unsigned long *serial, char *history,
                      size_t history_room, char *error, size_t room);
/* A replication command on a connection of its own (FAILOVER_STATE and
 * the like, failover.c): the first columns of its one row into cells,
 * 128 bytes each, at most 8. Blocking, at most timeout_ms. 1, or 0 with
 * an error. */
int upstream_command(const upstream_conninfo_t *ci, const char *command, char cells[][128], size_t columns,
                     long timeout_ms, char *error, size_t room);
typedef struct upstream upstream_t;
/* Streaming from serial from on, the primary's identity checked against
 * identity: a connection started (non-blocking), its handshake driven by
 * upstream_step as its socket is ready. NULL with an error. */
upstream_t *upstream_start(const upstream_conninfo_t *ci, unsigned long from, const char *identity, char *error,
                           size_t room);
/* A logical subscription's stream (logical.c): the publication's changes
 * from serial from on (0: a copy of its tables first, as kind C). */
upstream_t *upstream_start_logical(const upstream_conninfo_t *ci, const char *publication, unsigned long from,
                                   char *error, size_t room);
int upstream_fd(const upstream_t *u);
int upstream_wants_write(const upstream_t *u);
/* Its socket is worth reading: not held, the input not full. */
int upstream_wants_read(const upstream_t *u);
/* Held (the replica's queue is full): nothing is read or handed out
 * until it is let go. */
void upstream_hold(upstream_t *u, int hold);
int upstream_streaming(const upstream_t *u);
/* What the socket allows: the handshake's next steps, then records, each
 * to fn (a nonzero answer stops the reading until the next step). 1 while
 * the connection lives, 0 once it ended (error says why). */
int upstream_step(upstream_t *u, int (*fn)(void *user, const db_stream_record_t *record), void *user, char *error,
                  size_t room);
/* The standby's status: written, flushed and applied serials. */
void upstream_feedback(upstream_t *u, unsigned long written, unsigned long flushed, unsigned long applied);
double upstream_last_receipt(const upstream_t *u);
/* 1 while the connection is in time: starting within connect_timeout,
 * then hearing from the primary within receiver_timeout_ms (0: no limit;
 * past half of it the replica asks the primary for a reply). 0 with an
 * error once it is not. */
int upstream_alive(upstream_t *u, long receiver_timeout_ms, char *error, size_t room);
unsigned long upstream_received(const upstream_t *u);
/* Once: the primary's history began from this replica's (a promoted
 * peer, or the upstream promoted) no further than the replica has come;
 * the replica takes its identity and history (db_adopt_identity,
 * db_adopt_history) to follow it. */
int upstream_switched(upstream_t *u, char identity[17], const char **history);
void upstream_close(upstream_t *u);

#endif
