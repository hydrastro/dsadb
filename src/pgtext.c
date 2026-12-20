/* PostgreSQL's text forms of values and command tags (see pgtext.h). */
#define _POSIX_C_SOURCE 200809L
#include "pgtext.h"
#include <unistd.h>
#include <errno.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int pgtext_reserve(pgtext_t *b, size_t more)
{
    size_t want;
    unsigned char *grown;
    if (b->failed) return 0;
    if (b->used + more <= b->capacity) return 1;
    want = b->capacity ? b->capacity : 4096;
    while (want < b->used + more) want *= 2;
    grown = (unsigned char *)realloc(b->data, want);
    if (!grown) { b->failed = 1; return 0; }
    b->data = grown;
    b->capacity = want;
    return 1;
}

void pgtext_put(pgtext_t *b, const void *data, size_t size)
{
    if (!size || !pgtext_reserve(b, size)) return;
    memcpy(b->data + b->used, data, size);
    b->used += size;
}

void pgtext_free(pgtext_t *b)
{
    free(b->data);
    b->data = NULL;
    b->used = b->capacity = 0;
    b->failed = 0;
}

static void put_byte(pgtext_t *b, int c)
{
    unsigned char ch;
    ch = (unsigned char)c;
    pgtext_put(b, &ch, 1);
}

static long digits_at(const char *s, size_t n, size_t *i, int count)
{
    long v;
    int k;
    v = 0;
    for (k = 0; k < count && *i < n && s[*i] >= '0' && s[*i] <= '9'; k++) v = v * 10 + (s[(*i)++] - '0');
    return v;
}

static int needs_array_quotes(const char *s, size_t n)
{
    size_t i;
    if (!n || (n == 4 && (s[0] == 'N' || s[0] == 'n') && (s[1] == 'U' || s[1] == 'u') &&
               (s[2] == 'L' || s[2] == 'l') && (s[3] == 'L' || s[3] == 'l')))
        return 1;
    for (i = 0; i < n; i++)
        if (s[i] == '"' || s[i] == '\\' || s[i] == '{' || s[i] == '}' || s[i] == ',' || s[i] == ' ' ||
            s[i] == '\t' || s[i] == '\n' || s[i] == '\r')
            return 1;
    return 0;
}

/* An interval view as PostgreSQL prints it ("postgres" style). */
static void interval_text(pgtext_t *b, int type, const char *s, size_t n)
{
    char out[96];
    size_t i;
    int negative;
    i = 0;
    negative = n && s[0] == '-';
    if (negative) i++;
    out[0] = '\0';
    if (type == DB_INTERVAL_YM) {
        long y, m;
        y = digits_at(s, n, &i, 12);
        if (i < n && s[i] == '-') i++;
        m = digits_at(s, n, &i, 4);
        if (y) sprintf(out, "%s%ld year%s", negative ? "-" : "", y, y == 1 ? "" : "s");
        if (m) sprintf(out + strlen(out), "%s%s%ld mon%s", y ? " " : "", negative ? "-" : "", m, m == 1 ? "" : "s");
        if (!y && !m) strcpy(out, "00:00:00");
        pgtext_put(b, out, strlen(out));
        return;
    }
    {
        long days;
        size_t mark, clock;
        mark = i;
        days = digits_at(s, n, &i, 12);
        if (i < n && s[i] == ' ') {
            i++;
            clock = i;
        } else {
            days = 0;
            clock = mark;
        }
        if (days) sprintf(out, "%s%ld day%s", negative ? "-" : "", days, days == 1 ? "" : "s");
        pgtext_put(b, out, strlen(out));
        /* The clock part unless it is zero beside days. */
        if (!days || strspn(s + clock, "0:.") != n - clock) {
            if (days) put_byte(b, ' ');
            if (negative) put_byte(b, '-');
            pgtext_put(b, s + clock, n - clock);
        }
    }
}

static void scalar_text(pgtext_t *b, int type, long integer, const char *text, size_t size)
{
    char number[32];
    size_t i;
    static const char hex[] = "0123456789abcdef";
    switch (type) {
    case DB_INTEGER:
        sprintf(number, "%ld", integer);
        pgtext_put(b, number, strlen(number));
        break;
    case DB_BOOLEAN:
        put_byte(b, integer ? 't' : 'f');
        break;
    case DB_BINARY:
        pgtext_put(b, "\\x", 2);
        if (pgtext_reserve(b, size * 2)) {
            for (i = 0; i < size; i++) {
                b->data[b->used++] = (unsigned char)hex[((const unsigned char *)text)[i] >> 4];
                b->data[b->used++] = (unsigned char)hex[((const unsigned char *)text)[i] & 15];
            }
        }
        break;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        interval_text(b, type, text, size);
        break;
    case DB_JSONB: {
        /* A document, as PostgreSQL prints jsonb. */
        db_text_t view;
        size_t n;
        view.data = text;
        view.size = size;
        n = db_jsonb_view_text(&view, NULL, 0);
        if (pgtext_reserve(b, n)) b->used += db_jsonb_view_text(&view, (char *)b->data + b->used, n);
        break;
    }
    case DB_TIMESTAMP_TZ: case DB_TIME_TZ:
        /* +HH:00 as PostgreSQL writes it, +HH. */
        if (size >= 6 && (text[size - 6] == '+' || text[size - 6] == '-') && text[size - 3] == ':' &&
            text[size - 2] == '0' && text[size - 1] == '0')
            size -= 3;
        pgtext_put(b, text, size);
        break;
    default:
        pgtext_put(b, text, size);
    }
}

