/* dsadb's interactive shell (see shell.h). Lines come from the line
 * editor (editor.c) or from a script; statements end where script.c's
 * scanner says; meta-commands begin with a backslash outside quotes.
 * Statements run on the embedded database or go over PostgreSQL's
 * protocol (pgwire.c); either way their results come here as text, as
 * PostgreSQL writes it (pgtext.c), and print as psql prints them. */
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700  /* realpath() in the embedded connection display */
#endif
#define _POSIX_C_SOURCE 200809L
#include "shell.h"
#include "editor.h"
#include "pgtext.h"
#include "pgwire.h"
#include "script.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* From the library (login.c): a SCRAM-SHA-256 verifier for \password. */
db_status_t db_password_verifier(db_t *db, const char *password, char *out, size_t capacity);

#define NO_CELL ((size_t)-1)
#define QUERY_LIMIT (64UL * 1024UL * 1024UL)
#define INCLUDE_DEPTH 16

enum { FORMAT_ALIGNED, FORMAT_UNALIGNED, FORMAT_CSV };

/* Ctrl-C while a statement runs: set by the signal handler. */
static volatile sig_atomic_t interrupted;

static void on_interrupt(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

/* A result as text, as it will print: rows of cells, NULL cells apart. */
typedef struct table {
    size_t columns, rows, row_capacity;
    char **names;
    unsigned char *right;           /* Numbers align right. */
    size_t *cells;                  /* rows x columns offsets into text; NO_CELL for NULL. */
    size_t *lengths;
    pgtext_t text;
    int failed;
} table_t;

typedef struct variable {
    char *name, *value;
    struct variable *next;
} variable_t;

/* \pset */
typedef struct printing {
    int format, border, expanded, tuples_only, footer, pager;
    char null[64], fieldsep[16], csv_fieldsep[4], title[256];
} printing_t;

typedef struct shell {
    db_t *db;                       /* Embedded; or */
    pgwire_t *conn;                 /* connected. */
    pgwire_params_t params;
    char name[256], where[512];
    int superuser;
    editor_t *editor;
    int interactive;
    char *history_path;
    pgtext_t typed;                 /* The lines of the statement being typed, for history. */
    FILE *source;                   /* Where lines come from: a script; NULL: the editor. */
    const char *source_name;
    unsigned long source_line;
    int depth;
    char *query;                    /* The query buffer. */
    size_t used, capacity;
    script_scan_t scan;
    char *previous;                 /* The statement sent last. */
    FILE *out;                      /* \o */
    int out_pipe;
    printing_t print;
    int timing;
    size_t timeout_ms;
    struct timespec started;
    variable_t *variables;
    /* For the statement running: \gx, \g FILE, \gset, \watch's title. */
    int expanded_once;
    FILE *out_once;
    char *gset;
    const char *title_once;
    FILE *copy_from, *copy_to;      /* \copy's file; NULL: the script, or the output. */
    int hold_tag;                   /* The tag waits in held_tag. */
    char held_tag[96];
    int failed;                     /* The last statement failed. */
    int stop;                       /* \q */
    int stop_script;                /* ON_ERROR_STOP: the scripts end. */
    int exit_status;
    char last_error[1024];          /* For \errverbose. */
    /* Completion's names, loaded when first needed and again after DDL. */
    char **names;                   /* Tables, views, sequences, schemas. */
    size_t name_count;
    char **columns;
    size_t column_count;
    int names_loaded;
    char last_sqlstate[6];
    int color;
    unsigned long notices;
} shell_t;

/* ---- small things ---------------------------------------------------------------- */

static char *copy_of(const char *s, size_t n)
{
    char *t;
    t = (char *)malloc(n + 1);
    if (!t) return NULL;
    memcpy(t, s, n);
    t[n] = '\0';
    return t;
}

static char *copy_string(const char *s)
{
    return copy_of(s, strlen(s));
}

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int same_text(const char *a, const char *b)
{
    while (*a && *b && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; }
    return !*a && !*b;
}

static int starts_with(const char *s, const char *prefix)
{
    while (*prefix && lower((unsigned char)*s) == lower((unsigned char)*prefix)) { s++; prefix++; }
    return !*prefix;
}

static int blank(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static int word_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
}

static void text_put(pgtext_t *b, const char *s)
{
    pgtext_put(b, s, strlen(s));
}

static void text_char(pgtext_t *b, int c)
{
    char ch;
    ch = (char)c;
    pgtext_put(b, &ch, 1);
}

static void text_repeat(pgtext_t *b, int c, size_t n)
{
    while (n--) text_char(b, c);
}

static void text_printf_number(pgtext_t *b, const char *format, unsigned long n)
{
    char number[64];
    sprintf(number, format, n);
    text_put(b, number);
}

static double now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1000000.0;
}

/* ---- variables ---------------------------------------------------------------------- */

static const char *variable(const shell_t *sh, const char *name)
{
    const variable_t *v;
    for (v = sh->variables; v; v = v->next)
        if (!strcmp(v->name, name)) return v->value;
    return NULL;
}

static int variable_on(const shell_t *sh, const char *name)
{
    const char *v;
    v = variable(sh, name);
    return v && (same_text(v, "on") || same_text(v, "true") || same_text(v, "yes") || same_text(v, "1"));
}

static int variable_name_valid(const char *name)
{
    if (!*name) return 0;
    for (; *name; name++)
        if (!word_char((unsigned char)*name)) return 0;
    return 1;
}

static void set_variable(shell_t *sh, const char *name, const char *value)
{
    variable_t *v, **at;
    char *copy;
    copy = copy_string(value);
    if (!copy) return;
    for (at = &sh->variables; *at; at = &(*at)->next) {
        if (!strcmp((*at)->name, name)) {
            free((*at)->value);
            (*at)->value = copy;
            return;
        }
        if (strcmp((*at)->name, name) > 0) break;
    }
    v = (variable_t *)malloc(sizeof(*v));
    if (!v || !(v->name = copy_string(name))) {
        free(v);
        free(copy);
        return;
    }
    v->value = copy;
    v->next = *at;
    *at = v;
}

static void unset_variable(shell_t *sh, const char *name)
{
    variable_t **at, *v;
    for (at = &sh->variables; *at; at = &(*at)->next) {
        if (!strcmp((*at)->name, name)) {
            v = *at;
            *at = v->next;
            free(v->name);
            free(v->value);
            free(v);
            return;
        }
    }
}

/* ---- tables -------------------------------------------------------------------------------- */

