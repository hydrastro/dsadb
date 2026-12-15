/* A line editor for terminals, without readline: editing keys, history
 * with reverse search, completion, highlighting and bracketed paste. */
#ifndef DSADB_EDITOR_H
#define DSADB_EDITOR_H

#include <stddef.h>

typedef struct editor editor_t;

/* Completion of the word before the cursor: the callback sets *start to
 * where the word begins in buffer and hands each candidate to add. */
typedef void (*editor_add_fn)(void *list, const char *candidate);
typedef void (*editor_complete_fn)(void *user, const char *buffer, size_t cursor, size_t *start,
                                   editor_add_fn add, void *list);
/* Highlighting: a class for each byte of the text (0: plain), drawn
 * with the colors given to editor_set_highlight. */
typedef void (*editor_highlight_fn)(void *user, const char *text, size_t length, unsigned char *classes);

/* The terminal on file descriptors in and out; NULL when in is no
 * terminal. */
editor_t *editor_open(int in, int out);
void editor_close(editor_t *e);
void editor_set_complete(editor_t *e, editor_complete_fn fn, void *user);
void editor_set_highlight(editor_t *e, editor_highlight_fn fn, void *user, const char *const *colors,
                          int count);

#define EDITOR_LINE 1
#define EDITOR_EOF 0               /* Ctrl-D on an empty line. */
#define EDITOR_INTERRUPT (-1)      /* Ctrl-C. */
#define EDITOR_ERROR (-2)
/* A line edited after the prompt (which may color itself with escape
 * sequences): *line is malloc'd, without the newline that ended it; it
 * holds newlines when it came from history or a paste. */
int editor_read(editor_t *e, const char *prompt, char **line);

/* History, oldest first; an entry may hold newlines. */
void editor_history_add(editor_t *e, const char *entry);
void editor_history_limit(editor_t *e, size_t limit);
size_t editor_history_count(const editor_t *e);
const char *editor_history_entry(const editor_t *e, size_t index);
/* The history file: one entry a line, \n and \\ escaped. 1, or 0. */
int editor_history_load(editor_t *e, const char *path);
int editor_history_save(const editor_t *e, const char *path);

/* The terminal's size (80 and 24 when it cannot say). */
int editor_columns(int fd);
int editor_rows(int fd);

/* Display width: of a character (0 for combining marks, 2 for wide
 * ones), and of UTF-8 text (escape sequences count for nothing). */
int editor_char_width(unsigned long c);
size_t editor_text_width(const char *s, size_t n);
/* The character at s (n bytes left): its length, and its value in *c. */
size_t editor_utf8(const char *s, size_t n, unsigned long *c);

#endif