static void array_text(pgtext_t *b, int type, const db_text_t *view)
{
    int element, valid, first;
    size_t offset;
    long integer;
    db_text_t text;
    char scratch[DB_ELEMENT_BUFFER];
    element = type >= DB_MULTISET ? type - DB_MULTISET : type - DB_ARRAY;
    put_byte(b, '{');
    offset = 0;
    first = 1;
    while (db_collection_next(view, (db_type_t)element, &offset, &valid, &integer, &text, scratch)) {
        if (!first) put_byte(b, ',');
        first = 0;
        if (!valid) { pgtext_put(b, "NULL", 4); continue; }
        if (element >= DB_ARRAY) { array_text(b, element, &text); continue; }
        {
            pgtext_t one;
            memset(&one, 0, sizeof(one));
            scalar_text(&one, element, integer, text.data, text.size);
            if (one.failed) b->failed = 1;
            else if (needs_array_quotes((const char *)one.data, one.used)) {
                size_t i;
                put_byte(b, '"');
                for (i = 0; i < one.used; i++) {
                    if (one.data[i] == '"' || one.data[i] == '\\') put_byte(b, '\\');
                    put_byte(b, one.data[i]);
                }
                put_byte(b, '"');
            } else pgtext_put(b, one.data, one.used);
            free(one.data);
        }
    }
    put_byte(b, '}');
}

void pgtext_value(pgtext_t *b, int type, long integer, const db_text_t *view)
{
    if (type >= DB_ARRAY) array_text(b, type, view);
    else scalar_text(b, type, integer, view ? view->data : NULL, view ? view->size : 0);
}

size_t pgtext_skip_space(const char *sql, size_t n, size_t i)
{
    for (;;) {
        while (i < n && (sql[i] == ' ' || sql[i] == '\t' || sql[i] == '\n' || sql[i] == '\r' || sql[i] == '\f')) i++;
        if (i + 1 < n && sql[i] == '-' && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') i++;
        } else if (i + 1 < n && sql[i] == '/' && sql[i + 1] == '*') {
            int depth;
            depth = 1;
            i += 2;
            while (i < n && depth) {
                if (i + 1 < n && sql[i] == '/' && sql[i + 1] == '*') { depth++; i += 2; }
                else if (i + 1 < n && sql[i] == '*' && sql[i + 1] == '/') { depth--; i += 2; }
                else i++;
            }
        } else return i;
    }
}

/* The word at i, lower case, into w (size 32); its end. */
size_t pgtext_word_at(const char *sql, size_t n, size_t i, char *w)
{
    size_t k;
    k = 0;
    while (i < n && ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') || sql[i] == '_')) {
        if (k < 31) w[k++] = (char)(sql[i] >= 'A' && sql[i] <= 'Z' ? sql[i] + 32 : sql[i]);
        i++;
    }
    w[k] = '\0';
    return i;
}

/* The first words of a statement, lower case. */
void pgtext_first_words(const char *sql, size_t n, char w[3][32])
{
    size_t i;
    int k;
    i = 0;
    for (k = 0; k < 3; k++) {
        i = pgtext_skip_space(sql, n, i);
        i = pgtext_word_at(sql, n, i, w[k]);
    }
}

/* The command tag: CREATE TABLE, DROP INDEX, ... from the text when the
 * engine names none. */
void pgtext_text_tag(char w[3][32], char *tag)
{
    const char *first;
    size_t k;
    first = w[0];
    if (!strcmp(first, "create") || !strcmp(first, "drop") || !strcmp(first, "alter")) {
        const char *second;
        second = w[1];
        if (!strcmp(second, "or")) second = "function";   /* CREATE OR REPLACE x: rare beyond these */
        if (!strcmp(second, "unique")) second = "index";
        if (!strcmp(second, "temp") || !strcmp(second, "temporary") || !strcmp(second, "unlogged") ||
            !strcmp(second, "global") || !strcmp(second, "local")) second = w[2][0] ? w[2] : "table";
        if (!strcmp(second, "materialized")) second = "materialized view";
        sprintf(tag, "%.31s %.31s", first, second);
    } else if (!strcmp(first, "start")) strcpy(tag, "start transaction");
    else if (!strcmp(first, "end")) strcpy(tag, "commit");
    else if (!strcmp(first, "abort")) strcpy(tag, "rollback");
    else if (!strcmp(first, "truncate")) strcpy(tag, "truncate table");
    else if (!strcmp(first, "refresh")) strcpy(tag, "refresh materialized view");
    else if (!strcmp(first, "discard")) sprintf(tag, "discard %.31s", w[1][0] ? w[1] : "all");
    else if (!strcmp(first, "reset")) strcpy(tag, "reset");
    else strcpy(tag, first[0] ? first : "select");
    for (k = 0; tag[k]; k++) if (tag[k] >= 'a' && tag[k] <= 'z') tag[k] = (char)(tag[k] - 32);
}