static table_t *table_new(size_t columns)
{
    table_t *t;
    t = (table_t *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->columns = columns;
    t->names = (char **)calloc(columns ? columns : 1, sizeof(char *));
    t->right = (unsigned char *)calloc(columns ? columns : 1, 1);
    if (!t->names || !t->right) {
        free(t->names);
        free(t->right);
        free(t);
        return NULL;
    }
    return t;
}

static void table_free(table_t *t)
{
    size_t i;
    if (!t) return;
    for (i = 0; i < t->columns; i++) free(t->names[i]);
    free(t->names);
    free(t->right);
    free(t->cells);
    free(t->lengths);
    pgtext_free(&t->text);
    free(t);
}

static void table_name(table_t *t, size_t column, const char *name)
{
    free(t->names[column]);
    t->names[column] = copy_string(name);
    if (!t->names[column]) t->failed = 1;
}

/* A new row, its cells NULL. */
static int table_row(table_t *t)
{
    size_t i;
    if (t->rows == t->row_capacity) {
        size_t want, *cells, *lengths;
        want = t->row_capacity ? t->row_capacity * 2 : 64;
        cells = (size_t *)realloc(t->cells, want * (t->columns ? t->columns : 1) * sizeof(size_t));
        if (!cells) { t->failed = 1; return 0; }
        t->cells = cells;
        lengths = (size_t *)realloc(t->lengths, want * (t->columns ? t->columns : 1) * sizeof(size_t));
        if (!lengths) { t->failed = 1; return 0; }
        t->lengths = lengths;
        t->row_capacity = want;
    }
    for (i = 0; i < t->columns; i++) {
        t->cells[t->rows * t->columns + i] = NO_CELL;
        t->lengths[t->rows * t->columns + i] = 0;
    }
    t->rows++;
    return 1;
}

static void table_set(table_t *t, size_t row, size_t column, const char *s, size_t n)
{
    size_t at;
    at = t->text.used;
    pgtext_put(&t->text, s, n);
    text_char(&t->text, 0);
    if (t->text.failed) { t->failed = 1; return; }
    t->cells[row * t->columns + column] = at;
    t->lengths[row * t->columns + column] = n;
}

static const char *table_cell(const table_t *t, size_t row, size_t column, size_t *n)
{
    size_t at;
    at = t->cells[row * t->columns + column];
    if (at == NO_CELL) return NULL;
    *n = t->lengths[row * t->columns + column];
    return (const char *)t->text.data + at;
}

static const char *table_text(const table_t *t, size_t row, size_t column)
{
    size_t n;
    const char *s;
    s = table_cell(t, row, column, &n);
    return s ? s : "";
}

/* ---- printing results ------------------------------------------------------------------- */

/* A cell as psql shows it: tabs as spaces to the next stop, \r and other
 * control characters spelled out, lines apart; appended to f. The number
 * of lines, the widest one's width in *widest. */
static size_t format_cell(pgtext_t *f, const char *s, size_t n, size_t *widest)
{
    size_t i, k, lines, width;
    unsigned long c;
    char spelled[12];
    lines = 1;
    width = 0;
    *widest = 0;
    for (i = 0; i < n; i += k) {
        k = editor_utf8(s + i, n - i, &c);
        if (!k) break;
        if (c == '\n') {
            text_char(f, '\n');
            if (width > *widest) *widest = width;
            width = 0;
            lines++;
        } else if (c == '\r') {
            text_put(f, "\\r");
            width += 2;
        } else if (c == '\t') {
            do { text_char(f, ' '); width++; } while (width % 8);
        } else if (c < 32 || c == 127) {
            sprintf(spelled, "\\x%02X", (unsigned)c);
            text_put(f, spelled);
            width += 4;
        } else if (c >= 0x80 && c < 0xA0) {
            sprintf(spelled, "\\u%04X", (unsigned)c);
            text_put(f, spelled);
            width += 6;
        } else {
            pgtext_put(f, s + i, k);
            width += (size_t)editor_char_width(c);
        }
    }
    if (width > *widest) *widest = width;
    return lines;
}

/* Line index of a formatted cell. */
static const char *line_at(const pgtext_t *f, size_t index, size_t *length)
{
    const char *s, *end, *nl;
    s = (const char *)f->data;
    end = s + f->used;
    if (!s) { *length = 0; return ""; }
    while (index--) {
        nl = (const char *)memchr(s, '\n', (size_t)(end - s));
        if (!nl) { *length = 0; return ""; }
        s = nl + 1;
    }
    nl = (const char *)memchr(s, '\n', (size_t)(end - s));
    *length = (size_t)((nl ? nl : end) - s);
    return s;
}

static const char *cell_or_null(const shell_t *sh, const table_t *t, size_t row, size_t column, size_t *n)
{
    const char *s;
    s = table_cell(t, row, column, n);
    if (!s) {
        s = sh->print.null;
        *n = strlen(s);
    }
    return s;
}

static void title_line(pgtext_t *o, const char *title, size_t total)
{
    size_t width;
    width = editor_text_width(title, strlen(title));
    if (width < total) text_repeat(o, ' ', (total - width) / 2);
    text_put(o, title);
    text_char(o, '\n');
}

static void footer_lines(const shell_t *sh, const table_t *t, const char *footer, pgtext_t *o)
{
    if (sh->print.tuples_only || !sh->print.footer) return;
    if (footer) {
        if (*footer) {
            text_put(o, footer);
            if (footer[strlen(footer) - 1] != '\n') text_char(o, '\n');
        }
        return;
    }
    text_printf_number(o, "(%lu ", (unsigned long)t->rows);
    text_put(o, t->rows == 1 ? "row)\n" : "rows)\n");
}

static void rule(const shell_t *sh, const size_t *widths, size_t columns, pgtext_t *o)
{
    size_t c;
    int border;
    border = sh->print.border;
    if (border == 2) text_char(o, '+');
    for (c = 0; c < columns; c++) {
        if (c) text_char(o, border == 0 ? ' ' : '+');
        text_repeat(o, '-', widths[c] + (border == 0 ? 0 : 2));
    }
    if (border == 2) text_char(o, '+');
    text_char(o, '\n');
}

/* One row of cells, formatted, over as many lines as its tallest cell. */
static void row_lines(const shell_t *sh, const size_t *widths, size_t columns, const pgtext_t *cells,
                      const size_t *counts, const unsigned char *right, int header, pgtext_t *o)
{
    size_t height, l, c, length, width;
    const char *line;
    int border, more, last;
    border = sh->print.border;
    height = 1;
    for (c = 0; c < columns; c++)
        if (counts[c] > height) height = counts[c];
    for (l = 0; l < height; l++) {
        if (border == 2) text_put(o, "| ");
        else if (border == 1) text_char(o, ' ');
        for (c = 0; c < columns; c++) {
            more = l + 1 < counts[c];
            last = c + 1 == columns;
            if (l < counts[c]) line = line_at(&cells[c], l, &length);
            else { line = ""; length = 0; }
            width = editor_text_width(line, length);
            if (width > widths[c]) width = widths[c];
            if (header) {
                text_repeat(o, ' ', (widths[c] - width) / 2);
                pgtext_put(o, line, length);
                text_repeat(o, ' ', widths[c] - width - (widths[c] - width) / 2);
            } else if (right[c]) {
                if (!last || l < counts[c] || border == 2) text_repeat(o, ' ', widths[c] - width);
                pgtext_put(o, line, length);
            } else {
                pgtext_put(o, line, length);
                if (!last || more || border == 2) text_repeat(o, ' ', widths[c] - width);
            }
            if (!last) {
                text_char(o, more ? '+' : ' ');
                if (border) text_put(o, "| ");
            } else if (border == 2) {
                text_char(o, more ? '+' : ' ');
                text_char(o, '|');
            } else if (more || header) text_char(o, more ? '+' : ' ');
        }
        text_char(o, '\n');
    }
}

static void render_aligned(const shell_t *sh, const table_t *t, const char *title, const char *footer, pgtext_t *o)
{
    size_t *widths, *counts, c, r, w, n, total;
    pgtext_t *cells, scratch;
    const char *s;
    widths = (size_t *)calloc(t->columns ? t->columns : 1, sizeof(size_t));
    counts = (size_t *)calloc(t->columns ? t->columns : 1, sizeof(size_t));
    cells = (pgtext_t *)calloc(t->columns ? t->columns : 1, sizeof(pgtext_t));
    if (!widths || !counts || !cells) {
        o->failed = 1;
        free(widths);
        free(counts);
        free(cells);
        return;
    }
    memset(&scratch, 0, sizeof(scratch));
    for (c = 0; c < t->columns; c++) {
        scratch.used = 0;
        format_cell(&scratch, t->names[c], strlen(t->names[c]), &w);
        widths[c] = w;
    }
    for (r = 0; r < t->rows; r++)
        for (c = 0; c < t->columns; c++) {
            s = cell_or_null(sh, t, r, c, &n);
            scratch.used = 0;
            format_cell(&scratch, s, n, &w);
            if (w > widths[c]) widths[c] = w;
        }
    total = 0;
    for (c = 0; c < t->columns; c++) total += widths[c];
    if (sh->print.border == 0) total += t->columns ? t->columns - 1 : 0;
    else total += 3 * t->columns - (sh->print.border == 1 ? 1 : 0) + (sh->print.border == 2 ? 1 : 0);
    if (title && *title) title_line(o, title, total);
    if (sh->print.border == 2) rule(sh, widths, t->columns, o);
    if (!sh->print.tuples_only) {
        for (c = 0; c < t->columns; c++) {
            cells[c].used = 0;
            counts[c] = format_cell(&cells[c], t->names[c], strlen(t->names[c]), &w);
        }
        row_lines(sh, widths, t->columns, cells, counts, t->right, 1, o);
        rule(sh, widths, t->columns, o);
    }
    for (r = 0; r < t->rows; r++) {
        for (c = 0; c < t->columns; c++) {
            s = cell_or_null(sh, t, r, c, &n);
            cells[c].used = 0;
            counts[c] = format_cell(&cells[c], s, n, &w);
        }
        row_lines(sh, widths, t->columns, cells, counts, t->right, 0, o);
    }
    if (sh->print.border == 2 && (t->rows || sh->print.tuples_only)) rule(sh, widths, t->columns, o);
    footer_lines(sh, t, footer, o);
    text_char(o, '\n');
    for (c = 0; c < t->columns; c++) pgtext_free(&cells[c]);
    pgtext_free(&scratch);
    free(widths);
    free(counts);
    free(cells);
}

/* \x: a record per row, a line per column. */
static void render_expanded(const shell_t *sh, const table_t *t, const char *title, const char *footer, pgtext_t *o)
{
    size_t hwidth, dwidth, c, r, w, n, lines, l, length, total;
    pgtext_t scratch, value;
    const char *s, *line;
    char label[64];
    int border;
    border = sh->print.border;
    memset(&scratch, 0, sizeof(scratch));
    memset(&value, 0, sizeof(value));
    hwidth = dwidth = 0;
    for (c = 0; c < t->columns; c++) {
        scratch.used = 0;
        format_cell(&scratch, t->names[c], strlen(t->names[c]), &w);
        if (w > hwidth) hwidth = w;
    }
    for (r = 0; r < t->rows; r++)
        for (c = 0; c < t->columns; c++) {
            s = cell_or_null(sh, t, r, c, &n);
            scratch.used = 0;
            format_cell(&scratch, s, n, &w);
            if (w > dwidth) dwidth = w;
        }
    if (!sh->print.tuples_only && t->rows) {
        /* The data's width makes room for the record lines' label. */
        size_t digits, rows, label, separator;
        for (digits = 1, rows = t->rows; rows >= 10; rows /= 10) digits++;
        label = digits + (border == 0 ? 9 : border == 1 ? 12 : 15);
        separator = border == 0 ? 1 : border == 1 ? 3 : 7;
        if (hwidth + separator + dwidth < label) dwidth = label - hwidth - separator;
    }
    total = hwidth + dwidth + (border == 0 ? 1 : border == 1 ? 3 : 7);
    if (title && *title) title_line(o, title, total);
    if (!t->rows) {
        if (!sh->print.tuples_only && sh->print.footer) text_put(o, footer ? footer : "(0 rows)\n");
        text_char(o, '\n');
        pgtext_free(&scratch);
        return;
    }
    for (r = 0; r < t->rows; r++) {
        if (sh->print.tuples_only && r == 0 && border != 2) {
            /* Rows only: a rule between records, none before the first. */
        } else {
            /* psql's record line: the label, then rules up to the
             * columns' separator and over the values. */
            long reclen;
            size_t i;
            label[0] = '\0';
            if (!sh->print.tuples_only)
                sprintf(label, border == 0 ? "* Record %lu" : "[ RECORD %lu ]", (unsigned long)(r + 1));
            if (border == 2) text_put(o, "+-");
            else if (border == 1) text_char(o, '-');
            text_put(o, label);
            reclen = (long)strlen(label);
            if (border != 2) reclen++;
            for (i = (size_t)reclen; i < hwidth; i++) text_char(o, border ? '-' : ' ');
            reclen -= (long)hwidth;
            if (border) {
                if (reclen-- <= 0) text_char(o, '-');
                if (reclen-- <= 0) text_char(o, '+');
                if (reclen-- <= 0) text_char(o, '-');
            } else if (reclen-- <= 0) text_char(o, ' ');
            if (reclen < 0) reclen = 0;
            for (i = (size_t)reclen; i < dwidth; i++) text_char(o, border ? '-' : ' ');
            if (border == 2) text_put(o, "-+");
            text_char(o, '\n');
        }
        for (c = 0; c < t->columns; c++) {
            s = cell_or_null(sh, t, r, c, &n);
            value.used = 0;
            lines = format_cell(&value, s, n, &w);
            for (l = 0; l < lines; l++) {
                if (border == 2) text_put(o, "| ");
                if (l == 0) {
                    w = editor_text_width(t->names[c], strlen(t->names[c]));
                    text_put(o, t->names[c]);
                    text_repeat(o, ' ', hwidth > w ? hwidth - w : 0);
                } else text_repeat(o, ' ', hwidth);
                text_put(o, border == 0 ? " " : " | ");
                line = line_at(&value, l, &length);
                pgtext_put(o, line, length);
                if (l + 1 < lines || border == 2) {
                    w = editor_text_width(line, length);
                    text_repeat(o, ' ', dwidth > w ? dwidth - w : 0);
                    text_char(o, l + 1 < lines ? '+' : ' ');
                    if (border == 2) text_char(o, '|');
                }
                text_char(o, '\n');
            }
        }
    }
    if (border == 2) {
        text_put(o, "+");
        text_repeat(o, '-', hwidth + 2);
        text_char(o, '+');
        text_repeat(o, '-', dwidth + 2);
        text_put(o, "+\n");
    }
    if (footer && *footer && !sh->print.tuples_only && sh->print.footer) text_put(o, footer);
    text_char(o, '\n');
    pgtext_free(&scratch);
    pgtext_free(&value);
}

static void render_unaligned(const shell_t *sh, const table_t *t, const char *title, const char *footer,
                             int expanded, pgtext_t *o)
{
    size_t r, c, n;
    const char *s;
    if (title && *title && !sh->print.tuples_only) {
        text_put(o, title);
        text_char(o, '\n');
    }
    if (expanded) {
        for (r = 0; r < t->rows; r++) {
            if (r) text_char(o, '\n');
            for (c = 0; c < t->columns; c++) {
                s = cell_or_null(sh, t, r, c, &n);
                text_put(o, t->names[c]);
                text_put(o, sh->print.fieldsep);
                pgtext_put(o, s, n);
                text_char(o, '\n');
            }
        }
        return;
    }
    if (!sh->print.tuples_only) {
        for (c = 0; c < t->columns; c++) {
            if (c) text_put(o, sh->print.fieldsep);
            text_put(o, t->names[c]);
        }
        text_char(o, '\n');
    }
    for (r = 0; r < t->rows; r++) {
        for (c = 0; c < t->columns; c++) {
            if (c) text_put(o, sh->print.fieldsep);
            s = cell_or_null(sh, t, r, c, &n);
            pgtext_put(o, s, n);
        }
        text_char(o, '\n');
    }
    footer_lines(sh, t, footer, o);
}

static void csv_field(pgtext_t *o, const char *s, size_t n, int separator)
{
    size_t i;
    int quote;
    /* As psql: the separator, a quote or a line end inside; "\." alone;
     * or a separator that is \ or . (no line may read as COPY's end). */
    quote = separator == '\\' || separator == '.' || (n == 2 && s[0] == '\\' && s[1] == '.');
    for (i = 0; i < n && !quote; i++)
        if (s[i] == separator || s[i] == '"' || s[i] == '\n' || s[i] == '\r') quote = 1;
    if (!quote) {
        pgtext_put(o, s, n);
        return;
    }
    text_char(o, '"');
    for (i = 0; i < n; i++) {
        if (s[i] == '"') text_char(o, '"');
        text_char(o, s[i]);
    }
    text_char(o, '"');
}

static void render_csv(const shell_t *sh, const table_t *t, pgtext_t *o)
{
    size_t r, c, n;
    const char *s;
    int separator;
    separator = sh->print.csv_fieldsep[0] ? sh->print.csv_fieldsep[0] : ',';
    if (!sh->print.tuples_only) {
        for (c = 0; c < t->columns; c++) {
            if (c) text_char(o, separator);
            csv_field(o, t->names[c], strlen(t->names[c]), separator);
        }
        text_char(o, '\n');
    }
    for (r = 0; r < t->rows; r++) {
        for (c = 0; c < t->columns; c++) {
            if (c) text_char(o, separator);
            s = table_cell(t, r, c, &n);
            if (s) csv_field(o, s, n, separator);
        }
        text_char(o, '\n');
    }
}

/* The widest line of the text, in columns. */
static size_t widest_line(const pgtext_t *o, size_t *lines)
{
    size_t i, start, widest, w;
    widest = 0;
    *lines = 0;
    start = 0;
    for (i = 0; i < o->used; i++)
        if (o->data[i] == '\n') {
            w = editor_text_width((const char *)o->data + start, i - start);
            if (w > widest) widest = w;
            (*lines)++;
            start = i + 1;
        }
    return widest;
}

/* Output to its place: through the pager when it does not fit the
 * terminal. */
static void emit(shell_t *sh, FILE *to, const pgtext_t *o)
{
    if (!o->used) return;
    if (to == stdout && sh->interactive && sh->print.pager && isatty(STDOUT_FILENO)) {
        size_t lines, widest;
        widest = widest_line(o, &lines);
        if (sh->print.pager == 2 || lines >= (size_t)editor_rows(STDOUT_FILENO) ||
            widest > (size_t)editor_columns(STDOUT_FILENO)) {
            const char *pager;
            FILE *p;
            pager = getenv("PSQL_PAGER");
            if (!pager || !*pager) pager = getenv("PAGER");
            if (!pager || !*pager) pager = "less";
            /* less: wide rows scroll sideways, short output stays on screen. */
            if (!strcmp(pager, "less") && !getenv("LESS")) (void)setenv("LESS", "-SRFX", 1);
            fflush(stdout);
            p = popen(pager, "w");
            if (p) {
                void (*previous)(int);
                previous = signal(SIGPIPE, SIG_IGN);
                (void)fwrite(o->data, 1, o->used, p);
                (void)pclose(p);
                (void)signal(SIGPIPE, previous);
                return;
            }
        }
    }
    (void)fwrite(o->data, 1, o->used, to);
    fflush(to);
}

static int terminal_width(FILE *to)
{
    const char *env;
    if (to == stdout && isatty(STDOUT_FILENO)) return editor_columns(STDOUT_FILENO);
    env = getenv("COLUMNS");
    return env ? atoi(env) : 0;
}

static void print_table(shell_t *sh, const table_t *t, const char *title, const char *footer)
{
    pgtext_t o;
    FILE *to;
    int expanded;
    memset(&o, 0, sizeof(o));
    to = sh->out_once ? sh->out_once : sh->out;
    if (!title) title = sh->title_once ? sh->title_once : sh->print.title[0] ? sh->print.title : NULL;
    expanded = sh->expanded_once ? 1 : sh->print.expanded;
    if (sh->print.format == FORMAT_CSV) render_csv(sh, t, &o);
    else if (sh->print.format == FORMAT_UNALIGNED) render_unaligned(sh, t, title, footer, expanded == 1, &o);
    else if (expanded == 1) render_expanded(sh, t, title, footer, &o);
    else {
        render_aligned(sh, t, title, footer, &o);
        if (expanded == 2 && t->columns > 1) {
            size_t lines;
            int width;
            width = terminal_width(to);
            if (width > 0 && widest_line(&o, &lines) > (size_t)width) {
                o.used = 0;
                render_expanded(sh, t, title, footer, &o);
            }
        }
    }
    if (o.failed) fputs("out of memory printing the result\n", stderr);
    else emit(sh, to, &o);
    pgtext_free(&o);
}

/* A message for stdout, unless QUIET. */
static void say(shell_t *sh, const char *text)
{
    if (variable_on(sh, "QUIET")) return;
    fputs(text, sh->out);
    fputc('\n', sh->out);
    fflush(sh->out);
}

/* ---- errors ------------------------------------------------------------------------------ */

static void where_prefix(shell_t *sh, pgtext_t *o)
{
    if (sh->source && sh->source_name) {
        text_put(o, "dsadb:");
        text_put(o, sh->source_name);
        text_printf_number(o, ":%lu: ", sh->source_line);
    }
}

/* LINE n: and a caret under the byte at offset, as psql shows it. */
static void error_position(pgtext_t *o, const char *sql, size_t offset)
{
    size_t i, start, end, lineno, before, total, k, from, to, width, caret;
    unsigned long c;
    char prefix[40];
    pgtext_t text;
    lineno = 1;
    start = 0;
    for (i = 0; i < offset && sql[i]; i++)
        if (sql[i] == '\n') { lineno++; start = i + 1; }
    if (i < offset) offset = i;
    end = start;
    while (sql[end] && sql[end] != '\n') end++;
    /* The line, tabs and control characters as one column each. */
    memset(&text, 0, sizeof(text));
    before = total = 0;
    for (i = start; i < end; i += k) {
        k = editor_utf8(sql + i, end - i, &c);
        if (i < offset) before += c < 32 ? 1 : (size_t)editor_char_width(c);
        total += c < 32 ? 1 : (size_t)editor_char_width(c);
    }
    /* A window of 60 columns around the caret, ... where cut. */
    from = 0;
    to = total;
    if (total > 60) {
        if (before > 50) from = before - 50;
        to = from + 60 < total ? from + 60 : total;
    }
    width = 0;
    caret = 0;
    if (from) text_put(&text, "...");
    for (i = start; i < end; i += k) {
        int w;
        k = editor_utf8(sql + i, end - i, &c);
        w = c < 32 ? 1 : editor_char_width(c);
        if (width >= from && width < to) {
            if (c < 32) text_char(&text, ' ');
            else pgtext_put(&text, sql + i, k);
        }
        width += (size_t)w;
    }
    if (to < total) text_put(&text, "...");
    caret = before - from + (from ? 3 : 0);
    sprintf(prefix, "LINE %lu: ", (unsigned long)lineno);
    text_put(o, prefix);
    pgtext_put(o, text.data ? (const char *)text.data : "", text.used);
    text_char(o, '\n');
    text_repeat(o, ' ', strlen(prefix) + caret);
    text_put(o, "^\n");
    pgtext_free(&text);
}

/* An error or notice for stderr: severity, SQLSTATE (unless VERBOSITY is
 * terse), message, and where in the statement it is. offset: a byte
 * offset into sql, or -1. */
static void show_message(shell_t *sh, const char *severity, const char *sqlstate, const char *message,
                         const char *detail, const char *hint, const char *context, const char *sql, long offset)
{
    pgtext_t o;
    const char *verbosity;
    int terse, code, error, paint;
    verbosity = variable(sh, "VERBOSITY");
    terse = verbosity && same_text(verbosity, "terse");
    /* Unset: psql's default with the SQLSTATE, as verbose has it. */
    code = !verbosity || same_text(verbosity, "verbose");
    error = !strcmp(severity, "ERROR") || !strcmp(severity, "FATAL") || !strcmp(severity, "PANIC");
    paint = sh->color && isatty(STDERR_FILENO);
    memset(&o, 0, sizeof(o));
    where_prefix(sh, &o);
    if (paint) text_put(&o, error ? "\033[1;31m" : !strcmp(severity, "WARNING") ? "\033[1;33m" : "\033[1;36m");
    text_put(&o, severity);
    text_char(&o, ':');
    if (paint) text_put(&o, "\033[0m");
    text_put(&o, "  ");
    if (error && code && sqlstate && *sqlstate) {
        text_put(&o, sqlstate);
        text_put(&o, ": ");
    }
    text_put(&o, message ? message : "");
    text_char(&o, '\n');
    if (!terse && sql && offset >= 0) error_position(&o, sql, (size_t)offset);
    if (!terse && detail) {
        text_put(&o, "DETAIL:  ");
        text_put(&o, detail);
        text_char(&o, '\n');
    }
    if (!terse && hint) {
        text_put(&o, "HINT:  ");
        text_put(&o, hint);
        text_char(&o, '\n');
    }
    if (!terse && context && error) {
        text_put(&o, "CONTEXT:  ");
        text_put(&o, context);
        text_char(&o, '\n');
    }
    fflush(sh->out);
    if (o.used) (void)fwrite(o.data, 1, o.used, stderr);
    fflush(stderr);
    if (error) sprintf(sh->last_sqlstate, "%.5s", sqlstate && *sqlstate ? sqlstate : "XX000");
    if (error && o.used) {
        /* \errverbose: the message without colors. */
        size_t i, k;
        for (i = k = 0; i < o.used && k + 1 < sizeof(sh->last_error); i++) {
            if (o.data[i] == 27) {
                while (i < o.used && o.data[i] != 'm') i++;
                continue;
            }
            sh->last_error[k++] = (char)o.data[i];
        }
        sh->last_error[k] = '\0';
    }
    pgtext_free(&o);
}

static void shell_error(shell_t *sh, const char *message)
{
    show_message(sh, "ERROR", NULL, message, NULL, NULL, NULL, NULL, -1);
}

/* ---- input lines ---------------------------------------------------------------------------- */

/* A line from a script, without its newline: 1, 0 at the end, -1 when
 * reading was interrupted. */
static int file_line(shell_t *sh, FILE *in, char **line)
{
    pgtext_t b;
    int c;
    memset(&b, 0, sizeof(b));
    for (;;) {
        c = getc(in);
        if (c == EOF) {
            if (ferror(in) && errno == EINTR && interrupted) {
                clearerr(in);
                pgtext_free(&b);
                return -1;
            }
            if (!b.used) {
                pgtext_free(&b);
                return 0;
            }
            break;
        }
        if (c == '\n') break;
        text_char(&b, c);
    }
    if (sh) sh->source_line++;
    text_char(&b, 0);
    if (b.failed) {
        pgtext_free(&b);
        return -1;
    }
    *line = (char *)b.data;
    return 1;
}

/* The next line from where lines come now: the script, or the terminal
 * after prompt. */
static int input_line(shell_t *sh, const char *prompt, char **line)
{
    int r;
    *line = NULL;
    if (sh->source) return file_line(sh, sh->source, line);
    if (sh->editor) {
        r = editor_read(sh->editor, prompt, line);
        if (r == EDITOR_LINE) return 1;
        if (r == EDITOR_INTERRUPT) return -1;
        return 0;
    }
    return file_line(sh, stdin, line);
}

/* ---- running statements ------------------------------------------------------------------------- */

static int numeric_type(int type)
{
    return type == DB_INTEGER || type == DB_BIGINT || type == DB_DECIMAL || type == DB_DOUBLE;
}

/* psql's right-aligned types: integers, oids, xids, floats, numeric, money. */
static int numeric_oid(unsigned long oid)
{
    return oid == 20 || oid == 21 || oid == 23 || oid == 26 || oid == 28 || oid == 29 || oid == 700 || oid == 701 ||
           oid == 790 || oid == 1700 || oid == 5069;
}

/* INSERT, UPDATE, DELETE and MERGE with RETURNING print their tag too. */
static int returning_tag(const char *tag)
{
    return starts_with(tag, "INSERT") || starts_with(tag, "UPDATE") || starts_with(tag, "DELETE") ||
           starts_with(tag, "MERGE");
}

static void command_tag(shell_t *sh, const char *tag)
{
    FILE *to;
    if (sh->hold_tag) {
        /* COPY TO STDOUT: the tag after the data. */
        sprintf(sh->held_tag, "%.95s", tag ? tag : "");
        return;
    }
    if (!tag || !*tag || variable_on(sh, "QUIET") || sh->gset) return;
    to = sh->out_once ? sh->out_once : sh->out;
    fputs(tag, to);
    fputc('\n', to);
    fflush(to);
}

/* A result: printed, or into variables (\gset). */
static int deliver(shell_t *sh, table_t *t)
{
    size_t c, n;
    const char *s;
    char name[256];
    if (t->failed) {
        shell_error(sh, "out of memory for the result");
        return 0;
    }
    if (!sh->gset) {
        print_table(sh, t, NULL, NULL);
        return 1;
    }
    if (t->rows != 1) {
        shell_error(sh, t->rows ? "more than one row returned for \\gset" : "no rows returned for \\gset");
        return 0;
    }
    for (c = 0; c < t->columns; c++) {
        sprintf(name, "%.100s%.120s", sh->gset, t->names[c]);
        if (!variable_name_valid(name)) {
            char text[300];
            sprintf(text, "invalid variable name: \"%s\"", name);
            shell_error(sh, text);
            continue;
        }
        s = table_cell(t, 0, c, &n);
        if (s) set_variable(sh, name, s);
        else unset_variable(sh, name);
    }
    return 1;
}

static int progress(void *user)
{
    shell_t *sh;
    sh = (shell_t *)user;
    if (interrupted) return 1;
    if (sh->timeout_ms) {
        struct timespec now;
        double elapsed;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 1;
        elapsed = (double)(now.tv_sec - sh->started.tv_sec) * 1000.0 +
                  (double)(now.tv_nsec - sh->started.tv_nsec) / 1000000.0;
        if (elapsed >= (double)sh->timeout_ms) return 1;
    }
    return 0;
}

static void embedded_error(shell_t *sh, const char *sql)
{
    const db_error_t *e;
    size_t n;
    long offset;
    e = db_last_error(sh->db);
    n = strlen(sql);
    offset = -1;
    if ((e->offset > 0 && e->offset <= n) || (e->offset == 0 && e->code == DB_SYNTAX)) offset = (long)e->offset;
    show_message(sh, "ERROR", e->sqlstate[0] ? e->sqlstate : db_status_sqlstate(e->code),
                 e->message[0] ? e->message : db_status_name(e->code), NULL, NULL, NULL, sql, offset);
}

static int run_embedded(shell_t *sh, const char *sql)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_status_t status;
    table_t *t;
    pgtext_t value;
    size_t c, r, rows;
    char tag[96];
    int ok;
    status = db_prepare(sh->db, sql, &stmt);
    if (status != DB_OK) {
        embedded_error(sh, sql);
        return 0;
    }
    status = db_execute(stmt);
    if (status != DB_OK) {
        embedded_error(sh, sql);
        db_finalize(stmt);
        return 0;
    }
    ok = 1;
    memset(&value, 0, sizeof(value));
    if (!db_column_count(stmt)) {
        pgtext_tag(stmt, sql, 0, tag);
        command_tag(sh, tag);
    } else do {
        if (!db_column_count(stmt)) continue;
        t = table_new(db_column_count(stmt));
        if (!t) {
            shell_error(sh, "out of memory for the result");
            ok = 0;
            break;
        }
        for (c = 0; c < t->columns; c++) {
            table_name(t, c, db_column_name(stmt, c));
            t->right[c] = (unsigned char)numeric_type((int)db_column_type(stmt, c));
        }
        rows = 0;
        while ((status = db_next(stmt, &batch)) == DB_ROW) {
            for (r = 0; r < batch->row_count && !t->failed; r++) {
                if (!table_row(t)) break;
                for (c = 0; c < batch->column_count && c < t->columns; c++) {
                    const db_vector_t *v;
                    v = &batch->columns[c];
                    if (!v->valid[r]) continue;
                    value.used = 0;
                    pgtext_value(&value, (int)v->type, v->integers ? v->integers[r] : 0, v->texts ? &v->texts[r] : NULL);
                    table_set(t, rows, c, value.data ? (const char *)value.data : "", value.used);
                }
                rows++;
            }
        }
        if (status != DB_DONE) {
            embedded_error(sh, sql);
            table_free(t);
            ok = 0;
            break;
        }
        if (!deliver(sh, t)) ok = 0;
        pgtext_tag(stmt, sql, (unsigned long)rows, tag);
        if (returning_tag(tag)) command_tag(sh, tag);
        table_free(t);
    } while (ok && db_next_result(stmt) == DB_OK);
    pgtext_free(&value);
    db_finalize(stmt);
    return ok;
}

/* COPY FROM STDIN's data: \copy's file, or lines of the script or the
 * terminal up to "\.". The next block, 0 at the end, -1 when cancelled. */
static long copy_data(shell_t *sh, char *buffer, size_t size, int *announced)
{
    char *line;
    size_t n;
    int r;
    if (sh->copy_from) {
        n = fread(buffer, 1, size, sh->copy_from);
        if (interrupted) return -1;
        if (!n && ferror(sh->copy_from)) return -1;
        return (long)n;
    }
    if (!sh->source && sh->editor && !*announced) {
        *announced = 1;
        say(sh, "Enter data to be copied followed by a newline.\n"
                "End with a backslash and a period on a line by itself, or an EOF signal.");
    }
    r = input_line(sh, ">> ", &line);
    if (r < 0 || interrupted) return -1;
    if (r == 0) return 0;
    n = strlen(line);
    if (n && line[n - 1] == '\r') n--;
    if (n == 2 && line[0] == '\\' && line[1] == '.') {
        free(line);
        return 0;
    }
    if (n + 1 > size) {
        free(line);
        shell_error(sh, "a line of COPY data is longer than 64 kB");
        return -1;
    }
    memcpy(buffer, line, n);
    buffer[n] = '\n';
    free(line);
    return (long)(n + 1);
}

/* Embedded COPY ... FROM STDIN or TO STDOUT: through a temporary file,
 * as the server does it. */
static int run_embedded_copy(shell_t *sh, const char *sql, size_t at, int in)
{
    char *path;
    char block[65536];
    char *statement;
    FILE *f;
    int fd, ok, announced;
    long n;
    fd = pgtext_temp_file(&path, 0);
    if (fd < 0) {
        shell_error(sh, "could not make a temporary file for COPY");
        return 0;
    }
    ok = 1;
    if (in) {
        f = fdopen(fd, "wb");
        if (!f) {
            close(fd);
            pgtext_remove_temp(&path);
            shell_error(sh, "could not write the COPY data");
            return 0;
        }
        announced = 0;
        while ((n = copy_data(sh, block, sizeof(block), &announced)) > 0)
            if (fwrite(block, 1, (size_t)n, f) != (size_t)n) { n = -2; break; }
        if (fclose(f) != 0) n = -2;
        if (n < 0) {
            pgtext_remove_temp(&path);
            if (n == -2) shell_error(sh, "could not write the COPY data");
            else show_message(sh, "ERROR", "57014", "COPY from stdin failed: canceled by user", NULL, NULL, NULL, NULL, -1);
            return 0;
        }
    } else close(fd);
    statement = pgtext_copy_statement(sql, at, in, path);
    if (!statement) {
        pgtext_remove_temp(&path);
        shell_error(sh, "out of memory");
        return 0;
    }
    sh->hold_tag = !in;
    sh->held_tag[0] = '\0';
    ok = run_embedded(sh, statement);
    sh->hold_tag = 0;
    free(statement);
    if (ok && !in) {
        FILE *to;
        to = sh->copy_to ? sh->copy_to : sh->out_once ? sh->out_once : sh->out;
        f = fopen(path, "rb");
        if (f) {
            size_t k;
            while ((k = fread(block, 1, sizeof(block), f)) > 0) (void)fwrite(block, 1, k, to);
            fclose(f);
            fflush(to);
        }
        command_tag(sh, sh->held_tag);
    }
    pgtext_remove_temp(&path);
    return ok;
}

typedef struct remote {
    shell_t *sh;
    const char *sql;
    table_t *table;
    int failed, announced;
} remote_t;

