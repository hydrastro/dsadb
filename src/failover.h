#ifndef DSADB_FAILOVER_H
#define DSADB_FAILOVER_H

#include "server.h"
#include "upstream.h"

/* Automatic failover between the members of a cluster: each member's
 * term, its vote and the leader it knows, kept in DIR/dsadb.term, and the
 * replication commands members ask one another (server.c answers them):
 *
 *   FAILOVER_STATE                          its term, role, leader, history
 *                                           term, serial and identity
 *   FAILOVER_VOTE term name history serial [PRE]
 *                                           a vote for name as the leader
 *                                           of term: its term, and t or f;
 *                                           PRE asks whether it would vote,
 *                                           changing nothing
 *   FAILOVER_LEADER term name               name leads term: its term
 *
 * See failover.c and docs/server.md. */

typedef struct failover_state {
    unsigned long term;             /* The latest term this member knows of. */
    unsigned long history_term;     /* The term whose leader made the history its store holds. */
    char voted[64];                 /* Whom it voted for in term; "" none. */
    char leader[64];                /* The leader of term, once known; "" none. */
} failover_state_t;

/* DIR/dsadb.term into st: 1 read, 0 there is none (st zeroed), -1 with an
 * error. */
int failover_load(const char *directory, failover_state_t *st, char *error, size_t room);
/* st into DIR/dsadb.term, synced (written aside, then renamed): 1, or 0
 * with an error. */
int failover_save(const char *directory, const failover_state_t *st, char *error, size_t room);

/* The member named name: its index among the options' members, or -1. */
int failover_member(const db_server_options_t *o, const char *name);
/* How many members make a majority. */
int failover_majority(const db_server_options_t *o);
/* Member i's conninfo as this member reaches it: application_name is this
 * member's name. 1, or 0 with an error. */
int failover_conninfo(const db_server_options_t *o, int i, upstream_conninfo_t *out, char *error, size_t room);
/* The same, as text for --replica-of (out holds 1024 bytes). */
void failover_conninfo_text(const db_server_options_t *o, int i, char *out);

/* A member's answer to FAILOVER_STATE. */
typedef struct failover_member {
    int reached;
    unsigned long term, history_term, serial;
    char role[16], leader[64], identity[17];
} failover_member_t;
/* Member i asked for its state within timeout_ms: out->reached 1 when it
 * answered. */
void failover_ask_state(const db_server_options_t *o, int i, long timeout_ms, failover_member_t *out);
/* Member i asked for its vote (pre: only whether it would give it): 1
 * when granted, 0 when not, -1 when it did not answer; *their_term its
 * term. */
int failover_ask_vote(const db_server_options_t *o, int i, unsigned long term, unsigned long history_term,
                      unsigned long serial, int pre, long timeout_ms, unsigned long *their_term);
/* Member i told this member leads term: 1 when it answered. */
int failover_tell_leader(const db_server_options_t *o, int i, unsigned long term, long timeout_ms);

#endif
