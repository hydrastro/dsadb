#ifndef DSADB_PGTEXT_H
#define DSADB_PGTEXT_H

#include "db.h"

/* PostgreSQL's text forms, shared by the server (what it sends) and the
 * shell (what it prints): values as PostgreSQL writes them, command tags,
 * and the first words of a statement. */

/* A growing byte buffer; failed once memory ran out. */
typedef struct pgtext {
    unsigned char *data;
    size_t used, capacity;
    int failed;
} pgtext_t;

int pgtext_reserve(pgtext_t *b, size_t more);
void pgtext_put(pgtext_t *b, const void *data, size_t size);
void pgtext_free(pgtext_t *b);

/* A value of a column vector (type, its integer and its view) in
 * PostgreSQL's text format: t and f, \x... bytea, {...} arrays, intervals
 * in the "postgres" style. */
void pgtext_value(pgtext_t *b, int type, long integer, const db_text_t *view);

/* Past blanks and comments from i. */
size_t pgtext_skip_space(const char *sql, size_t n, size_t i);
/* The word at i, lower case, into w (size 32); its end. */
size_t pgtext_word_at(const char *sql, size_t n, size_t i, char *w);
/* The first words of a statement, lower case. */
void pgtext_first_words(const char *sql, size_t n, char w[3][32]);
/* The command tag from the first words: CREATE TABLE, DROP INDEX, ... */
void pgtext_text_tag(char w[3][32], char *tag);
/* The tag of an executed statement, as PostgreSQL's CommandComplete
 * names it (rows: those sent for a query). */
void pgtext_tag(db_stmt_t *stmt, const char *sql, unsigned long rows, char tag[96]);
/* The same from the statement's first words (pgtext_first_words), as a
 * prepared statement keeps them. */
void pgtext_tag_words(db_stmt_t *stmt, char words[3][32], unsigned long rows, char tag[96]);

/* COPY ... FROM STDIN or TO STDOUT: where that word starts (*at), and
 * which it is (*in: 1 for STDIN). */
int pgtext_copy_target(const char *sql, size_t n, size_t *at, int *in);
/* The embedded shell and the server use the process's temporary
 * directory for COPY and editor files. Release the path on every exit. */
int pgtext_temp_file(char **path, int editor);
void pgtext_remove_temp(char **path);

/* The COPY statement with a file's path in place of STDIN or STDOUT
 * (malloc'd; NULL without memory). */
char *pgtext_copy_statement(const char *sql, size_t at, int in, const char *path);

#endif