static void on_columns(void *user, int count, const char *const *names, const unsigned long *types)
{
    remote_t *r;
    int i;
    r = (remote_t *)user;
    table_free(r->table);
    r->table = table_new((size_t)count);
    if (!r->table) return;
    for (i = 0; i < count; i++) {
        table_name(r->table, (size_t)i, names[i]);
        r->table->right[i] = (unsigned char)numeric_oid(types[i]);
    }
}

static void on_row(void *user, int count, const char *const *values, const size_t *lengths)
{
    remote_t *r;
    int i;
    r = (remote_t *)user;
    if (!r->table || r->table->failed || !table_row(r->table)) return;
    for (i = 0; i < count && (size_t)i < r->table->columns; i++)
        if (values[i]) table_set(r->table, r->table->rows - 1, (size_t)i, values[i], lengths[i]);
}

static void on_complete(void *user, const char *tag)
{
    remote_t *r;
    r = (remote_t *)user;
    if (r->table) {
        if (!deliver(r->sh, r->table)) r->failed = 1;
        table_free(r->table);
        r->table = NULL;
        if (returning_tag(tag)) command_tag(r->sh, tag);
    } else command_tag(r->sh, tag);
}

static void on_error(void *user, const pgwire_fields_t *f)
{
    remote_t *r;
    long offset;
    r = (remote_t *)user;
    offset = -1;
    if (f->position && r->sql) {
        /* A character position, from 1. */
        long chars;
        size_t i;
        chars = atol(f->position) - 1;
        for (i = 0; r->sql[i] && chars > 0; i++)
            if (((unsigned char)r->sql[i + 1] & 0xC0) != 0x80) chars--;
        if (chars >= 0) offset = (long)i;
    }
    table_free(r->table);
    r->table = NULL;
    show_message(r->sh, f->severity ? f->severity : "ERROR", f->sqlstate, f->message, f->detail, f->hint,
                 f->context, r->sql, offset);
    r->failed = 1;
}

static void on_notice(void *user, const pgwire_fields_t *f)
{
    remote_t *r;
    r = (remote_t *)user;
    show_message(r->sh, f->severity ? f->severity : "NOTICE", f->sqlstate, f->message, f->detail, f->hint, NULL,
                 NULL, -1);
}

static void notification(shell_t *sh, long pid, const char *channel, const char *payload)
{
    if (payload && *payload)
        fprintf(sh->out, "Asynchronous notification \"%s\" with payload \"%s\" received from server process with PID %ld.\n",
                channel, payload, pid);
    else
        fprintf(sh->out, "Asynchronous notification \"%s\" received from server process with PID %ld.\n", channel, pid);
    fflush(sh->out);
}

static void on_notify(void *user, long pid, const char *channel, const char *payload)
{
    notification(((remote_t *)user)->sh, pid, channel, payload);
}

static long on_copy_in(void *user, char *buffer, size_t size)
{
    remote_t *r;
    r = (remote_t *)user;
    return copy_data(r->sh, buffer, size, &r->announced);
}

static void on_copy_out(void *user, const char *data, size_t size)
{
    remote_t *r;
    FILE *to;
    r = (remote_t *)user;
    to = r->sh->copy_to ? r->sh->copy_to : r->sh->out_once ? r->sh->out_once : r->sh->out;
    (void)fwrite(data, 1, size, to);
}

static int connect_server(shell_t *sh, pgwire_params_t *p, int ask, int quiet);
static void embedded_superuser(shell_t *sh);

static int run_remote(shell_t *sh, const char *sql)
{
    remote_t r;
    pgwire_events_t events;
    char error[512];
    if (!sh->conn) {
        shell_error(sh, "there is no connection to a server: \\c connects");
        return 0;
    }
    memset(&r, 0, sizeof(r));
    r.sh = sh;
    r.sql = sql;
    memset(&events, 0, sizeof(events));
    events.user = &r;
    events.columns = on_columns;
    events.row = on_row;
    events.complete = on_complete;
    events.error = on_error;
    events.notice = on_notice;
    events.notify = on_notify;
    events.copy_in = on_copy_in;
    events.copy_out = on_copy_out;
    if (!pgwire_query(sh->conn, sql, &events, error, sizeof(error))) {
        pgwire_params_t p;
        table_free(r.table);
        fprintf(stderr, "%s\n", error);
        p = *pgwire_params(sh->conn);
        pgwire_close(sh->conn);
        sh->conn = NULL;
        fputs("The connection to the server was lost. Attempting reset: ", stderr);
        if (connect_server(sh, &p, 0, 1)) fputs("Succeeded.\n", stderr);
        else fputs("Failed.\n", stderr);
        return 0;
    }
    if (r.table) {
        if (!deliver(sh, r.table)) r.failed = 1;
        table_free(r.table);
    }
    fflush(sh->out);
    return !r.failed;
}

static void print_timing(shell_t *sh, double ms)
{
    double seconds, minutes, hours, days;
    FILE *to;
    to = sh->out;
    if (ms < 1000.0) {
        fprintf(to, "Time: %.3f ms\n", ms);
        return;
    }
    seconds = ms / 1000.0;
    minutes = floor(seconds / 60.0);
    seconds -= 60.0 * minutes;
    if (minutes < 60.0) {
        fprintf(to, "Time: %.3f ms (%02d:%06.3f)\n", ms, (int)minutes, seconds);
        return;
    }
    hours = floor(minutes / 60.0);
    minutes -= 60.0 * hours;
    if (hours < 24.0) {
        fprintf(to, "Time: %.3f ms (%02d:%02d:%06.3f)\n", ms, (int)hours, (int)minutes, seconds);
        return;
    }
    days = floor(hours / 24.0);
    hours -= 24.0 * days;
    fprintf(to, "Time: %.3f ms (%.0f d %02d:%02d:%06.3f)\n", ms, days, (int)hours, (int)minutes, seconds);
}

/* A statement: run, its results printed. */
static int execute(shell_t *sh, const char *sql)
{
    double start;
    const char *echo;
    char words[3][32];
    size_t at;
    int ok, in;
    while (blank((unsigned char)*sql)) sql++;
    if (!*sql) return 1;
    echo = variable(sh, "ECHO");
    if (echo && same_text(echo, "queries")) {
        fputs(sql, sh->out);
        fputc('\n', sh->out);
    }
    if (sh->previous != sql) {
        free(sh->previous);
        sh->previous = copy_string(sql);
    }
    interrupted = 0;
    start = now_ms();
    (void)clock_gettime(CLOCK_MONOTONIC, &sh->started);
    if (sh->db && pgtext_copy_target(sql, strlen(sql), &at, &in)) ok = run_embedded_copy(sh, sql, at, in);
    else ok = sh->db ? run_embedded(sh, sql) : run_remote(sh, sql);
    if (sh->timing) print_timing(sh, now_ms() - start);
    fflush(sh->out);
    sh->failed = !ok;
    set_variable(sh, "ERROR", ok ? "false" : "true");
    set_variable(sh, "SQLSTATE", ok ? "00000" : sh->last_sqlstate);
    if (!ok) set_variable(sh, "LAST_ERROR_SQLSTATE", sh->last_sqlstate);
    if (!ok && variable_on(sh, "ON_ERROR_STOP") && (sh->source || !sh->interactive)) sh->stop_script = 1;
    pgtext_first_words(sql, strlen(sql), words);
    if (!strcmp(words[0], "create") || !strcmp(words[0], "drop") || !strcmp(words[0], "alter") ||
        !strcmp(words[0], "import") || !strcmp(words[0], "set")) sh->names_loaded = 0;
    if (sh->db && ok && (!strcmp(words[0], "set") || !strcmp(words[0], "reset")) &&
        (!strcmp(words[1], "role") || !strcmp(words[1], "session") || !strcmp(words[1], "all")))
        embedded_superuser(sh);
    return ok;
}

/* A query run for the shell itself (\d, completion): its result, or NULL
 * (the error shown unless quiet). */
static table_t *query_table(shell_t *sh, const char *sql, int quiet)
{
    table_t *t;
    if (sh->db) {
        db_stmt_t *stmt;
        const db_batch_t *batch;
        db_status_t status;
        pgtext_t value;
        size_t c, r;
        (void)clock_gettime(CLOCK_MONOTONIC, &sh->started);
        if (db_prepare(sh->db, sql, &stmt) != DB_OK) {
            if (!quiet) embedded_error(sh, sql);
            return NULL;
        }
        if (db_execute(stmt) != DB_OK) {
            if (!quiet) embedded_error(sh, sql);
            db_finalize(stmt);
            return NULL;
        }
        t = table_new(db_column_count(stmt));
        if (!t) {
            db_finalize(stmt);
            return NULL;
        }
        for (c = 0; c < t->columns; c++) {
            table_name(t, c, db_column_name(stmt, c));
            t->right[c] = (unsigned char)numeric_type((int)db_column_type(stmt, c));
        }
        memset(&value, 0, sizeof(value));
        while ((status = db_next(stmt, &batch)) == DB_ROW) {
            for (r = 0; r < batch->row_count && !t->failed; r++) {
                if (!table_row(t)) break;
                for (c = 0; c < batch->column_count && c < t->columns; c++) {
                    const db_vector_t *v;
                    v = &batch->columns[c];
                    if (!v->valid[r]) continue;
                    value.used = 0;
                    pgtext_value(&value, (int)v->type, v->integers ? v->integers[r] : 0, v->texts ? &v->texts[r] : NULL);
                    table_set(t, t->rows - 1, c, value.data ? (const char *)value.data : "", value.used);
                }
            }
        }
        pgtext_free(&value);
        if (status != DB_DONE) {
            if (!quiet) embedded_error(sh, sql);
            table_free(t);
            t = NULL;
        }
        db_finalize(stmt);
        return t;
    } else {
        remote_t r;
        pgwire_events_t events;
        char error[512];
        if (!sh->conn) return NULL;
        memset(&r, 0, sizeof(r));
        r.sh = sh;
        r.sql = sql;
        memset(&events, 0, sizeof(events));
        events.user = &r;
        events.columns = on_columns;
        events.row = on_row;
        events.error = quiet ? NULL : on_error;
        if (!pgwire_query(sh->conn, sql, &events, error, sizeof(error))) {
            table_free(r.table);
            if (!quiet) fprintf(stderr, "%s\n", error);
            return NULL;
        }
        if (r.failed || !r.table) {
            table_free(r.table);
            return NULL;
        }
        return r.table;
    }
}

/* ---- connecting --------------------------------------------------------------------------------- */

