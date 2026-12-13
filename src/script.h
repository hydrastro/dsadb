/* Splitting SQL scripts into statements: shared by the CLI and the
 * server. */
#ifndef DSADB_SCRIPT_H
#define DSADB_SCRIPT_H

#include <stddef.h>

/* Words outside quotes and comments: in CREATE PROCEDURE, FUNCTION or
 * TRIGGER, BEGIN ... END keeps its semicolons, with CASE ... END and the
 * statements that end in END IF, END LOOP, END WHILE, END REPEAT, END FOR
 * and END CASE inside it. */
typedef struct script_block {
    char word[16];
    size_t length;
    int words, create, routine, depth, cases, ended;
    int module, after_end;         /* CREATE MODULE: 1 until END MODULE, then 2. */
} script_block_t;

void script_block_word(script_block_t *b);
/* At a semicolon: whether a block is still open. */
int script_block_open(script_block_t *b);
void script_block_char(script_block_t *b, int ch);

#endif
