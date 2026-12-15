/* dsadb's interactive shell: psql's ways (prompts, aligned tables, \d,
 * \x, \timing, \i, \o, \copy, variables, ...), on an embedded database
 * or connected to a server that speaks PostgreSQL's protocol. */
#ifndef DSADB_SHELL_H
#define DSADB_SHELL_H

#include "db.h"

typedef struct shell_options {
    db_t *db;                       /* Embedded: the database open; NULL to connect. */
    const char *name;               /* Its name in prompts. */
    const char *where;              /* Its directory or snapshot file (NULL: in memory). */
    /* Connecting: a postgresql:// URL or key=value pairs, and psql's
     * -h, -p, -U and -d over it (NULL: not given). */
    const char *conninfo, *host, *port, *user, *dbname;
    int password_prompt;            /* -W: ask for a password before connecting. */
    int no_password;                /* -w: never ask. */
    const char *const *commands;    /* -c: run these and quit. */
    size_t command_count;
    const char *const *files;       /* -f: run these files and quit ("-": standard input). */
    size_t file_count;
    const char *const *variables;   /* -v name=value */
    size_t variable_count;
    const char *const *psets;       /* -P name=value, and -A, -t, -x, -F, --csv as such */
    size_t pset_count;
    int interactive;                /* Prompts, line editing and history (a terminal). */
    int quiet;                      /* -q: no banner, no messages. */
    int no_rc;                      /* -X: no ~/.dsadbrc. */
    int single_transaction;         /* -1: -c and -f inside BEGIN ... COMMIT. */
    size_t timeout_ms;              /* Each statement's limit (embedded); 0: none. */
} shell_options_t;

/* Runs the shell: an exit status (0; 1 when a -c failed; 2 when the
 * connection failed; 3 when ON_ERROR_STOP stopped a script). */
int shell_main(const shell_options_t *options);

#endif