static void put_fd(int fd, const char *text)
{
    size_t n;
    long k;
    n = strlen(text);
    while (n) {
        k = (long)write(fd, text, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return;
        text += k;
        n -= (size_t)k;
    }
}

/* A password read from the terminal, not echoed. */
static int read_password(const char *prompt, char *out, size_t room)
{
    struct termios saved, quiet;
    int fd, c, echo_off;
    size_t n;
    char ch;
    fd = open("/dev/tty", O_RDWR);
    if (fd < 0) return 0;
    echo_off = tcgetattr(fd, &saved) == 0;
    if (echo_off) {
        quiet = saved;
        quiet.c_lflag &= ~(tcflag_t)ECHO;
        quiet.c_lflag |= ICANON;
        (void)tcsetattr(fd, TCSAFLUSH, &quiet);
    }
    put_fd(fd, prompt);
    n = 0;
    for (;;) {
        long k;
        k = (long)read(fd, &ch, 1);
        if (k < 0 && errno == EINTR && !interrupted) continue;
        if (k <= 0) break;
        c = (unsigned char)ch;
        if (c == '\n' || c == '\r') break;
        if (n + 1 < room) out[n++] = (char)c;
    }
    out[n] = '\0';
    if (echo_off) (void)tcsetattr(fd, TCSAFLUSH, &saved);
    put_fd(fd, "\n");
    close(fd);
    return !interrupted;
}

static int connect_server(shell_t *sh, pgwire_params_t *p, int ask, int quiet)
{
    pgwire_t *c;
    char error[512];
    const char *superuser;
    int r;
    if (!p->password[0]) (void)pgwire_pgpass(p);
    r = pgwire_connect(p, &interrupted, &c, error, sizeof(error));
    if (r == PGWIRE_PASSWORD && ask) {
        char prompt[200];
        sprintf(prompt, "Password for user %.100s: ", p->user);
        if (read_password(prompt, p->password, sizeof(p->password)) && p->password[0])
            r = pgwire_connect(p, &interrupted, &c, error, sizeof(error));
        else {
            r = PGWIRE_FAILED;
            strcpy(error, "no password supplied");
        }
    }
    if (r == PGWIRE_PASSWORD) strcpy(error, "the server asks for a password, and none was supplied");
    if (r != PGWIRE_OK) {
        if (!quiet) fprintf(stderr, "dsadb: error: %s\n", error);
        return 0;
    }
    if (sh->conn) pgwire_close(sh->conn);
    sh->conn = c;
    sh->params = *p;
    superuser = pgwire_parameter(c, "is_superuser");
    sh->superuser = superuser && !strcmp(superuser, "on");
    sprintf(sh->name, "%.200s", p->dbname);
    sh->names_loaded = 0;
    return 1;
}

/* ---- the query buffer ---------------------------------------------------------------------- */

static void query_clear(shell_t *sh)
{
    char delimiter[16];
    size_t length;
    memcpy(delimiter, sh->scan.delimiter, sizeof(delimiter));
    length = sh->scan.delimiter_length;
    script_scan_init(&sh->scan);
    memcpy(sh->scan.delimiter, delimiter, sizeof(delimiter));
    sh->scan.delimiter_length = length;
    sh->used = 0;
}

static int query_append(shell_t *sh, int c)
{
    if (sh->used + 2 > sh->capacity) {
        char *grown;
        size_t want;
        want = sh->capacity ? sh->capacity * 2 : 1024;
        if (want > QUERY_LIMIT) {
            shell_error(sh, "the statement is too long: the query buffer was reset");
            query_clear(sh);
            return 0;
        }
        grown = (char *)realloc(sh->query, want);
        if (!grown) {
            shell_error(sh, "out of memory: the query buffer was reset");
            query_clear(sh);
            return 0;
        }
        sh->query = grown;
        sh->capacity = want;
    }
    sh->query[sh->used++] = (char)c;
    sh->query[sh->used] = '\0';
    return 1;
}

/* The query buffer's statement, trimmed (malloc'd), and the buffer
 * cleared; NULL when it holds nothing to run. */
static char *query_take(shell_t *sh)
{
    char *statement;
    size_t start, end;
    if (!sh->used || !script_scan_pending(&sh->scan)) {
        query_clear(sh);
        return NULL;
    }
    start = 0;
    end = sh->used;
    while (end > start && blank((unsigned char)sh->query[end - 1])) end--;
    statement = copy_of(sh->query + start, end - start);
    query_clear(sh);
    return statement;
}

/* A character of SQL into the query buffer: a statement it ends runs. */
static void feed(shell_t *sh, int c)
{
    int event, backslashes;
    if (!sh->used && blank(c)) return;
    if (!query_append(sh, c)) return;
    backslashes = sh->db ? db_string_escapes(sh->db) & 1 : 0;
    event = script_scan_char(&sh->scan, sh->query, sh->used, backslashes);
    if (event == SCRIPT_DELIMITER) {
        if (!script_scan_delimiter(&sh->scan, sh->query, sh->used)) shell_error(sh, "DELIMITER needs a terminator");
        sh->used = 0;
    } else if (event == SCRIPT_STATEMENT) {
        char *statement;
        int meaningful;
        meaningful = sh->scan.meaningful;
        /* As psql sends it: with its semicolon (a DELIMITER's own goes). */
        statement = copy_of(sh->query, sh->used - (sh->scan.delimiter[0] == ';' && sh->scan.delimiter_length == 1 ? 0 :
                                                   sh->scan.delimiter_length));
        sh->used = 0;
        script_scan_next(&sh->scan);
        if (meaningful && statement) execute(sh, statement);
        else if (!statement) shell_error(sh, "out of memory");
        free(statement);
    }
}

static int name_char(int c)
{
    return word_char(c);
}

/* :name, :'name' and :"name": a variable's value, as it is, as a string
 * literal, or as an identifier. 1 when the text at *i was one (*i: its
 * last character). */
static int interpolate(shell_t *sh, const char *line, size_t n, size_t *i)
{
    size_t k, start;
    int quote;
    const char *value;
    char name[128];
    if (sh->used && sh->query[sh->used - 1] == ':') return 0;
    k = *i + 1;
    if (k >= n || line[k] == ':') return 0;
    quote = 0;
    if (line[k] == '\'' || line[k] == '"') quote = line[k++];
    start = k;
    while (k < n && name_char((unsigned char)line[k])) k++;
    if (k == start || k - start >= sizeof(name)) return 0;
    if (quote && (k >= n || line[k] != quote)) return 0;
    memcpy(name, line + start, k - start);
    name[k - start] = '\0';
    value = variable(sh, name);
    if (!value) return 0;
    if (quote) feed(sh, quote);
    for (; *value; value++) {
        if (*value == quote) feed(sh, quote);
        feed(sh, (unsigned char)*value);
    }
    if (quote) feed(sh, quote);
    *i = quote ? k : k - 1;
    return 1;
}

static void meta(shell_t *sh, const char *text, size_t n);

static void process_line(shell_t *sh, const char *line, size_t n)
{
    size_t i;
    int c, in_text, fed;
    if (!sh->used) {
        /* help, quit and exit alone, where a statement would start. */
        size_t a, b;
        a = 0;
        b = n;
        while (a < b && blank((unsigned char)line[a])) a++;
        while (b > a && (blank((unsigned char)line[b - 1]) || line[b - 1] == ';')) b--;
        if (b - a == 4 && starts_with(line + a, "help")) {
            meta(sh, "help-banner", 11);
            return;
        }
        if (b - a == 4 && (starts_with(line + a, "quit") || starts_with(line + a, "exit"))) {
            sh->stop = 1;
            return;
        }
    }
    fed = 0;
    for (i = 0; i < n && !sh->stop && !sh->stop_script; i++) {
        c = (unsigned char)line[i];
        in_text = sh->scan.quote || sh->scan.comment || sh->scan.dollar_length || sh->scan.command;
        if (c == '\\' && !in_text) {
            /* A meta-command: the rest of the line. */
            meta(sh, line + i + 1, n - i - 1);
            break;
        }
        fed = 1;
        if (c == ':' && !in_text && interpolate(sh, line, n, &i)) continue;
        feed(sh, c);
    }
    /* The line's end, where it brought SQL. */
    if (sh->used && !sh->stop && fed) {
        feed(sh, '\n');
        /* Only blanks and comments: nothing to keep. */
        if (sh->used && !script_scan_pending(&sh->scan) && !sh->scan.command) query_clear(sh);
    }
}

static void process_text(shell_t *sh, const char *text, size_t n)
{
    size_t i, end;
    i = 0;
    while (!sh->stop && !sh->stop_script) {
        end = i;
        while (end < n && text[end] != '\n') end++;
        process_line(sh, text + i, end - i);
        if (end >= n) break;
        i = end + 1;
    }
}

/* Lines from a script up to its end, with a query buffer of its own; a
 * statement left at the end runs. */
static void run_script(shell_t *sh, FILE *in, const char *name)
{
    FILE *outer_source;
    const char *outer_name;
    unsigned long outer_line;
    char *outer_query, *line, *rest;
    size_t outer_used, outer_capacity;
    script_scan_t outer_scan;
    int r;
    const char *echo;
    outer_source = sh->source;
    outer_name = sh->source_name;
    outer_line = sh->source_line;
    outer_query = sh->query;
    outer_used = sh->used;
    outer_capacity = sh->capacity;
    outer_scan = sh->scan;
    sh->source = in;
    sh->source_name = name;
    sh->source_line = 0;
    sh->query = NULL;
    sh->used = sh->capacity = 0;
    script_scan_init(&sh->scan);
    sh->depth++;
    echo = NULL;
    while (!sh->stop && !sh->stop_script) {
        r = file_line(sh, in, &line);
        if (r <= 0) break;
        echo = variable(sh, "ECHO");
        if (echo && same_text(echo, "all")) {
            fputs(line, sh->out);
            fputc('\n', sh->out);
        }
        process_text(sh, line, strlen(line));
        free(line);
    }
    if (!sh->stop && !sh->stop_script) {
        rest = query_take(sh);
        if (rest) execute(sh, rest);
        free(rest);
    }
    free(sh->query);
    sh->depth--;
    sh->source = outer_source;
    sh->source_name = outer_name;
    sh->source_line = outer_line;
    sh->query = outer_query;
    sh->used = outer_used;
    sh->capacity = outer_capacity;
    sh->scan = outer_scan;
}

/* ---- meta-commands ------------------------------------------------------------------------------ */

#define MAX_ARGS 32

typedef struct args {
    char *item[MAX_ARGS];
    size_t count;
    const char *rest;               /* The text after the command, as it was written. */
    size_t rest_length;
} args_t;

static void args_free(args_t *a)
{
    size_t i;
    for (i = 0; i < a->count; i++) free(a->item[i]);
    a->count = 0;
}

/* psql's way with arguments: words; '...' with '' and backslash
 * escapes; "..." kept with its quotes; :name and :'name' interpolated. */
static void args_parse(shell_t *sh, const char *s, size_t n, args_t *a)
{
    size_t i;
    a->count = 0;
    i = 0;
    while (i < n && blank((unsigned char)s[i])) i++;
    a->rest = s + i;
    a->rest_length = n - i;
    while (a->rest_length && blank((unsigned char)a->rest[a->rest_length - 1])) a->rest_length--;
    while (i < n && a->count < MAX_ARGS) {
        pgtext_t w;
        while (i < n && blank((unsigned char)s[i])) i++;
        if (i >= n) break;
        memset(&w, 0, sizeof(w));
        while (i < n && !blank((unsigned char)s[i])) {
            if (s[i] == '\'') {
                i++;
                while (i < n) {
                    if (s[i] == '\'' && i + 1 < n && s[i + 1] == '\'') { text_char(&w, '\''); i += 2; continue; }
                    if (s[i] == '\'') { i++; break; }
                    if (s[i] == '\\' && i + 1 < n) {
                        i++;
                        text_char(&w, s[i] == 'n' ? '\n' : s[i] == 't' ? '\t' : s[i] == 'r' ? '\r' : s[i]);
                        i++;
                        continue;
                    }
                    text_char(&w, s[i++]);
                }
            } else if (s[i] == '"') {
                text_char(&w, s[i++]);
                while (i < n) {
                    if (s[i] == '"' && i + 1 < n && s[i + 1] == '"') { text_put(&w, "\"\""); i += 2; continue; }
                    text_char(&w, s[i]);
                    if (s[i++] == '"') break;
                }
            } else if (s[i] == ':' && i + 1 < n && (name_char((unsigned char)s[i + 1]) || s[i + 1] == '\'')) {
                size_t k, start;
                int quote;
                char name[128];
                const char *value;
                k = i + 1;
                quote = s[k] == '\'' ? s[k++] : 0;
                start = k;
                while (k < n && name_char((unsigned char)s[k])) k++;
                value = NULL;
                if (k > start && k - start < sizeof(name) && (!quote || (k < n && s[k] == quote))) {
                    memcpy(name, s + start, k - start);
                    name[k - start] = '\0';
                    value = variable(sh, name);
                }
                if (value) {
                    if (quote) text_char(&w, '\'');
                    for (; *value; value++) {
                        if (quote && *value == '\'') text_char(&w, '\'');
                        text_char(&w, *value);
                    }
                    if (quote) text_char(&w, '\'');
                    i = quote ? k + 1 : k;
                } else text_char(&w, s[i++]);
            } else text_char(&w, s[i++]);
        }
        text_char(&w, 0);
        if (w.failed) break;
        a->item[a->count++] = (char *)w.data;
    }
}

static int boolean_argument(shell_t *sh, const char *command, const char *value, int *out)
{
    if (same_text(value, "on") || same_text(value, "true") || same_text(value, "yes") || same_text(value, "1"))
        *out = 1;
    else if (same_text(value, "off") || same_text(value, "false") || same_text(value, "no") || same_text(value, "0"))
        *out = 0;
    else {
        char text[300];
        sprintf(text, "unrecognized value \"%.100s\" for \"%.40s\": Boolean expected", value, command);
        shell_error(sh, text);
        return 0;
    }
    return 1;
}

static FILE *open_output(shell_t *sh, const char *target, int *piped)
{
    FILE *f;
    *piped = target[0] == '|';
    fflush(stdout);
    f = *piped ? popen(target + 1, "w") : fopen(target, "w");
    if (!f) {
        char text[600];
        sprintf(text, "%.400s: %.100s", target, strerror(errno));
        shell_error(sh, text);
    }
    return f;
}

static void close_output(FILE *f, int piped)
{
    if (!f || f == stdout) return;
    if (piped) (void)pclose(f);
    else fclose(f);
}

/* \g, \gx and \gset: the query buffer (else the last statement) once. */
static void send_buffer(shell_t *sh, int expanded, const char *target, const char *gset)
{
    char *sql;
    int piped;
    sql = query_take(sh);
    if (!sql) {
        if (!sh->previous) {
            if (gset) shell_error(sh, "\\gset: the query buffer is empty");
            return;
        }
        sql = copy_string(sh->previous);
        if (!sql) return;
    }
    piped = 0;
    if (target && *target) {
        sh->out_once = open_output(sh, target, &piped);
        if (!sh->out_once) {
            free(sql);
            sh->failed = 1;
            return;
        }
    }
    sh->expanded_once = expanded;
    if (gset) sh->gset = copy_string(gset);
    execute(sh, sql);
    if (sh->out_once) close_output(sh->out_once, piped);
    sh->out_once = NULL;
    sh->expanded_once = 0;
    free(sh->gset);
    sh->gset = NULL;
    free(sql);
}

static void print_query_buffer(shell_t *sh)
{
    if (sh->used) {
        sh->query[sh->used] = '\0';
        fputs(sh->query, sh->out);
        if (sh->query[sh->used - 1] != '\n') fputc('\n', sh->out);
    } else if (sh->previous) {
        fputs(sh->previous, sh->out);
        fputc('\n', sh->out);
    } else fputs("Query buffer is empty.\n", sh->out);
    fflush(sh->out);
}

/* The editor is a shell command. Its single filename argument is data. */
static char *editor_command(const char *editor, const char *target)
{
    char *command, *out;
    size_t n, len;
    n = strlen(editor);
    len = strlen(target);
    if (n > (size_t)-1 - 4 || len > ((size_t)-1 - n - 4) / 4) return NULL;
    command = (char *)malloc(n + 4 * len + 4);
    if (!command) return NULL;
    memcpy(command, editor, n);
    out = command + n;
    *out++ = ' ';
    *out++ = '\'';
    while (*target) {
        if (*target == '\'') { memcpy(out, "'\\''", 4); out += 4; }
        else *out++ = *target;
        target++;
    }
    *out++ = '\'';
    *out = '\0';
    return command;
}

static void edit_buffer(shell_t *sh, const char *file)
{
    char *path = NULL;
    const char *editor, *target;
    char *command, *text;
    FILE *f;
    long size;
    int fd;
    editor = getenv("PSQL_EDITOR");
    if (!editor || !*editor) editor = getenv("EDITOR");
    if (!editor || !*editor) editor = getenv("VISUAL");
    if (!editor || !*editor) editor = "vi";
    if (file && *file) target = file;
    else {
        fd = pgtext_temp_file(&path, 1);
        if (fd < 0) {
            shell_error(sh, "could not make a temporary file to edit");
            return;
        }
        f = fdopen(fd, "w");
        if (!f) {
            close(fd);
            pgtext_remove_temp(&path);
            return;
        }
        if (sh->used) (void)fwrite(sh->query, 1, sh->used, f);
        else if (sh->previous) {
            fputs(sh->previous, f);
            fputc('\n', f);
        }
        fclose(f);
        target = path;
    }
    command = editor_command(editor, target);
    if (!command) { pgtext_remove_temp(&path); return; }
    if (system(command) != 0) shell_error(sh, "the editor did not finish well");
    free(command);
    f = fopen(target, "rb");
    text = NULL;
    size = 0;
    if (f && fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        text = (char *)malloc((size_t)size + 1);
        if (text && fread(text, 1, (size_t)size, f) != (size_t)size) size = 0;
        if (text) text[size] = '\0';
    }
    if (f) fclose(f);
    if (target == path) pgtext_remove_temp(&path);
    if (!text) return;
    /* What the editor left: the new query buffer; whole statements run. */
    query_clear(sh);
    while (size && (text[size - 1] == '\n' || text[size - 1] == ' ')) text[--size] = '\0';
    if (sh->editor) editor_history_add(sh->editor, text);
    process_text(sh, text, (size_t)size);
    free(text);
}

static void write_buffer(shell_t *sh, const char *target)
{
    FILE *f;
    int piped;
    if (!target) {
        shell_error(sh, "\\w: missing required argument");
        return;
    }
    f = open_output(sh, target, &piped);
    if (!f) return;
    if (sh->used) (void)fwrite(sh->query, 1, sh->used, f);
    else if (sh->previous) fputs(sh->previous, f);
    if (sh->used ? sh->query[sh->used - 1] != '\n' : sh->previous && *sh->previous) fputc('\n', f);
    close_output(f, piped);
}

static void include_file(shell_t *sh, const char *file, int relative)
{
    char path[1024];
    FILE *f;
    if (!file) {
        shell_error(sh, "\\i: missing required argument");
        return;
    }
    if (sh->depth >= INCLUDE_DEPTH) {
        shell_error(sh, "\\i: scripts are nested too deeply");
        return;
    }
    if (relative && file[0] != '/' && sh->source_name && strchr(sh->source_name, '/')) {
        const char *slash;
        slash = strrchr(sh->source_name, '/');
        sprintf(path, "%.*s/%.500s", (int)(slash - sh->source_name > 500 ? 500 : slash - sh->source_name),
                sh->source_name, file);
    } else sprintf(path, "%.1000s", file);
    if (!strcmp(path, "-")) {
        run_script(sh, stdin, NULL);
        return;
    }
    f = fopen(path, "r");
    if (!f) {
        char text[1200];
        sprintf(text, "%.1000s: %.100s", path, strerror(errno));
        shell_error(sh, text);
        sh->failed = 1;
        if (variable_on(sh, "ON_ERROR_STOP") && (sh->source || !sh->interactive)) sh->stop_script = 1;
        return;
    }
    run_script(sh, f, path);
    fclose(f);
}

static void set_output(shell_t *sh, const char *target)
{
    close_output(sh->out, sh->out_pipe);
    sh->out = stdout;
    sh->out_pipe = 0;
    if (target && *target) {
        FILE *f;
        int piped;
        f = open_output(sh, target, &piped);
        if (f) {
            sh->out = f;
            sh->out_pipe = piped;
        }
    }
}

static void show_variables(shell_t *sh)
{
    const variable_t *v;
    for (v = sh->variables; v; v = v->next) fprintf(sh->out, "%s = '%s'\n", v->name, v->value);
    fflush(sh->out);
}

static void expanded_message(shell_t *sh)
{
    say(sh, sh->print.expanded == 2 ? "Expanded display is used automatically." :
            sh->print.expanded ? "Expanded display is on." : "Expanded display is off.");
}

static const char *format_name(int format)
{
    return format == FORMAT_CSV ? "csv" : format == FORMAT_UNALIGNED ? "unaligned" : "aligned";
}

/* \pset name [value]: one printing option, and what it is now. */
static void pset(shell_t *sh, const char *name, const char *value, int show)
{
    char text[400];
    int on;
    if (!strcmp(name, "format")) {
        if (value) {
            if (same_text(value, "aligned") || same_text(value, "wrapped")) sh->print.format = FORMAT_ALIGNED;
            else if (same_text(value, "unaligned")) sh->print.format = FORMAT_UNALIGNED;
            else if (same_text(value, "csv")) sh->print.format = FORMAT_CSV;
            else {
                shell_error(sh, "\\pset: allowed formats are aligned, unaligned, csv");
                return;
            }
        }
        sprintf(text, "Output format is %s.", format_name(sh->print.format));
    } else if (!strcmp(name, "border")) {
        if (value) sh->print.border = atoi(value) < 0 ? 0 : atoi(value) > 2 ? 2 : atoi(value);
        sprintf(text, "Border style is %d.", sh->print.border);
    } else if (!strcmp(name, "expanded") || !strcmp(name, "x")) {
        if (value && same_text(value, "auto")) sh->print.expanded = 2;
        else if (value) {
            if (!boolean_argument(sh, "expanded", value, &on)) return;
            sh->print.expanded = on;
        } else if (show != 2) sh->print.expanded = sh->print.expanded == 1 ? 0 : 1;
        if (show) expanded_message(sh);
        return;
    } else if (!strcmp(name, "null")) {
        if (value) sprintf(sh->print.null, "%.63s", value);
        sprintf(text, "Null display is \"%s\".", sh->print.null);
    } else if (!strcmp(name, "fieldsep")) {
        if (value) sprintf(sh->print.fieldsep, "%.15s", value);
        sprintf(text, "Field separator is \"%s\".", sh->print.fieldsep);
    } else if (!strcmp(name, "csv_fieldsep")) {
        if (value) {
            if (strlen(value) != 1 || value[0] == '"' || value[0] == '\n' || value[0] == '\r') {
                shell_error(sh, "\\pset: csv_fieldsep must be a single one-byte character");
                return;
            }
            sh->print.csv_fieldsep[0] = value[0];
            sh->print.csv_fieldsep[1] = '\0';
        }
        sprintf(text, "Field separator for CSV is \"%s\".", sh->print.csv_fieldsep);
    } else if (!strcmp(name, "tuples_only") || !strcmp(name, "t")) {
        if (value) {
            if (!boolean_argument(sh, "tuples_only", value, &on)) return;
            sh->print.tuples_only = on;
        } else if (show != 2) sh->print.tuples_only = !sh->print.tuples_only;
        sprintf(text, "Tuples only is %s.", sh->print.tuples_only ? "on" : "off");
    } else if (!strcmp(name, "footer")) {
        if (value) {
            if (!boolean_argument(sh, "footer", value, &on)) return;
            sh->print.footer = on;
        } else if (show != 2) sh->print.footer = !sh->print.footer;
        sprintf(text, "Default footer is %s.", sh->print.footer ? "on" : "off");
    } else if (!strcmp(name, "pager")) {
        if (value && same_text(value, "always")) sh->print.pager = 2;
        else if (value) {
            if (!boolean_argument(sh, "pager", value, &on)) return;
            sh->print.pager = on;
        } else if (show != 2) sh->print.pager = !sh->print.pager;
        sprintf(text, "%s", sh->print.pager == 2 ? "Pager is always used." :
                            sh->print.pager ? "Pager is used for long output." : "Pager usage is off.");
    } else if (!strcmp(name, "title")) {
        if (show != 2) sprintf(sh->print.title, "%.255s", value ? value : "");
        if (sh->print.title[0]) sprintf(text, "Title is \"%.300s\".", sh->print.title);
        else strcpy(text, "Title is unset.");
    } else {
        sprintf(text, "\\pset: unknown option: %.100s", name);
        shell_error(sh, text);
        return;
    }
    if (show) say(sh, text);
}

static void pset_all(shell_t *sh)
{
    fprintf(sh->out, "%-24s %d\n", "border", sh->print.border);
    fprintf(sh->out, "%-24s '%s'\n", "csv_fieldsep", sh->print.csv_fieldsep);
    fprintf(sh->out, "%-24s %s\n", "expanded", sh->print.expanded == 2 ? "auto" : sh->print.expanded ? "on" : "off");
    fprintf(sh->out, "%-24s '%s'\n", "fieldsep", sh->print.fieldsep);
    fprintf(sh->out, "%-24s %s\n", "footer", sh->print.footer ? "on" : "off");
    fprintf(sh->out, "%-24s %s\n", "format", format_name(sh->print.format));
    fprintf(sh->out, "%-24s '%s'\n", "null", sh->print.null);
    fprintf(sh->out, "%-24s %d\n", "pager", sh->print.pager);
    fprintf(sh->out, "%-24s %s\n", "title", sh->print.title);
    fprintf(sh->out, "%-24s %s\n", "tuples_only", sh->print.tuples_only ? "on" : "off");
    fflush(sh->out);
}

static void echo(shell_t *sh, const args_t *a, FILE *to)
{
    size_t i, first;
    int newline;
    newline = 1;
    first = 0;
    if (a->count && !strcmp(a->item[0], "-n")) {
        newline = 0;
        first = 1;
    }
    for (i = first; i < a->count; i++) {
        if (i > first) fputc(' ', to);
        fputs(a->item[i], to);
    }
    if (newline) fputc('\n', to);
    fflush(to);
    (void)sh;
}

static void pause_ms(double ms)
{
    struct timespec t;
    double end;
    end = now_ms() + ms;
    while (!interrupted && now_ms() < end) {
        double left;
        left = end - now_ms();
        if (left > 50) left = 50;
        if (left <= 0) break;
        t.tv_sec = 0;
        t.tv_nsec = (long)(left * 1000000.0);
        (void)nanosleep(&t, NULL);
    }
}

/* \watch [seconds]: the statement again and again until Ctrl-C. */
static void watch(shell_t *sh, const args_t *a)
{
    char *sql, title[300], when[128];
    double seconds;
    long count, done;
    size_t i;
    time_t now;
    seconds = 2;
    count = 0;
    for (i = 0; i < a->count; i++) {
        if (!strncmp(a->item[i], "i=", 2) || !strncmp(a->item[i], "interval=", 9))
            seconds = atof(strchr(a->item[i], '=') + 1);
        else if (!strncmp(a->item[i], "c=", 2) || !strncmp(a->item[i], "count=", 6))
            count = atol(strchr(a->item[i], '=') + 1);
        else seconds = atof(a->item[i]);
    }
    if (seconds < 0) seconds = 0;
    sql = query_take(sh);
    if (!sql && sh->previous) sql = copy_string(sh->previous);
    if (!sql) {
        shell_error(sh, "\\watch cannot be used with an empty query");
        return;
    }
    for (done = 0; !count || done < count; done++) {
        now = time(NULL);
        if (!strftime(when, sizeof(when), "%c", localtime(&now))) when[0] = '\0';
        sprintf(title, "%.120s (every %gs)\n", when, seconds);
        sh->title_once = title;
        execute(sh, sql);
        sh->title_once = NULL;
        if (sh->failed || interrupted) break;
        if (count && done + 1 >= count) break;
        pause_ms(seconds * 1000.0);
        if (interrupted) break;
    }
    interrupted = 0;
    free(sql);
}

static void conninfo(shell_t *sh)
{
    if (sh->db) {
        char *full;
        full = sh->where[0] ? realpath(sh->where, NULL) : NULL;
        if (sh->where[0])
            fprintf(sh->out, "You are using the embedded database \"%s\" in \"%s\".\n", sh->name, full ? full : sh->where);
        else fprintf(sh->out, "You are using an embedded database in memory.\n");
        free(full);
    } else if (sh->conn) {
        const pgwire_params_t *p;
        const char *tls;
        p = pgwire_params(sh->conn);
        if (p->host[0] == '/')
            fprintf(sh->out, "You are connected to database \"%s\" as user \"%s\" via socket in \"%s\" at port \"%s\".\n",
                    p->dbname, p->user, p->host, p->port);
        else
            fprintf(sh->out, "You are connected to database \"%s\" as user \"%s\" on host \"%s\" at port \"%s\".\n",
                    p->dbname, p->user, p->host, p->port);
        tls = pgwire_tls(sh->conn);
        if (tls) fprintf(sh->out, "SSL connection (protocol: %s)\n", tls);
    } else fputs("You are currently not connected to a database.\n", sh->out);
    fflush(sh->out);
}

static void reconnect(shell_t *sh, const args_t *a)
{
    pgwire_params_t p;
    char error[300];
    if (sh->db) {
        shell_error(sh, "\\connect: this database is embedded; start dsadb with a server's address to connect");
        return;
    }
    memset(&p, 0, sizeof(p));
    if (sh->conn) p = *pgwire_params(sh->conn);
    else p = sh->params;
    if (a->count && (strchr(a->item[0], '=') || starts_with(a->item[0], "postgres"))) {
        pgwire_params_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        if (!pgwire_parse(a->item[0], &fresh, error, sizeof(error))) {
            shell_error(sh, error);
            return;
        }
        if (!fresh.host[0]) strcpy(fresh.host, p.host);
        if (!fresh.port[0]) strcpy(fresh.port, p.port);
        if (!fresh.user[0]) strcpy(fresh.user, p.user);
        if (!fresh.dbname[0]) strcpy(fresh.dbname, p.dbname);
        if (!fresh.sslmode[0]) strcpy(fresh.sslmode, p.sslmode);
        if (!fresh.password[0] && !strcmp(fresh.user, p.user) && !strcmp(fresh.host, p.host)) strcpy(fresh.password, p.password);
        p = fresh;
    } else {
        int user_changed;
        user_changed = a->count > 1 && strcmp(a->item[1], "-") && strcmp(a->item[1], p.user);
        if (a->count > 0 && strcmp(a->item[0], "-")) sprintf(p.dbname, "%.127s", a->item[0]);
        if (a->count > 1 && strcmp(a->item[1], "-")) sprintf(p.user, "%.127s", a->item[1]);
        if (a->count > 2 && strcmp(a->item[2], "-")) sprintf(p.host, "%.255s", a->item[2]);
        if (a->count > 3 && strcmp(a->item[3], "-")) sprintf(p.port, "%.15s", a->item[3]);
        if (user_changed) p.password[0] = '\0';
    }
    pgwire_defaults(&p);
    if (!connect_server(sh, &p, sh->interactive, 0)) {
        if (sh->conn) fputs("Previous connection kept\n", stderr);
        sh->failed = 1;
        return;
    }
    if (!variable_on(sh, "QUIET")) {
        if (p.host[0] == '/') fprintf(sh->out, "You are now connected to database \"%s\" as user \"%s\".\n", p.dbname, p.user);
        else fprintf(sh->out, "You are now connected to database \"%s\" as user \"%s\" on host \"%s\" at port \"%s\".\n",
                     p.dbname, p.user, p.host, p.port);
        fflush(sh->out);
    }
}

/* \copy: COPY FROM STDIN or TO STDOUT, with a file here as its end. */
static void client_copy(shell_t *sh, const char *text, size_t n)
{
    size_t i, word_start, keyword_at, after;
    int depth, quote, from;
    char word[16], file[1024], *statement;
    FILE *f;
    int piped, in, standard;
    depth = quote = 0;
    keyword_at = 0;
    from = -1;
    for (i = 0; i < n && from < 0;) {
        int c;
        c = (unsigned char)text[i];
        if (quote) { if (c == quote) quote = 0; i++; continue; }
        if (c == '\'' || c == '"') { quote = c; i++; continue; }
        if (c == '(') { depth++; i++; continue; }
        if (c == ')') { if (depth) depth--; i++; continue; }
        if (!depth && word_char(c) && (i == 0 || blank((unsigned char)text[i - 1]) || text[i - 1] == ')')) {
            size_t k;
            word_start = i;
            for (k = 0; i < n && word_char((unsigned char)text[i]); i++)
                if (k + 1 < sizeof(word)) word[k++] = (char)lower((unsigned char)text[i]);
            word[k] = '\0';
            if (word_start && (!strcmp(word, "from") || !strcmp(word, "to")) && (i == n || blank((unsigned char)text[i]))) {
                from = word[0] == 'f';
                keyword_at = word_start;
            }
            continue;
        }
        i++;
    }
    if (from < 0) {
        shell_error(sh, "\\copy: parse error: expected FROM or TO");
        return;
    }
    in = from;
    after = keyword_at + (in ? 4 : 2);
    while (after < n && blank((unsigned char)text[after])) after++;
    i = after;
    if (i < n && text[i] == '\'') {
        size_t k;
        for (k = 0, i++; i < n; i++) {
            if (text[i] == '\'' && i + 1 < n && text[i + 1] == '\'') { if (k + 1 < sizeof(file)) file[k++] = '\''; i++; continue; }
            if (text[i] == '\'') { i++; break; }
            if (k + 1 < sizeof(file)) file[k++] = text[i];
        }
        file[k] = '\0';
    } else {
        size_t k;
        for (k = 0; i < n && !blank((unsigned char)text[i]); i++)
            if (k + 1 < sizeof(file)) file[k++] = text[i];
        file[k] = '\0';
    }
    if (!file[0]) {
        shell_error(sh, "\\copy: parse error: a file name is missing");
        return;
    }
    standard = same_text(file, "stdin") || same_text(file, "stdout") || same_text(file, "pstdin") ||
               same_text(file, "pstdout");
    statement = (char *)malloc(n + 32);
    if (!statement) return;
    sprintf(statement, "COPY %.*s %s%.*s", (int)keyword_at, text, in ? "FROM STDIN" : "TO STDOUT",
            (int)(n - i), text + i);
    f = NULL;
    piped = 0;
    if (!standard) {
        if (in) {
            f = file[0] == '|' ? popen(file + 1, "r") : fopen(file, "rb");
            piped = file[0] == '|';
        } else f = open_output(sh, file, &piped);
        if (!f) {
            char message[1200];
            if (in) {
                sprintf(message, "%.1000s: %.100s", file, strerror(errno));
                shell_error(sh, message);
            }
            free(statement);
            sh->failed = 1;
            return;
        }
    } else if (same_text(file, "pstdin")) f = stdin;
    else if (same_text(file, "pstdout")) f = stdout;
    if (in) sh->copy_from = f;
    else sh->copy_to = f;
    execute(sh, statement);
    sh->copy_from = sh->copy_to = NULL;
    if (f && f != stdin && f != stdout) {
        if (piped) (void)pclose(f);
        else fclose(f);
    }
    free(statement);
}

static void change_password(shell_t *sh, const char *user)
{
    char first[256], second[256], verifier[512], prompt[300];
    char *owned;
    const char *who, *p;
    db_t *db;
    pgtext_t statement;
    owned = NULL;
    who = user;
    if (!who) {
        table_t *t;
        t = query_table(sh, "SELECT current_user", 0);
        if (t && t->rows) owned = copy_string(table_text(t, 0, 0));
        table_free(t);
        if (!owned) return;
        who = owned;
    }
    sprintf(prompt, "Enter new password for user \"%.200s\": ", who);
    if (!read_password(prompt, first, sizeof(first)) || !read_password("Enter it again: ", second, sizeof(second))) {
        free(owned);
        return;
    }
    if (strcmp(first, second)) {
        fputs("Passwords didn't match.\n", stderr);
        free(owned);
        return;
    }
    /* The verifier is made here: the password itself never travels. */
    db = sh->db;
    if (!db) {
        db_config_t config;
        db_config_init(&config);
        if (db_open(&config, &db) != DB_OK) db = NULL;
    }
    if (!db || db_password_verifier(db, first, verifier, sizeof(verifier)) != DB_OK) {
        shell_error(sh, "could not make the password's verifier");
        if (db && db != sh->db) db_close(db);
        free(owned);
        return;
    }
    if (db != sh->db) db_close(db);
    memset(first, 0, sizeof(first));
    memset(second, 0, sizeof(second));
    memset(&statement, 0, sizeof(statement));
    text_put(&statement, "ALTER USER \"");
    for (p = who; *p; p++) {
        if (*p == '"') text_char(&statement, '"');
        text_char(&statement, *p);
    }
    text_put(&statement, "\" PASSWORD '");
    text_put(&statement, verifier);
    text_char(&statement, '\'');
    text_char(&statement, 0);
    if (statement.data && !statement.failed) {
        /* Not kept as the last statement. */
        char *previous;
        previous = sh->previous;
        sh->previous = NULL;
        execute(sh, (const char *)statement.data);
        free(sh->previous);
        sh->previous = previous;
    }
    pgtext_free(&statement);
    free(owned);
}

static void prompt_variable(shell_t *sh, const args_t *a)
{
    char *line, prompt[300];
    const char *name;
    int r;
    if (!a->count) {
        shell_error(sh, "\\prompt: missing required argument");
        return;
    }
    name = a->item[a->count - 1];
    prompt[0] = '\0';
    if (a->count > 1) sprintf(prompt, "%.290s", a->item[0]);
    if (sh->editor && !sh->source) r = editor_read(sh->editor, prompt, &line) == EDITOR_LINE;
    else {
        fputs(prompt, stdout);
        fflush(stdout);
        r = file_line(NULL, stdin, &line) == 1;
    }
    if (r) {
        set_variable(sh, name, line);
        free(line);
    }
}

static void show_history(shell_t *sh, const char *target)
{
    FILE *to;
    size_t i;
    int piped;
    if (!sh->editor) return;
    to = sh->out;
    piped = 0;
    if (target) {
        to = open_output(sh, target, &piped);
        if (!to) return;
    }
    for (i = 0; i < editor_history_count(sh->editor); i++) fprintf(to, "%s\n", editor_history_entry(sh->editor, i));
    if (target) {
        close_output(to, piped);
        if (!variable_on(sh, "QUIET")) fprintf(sh->out, "Wrote history to file \"%s\".\n", target);
    }
    fflush(sh->out);
}

/* ---- \d and its kin ---------------------------------------------------------------------------------- */

/* A part of a psql name pattern as a regular expression in a string
 * literal: * any characters, ? one, letters in lower case outside
 * double quotes. */
static void pattern_part(pgtext_t *q, const char *p, size_t n)
{
    size_t i;
    int quoted, c;
    quoted = 0;
    text_put(q, "'^(");
    for (i = 0; i < n; i++) {
        c = (unsigned char)p[i];
        if (c == '"') {
            if (quoted && i + 1 < n && p[i + 1] == '"') {
                text_char(q, '"');
                i++;
            } else quoted = !quoted;
            continue;
        }
        if (!quoted && c == '*') { text_put(q, ".*"); continue; }
        if (!quoted && c == '?') { text_char(q, '.'); continue; }
        if (strchr("|*+?()[]{}.^$\\", c)) text_char(q, '\\');
        if (c == '\'') text_char(q, '\'');
        text_char(q, quoted ? c : lower(c));
    }
    text_put(q, ")$'");
}

/* The conditions a pattern puts on a name and its schema; visible: what
 * holds when it names no schema (NULL: nothing). */
static void pattern_where(pgtext_t *q, const char *pattern, const char *name_column, const char *schema_column,
                          const char *visible)
{
    size_t n, dot, i;
    int quoted;
    n = strlen(pattern);
    dot = n;
    quoted = 0;
    for (i = 0; i < n; i++) {
        if (pattern[i] == '"') quoted = !quoted;
        else if (pattern[i] == '.' && !quoted) dot = i;
    }
    if (dot < n && schema_column) {
        text_put(q, " AND ");
        text_put(q, schema_column);
        text_put(q, " ~ ");
        pattern_part(q, pattern, dot);
        pattern += dot + 1;
        n -= dot + 1;
    } else if (visible) {
        text_put(q, " AND ");
        text_put(q, visible);
    }
    if (n && strcmp(pattern, "*")) {
        text_put(q, " AND ");
        text_put(q, name_column);
        text_put(q, " ~ ");
        pattern_part(q, pattern, n);
    }
}

static table_t *catalog(shell_t *sh, pgtext_t *q)
{
    table_t *t;
    text_char(q, 0);
    if (q->failed) {
        pgtext_free(q);
        return NULL;
    }
    t = query_table(sh, (const char *)q->data, 0);
    pgtext_free(q);
    return t;
}

static void not_found(shell_t *sh, const char *what, const char *pattern)
{
    char text[400];
    if (pattern) sprintf(text, "Did not find any %.40s named \"%.300s\".", what, pattern);
    else sprintf(text, "Did not find any %.40s.", what);
    fflush(sh->out);
    fprintf(stderr, "%s\n", text);
}

static const char *const relation_kinds =
    "CASE c.relkind WHEN 'r' THEN 'table' WHEN 'v' THEN 'view' WHEN 'm' THEN 'materialized view' "
    "WHEN 'i' THEN 'index' WHEN 'S' THEN 'sequence' WHEN 't' THEN 'TOAST table' WHEN 'f' THEN 'foreign table' "
    "WHEN 'p' THEN 'partitioned table' WHEN 'I' THEN 'partitioned index' END";

/* \d, \dt, \dv, \dm, \ds, \di, \dE: relations of these kinds (verbose:
 * \d+ and its kin, as psql shows them). */
static void list_relations(shell_t *sh, const char *kinds, const char *pattern, int system, int verbose)
{
    pgtext_t q;
    table_t *t;
    size_t i;
    int indexes, method;
    indexes = strchr(kinds, 'i') != NULL;
    method = strchr(kinds, 'r') || strchr(kinds, 'm') || indexes;
    memset(&q, 0, sizeof(q));
    text_put(&q, "SELECT n.nspname AS \"Schema\", c.relname AS \"Name\", ");
    text_put(&q, relation_kinds);
    text_put(&q, " AS \"Type\", pg_catalog.pg_get_userbyid(c.relowner) AS \"Owner\"");
    if (indexes) text_put(&q, ", c2.relname AS \"Table\"");
    if (verbose) {
        text_put(&q, ", CASE c.relpersistence WHEN 'p' THEN 'permanent' WHEN 't' THEN 'temporary' "
                     "WHEN 'u' THEN 'unlogged' END AS \"Persistence\"");
        if (method) text_put(&q, ", am.amname AS \"Access method\"");
        text_put(&q, ", pg_catalog.pg_size_pretty(pg_catalog.pg_table_size(c.oid)) AS \"Size\", "
                     "pg_catalog.obj_description(c.oid, 'pg_class') AS \"Description\"");
    }
    text_put(&q, " FROM pg_catalog.pg_class c LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace");
    if (verbose && method) text_put(&q, " LEFT JOIN pg_catalog.pg_am am ON am.oid = c.relam");
    if (indexes)
        text_put(&q, " LEFT JOIN pg_catalog.pg_index i ON i.indexrelid = c.oid"
                     " LEFT JOIN pg_catalog.pg_class c2 ON i.indrelid = c2.oid");
    text_put(&q, " WHERE c.relkind IN (");
    for (i = 0; kinds[i]; i++) {
        if (i) text_char(&q, ',');
        text_char(&q, '\'');
        text_char(&q, kinds[i]);
        text_char(&q, '\'');
    }
    text_char(&q, ')');
    if (!system && !pattern)
        text_put(&q, " AND n.nspname <> 'pg_catalog' AND n.nspname !~ '^pg_toast' AND n.nspname <> 'information_schema'");
    if (pattern) pattern_where(&q, pattern, "c.relname", "n.nspname", "pg_catalog.pg_table_is_visible(c.oid)");
    else text_put(&q, " AND pg_catalog.pg_table_is_visible(c.oid)");
    text_put(&q, " ORDER BY 1, 2");
    t = catalog(sh, &q);
    if (!t) return;
    /* Nothing: psql says so, unless quiet, where it shows the empty list. */
    if (!t->rows && !variable_on(sh, "QUIET")) {
        if (pattern) not_found(sh, "relation", pattern);
        else not_found(sh, "relations", NULL);
    } else print_table(sh, t, "List of relations", NULL);
    table_free(t);
}

static void footer_line(pgtext_t *f, const char *text)
{
    text_put(f, "    ");
    text_put(f, text);
    text_char(f, '\n');
}

/* "name" PRIMARY KEY, btree (id): an index as psql lists it under a table. */
static void index_line(pgtext_t *f, const table_t *t, size_t r)
{
    const char *definition, *using;
    text_put(f, "    \"");
    text_put(f, table_text(t, r, 0));
    text_put(f, "\" ");
    if (!strcmp(table_text(t, r, 1), "t")) text_put(f, "PRIMARY KEY, ");
    else if (!strcmp(table_text(t, r, 2), "t")) text_put(f, !strcmp(table_text(t, r, 4), "u") ? "UNIQUE CONSTRAINT, " : "UNIQUE, ");
    definition = table_text(t, r, 3);
    using = strstr(definition, " USING ");
    text_put(f, using ? using + 7 : definition);
    text_char(f, '\n');
}

static void describe_one(shell_t *sh, const char *oid, const char *schema, const char *name, int kind, int verbose)
{
    pgtext_t q, footer;
    table_t *t, *more;
    char title[600];
    const char *what;
    size_t r;
    what = kind == 'r' ? "Table" : kind == 'p' ? "Partitioned table" : kind == 'v' ? "View" :
           kind == 'm' ? "Materialized view" : kind == 'i' ? "Index" : kind == 'I' ? "Partitioned index" :
           kind == 'S' ? "Sequence" : kind == 'f' ? "Foreign table" : "Relation";
    sprintf(title, "%s \"%.250s.%.250s\"", what, schema, name);
    memset(&q, 0, sizeof(q));
    memset(&footer, 0, sizeof(footer));
    if (kind == 'S') {
        text_put(&q, "SELECT pg_catalog.format_type(s.seqtypid, NULL) AS \"Type\", s.seqstart AS \"Start\", "
                     "s.seqmin AS \"Minimum\", s.seqmax AS \"Maximum\", s.seqincrement AS \"Increment\", "
                     "CASE WHEN s.seqcycle THEN 'yes' ELSE 'no' END AS \"Cycles?\", s.seqcache AS \"Cache\" "
                     "FROM pg_catalog.pg_sequence s WHERE s.seqrelid = ");
        text_put(&q, oid);
        t = catalog(sh, &q);
        if (t) print_table(sh, t, title, "");
        table_free(t);
        return;
    }
    if (kind == 'i' || kind == 'I') {
        text_put(&q, "SELECT a.attname AS \"Column\", pg_catalog.format_type(a.atttypid, a.atttypmod) AS \"Type\" "
                     "FROM pg_catalog.pg_attribute a WHERE a.attrelid = ");
        text_put(&q, oid);
        text_put(&q, " AND a.attnum > 0 AND NOT a.attisdropped ORDER BY a.attnum");
        t = catalog(sh, &q);
        if (!t) return;
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT i.indisprimary, i.indisunique, pg_catalog.pg_get_indexdef(i.indexrelid, 0, true), "
                     "n.nspname, c.relname FROM pg_catalog.pg_index i JOIN pg_catalog.pg_class c ON c.oid = i.indrelid "
                     "LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace WHERE i.indexrelid = ");
        text_put(&q, oid);
        more = catalog(sh, &q);
        if (more && more->rows) {
            const char *definition, *using;
            char method[64];
            size_t k;
            definition = table_text(more, 0, 2);
            using = strstr(definition, " USING ");
            method[0] = '\0';
            if (using) {
                for (k = 0, using += 7; using[k] && using[k] != ' ' && using[k] != '(' && k + 1 < sizeof(method); k++)
                    method[k] = using[k];
                method[k] = '\0';
            }
            if (!strcmp(table_text(more, 0, 0), "t")) text_put(&footer, "primary key, ");
            else if (!strcmp(table_text(more, 0, 1), "t")) text_put(&footer, "unique, ");
            if (method[0]) {
                text_put(&footer, method);
                text_put(&footer, ", ");
            }
            text_put(&footer, "for table \"");
            text_put(&footer, table_text(more, 0, 3));
            text_char(&footer, '.');
            text_put(&footer, table_text(more, 0, 4));
            text_put(&footer, "\"\n");
        }
        table_free(more);
        text_char(&footer, 0);
        print_table(sh, t, title, footer.data ? (const char *)footer.data : "");
        table_free(t);
        pgtext_free(&footer);
        return;
    }
    /* Tables, views, materialized views, foreign tables: their columns. */
    text_put(&q, "SELECT a.attname AS \"Column\", pg_catalog.format_type(a.atttypid, a.atttypmod) AS \"Type\", "
                 "COALESCE((SELECT c.collname FROM pg_catalog.pg_collation c, pg_catalog.pg_type t "
                 "WHERE c.oid = a.attcollation AND t.oid = a.atttypid AND a.attcollation <> t.typcollation), '') "
                 "AS \"Collation\", CASE WHEN a.attnotnull THEN 'not null' ELSE '' END AS \"Nullable\", ");
    text_put(&q, "CASE a.attidentity WHEN 'a' THEN 'generated always as identity' "
                 "WHEN 'd' THEN 'generated by default as identity' ELSE "
                 "CASE WHEN a.attgenerated = 's' THEN 'generated always as (' || "
                 "(SELECT pg_catalog.pg_get_expr(d.adbin, d.adrelid, true) FROM pg_catalog.pg_attrdef d "
                 "WHERE d.adrelid = a.attrelid AND d.adnum = a.attnum) || ') stored' ELSE ");
    text_put(&q, "COALESCE((SELECT pg_catalog.pg_get_expr(d.adbin, d.adrelid, true) FROM pg_catalog.pg_attrdef d "
                 "WHERE d.adrelid = a.attrelid AND d.adnum = a.attnum AND a.atthasdef), '') END END AS \"Default\"");
    if (verbose) {
        text_put(&q, ", CASE a.attstorage WHEN 'p' THEN 'plain' WHEN 'e' THEN 'external' WHEN 'm' THEN 'main' "
                     "WHEN 'x' THEN 'extended' END AS \"Storage\"");
        if (kind == 'r' || kind == 'p' || kind == 'm')
            text_put(&q, ", CASE a.attcompression WHEN 'p' THEN 'pglz' WHEN 'l' THEN 'lz4' END AS \"Compression\"");
        if (kind != 'v')
            text_put(&q, ", CASE WHEN a.attstattarget = -1 THEN NULL ELSE a.attstattarget END AS \"Stats target\"");
        text_put(&q, ", pg_catalog.col_description(a.attrelid, a.attnum) AS \"Description\"");
    }
    text_put(&q, " FROM pg_catalog.pg_attribute a WHERE a.attrelid = ");
    text_put(&q, oid);
    text_put(&q, " AND a.attnum > 0 AND NOT a.attisdropped ORDER BY a.attnum");
    t = catalog(sh, &q);
    if (!t) return;
    if (kind == 'r' || kind == 'p' || kind == 'm' || kind == 'f') {
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT c2.relname, i.indisprimary, i.indisunique, pg_catalog.pg_get_indexdef(i.indexrelid, 0, true), "
                     "con.contype FROM pg_catalog.pg_class c2 JOIN pg_catalog.pg_index i ON i.indexrelid = c2.oid "
                     "LEFT JOIN pg_catalog.pg_constraint con ON (con.conrelid = i.indrelid AND con.conindid = i.indexrelid "
                     "AND con.contype IN ('p','u','x')) WHERE i.indrelid = ");
        text_put(&q, oid);
        text_put(&q, " ORDER BY i.indisprimary DESC, c2.relname");
        more = catalog(sh, &q);
        if (more && more->rows) {
            text_put(&footer, "Indexes:\n");
            for (r = 0; r < more->rows; r++) index_line(&footer, more, r);
        }
        table_free(more);
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT r.conname, pg_catalog.pg_get_constraintdef(r.oid, true), r.contype "
                     "FROM pg_catalog.pg_constraint r WHERE r.conrelid = ");
        text_put(&q, oid);
        text_put(&q, " AND r.contype IN ('c', 'f') ORDER BY r.contype, 1");
        more = catalog(sh, &q);
        if (more) {
            int pass;
            for (pass = 0; pass < 2; pass++) {
                int any;
                any = 0;
                for (r = 0; r < more->rows; r++) {
                    char line[1200];
                    if (strcmp(table_text(more, r, 2), pass ? "f" : "c")) continue;
                    if (!any) text_put(&footer, pass ? "Foreign-key constraints:\n" : "Check constraints:\n");
                    any = 1;
                    sprintf(line, "\"%.200s\" %.900s", table_text(more, r, 0), table_text(more, r, 1));
                    footer_line(&footer, line);
                }
            }
        }
        table_free(more);
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT r.conname, c.relname, pg_catalog.pg_get_constraintdef(r.oid, true) "
                     "FROM pg_catalog.pg_constraint r JOIN pg_catalog.pg_class c ON c.oid = r.conrelid "
                     "WHERE r.contype = 'f' AND r.confrelid = ");
        text_put(&q, oid);
        text_put(&q, " ORDER BY 2, 1");
        more = catalog(sh, &q);
        if (more && more->rows) {
            text_put(&footer, "Referenced by:\n");
            for (r = 0; r < more->rows; r++) {
                char line[1200];
                sprintf(line, "TABLE \"%.200s\" CONSTRAINT \"%.200s\" %.700s", table_text(more, r, 1),
                        table_text(more, r, 0), table_text(more, r, 2));
                footer_line(&footer, line);
            }
        }
        table_free(more);
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT t.tgname, pg_catalog.pg_get_triggerdef(t.oid, true) FROM pg_catalog.pg_trigger t "
                     "WHERE NOT t.tgisinternal AND t.tgrelid = ");
        text_put(&q, oid);
        text_put(&q, " ORDER BY 1");
        text_char(&q, 0);
        more = q.failed ? NULL : query_table(sh, (const char *)q.data, 1);
        pgtext_free(&q);
        if (more && more->rows) {
            text_put(&footer, "Triggers:\n");
            for (r = 0; r < more->rows; r++) {
                const char *definition, *after;
                definition = table_text(more, r, 1);
                /* CREATE TRIGGER name AFTER ...: from the name on. */
                after = starts_with(definition, "CREATE TRIGGER ") ? definition + 15 : definition;
                footer_line(&footer, after);
            }
        }
        table_free(more);
    }
    if ((kind == 'v' || kind == 'm') && verbose) {
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT pg_catalog.pg_get_viewdef(");
        text_put(&q, oid);
        text_put(&q, ", true)");
        more = catalog(sh, &q);
        if (more && more->rows) {
            text_put(&footer, "View definition:\n");
            text_put(&footer, table_text(more, 0, 0));
            text_char(&footer, '\n');
        }
        table_free(more);
    }
    if ((kind == 'r' || kind == 'm') && verbose) {
        memset(&q, 0, sizeof(q));
        text_put(&q, "SELECT am.amname FROM pg_catalog.pg_class c JOIN pg_catalog.pg_am am ON am.oid = c.relam "
                     "WHERE c.oid = ");
        text_put(&q, oid);
        more = catalog(sh, &q);
        if (more && more->rows && *table_text(more, 0, 0)) {
            text_put(&footer, "Access method: ");
            text_put(&footer, table_text(more, 0, 0));
            text_char(&footer, '\n');
        }
        table_free(more);
    }
    text_char(&footer, 0);
    print_table(sh, t, title, footer.data ? (const char *)footer.data : "");
    table_free(t);
    pgtext_free(&footer);
}

