/* Splitting SQL scripts into statements: shared by the CLI and the
 * server. */
#ifndef DSADB_SCRIPT_H
#define DSADB_SCRIPT_H

#include <stddef.h>

/* Words outside quotes and comments: in CREATE PROCEDURE, FUNCTION or
 * TRIGGER, and in a statement that is BEGIN [NOT] ATOMIC ... END, BEGIN
 * ... END keeps its semicolons, with CASE ... END and the statements that
 * end in END IF, END LOOP, END WHILE, END REPEAT, END FOR and END CASE
 * inside it. CQL's BEGIN [UNLOGGED | COUNTER] BATCH keeps them until
 * APPLY BATCH. */
typedef struct script_block {
    char word[16];
    size_t length;
    int words, create, routine, depth, cases, ended;
    int module, after_end;         /* CREATE MODULE: 1 until END MODULE, then 2. */
    int begin;                     /* A statement's first word was BEGIN: 1, then 2 after NOT, 3 after UNLOGGED. */
    int batch, after_apply;        /* BEGIN ... BATCH: 1 until APPLY BATCH, then 2. */
} script_block_t;

void script_block_word(script_block_t *b);
/* At a semicolon: whether a block is still open. */
int script_block_open(script_block_t *b);
void script_block_char(script_block_t *b, int ch);

/* Where statements end, one character at a time: quotes, PostgreSQL's
 * dollar quotes, nested comments, blocks, and MySQL's DELIMITER lines. The caller appends each character to
 * its buffer, then calls script_scan_char with the buffer so far. */
typedef struct script_scan {
    char delimiter[16];             /* The terminator: ";" unless DELIMITER changed it. */
    size_t delimiter_length;
    script_block_t block;
    unsigned long depth;            /* Of nested bracketed comments. */
    unsigned long parens;           /* Open parentheses, for a continuation prompt. */
    char dollar[64];                /* Inside a dollar quote: its delimiter, $tag$. */
    size_t dollar_length, dollar_open;
    int quote, comment, meaningful, previous, escaped, opened, command, previous_meaningful;
    int estring;                    /* Inside E'...': backslashes escape. */
} script_scan_t;

#define SCRIPT_MORE 0               /* The statement goes on. */
#define SCRIPT_STATEMENT 1          /* The terminator ended it: the buffer's last delimiter_length bytes. */
#define SCRIPT_DELIMITER 2          /* A DELIMITER line ended: script_scan_delimiter reads it. */

void script_scan_init(script_scan_t *s);
/* backslashes: whether a backslash escapes the next character of a string
 * (after SET sql_mode, as MySQL reads them). */
int script_scan_char(script_scan_t *s, const char *buffer, size_t used, int backslashes);
/* After SCRIPT_DELIMITER: takes the terminator the line names (0: none). */
int script_scan_delimiter(script_scan_t *s, const char *buffer, size_t used);
/* After a statement: the next one starts. */
void script_scan_next(script_scan_t *s);
/* Whether the text so far holds anything but blanks and comments, or is
 * inside a quote or a comment. */
int script_scan_pending(const script_scan_t *s);

#endif