void pgtext_tag(db_stmt_t *stmt, const char *sql, unsigned long rows, char tag[96])
{
    char words[3][32];
    const char *engine;
    pgtext_first_words(sql, strlen(sql), words);
    engine = db_command_tag(stmt);
    if (!strcmp(words[0], "copy") && db_column_count(stmt) == 0) {
        /* COPY: its rows, whichever way they went. */
        sprintf(tag, "COPY %lu", (unsigned long)db_changes(stmt));
        return;
    }
    if (engine && !strcmp(engine, "SELECT")) {
        if (!strcmp(words[0], "show")) strcpy(tag, "SHOW");
        else if (!strcmp(words[0], "explain")) strcpy(tag, "EXPLAIN");
        else if (!strcmp(words[0], "fetch") || !strcmp(words[0], "move"))
            sprintf(tag, "%s %lu", words[0][0] == 'f' ? "FETCH" : "MOVE", rows);
        else if (!strcmp(words[0], "create")) sprintf(tag, "SELECT %lu", (unsigned long)db_changes(stmt));
        else sprintf(tag, "SELECT %lu", rows);
    } else if (engine && !strcmp(engine, "INSERT"))
        sprintf(tag, "INSERT 0 %lu", (unsigned long)db_changes(stmt));
    else if (engine && (!strcmp(engine, "UPDATE") || !strcmp(engine, "DELETE") || !strcmp(engine, "MERGE")))
        sprintf(tag, "%s %lu", engine, (unsigned long)db_changes(stmt));
    else if (engine && !strcmp(engine, "ROLLBACK") && !strcmp(words[0], "release")) strcpy(tag, "RELEASE");
    else if (engine && strcmp(engine, "SET")) {
        if (!strcmp(words[0], "start")) strcpy(tag, "START TRANSACTION");
        else strcpy(tag, engine);
    } else if (!strcmp(words[0], "copy")) sprintf(tag, "COPY %lu", (unsigned long)db_changes(stmt));
    else pgtext_text_tag(words, tag);
}


/* COPY ... FROM STDIN or TO STDOUT: where STDIN/STDOUT is, or 0. */
int pgtext_copy_target(const char *sql, size_t n, size_t *at, int *in)
{
    char w[32];
    size_t i;
    int quote, words, from;
    i = pgtext_skip_space(sql, n, 0);
    i = pgtext_word_at(sql, n, i, w);
    if (strcmp(w, "copy")) return 0;
    words = from = 0;
    quote = 0;
    while (i < n) {
        if (quote) { if (sql[i] == quote) quote = 0; i++; continue; }
        if (sql[i] == '\'' || sql[i] == '"') { quote = sql[i++]; continue; }
        if ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z')) {
            size_t start;
            start = i;
            i = pgtext_word_at(sql, n, i, w);
            words++;
            if (from == 1 && !strcmp(w, "stdin")) { *at = start; *in = 1; return 1; }
            if (from == 2 && !strcmp(w, "stdout")) { *at = start; *in = 0; return 1; }
            from = !strcmp(w, "from") ? 1 : !strcmp(w, "to") ? 2 : 0;
            continue;
        }
        i++;
    }
    (void)words;
    return 0;
}

/* The caller owns the name until pgtext_remove_temp. */
int pgtext_temp_file(char **path, int editor)
{
    const char *dir, *suffix;
    size_t n, bytes;
    int fd;
    *path = NULL;
    dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    suffix = editor ? "/dsadb-edit-XXXXXX" : "/dsadb-copy-XXXXXX";
    n = strlen(dir);
    bytes = strlen(suffix) + 1;
    if (n > (size_t)-1 - bytes) return -1;
    *path = (char *)malloc(n + bytes);
    if (!*path) return -1;
    memcpy(*path, dir, n);
    memcpy(*path + n, suffix, bytes);
    fd = mkstemp(*path);
    if (fd < 0) { free(*path); *path = NULL; }
    return fd;
}

void pgtext_remove_temp(char **path)
{
    if (!*path) return;
    while (unlink(*path) < 0 && errno == EINTR) {}
    free(*path);
    *path = NULL;
}

/* The COPY statement with the file's path in place of STDIN or STDOUT. */
char *pgtext_copy_statement(const char *sql, size_t at, int in, const char *path)
{
    char *t, *out;
    size_t n, word, len;
    n = strlen(sql);
    word = in ? 5 : 6;
    len = strlen(path);
    if (n > (size_t)-1 - 4 || len > ((size_t)-1 - n - 4) / 2) return NULL;
    t = (char *)malloc(n + 2 * len + 4);
    if (!t) return NULL;
    memcpy(t, sql, at);
    out = t + at;
    *out++ = '\'';
    while (*path) {
        if (*path == '\'') *out++ = '\'';
        *out++ = *path++;
    }
    *out++ = '\'';
    strcpy(out, sql + at + word);
    return t;
}