/* \d NAME: each relation the pattern names, described. */
static void describe(shell_t *sh, const char *pattern, int verbose, int system)
{
    pgtext_t q;
    table_t *t;
    size_t r;
    memset(&q, 0, sizeof(q));
    text_put(&q, "SELECT c.oid, n.nspname, c.relname, c.relkind FROM pg_catalog.pg_class c "
                 "LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace WHERE true");
    pattern_where(&q, pattern, "c.relname", "n.nspname", system ? NULL : "pg_catalog.pg_table_is_visible(c.oid)");
    text_put(&q, " ORDER BY 2, 3");
    t = catalog(sh, &q);
    if (!t) return;
    if (!t->rows && !variable_on(sh, "QUIET")) not_found(sh, "relation", pattern);
    for (r = 0; r < t->rows && !interrupted; r++)
        describe_one(sh, table_text(t, r, 0), table_text(t, r, 1), table_text(t, r, 2), table_text(t, r, 3)[0], verbose);
    table_free(t);
}

static void list_simple(shell_t *sh, const char *sql_head, const char *name_column, const char *schema_column,
                        const char *filter, const char *pattern, const char *tail, const char *title, const char *what)
{
    pgtext_t q;
    table_t *t;
    memset(&q, 0, sizeof(q));
    text_put(&q, sql_head);
    text_put(&q, " WHERE true");
    if (filter && !pattern) text_put(&q, filter);
    if (pattern) pattern_where(&q, pattern, name_column, schema_column, NULL);
    text_put(&q, tail);
    t = catalog(sh, &q);
    if (!t) return;
    print_table(sh, t, title, NULL);
    table_free(t);
    (void)what;
}

static void list_roles(shell_t *sh, const char *pattern, int verbose)
{
    pgtext_t q;
    table_t *t, *shown;
    size_t r, k;
    memset(&q, 0, sizeof(q));
    text_put(&q, "SELECT r.rolname, r.rolsuper, r.rolinherit, r.rolcreaterole, r.rolcreatedb, r.rolcanlogin, "
                 "r.rolconnlimit, r.rolvaliduntil, r.rolreplication, r.rolbypassrls, "
                 "pg_catalog.shobj_description(r.oid, 'pg_authid') FROM pg_catalog.pg_roles r WHERE true");
    if (pattern) pattern_where(&q, pattern, "r.rolname", NULL, NULL);
    else text_put(&q, " AND r.rolname !~ '^pg_'");
    text_put(&q, " ORDER BY 1");
    t = catalog(sh, &q);
    if (!t) return;
    shown = table_new(verbose ? 3 : 2);
    if (shown) {
        table_name(shown, 0, "Role name");
        table_name(shown, 1, "Attributes");
        if (verbose) table_name(shown, 2, "Description");
        for (r = 0; r < t->rows; r++) {
            pgtext_t a;
            memset(&a, 0, sizeof(a));
#define ROLE_FLAG(column, yes, text) \
            if ((strcmp(table_text(t, r, column), "t") == 0) == (yes)) { if (a.used) text_put(&a, ", "); text_put(&a, text); }
            ROLE_FLAG(1, 1, "Superuser")
            ROLE_FLAG(2, 0, "No inheritance")
            ROLE_FLAG(3, 1, "Create role")
            ROLE_FLAG(4, 1, "Create DB")
            ROLE_FLAG(5, 0, "Cannot login")
            ROLE_FLAG(8, 1, "Replication")
            ROLE_FLAG(9, 1, "Bypass RLS")
#undef ROLE_FLAG
            if (strcmp(table_text(t, r, 6), "-1") && *table_text(t, r, 6)) {
                if (a.used) text_put(&a, "\n");
                text_put(&a, table_text(t, r, 6));
                text_put(&a, strcmp(table_text(t, r, 6), "1") ? " connections" : " connection");
            }
            if (*table_text(t, r, 7)) {
                if (a.used) text_put(&a, "\n");
                text_put(&a, "Password valid until ");
                text_put(&a, table_text(t, r, 7));
            }
            if (!table_row(shown)) break;
            table_set(shown, r, 0, table_text(t, r, 0), strlen(table_text(t, r, 0)));
            table_set(shown, r, 1, a.data ? (const char *)a.data : "", a.used);
            if (verbose && table_cell(t, r, 10, &k)) table_set(shown, r, 2, table_text(t, r, 10), k);
            pgtext_free(&a);
        }
        print_table(sh, shown, "List of roles", "");
    }
    table_free(shown);
    table_free(t);
}

static void show_view(shell_t *sh, const char *name)
{
    pgtext_t q;
    table_t *t;
    if (!name) {
        shell_error(sh, "\\sv: missing required argument");
        return;
    }
    memset(&q, 0, sizeof(q));
    text_put(&q, "SELECT n.nspname, c.relname, pg_catalog.pg_get_viewdef(c.oid, true) FROM pg_catalog.pg_class c "
                 "LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace WHERE c.relkind IN ('v', 'm')");
    pattern_where(&q, name, "c.relname", "n.nspname", "pg_catalog.pg_table_is_visible(c.oid)");
    t = catalog(sh, &q);
    if (!t) return;
    if (!t->rows) not_found(sh, "view", name);
    else fprintf(sh->out, "CREATE OR REPLACE VIEW %s.%s AS\n %s\n", table_text(t, 0, 0), table_text(t, 0, 1),
                 table_text(t, 0, 2));
    fflush(sh->out);
    table_free(t);
}

static const char *const functions_plain =
    "SELECT n.nspname AS \"Schema\", p.proname AS \"Name\", "
    "pg_catalog.pg_get_function_result(p.oid) AS \"Result data type\", "
    "pg_catalog.pg_get_function_arguments(p.oid) AS \"Argument data types\", "
    "CASE p.prokind WHEN 'a' THEN 'agg' WHEN 'w' THEN 'window' WHEN 'p' THEN 'proc' ELSE 'func' END "
    "AS \"Type\" FROM pg_catalog.pg_proc p LEFT JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace";

/* \df+: as psql 16 lists them, in parts (C89 caps a literal at 509). */
static const char *const functions_verbose[] = {
    "SELECT n.nspname AS \"Schema\", p.proname AS \"Name\", "
    "pg_catalog.pg_get_function_result(p.oid) AS \"Result data type\", "
    "pg_catalog.pg_get_function_arguments(p.oid) AS \"Argument data types\", "
    "CASE p.prokind WHEN 'a' THEN 'agg' WHEN 'w' THEN 'window' WHEN 'p' THEN 'proc' ELSE 'func' END AS \"Type\", ",
    "CASE WHEN p.provolatile = 'i' THEN 'immutable' WHEN p.provolatile = 's' THEN 'stable' "
    "WHEN p.provolatile = 'v' THEN 'volatile' END AS \"Volatility\", "
    "CASE WHEN p.proparallel = 'r' THEN 'restricted' WHEN p.proparallel = 's' THEN 'safe' "
    "WHEN p.proparallel = 'u' THEN 'unsafe' END AS \"Parallel\", "
    "pg_catalog.pg_get_userbyid(p.proowner) AS \"Owner\", ",
    "CASE WHEN p.prosecdef THEN 'definer' ELSE 'invoker' END AS \"Security\", "
    "pg_catalog.array_to_string(p.proacl, E'\\n') AS \"Access privileges\", l.lanname AS \"Language\", "
    "CASE WHEN l.lanname IN ('internal', 'c') THEN p.prosrc END AS \"Internal name\", "
    "pg_catalog.obj_description(p.oid, 'pg_proc') AS \"Description\" FROM pg_catalog.pg_proc p ",
    "LEFT JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace "
    "LEFT JOIN pg_catalog.pg_language l ON l.oid = p.prolang"
};

/* \d with its letters: what to list or describe. */
static void describe_command(shell_t *sh, const char *name, const args_t *a)
{
    const char *letters, *pattern;
    char kinds[16];
    size_t k, i;
    int verbose, system;
    letters = name + 1;
    verbose = strchr(letters, '+') != NULL;
    system = strchr(letters, 'S') != NULL;
    pattern = a->count ? a->item[0] : NULL;
    k = 0;
    for (i = 0; letters[i]; i++) {
        int c;
        c = letters[i];
        if (c == '+' || c == 'S') continue;
        if (strchr("tvmsiE", c) && k + 2 < sizeof(kinds)) {
            kinds[k++] = c == 't' ? 'r' : c == 's' ? 'S' : c == 'E' ? 'f' : (char)c;
            if (c == 't') kinds[k++] = 'p';
            if (c == 'i') kinds[k++] = 'I';
        } else if (i == 0) break;
        else {
            char text[120];
            sprintf(text, "invalid command \\%.60s", name);
            shell_error(sh, text);
            return;
        }
    }
    kinds[k] = '\0';
    if (!letters[0] || (!k && !strchr("fnulT", letters[0]))) {
        if (pattern) describe(sh, pattern, verbose, system);
        else list_relations(sh, "rpvmSf", NULL, system, verbose);
        return;
    }
    if (k) {
        list_relations(sh, kinds, pattern, system, verbose);
        return;
    }
    switch (letters[0]) {
    case 'n':
        list_simple(sh, verbose ? "SELECT n.nspname AS \"Name\", pg_catalog.pg_get_userbyid(n.nspowner) AS \"Owner\", "
                                  "pg_catalog.array_to_string(n.nspacl, E'\\n') AS \"Access privileges\", "
                                  "pg_catalog.obj_description(n.oid, 'pg_namespace') AS \"Description\" "
                                  "FROM pg_catalog.pg_namespace n" :
                                  "SELECT n.nspname AS \"Name\", pg_catalog.pg_get_userbyid(n.nspowner) AS \"Owner\" "
                                  "FROM pg_catalog.pg_namespace n", "n.nspname", NULL,
                    system ? NULL : " AND n.nspname !~ '^pg_' AND n.nspname <> 'information_schema'", pattern,
                    " ORDER BY 1", "List of schemas", "schema");
        break;
    case 'f': {
        pgtext_t head;
        memset(&head, 0, sizeof(head));
        if (verbose)
            for (i = 0; i < sizeof(functions_verbose) / sizeof(functions_verbose[0]); i++)
                text_put(&head, functions_verbose[i]);
        else text_put(&head, functions_plain);
        text_char(&head, 0);
        if (head.failed) break;
        list_simple(sh, (const char *)head.data,
                    "p.proname", "n.nspname",
                    system ? NULL : " AND n.nspname <> 'pg_catalog' AND n.nspname <> 'information_schema'", pattern,
                    " ORDER BY 1, 2, 4", "List of functions", "function");
        pgtext_free(&head);
        break;
    }
    case 'u':
        list_roles(sh, pattern, verbose);
        break;
    default: {
        char text[120];
        sprintf(text, "invalid command \\%.60s", name);
        shell_error(sh, text);
        break;
    }
    }
}

/* ---- help ------------------------------------------------------------------------------------------- */

static const char *const meta_help[] = {
    "General\n"
    "  \\q                      quit (also quit, exit, Ctrl-D)\n"
    "  \\? \\h [NAME]            this help; SQL statements' syntax\n"
    "  \\timing [on|off]        how long each statement takes\n"
    "  \\watch [[i=]SEC] [c=N]  run the query buffer every SEC seconds (N times)\n"
    "  \\errverbose             the last error again, in full\n"
    "\n"
    "Query buffer\n",
    "  \\e [FILE]               edit the buffer (or FILE) in $EDITOR\n"
    "  \\g [FILE|\\|CMD] or ;    run the buffer (output to FILE or a pipe)\n"
    "  \\gx [FILE]              as \\g, in expanded form\n"
    "  \\gset [PREFIX]          run the buffer, its one row into variables\n"
    "  \\p                      show the buffer\n"
    "  \\r                      clear the buffer\n",
    "  \\s [FILE]               show the history, or write it to FILE\n"
    "  \\w FILE                 write the buffer to FILE\n"
    "\n"
    "Input and output\n"
    "  \\copy ...               COPY with the data in a file here (FROM/TO 'file', stdin, stdout)\n"
    "  \\echo [-n] TEXT         write TEXT (\\qecho: to \\o's output, \\warn: to stderr)\n",
    "  \\i FILE                 run the commands in FILE (\\ir: relative to this script)\n"
    "  \\o [FILE|\\|CMD]         results to FILE or a pipe, or back to the terminal\n"
    "\n"
    "Describing (S: system objects too, +: more detail)\n"
    "  \\d[S+] [NAME]           list relations, or describe the ones NAME matches\n"
    "  \\dt \\dv \\dm \\di \\ds \\dE [PATTERN]\n",
    "                          tables, views, materialized views, indexes, sequences, foreign tables\n"
    "  \\df[S] [PATTERN]        functions and procedures\n"
    "  \\dn[S] [PATTERN]        schemas\n"
    "  \\du [PATTERN]           roles\n"
    "  \\l [PATTERN]            databases\n"
    "  \\sv VIEW                a view's definition\n"
    "\n"
    "Formatting\n"
    "  \\a                      aligned or unaligned output\n",
    "  \\C [TITLE]              a title over tables\n"
    "  \\f [SEPARATOR]          the field separator for unaligned output\n"
    "  \\pset [NAME [VALUE]]    border, csv_fieldsep, expanded, fieldsep, footer, format,\n"
    "                          null, pager, title, tuples_only\n"
    "  \\t [on|off]             rows only\n"
    "  \\x [on|off|auto]        expanded output\n"
    "\n"
    "Connection\n",
    "  \\c [DBNAME [USER [HOST [PORT]]]] or \\c URL\n"
    "                          connect again (to a server)\n"
    "  \\conninfo               where statements go\n"
    "  \\encoding               the client encoding (UTF8)\n"
    "  \\password [USER]        change a password (hashed here, never sent)\n"
    "\n"
    "Operating system\n"
    "  \\cd [DIR]               change directory\n",
    "  \\setenv NAME [VALUE]    set or unset an environment variable\n"
    "  \\! [COMMAND]            run COMMAND, or a shell\n"
    "\n"
    "Variables\n"
    "  \\prompt [TEXT] NAME     ask for a variable's value\n"
    "  \\set [NAME [VALUE]]     set a variable, or list them all\n"
    "  \\unset NAME             remove a variable\n"
    "  :NAME :'NAME' :\"NAME\"   a variable in SQL: as it is, as a string, as an identifier\n",
    "  Special: ON_ERROR_STOP, QUIET, ECHO (all, queries), VERBOSITY (terse), PROMPT1,\n"
};

typedef struct sql_help {
    const char *name, *syntax, *more;
} sql_help_t;

static const sql_help_t sql_help[] = {
    { "ALTER TABLE", "ALTER TABLE [IF EXISTS] name\n"
                     "    ADD [COLUMN] column type [constraint ...]\n"
                     "  | DROP [COLUMN] [IF EXISTS] column\n"
                     "  | ALTER [COLUMN] column { SET DEFAULT expression | DROP DEFAULT | SET NOT NULL | DROP NOT NULL | TYPE type }\n"
                     "  | ADD [CONSTRAINT name] { PRIMARY KEY (...) | UNIQUE (...) | CHECK (...) | FOREIGN KEY (...) REFERENCES ... }\n"
                     "  | DROP CONSTRAINT name\n"
                     "  | RENAME [COLUMN] column TO new_column | RENAME TO new_name", NULL },
    { "BEGIN", "BEGIN [ISOLATION LEVEL { SERIALIZABLE | REPEATABLE READ | READ COMMITTED }] [READ ONLY | READ WRITE]", NULL },
    { "CALL", "CALL procedure ( [argument [, ...]] )", NULL },
    { "COMMIT", "COMMIT [AND [NO] CHAIN]", NULL },
    { "COPY", "COPY table [(column [, ...])] FROM { 'file' | STDIN } [[WITH] (option [, ...])]\n"
              "COPY { table [(column [, ...])] | (query) } TO { 'file' | STDOUT } [[WITH] (option [, ...])]\n"
              "  options: FORMAT { text | csv }, DELIMITER 'c', NULL 'text', HEADER [boolean], QUOTE 'c', ESCAPE 'c'", NULL },
    { "CREATE FUNCTION", "CREATE [OR REPLACE] FUNCTION name ( [argument type [, ...]] ) RETURNS type\n"
                         "    LANGUAGE SQL AS 'body' | BEGIN ATOMIC ... END", NULL },
    { "CREATE INDEX", "CREATE [UNIQUE] INDEX [IF NOT EXISTS] [name] ON table [USING method]\n"
                      "    ( { column | (expression) } [ASC | DESC] [, ...] ) [INCLUDE (column [, ...])] [WHERE predicate]", NULL },
    { "CREATE MATERIALIZED VIEW", "CREATE MATERIALIZED VIEW [IF NOT EXISTS] name [(column [, ...])] AS query [WITH [NO] DATA]", NULL },
    { "CREATE PROCEDURE", "CREATE [OR REPLACE] PROCEDURE name ( [argument type [, ...]] ) LANGUAGE SQL AS 'body'", NULL },
    { "CREATE SCHEMA", "CREATE SCHEMA [IF NOT EXISTS] name [AUTHORIZATION role]", NULL },
    { "CREATE SEQUENCE", "CREATE SEQUENCE [IF NOT EXISTS] name [AS type] [INCREMENT [BY] n] [MINVALUE n] [MAXVALUE n]\n"
                         "    [START [WITH] n] [CACHE n] [[NO] CYCLE]", NULL },
    { "CREATE TABLE", "CREATE [TEMPORARY] TABLE [IF NOT EXISTS] name (\n"
                      "    column type [DEFAULT expression] [NOT NULL] [PRIMARY KEY] [UNIQUE] [CHECK (...)]\n"
                      "        [REFERENCES table [(column)]] [GENERATED { ALWAYS | BY DEFAULT } AS IDENTITY] [, ...]\n"
                      "    [, table_constraint [, ...]] ) [PARTITION BY { RANGE | LIST | HASH } (column)]\n"
                      "CREATE TABLE name AS query [WITH [NO] DATA]", NULL },
    { "CREATE TRIGGER", "CREATE TRIGGER name { BEFORE | AFTER | INSTEAD OF } { INSERT | UPDATE | DELETE } [OR ...]\n"
                        "    ON table [FOR EACH { ROW | STATEMENT }] [WHEN (condition)] EXECUTE { FUNCTION | PROCEDURE } name ()", NULL },
    { "CREATE VIEW", "CREATE [OR REPLACE] VIEW name [(column [, ...])] AS query [WITH [CASCADED | LOCAL] CHECK OPTION]", NULL },
    { "DELETE", "[WITH ...] DELETE FROM table [[AS] alias] [USING from_item [, ...]] [WHERE condition]\n"
                "    [RETURNING expression [, ...]]", NULL },
    { "DROP", "DROP { TABLE | VIEW | MATERIALIZED VIEW | INDEX | SEQUENCE | SCHEMA | FUNCTION | PROCEDURE | TRIGGER | ROLE }\n"
              "    [IF EXISTS] name [, ...] [CASCADE | RESTRICT]", NULL },
    { "EXPLAIN", "EXPLAIN [ANALYZE] statement", NULL },
    { "GRANT", "GRANT { SELECT | INSERT | UPDATE | DELETE | ALL [PRIVILEGES] } [, ...] ON [TABLE] name [, ...]\n"
               "    TO role [, ...] [WITH GRANT OPTION]\n"
               "GRANT role TO role [, ...]", NULL },
    { "INSERT", "[WITH ...] INSERT INTO table [AS alias] [(column [, ...])]\n"
                "    { DEFAULT VALUES | VALUES (expression [, ...]) [, ...] | query }\n"
                "    [ON CONFLICT [(column [, ...])] { DO NOTHING | DO UPDATE SET column = expression [, ...] [WHERE ...] }]\n"
                "    [RETURNING expression [, ...]]", NULL },
    { "MERGE", "MERGE INTO target [[AS] alias] USING source ON condition\n"
               "    WHEN MATCHED [AND condition] THEN { UPDATE SET ... | DELETE | DO NOTHING }\n"
               "    WHEN NOT MATCHED [AND condition] THEN { INSERT [(column [, ...])] VALUES (...) | DO NOTHING }", NULL },
    { "PREPARE", "PREPARE name [(type [, ...])] AS statement\nEXECUTE name [(value [, ...])]\nDEALLOCATE [PREPARE] { name | ALL }", NULL },
    { "REFRESH MATERIALIZED VIEW", "REFRESH MATERIALIZED VIEW [CONCURRENTLY] name [WITH [NO] DATA]", NULL },
    { "REVOKE", "REVOKE { SELECT | INSERT | UPDATE | DELETE | ALL [PRIVILEGES] } [, ...] ON [TABLE] name [, ...]\n"
                "    FROM role [, ...] [CASCADE | RESTRICT]", NULL },
    { "ROLLBACK", "ROLLBACK [AND [NO] CHAIN]\nROLLBACK TO [SAVEPOINT] name", NULL },
    { "SAVEPOINT", "SAVEPOINT name\nRELEASE [SAVEPOINT] name\nROLLBACK TO [SAVEPOINT] name", NULL },
    { "SELECT", "[WITH [RECURSIVE] name [(column [, ...])] AS (query) [, ...]]\n"
                "SELECT [ALL | DISTINCT [ON (expression [, ...])]] { * | expression [[AS] name] } [, ...]\n"
                "    [FROM from_item [, ...]]\n"
                "    [WHERE condition]\n"
                "    [GROUP BY { expression | ROLLUP (...) | CUBE (...) | GROUPING SETS (...) } [, ...]]\n"
                "    [HAVING condition]\n"
                "    [WINDOW name AS (window_definition) [, ...]]\n"
                "    [{ UNION | INTERSECT | EXCEPT } [ALL | DISTINCT] select]\n",
                "    [ORDER BY expression [ASC | DESC] [NULLS { FIRST | LAST }] [, ...]]\n"
                "    [LIMIT { count | ALL }] [OFFSET start] [FETCH { FIRST | NEXT } n ROWS { ONLY | WITH TIES }]\n"
                "    [FOR { UPDATE | SHARE } [OF table [, ...]] [NOWAIT | SKIP LOCKED]]\n"
                "from_item: table [[AS] alias] | (query) [AS] alias | function (...) [AS] alias\n"
                "         | from_item [NATURAL] [INNER | LEFT | RIGHT | FULL] JOIN from_item [ON condition | USING (...)]\n"
                "         | LATERAL (query) [AS] alias" },
    { "SET", "SET [SESSION | LOCAL] name { TO | = } { value | DEFAULT }\nSET TIME ZONE { zone | LOCAL | DEFAULT }\nRESET name", NULL },
    { "SHOW", "SHOW name\nSHOW ALL", NULL },
    { "TRUNCATE", "TRUNCATE [TABLE] name [, ...] [RESTART IDENTITY | CONTINUE IDENTITY] [CASCADE | RESTRICT]", NULL },
    { "UPDATE", "[WITH ...] UPDATE table [[AS] alias] SET { column = expression | (column [, ...]) = (...) } [, ...]\n"
                "    [FROM from_item [, ...]] [WHERE condition] [RETURNING expression [, ...]]", NULL },
    { "VALUES", "VALUES (expression [, ...]) [, ...] [ORDER BY ...] [LIMIT ...]", NULL },
    { "WITH", "WITH [RECURSIVE] name [(column [, ...])] AS ([NOT] MATERIALIZED] (query) [, ...] statement", NULL }
};

static void help_sql(shell_t *sh, const char *topic, size_t n)
{
    size_t i, count, shown;
    count = sizeof(sql_help) / sizeof(sql_help[0]);
    while (n && blank((unsigned char)topic[n - 1])) n--;
    if (!n) {
        size_t rows, r, c;
        fputs("Available help:\n", sh->out);
        rows = (count + 2) / 3;
        for (r = 0; r < rows; r++) {
            fputs(" ", sh->out);
            for (c = 0; c < 3; c++) {
                i = c * rows + r;
                if (i < count) fprintf(sh->out, "  %-27s", sql_help[i].name);
            }
            fputc('\n', sh->out);
        }
        fputs("\nMore in docs/sql.md and docs/compatibility.md.\n", sh->out);
        fflush(sh->out);
        return;
    }
    shown = 0;
    for (i = 0; i < count; i++) {
        size_t k;
        int match;
        match = topic[0] == '*';
        for (k = 0; !match && k < n && sql_help[i].name[k] && lower((unsigned char)topic[k]) == lower((unsigned char)sql_help[i].name[k]); k++) {}
        if (!match) match = k == n;
        if (!match) continue;
        fprintf(sh->out, "Command:     %s\nSyntax:\n%s%s\n\n", sql_help[i].name, sql_help[i].syntax,
                sql_help[i].more ? sql_help[i].more : "");
        shown++;
    }
    if (!shown) fprintf(sh->out, "No help available for \"%.*s\".\nTry \\h with no arguments to see available help.\n",
                        (int)n, topic);
    fflush(sh->out);
}

/* ---- the meta-commands --------------------------------------------------------------------------------- */

static void meta(shell_t *sh, const char *text, size_t n)
{
    char name[64];
    size_t k, i;
    args_t a;
    const char *first;
    k = 0;
    i = 0;
    if (n && (text[0] == '!' || text[0] == '?')) name[k++] = text[i++];
    else
        while (i < n && !blank((unsigned char)text[i]) && text[i] != '\\' && k + 1 < sizeof(name)) name[k++] = text[i++];
    name[k] = '\0';
    args_parse(sh, text + i, n - i, &a);
    first = a.count ? a.item[0] : NULL;
    sh->failed = 0;
    if (!strcmp(name, "q") || !strcmp(name, "quit")) sh->stop = 1;
    else if (!strcmp(name, "help-banner")) {
        fputs("You are using dsadb's shell.\n"
              "Type:  \\? for help with the shell's commands\n"
              "       \\h for help with SQL commands\n"
              "       \\g or end with a semicolon to run a statement\n"
              "       \\q to quit\n", sh->out);
        fflush(sh->out);
    } else if (!strcmp(name, "?")) {
        pgtext_t o;
        size_t j;
        memset(&o, 0, sizeof(o));
        for (j = 0; j < sizeof(meta_help) / sizeof(meta_help[0]); j++) text_put(&o, meta_help[j]);
        emit(sh, sh->out, &o);
        pgtext_free(&o);
    } else if (!strcmp(name, "h") || !strcmp(name, "help")) help_sql(sh, a.rest, a.rest_length);
    else if (!strcmp(name, "g") || !strcmp(name, "gx")) {
        char target[1024];
        target[0] = '\0';
        if (a.rest_length) sprintf(target, "%.*s", (int)(a.rest_length > 1000 ? 1000 : a.rest_length), a.rest);
        if (first && first[0] != '|') sprintf(target, "%.1000s", first);
        send_buffer(sh, name[1] == 'x', target[0] ? target : NULL, NULL);
    } else if (!strcmp(name, "gset")) send_buffer(sh, 0, NULL, first ? first : "");
    else if (!strcmp(name, "p") || !strcmp(name, "print")) print_query_buffer(sh);
    else if (!strcmp(name, "r") || !strcmp(name, "reset")) {
        query_clear(sh);
        say(sh, "Query buffer reset (cleared).");
    } else if (!strcmp(name, "e") || !strcmp(name, "edit")) edit_buffer(sh, first);
    else if (!strcmp(name, "w") || !strcmp(name, "write")) {
        char target[1024];
        if (first && first[0] == '|') sprintf(target, "%.*s", (int)(a.rest_length > 1000 ? 1000 : a.rest_length), a.rest);
        else sprintf(target, "%.1000s", first ? first : "");
        write_buffer(sh, first ? target : NULL);
    } else if (!strcmp(name, "i") || !strcmp(name, "include")) include_file(sh, first, 0);
    else if (!strcmp(name, "ir") || !strcmp(name, "include_relative")) include_file(sh, first, 1);
    else if (!strcmp(name, "o") || !strcmp(name, "out")) {
        char target[1024];
        if (first && first[0] == '|') sprintf(target, "%.*s", (int)(a.rest_length > 1000 ? 1000 : a.rest_length), a.rest);
        else sprintf(target, "%.1000s", first ? first : "");
        set_output(sh, target);
    } else if (!strcmp(name, "x")) pset(sh, "expanded", first, 1);
    else if (!strcmp(name, "a")) {
        sh->print.format = sh->print.format == FORMAT_ALIGNED ? FORMAT_UNALIGNED : FORMAT_ALIGNED;
        pset(sh, "format", NULL, 1);
    } else if (!strcmp(name, "t")) pset(sh, "tuples_only", first, 1);
    else if (!strcmp(name, "f")) pset(sh, "fieldsep", first, 1);
    else if (!strcmp(name, "C")) pset(sh, "title", first, 1);
    else if (!strcmp(name, "H") || !strcmp(name, "html")) shell_error(sh, "\\H: HTML output is not supported");
    else if (!strcmp(name, "pset")) {
        if (!first) pset_all(sh);
        else pset(sh, first, a.count > 1 ? a.item[1] : NULL, 1);
    } else if (!strcmp(name, "timing")) {
        if (first) {
            int on;
            if (boolean_argument(sh, "timing", first, &on)) sh->timing = on;
        } else sh->timing = !sh->timing;
        say(sh, sh->timing ? "Timing is on." : "Timing is off.");
    } else if (!strcmp(name, "echo")) echo(sh, &a, stdout);
    else if (!strcmp(name, "qecho")) echo(sh, &a, sh->out);
    else if (!strcmp(name, "warn")) echo(sh, &a, stderr);
    else if (!strcmp(name, "set")) {
        if (!first) show_variables(sh);
        else if (!variable_name_valid(first)) {
            char text[200];
            sprintf(text, "invalid variable name: \"%.100s\"", first);
            shell_error(sh, text);
        } else {
            pgtext_t value;
            size_t j;
            memset(&value, 0, sizeof(value));
            for (j = 1; j < a.count; j++) text_put(&value, a.item[j]);
            text_char(&value, 0);
            set_variable(sh, first, value.data ? (const char *)value.data : "");
            if (!strcmp(first, "HISTSIZE") && sh->editor) editor_history_limit(sh->editor, (size_t)atol((const char *)value.data));
            pgtext_free(&value);
        }
    } else if (!strcmp(name, "unset")) {
        if (first) unset_variable(sh, first);
        else shell_error(sh, "\\unset: missing required argument");
    } else if (!strcmp(name, "setenv")) {
        if (!first) shell_error(sh, "\\setenv: missing required argument");
        else if (a.count > 1) (void)setenv(first, a.item[1], 1);
        else (void)unsetenv(first);
    } else if (!strcmp(name, "cd")) {
        const char *dir;
        dir = first ? first : getenv("HOME");
        if (dir && chdir(dir) != 0) {
            char text[600];
            sprintf(text, "\\cd: could not change directory to \"%.400s\": %.100s", dir, strerror(errno));
            shell_error(sh, text);
        }
    } else if (!strcmp(name, "!")) {
        char *command;
        const char *shell;
        shell = getenv("SHELL");
        fflush(stdout);
        if (a.rest_length) {
            command = copy_of(a.rest, a.rest_length);
            if (command) {
                if (system(command) == -1) shell_error(sh, "\\!: the command could not run");
                free(command);
            }
        } else if (system(shell && *shell ? shell : "/bin/sh") == -1) shell_error(sh, "\\!: the shell could not run");
    } else if (!strcmp(name, "watch")) watch(sh, &a);
    else if (!strcmp(name, "conninfo")) conninfo(sh);
    else if (!strcmp(name, "c") || !strcmp(name, "connect")) {
        if (sh->db && sh->source) { /* A dump's \connect: the database is this one. */ }
        else reconnect(sh, &a);
    } else if (!strcmp(name, "copy")) client_copy(sh, a.rest, a.rest_length);
    else if (!strcmp(name, "encoding")) {
        if (first && !same_text(first, "UTF8") && !same_text(first, "UTF-8"))
            shell_error(sh, "\\encoding: only UTF8 is spoken here");
        else if (!first) {
            fputs("UTF8\n", sh->out);
            fflush(sh->out);
        }
    } else if (!strcmp(name, "errverbose")) {
        if (sh->last_error[0]) fputs(sh->last_error, stderr);
        else fputs("There is no previous error.\n", sh->out);
    } else if (!strcmp(name, "password")) change_password(sh, first);
    else if (!strcmp(name, "prompt")) prompt_variable(sh, &a);
    else if (!strcmp(name, "s")) show_history(sh, first);
    else if (!strcmp(name, "l") || !strcmp(name, "l+") || !strcmp(name, "list"))
        list_simple(sh, "SELECT d.datname AS \"Name\", pg_catalog.pg_get_userbyid(d.datdba) AS \"Owner\", "
                        "pg_catalog.pg_encoding_to_char(d.encoding) AS \"Encoding\", "
                        "CASE d.datlocprovider WHEN 'c' THEN 'libc' WHEN 'i' THEN 'icu' END AS \"Locale Provider\", "
                        "d.datcollate AS \"Collate\", d.datctype AS \"Ctype\", d.daticulocale AS \"ICU Locale\", "
                        "d.daticurules AS \"ICU Rules\", pg_catalog.array_to_string(d.datacl, E'\\n') "
                        "AS \"Access privileges\" FROM pg_catalog.pg_database d", "d.datname", NULL, NULL, first,
                    " ORDER BY 1", "List of databases", "database");
    else if (!strcmp(name, "sv") || !strcmp(name, "sv+")) show_view(sh, first);
    else if (name[0] == 'd' && (!name[1] || strchr("tvmsiEnfuSl+", name[1]))) describe_command(sh, name, &a);
    else if (!strcmp(name, "restrict") || !strcmp(name, "unrestrict")) { /* pg_dump's guard lines: nothing to do. */ }
    else {
        char text[120];
        sprintf(text, "invalid command \\%.60s", name);
        fflush(sh->out);
        fprintf(stderr, "%s\nTry \\? for help.\n", text);
        sh->failed = 1;
        if (variable_on(sh, "ON_ERROR_STOP") && (sh->source || !sh->interactive)) sh->stop_script = 1;
    }
    args_free(&a);
}

/* ---- completion and highlighting ------------------------------------------------------------------------- */

static const char *const keywords[] = {
    "ABORT", "ADD", "ALL", "ALTER", "ALWAYS", "ANALYZE", "AND", "ANY", "ARRAY", "AS", "ASC", "ATOMIC",
    "AUTHORIZATION", "BEGIN", "BETWEEN", "BIGINT", "BIGSERIAL", "BOOLEAN", "BOTH", "BY", "BYTEA", "CALL", "CASCADE",
    "CASE", "CAST", "CHAR", "CHARACTER", "CHECK", "CHECKPOINT", "COLLATE", "COLUMN", "COMMENT", "COMMIT",
    "CONCURRENTLY", "CONFLICT", "CONSTRAINT", "COPY", "CREATE", "CROSS", "CSV", "CUBE", "CURRENT_DATE",
    "CURRENT_TIME", "CURRENT_TIMESTAMP", "CURRENT_USER", "CURSOR", "CYCLE", "DATABASE", "DATE", "DEALLOCATE",
    "DECIMAL", "DECLARE", "DEFAULT", "DEFERRABLE", "DELETE", "DELIMITER", "DESC", "DISTINCT", "DO", "DOUBLE",
    "DROP", "ELSE", "END", "ESCAPE", "EXCEPT", "EXCLUDE", "EXECUTE", "EXISTS", "EXPLAIN", "EXTRACT", "FALSE",
    "FETCH", "FILTER", "FIRST", "FLOAT", "FOLLOWING", "FOR", "FOREIGN", "FORMAT", "FROM", "FULL", "FUNCTION",
    "GENERATED", "GRANT", "GROUP", "GROUPING", "HAVING", "HEADER", "IDENTITY", "IF", "ILIKE", "IN", "INCLUDE",
    "INDEX", "INNER", "INSERT", "INT", "INT2", "INT4", "INT8", "INTEGER", "INTERSECT", "INTERVAL", "INTO", "IS",
    "ISOLATION", "JOIN", "JSON", "JSONB", "KEY", "LANGUAGE", "LAST", "LATERAL", "LEADING", "LEFT", "LEVEL", "LIKE",
    "LIMIT", "LISTEN", "LOCAL", "LOCK", "MATCHED", "MATERIALIZED", "MERGE", "NATURAL", "NEXT", "NO", "NOT",
    "NOTHING", "NOTIFY", "NULL", "NULLS", "NUMERIC", "OF", "OFFSET", "ON", "ONLY", "OR", "ORDER", "OUTER", "OVER",
    "OVERLAPS", "OWNER", "PARTITION", "PASSWORD", "PRECEDING", "PRECISION", "PREPARE", "PRIMARY", "PRIVILEGES",
    "PROCEDURE", "PUBLICATION", "RANGE", "READ", "REAL", "RECURSIVE", "REFERENCES", "REFRESH", "RELEASE", "RENAME",
    "REPEATABLE", "REPLACE", "RESET", "RESTRICT", "RETURNING", "RETURNS", "REVOKE", "RIGHT", "ROLE", "ROLLBACK",
    "ROLLUP", "ROW", "ROWS", "SAVEPOINT", "SCHEMA", "SELECT", "SEQUENCE", "SERIAL", "SERIALIZABLE", "SESSION",
    "SET", "SETS", "SHOW", "SIMILAR", "SMALLINT", "SOME", "START", "STATEMENT", "STDIN", "STDOUT", "SUBSCRIPTION",
    "TABLE", "TABLESAMPLE", "TEMPORARY", "TEXT", "THEN", "TIES", "TIME", "TIMESTAMP", "TIMESTAMPTZ", "TO",
    "TRAILING", "TRANSACTION", "TRIGGER", "TRUE", "TRUNCATE", "TYPE", "UNBOUNDED", "UNION", "UNIQUE", "UNLISTEN",
    "UNLOGGED", "UPDATE", "USER", "USING", "UUID", "VACUUM", "VALUES", "VARCHAR", "VARYING", "VIEW", "WHEN",
    "WHERE", "WINDOW", "WITH", "WITHIN", "WITHOUT", "WORK", "ZONE"
};

static int is_keyword(const char *word, size_t n)
{
    size_t low, high, mid, k;
    char upper[32];
    int cmp;
    if (!n || n >= sizeof(upper)) return 0;
    for (k = 0; k < n; k++) upper[k] = (char)(word[k] >= 'a' && word[k] <= 'z' ? word[k] - 32 : word[k]);
    upper[n] = '\0';
    low = 0;
    high = sizeof(keywords) / sizeof(keywords[0]);
    while (low < high) {
        mid = (low + high) / 2;
        cmp = strcmp(upper, keywords[mid]);
        if (!cmp) return 1;
        if (cmp < 0) high = mid;
        else low = mid + 1;
    }
    return 0;
}

static const char *const meta_names[] = {
    "\\?", "\\C", "\\a", "\\c", "\\cd", "\\conninfo", "\\copy", "\\d", "\\dE", "\\df", "\\di", "\\dm", "\\dn",
    "\\ds", "\\dt", "\\du", "\\dv", "\\e", "\\echo", "\\encoding", "\\errverbose", "\\f", "\\g", "\\gset", "\\gx",
    "\\h", "\\i", "\\ir", "\\l", "\\o", "\\p", "\\password", "\\prompt", "\\pset", "\\q", "\\qecho", "\\r", "\\s",
    "\\set", "\\setenv", "\\sv", "\\t", "\\timing", "\\unset", "\\w", "\\warn", "\\watch", "\\x"
};

static void free_names(char **names, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) free(names[i]);
    free(names);
}

static char **column_strings(const table_t *t, size_t *count)
{
    char **out;
    size_t r;
    *count = 0;
    if (!t || !t->rows) return NULL;
    out = (char **)calloc(t->rows, sizeof(char *));
    if (!out) return NULL;
    for (r = 0; r < t->rows; r++) {
        out[*count] = copy_string(table_text(t, r, 0));
        if (out[*count]) (*count)++;
    }
    return out;
}

static void load_names(shell_t *sh)
{
    table_t *t;
    int stopped;
    if (sh->names_loaded) return;
    stopped = interrupted;
    free_names(sh->names, sh->name_count);
    free_names(sh->columns, sh->column_count);
    sh->names = sh->columns = NULL;
    sh->name_count = sh->column_count = 0;
    t = query_table(sh, "SELECT c.relname FROM pg_catalog.pg_class c WHERE c.relkind IN ('r','p','v','m','f','S') "
                        "AND pg_catalog.pg_table_is_visible(c.oid) UNION SELECT n.nspname FROM pg_catalog.pg_namespace n "
                        "WHERE n.nspname !~ '^pg_' AND n.nspname <> 'information_schema'", 1);
    sh->names = column_strings(t, &sh->name_count);
    table_free(t);
    t = query_table(sh, "SELECT DISTINCT a.attname FROM pg_catalog.pg_attribute a JOIN pg_catalog.pg_class c "
                        "ON c.oid = a.attrelid WHERE c.relkind IN ('r','p','v','m','f') AND a.attnum > 0 "
                        "AND NOT a.attisdropped AND pg_catalog.pg_table_is_visible(c.oid)", 1);
    sh->columns = column_strings(t, &sh->column_count);
    table_free(t);
    sh->names_loaded = 1;
    interrupted = stopped;
}

/* What Tab offers for the word before the cursor. */
static void complete(void *user, const char *buffer, size_t cursor, size_t *start, editor_add_fn add, void *list)
{
    shell_t *sh;
    size_t line, s, i, k, typed;
    int lower_case, relations_only;
    char previous[32], candidate[300];
    sh = (shell_t *)user;
    line = cursor;
    while (line && buffer[line - 1] != '\n') line--;
    while (line < cursor && blank((unsigned char)buffer[line])) line++;
    /* A meta-command's name. */
    s = cursor;
    while (s > line && !blank((unsigned char)buffer[s - 1])) s--;
    if (buffer[line] == '\\' && s == line) {
        *start = s;
        for (i = 0; i < sizeof(meta_names) / sizeof(meta_names[0]); i++)
            if (!strncmp(meta_names[i], buffer + s, cursor - s)) add(list, meta_names[i]);
        return;
    }
    /* A file's name after \i, \ir, \o, \w, \e, \s and \copy ... FROM/TO. */
    if (buffer[line] == '\\' && (starts_with(buffer + line, "\\i ") || starts_with(buffer + line, "\\ir ") ||
                                 starts_with(buffer + line, "\\o ") || starts_with(buffer + line, "\\w ") ||
                                 starts_with(buffer + line, "\\e ") || starts_with(buffer + line, "\\s ") ||
                                 starts_with(buffer + line, "\\copy "))) {
        char dir[1024], *slash;
        const char *word;
        size_t word_length;
        DIR *d;
        struct dirent *entry;
        if (buffer[s] == '\'') s++;
        *start = s;
        word = buffer + s;
        word_length = cursor - s;
        sprintf(dir, "%.*s", (int)(word_length > 1000 ? 1000 : word_length), word);
        slash = strrchr(dir, '/');
        if (slash) slash[1] = '\0';
        d = opendir(slash ? dir : ".");
        if (!d) return;
        while ((entry = readdir(d)) != NULL) {
            struct stat st;
            size_t prefix;
            prefix = slash ? strlen(dir) : 0;
            if (entry->d_name[0] == '.' && word[prefix] != '.') continue;
            if (strncmp(entry->d_name, word + prefix, word_length - prefix)) continue;
            sprintf(candidate, "%.*s%.200s", (int)prefix, dir, entry->d_name);
            if (stat(candidate, &st) == 0 && S_ISDIR(st.st_mode)) strcat(candidate, "/");
            add(list, candidate);
        }
        closedir(d);
        return;
    }
    /* SQL: keywords, and the names in the database. */
    s = cursor;
    while (s > line && (word_char((unsigned char)buffer[s - 1]) || buffer[s - 1] == '_')) s--;
    *start = s;
    typed = cursor - s;
    lower_case = 0;
    for (i = s; i < cursor; i++)
        if (buffer[i] >= 'a' && buffer[i] <= 'z') lower_case = 1;
    /* The word before: after FROM, JOIN and the like only relations. */
    k = s;
    while (k > 0 && (blank((unsigned char)buffer[k - 1]) || buffer[k - 1] == ',')) k--;
    i = k;
    while (i > 0 && word_char((unsigned char)buffer[i - 1])) i--;
    sprintf(previous, "%.*s", (int)(k - i > 30 ? 30 : k - i), buffer + i);
    relations_only = same_text(previous, "from") || same_text(previous, "join") || same_text(previous, "into") ||
                     same_text(previous, "update") || same_text(previous, "table") || same_text(previous, "truncate") ||
                     same_text(previous, "describe") || (buffer[line] == '\\' && buffer[line + 1] == 'd');
    load_names(sh);
    for (i = 0; i < sh->name_count; i++)
        if (!strncmp(sh->names[i], buffer + s, typed)) add(list, sh->names[i]);
    if (relations_only) return;
    for (i = 0; i < sh->column_count; i++)
        if (!strncmp(sh->columns[i], buffer + s, typed)) add(list, sh->columns[i]);
    if (!typed) return;
    for (i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        size_t j;
        if (strlen(keywords[i]) < typed) continue;
        for (j = 0; j < typed; j++)
            if (lower((unsigned char)keywords[i][j]) != lower((unsigned char)buffer[s + j])) break;
        if (j < typed) continue;
        sprintf(candidate, "%.60s", keywords[i]);
        if (lower_case)
            for (k = 0; candidate[k]; k++) candidate[k] = (char)lower((unsigned char)candidate[k]);
        add(list, candidate);
    }
}

enum { SHADE_PLAIN, SHADE_KEYWORD, SHADE_STRING, SHADE_NUMBER, SHADE_COMMENT, SHADE_META };

static const char *const shades[] = { "\033[1;34m", "\033[32m", "\033[33m", "\033[90m", "\033[35m" };

/* Colors for what is typed: keywords, strings, numbers, comments and
 * meta-commands, from where the statement's earlier lines left off. */
static void highlight(void *user, const char *text, size_t n, unsigned char *classes)
{
    shell_t *sh;
    size_t i, k;
    int quote, comment, c;
    sh = (shell_t *)user;
    quote = sh->used ? sh->scan.quote : 0;
    comment = sh->used && sh->scan.comment == 2;
    for (i = 0; i < n;) {
        c = (unsigned char)text[i];
        if (comment) {
            classes[i] = SHADE_COMMENT;
            if (c == '*' && i + 1 < n && text[i + 1] == '/') {
                classes[i + 1] = SHADE_COMMENT;
                i += 2;
                comment = 0;
                continue;
            }
            i++;
            continue;
        }
        if (quote) {
            classes[i] = quote == '"' ? SHADE_PLAIN : SHADE_STRING;
            if (c == quote) quote = 0;
            i++;
            continue;
        }
        if (c == '\n') { i++; continue; }
        if (c == '-' && i + 1 < n && text[i + 1] == '-') {
            while (i < n && text[i] != '\n') classes[i++] = SHADE_COMMENT;
            continue;
        }
        if (c == '/' && i + 1 < n && text[i + 1] == '*') {
            classes[i] = classes[i + 1] = SHADE_COMMENT;
            i += 2;
            comment = 1;
            continue;
        }
        if (c == '\\') {
            while (i < n && text[i] != '\n') classes[i++] = SHADE_META;
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            classes[i++] = c == '"' ? SHADE_PLAIN : SHADE_STRING;
            continue;
        }
        if (c == '$') {
            /* $tag$ ... $tag$ */
            k = i + 1;
            while (k < n && (word_char((unsigned char)text[k]) && !(text[k] >= '0' && text[k] <= '9' && k == i + 1))) k++;
            if (k < n && text[k] == '$' && (i == 0 || !word_char((unsigned char)text[i - 1]))) {
                size_t tag, end;
                tag = k + 1 - i;
                for (end = k + 1; end + tag <= n && memcmp(text + end, text + i, tag); end++) {}
                end = end + tag <= n ? end + tag : n;
                while (i < end) classes[i++] = SHADE_STRING;
                continue;
            }
        }
        if (c >= '0' && c <= '9' && (i == 0 || !word_char((unsigned char)text[i - 1]))) {
            while (i < n && ((text[i] >= '0' && text[i] <= '9') || text[i] == '.' || text[i] == 'e' || text[i] == 'E' ||
                             ((text[i] == '-' || text[i] == '+') && (text[i - 1] == 'e' || text[i - 1] == 'E'))))
                classes[i++] = SHADE_NUMBER;
            continue;
        }
        if (word_char(c)) {
            k = i;
            while (k < n && (word_char((unsigned char)text[k]) || text[k] == '$')) k++;
            if (is_keyword(text + i, k - i) && (i == 0 || text[i - 1] != '.') && (k >= n || text[k] != '.')) {
                while (i < k) classes[i++] = SHADE_KEYWORD;
            }
            i = k;
            continue;
        }
        i++;
    }
}

/* ---- prompts ------------------------------------------------------------------------------------------- */

static int prompt_state(const shell_t *sh)
{
    if (!sh->used) return '=';
    if (sh->scan.quote) return sh->scan.quote;
    if (sh->scan.comment == 2) return '*';
    if (sh->scan.dollar_length) return '$';
    if (sh->scan.parens) return '(';
    return '-';
}

static const char *transaction_mark(const shell_t *sh)
{
    if (sh->db) return db_in_transaction(sh->db) ? "*" : "";
    if (!sh->conn) return "";
    switch (pgwire_status(sh->conn)) {
    case 'T': return "*";
    case 'E': return "!";
    default: return "";
    }
}

/* PROMPT1 or PROMPT2 (or the default, %/%R%x%#), its escapes expanded. */
static char *make_prompt(shell_t *sh, const char *which)
{
    const char *format, *p;
    pgtext_t o;
    memset(&o, 0, sizeof(o));
    format = variable(sh, which);
    if (!format) format = sh->color ? "%[\033[1;34m%]%/%[\033[0m%]%R%x%# " : "%/%R%x%# ";
    for (p = format; *p; p++) {
        if (*p != '%' || !p[1]) {
            text_char(&o, *p);
            continue;
        }
        p++;
        switch (*p) {
        case '/': text_put(&o, sh->name); break;
        case '~': text_put(&o, sh->conn && !strcmp(sh->name, pgwire_params(sh->conn)->user) ? "~" : sh->name); break;
        case 'n': text_put(&o, sh->conn ? pgwire_params(sh->conn)->user : "dsadb"); break;
        case 'M': case 'm':
            if (!sh->conn || pgwire_params(sh->conn)->host[0] == '/') text_put(&o, "[local]");
            else if (*p == 'M') text_put(&o, pgwire_params(sh->conn)->host);
            else {
                const char *host;
                host = pgwire_params(sh->conn)->host;
                pgtext_put(&o, host, strcspn(host, "."));
            }
            break;
        case '>': text_put(&o, sh->conn ? pgwire_params(sh->conn)->port : ""); break;
        case '#': text_char(&o, sh->superuser ? '#' : '>'); break;
        case 'R': text_char(&o, !strcmp(which, "PROMPT1") ? (sh->conn || sh->db ? '=' : '!') : prompt_state(sh)); break;
        case 'x': text_put(&o, transaction_mark(sh)); break;
        case 'p': if (sh->conn) text_printf_number(&o, "%lu", (unsigned long)pgwire_backend_pid(sh->conn)); break;
        case '[': case ']': break;
        case '%': text_char(&o, '%'); break;
        case ':': {
            const char *end;
            end = strchr(p + 1, ':');
            if (end) {
                char name[128];
                const char *value;
                sprintf(name, "%.*s", (int)(end - p - 1 > 127 ? 127 : end - p - 1), p + 1);
                value = variable(sh, name);
                if (value) text_put(&o, value);
                p = end;
            }
            break;
        }
        default:
            if (*p >= '0' && *p <= '7') {
                int v, k;
                for (v = 0, k = 0; k < 3 && p[k] >= '0' && p[k] <= '7'; k++) v = v * 8 + (p[k] - '0');
                text_char(&o, v);
                p += k - 1;
            } else {
                text_char(&o, '%');
                text_char(&o, *p);
            }
        }
    }
    text_char(&o, 0);
    return (char *)o.data;
}

/* ---- the shell --------------------------------------------------------------------------------------- */

/* Embedded: whether the session's user is a superuser (# in the prompt). */
static void embedded_superuser(shell_t *sh)
{
    table_t *t;
    t = query_table(sh, "SELECT current_setting('is_superuser')", 1);
    sh->superuser = t && t->rows && !strcmp(table_text(t, 0, 0), "on");
    table_free(t);
}

static void interactive_loop(shell_t *sh)
{
    char *line, *prompt;
    int r;
    for (;;) {
        prompt = make_prompt(sh, sh->used ? "PROMPT2" : "PROMPT1");
        r = editor_read(sh->editor, prompt ? prompt : "=> ", &line);
        free(prompt);
        if (r == EDITOR_EOF || r == EDITOR_ERROR) {
            if (r == EDITOR_EOF && !variable_on(sh, "QUIET")) fputs("\\q\n", stdout);
            break;
        }
        if (r == EDITOR_INTERRUPT) {
            query_clear(sh);
            sh->typed.used = 0;
            interrupted = 0;
            continue;
        }
        if (sh->typed.used) text_char(&sh->typed, '\n');
        text_put(&sh->typed, line);
        process_text(sh, line, strlen(line));
        free(line);
        if (!sh->used && sh->typed.used) {
            text_char(&sh->typed, 0);
            if (!sh->typed.failed) editor_history_add(sh->editor, (const char *)sh->typed.data);
            sh->typed.used = 0;
        }
        sh->stop_script = 0;
        if (sh->stop) break;
    }
}

static void banner(shell_t *sh)
{
    if (variable_on(sh, "QUIET")) return;
    if (sh->db) {
        struct stat st;
        if (!sh->where[0]) printf("dsadb: a database in memory, gone when you quit (dsadb DIR keeps one)\n");
        else if (stat(sh->where, &st) == 0 && S_ISDIR(st.st_mode))
            printf("dsadb: the database in %s%s\n", sh->where, sh->where[strlen(sh->where) - 1] == '/' ? "" : "/");
        else printf("dsadb: the snapshot %s\n", sh->where);
    } else {
        const pgwire_params_t *p;
        const char *version, *tls;
        p = pgwire_params(sh->conn);
        version = pgwire_parameter(sh->conn, "server_version");
        if (p->host[0] == '/') printf("dsadb: database \"%s\" as %s, via %s/.s.PGSQL.%s", p->dbname, p->user, p->host, p->port);
        else printf("dsadb: database \"%s\" as %s, on %s:%s", p->dbname, p->user, p->host, p->port);
        if (version) printf(", server %s", version);
        putchar('\n');
        tls = pgwire_tls(sh->conn);
        if (tls) printf("SSL connection (protocol: %s)\n", tls);
    }
    printf("Type \"help\" for help.\n\n");
    fflush(stdout);
}

static char *home_file(const char *environment, const char *name)
{
    const char *value, *home;
    char *path;
    value = getenv(environment);
    if (value && *value) return copy_string(value);
    home = getenv("HOME");
    if (!home) return NULL;
    path = (char *)malloc(strlen(home) + strlen(name) + 2);
    if (path) sprintf(path, "%s/%s", home, name);
    return path;
}

int shell_main(const shell_options_t *o)
{
    shell_t sh;
    struct sigaction action, saved_interrupt;
    size_t i;
    int status;
    const char *term;
    memset(&sh, 0, sizeof(sh));
    sh.db = o->db;
    sh.out = stdout;
    sh.interactive = o->interactive;
    sh.timeout_ms = o->timeout_ms;
    script_scan_init(&sh.scan);
    sh.print.format = FORMAT_ALIGNED;
    sh.print.border = 1;
    sh.print.footer = 1;
    sh.print.pager = 1;
    strcpy(sh.print.fieldsep, "|");
    strcpy(sh.print.csv_fieldsep, ",");
    term = getenv("TERM");
    sh.color = o->interactive && isatty(STDOUT_FILENO) && !getenv("NO_COLOR") && !(term && !strcmp(term, "dumb"));
    sprintf(sh.name, "%.200s", o->name ? o->name : "dsadb");
    if (o->where) sprintf(sh.where, "%.500s", o->where);
    set_variable(&sh, "ENCODING", "UTF8");
    if (o->quiet) set_variable(&sh, "QUIET", "on");
    for (i = 0; i < o->variable_count; i++) {
        const char *eq;
        char name[128];
        eq = strchr(o->variables[i], '=');
        sprintf(name, "%.*s", (int)(eq ? (eq - o->variables[i] > 127 ? 127 : eq - o->variables[i]) : 127), o->variables[i]);
        if (eq) set_variable(&sh, name, eq + 1);
        else unset_variable(&sh, name);
    }
    for (i = 0; i < o->pset_count; i++) {
        const char *eq;
        char name[64];
        eq = strchr(o->psets[i], '=');
        sprintf(name, "%.*s", (int)(eq ? (eq - o->psets[i] > 63 ? 63 : eq - o->psets[i]) : 63), o->psets[i]);
        pset(&sh, name, eq ? eq + 1 : NULL, 0);
    }
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;            /* No SA_RESTART: reads end, and a query is cancelled. */
    action.sa_handler = on_interrupt;
    (void)sigaction(SIGINT, &action, &saved_interrupt);
    status = 0;
    if (!sh.db) {
        pgwire_params_t p;
        char error[512];
        memset(&p, 0, sizeof(p));
        if (o->conninfo && !pgwire_parse(o->conninfo, &p, error, sizeof(error))) {
            fprintf(stderr, "dsadb: error: %s\n", error);
            status = 2;
            goto done;
        }
        if (o->host) sprintf(p.host, "%.255s", o->host);
        if (o->port) sprintf(p.port, "%.15s", o->port);
        if (o->user) sprintf(p.user, "%.127s", o->user);
        if (o->dbname) sprintf(p.dbname, "%.127s", o->dbname);
        pgwire_defaults(&p);
        if (o->password_prompt) {
            char prompt[200];
            sprintf(prompt, "Password for user %.100s: ", p.user);
            (void)read_password(prompt, p.password, sizeof(p.password));
        }
        if (!connect_server(&sh, &p, !o->no_password && isatty(STDIN_FILENO), 0)) {
            status = 2;
            goto done;
        }
        set_variable(&sh, "USER", p.user);
        set_variable(&sh, "HOST", p.host);
        set_variable(&sh, "PORT", p.port);
    } else {
        db_set_progress_handler(sh.db, 128, progress, &sh);
        embedded_superuser(&sh);
    }
    set_variable(&sh, "DBNAME", sh.name);
    if (!o->no_rc) {
        char *rc;
        FILE *f;
        rc = home_file("DSADBRC", ".dsadbrc");
        f = rc ? fopen(rc, "r") : NULL;
        if (f) {
            run_script(&sh, f, rc);
            fclose(f);
            sh.stop_script = 0;
        }
        free(rc);
    }
    if (o->command_count || o->file_count) {
        int failed;
        failed = 0;
        if (o->single_transaction) execute(&sh, "BEGIN");
        for (i = 0; i < o->command_count && !sh.stop && !sh.stop_script; i++) {
            char *rest;
            process_text(&sh, o->commands[i], strlen(o->commands[i]));
            rest = query_take(&sh);
            if (rest) execute(&sh, rest);
            free(rest);
            if (sh.failed) failed = 1;
        }
        for (i = 0; i < o->file_count && !sh.stop && !sh.stop_script; i++) include_file(&sh, o->files[i], 0);
        if (o->single_transaction && !sh.stop) execute(&sh, sh.stop_script ? "ROLLBACK" : "COMMIT");
        status = sh.stop_script ? 3 : failed ? 1 : 0;
    } else if (sh.interactive) {
        sh.editor = editor_open(STDIN_FILENO, STDOUT_FILENO);
        if (sh.editor) {
            const char *size;
            sh.history_path = home_file("DSADB_HISTORY", ".dsadb_history");
            size = variable(&sh, "HISTSIZE");
            if (size) editor_history_limit(sh.editor, (size_t)atol(size));
            if (sh.history_path) (void)editor_history_load(sh.editor, sh.history_path);
            editor_set_complete(sh.editor, complete, &sh);
            if (sh.color) editor_set_highlight(sh.editor, highlight, &sh, shades, (int)(sizeof(shades) / sizeof(shades[0])));
            banner(&sh);
            interactive_loop(&sh);
            if (sh.history_path) (void)editor_history_save(sh.editor, sh.history_path);
        } else run_script(&sh, stdin, NULL);
    } else {
        run_script(&sh, stdin, NULL);
        status = sh.stop_script ? 3 : 0;
    }
done:
    if (sh.db) {
        db_set_progress_handler(sh.db, 0, NULL, NULL);
        if (db_in_transaction(sh.db)) {
            db_stmt_t *stmt;
            if (db_prepare(sh.db, "ROLLBACK", &stmt) == DB_OK) {
                (void)db_execute(stmt);
                db_finalize(stmt);
            }
            if (sh.interactive && !variable_on(&sh, "QUIET"))
                fputs("WARNING:  the transaction left open was rolled back\n", stderr);
        }
    }
    set_output(&sh, NULL);
    if (sh.conn) pgwire_close(sh.conn);
    editor_close(sh.editor);
    free(sh.history_path);
    free(sh.query);
    free(sh.previous);
    pgtext_free(&sh.typed);
    free_names(sh.names, sh.name_count);
    free_names(sh.columns, sh.column_count);
    while (sh.variables) unset_variable(&sh, sh.variables->name);
    (void)sigaction(SIGINT, &saved_interrupt, NULL);
    fflush(stdout);
    return status;
}
