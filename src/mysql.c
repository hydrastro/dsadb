/* MySQL's text conventions, rewritten into standard SQL before a statement
 * is parsed (db_prepare):
 *
 *   - executable comments, slash-star-bang [version] ... star-slash: their
 *     text is SQL when the version is at most 5.7.99 (or absent), as a
 *     MySQL 5.7 server reads them; newer ones and MariaDB's
 *     slash-star-M-bang stay comments;
 *   - with backslash escapes (SET sql_mode without NO_BACKSLASH_ESCAPES, or
 *     PostgreSQL's SET standard_conforming_strings = off): '...' strings
 *     with \' \" \\ \n \r \t \b \0 \Z \% \_, written back as standard
 *     literals;
 *   - with MySQL's syntax (SET sql_mode): "..." strings unless ANSI_QUOTES,
 *     # comments, the _charset introducers (_binary 'x' is binary),
 *     0x... hexadecimal strings and b'...' bit values.
 *
 * The rewritten text is a copy; stored definitions (views, triggers,
 * routines) keep it, so they read the same whatever the session's mode
 * when they are used. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

typedef struct rewrite {
    const char *sql;
    size_t size, at;
    int mode, depth;
    db_sql_text_t out;
} rewrite_t;

static int word_char(int ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
           ch == '$' || ch >= 0x80;
}

static int hex_digit(int ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

/* Copy sql[from, to) unchanged. */
static void copy(rewrite_t *r, size_t from, size_t to)
{
    if (to > from) db_sql_add(&r->out, r->sql + from, to - from);
}

/* A quoted run closed by quote, doubled quotes inside it, copied as it
 * is; with escapes, a backslash takes the next character with it. */
static void copy_quoted(rewrite_t *r, char quote, int escapes)
{
    size_t start;
    start = r->at++;
    while (r->at < r->size) {
        if (escapes && r->sql[r->at] == '\\' && r->at + 1 < r->size) { r->at += 2; continue; }
        if (r->sql[r->at] == quote) {
            if (r->at + 1 < r->size && r->sql[r->at + 1] == quote) { r->at += 2; continue; }
            r->at++;
            break;
        }
        r->at++;
    }
    copy(r, start, r->at);
}

/* A string in MySQL's form at r->at (its opening quote): its characters,
 * escapes decoded, into text (which has room for the whole input).
 * Returns the length; *nul is set when it holds a NUL. */
static size_t decode_string(rewrite_t *r, char *text, int *nul)
{
    char quote, ch;
    size_t n;
    quote = r->sql[r->at++];
    n = 0;
    *nul = 0;
    while (r->at < r->size) {
        ch = r->sql[r->at++];
        if (ch == quote) {
            if (r->at < r->size && r->sql[r->at] == quote) { text[n++] = quote; r->at++; continue; }
            break;
        }
        if (ch == '\\' && (r->mode & DB_TEXT_BACKSLASH) && r->at < r->size) {
            ch = r->sql[r->at++];
            switch (ch) {
            case '0': ch = '\0'; *nul = 1; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'b': ch = '\b'; break;
            case 'Z': ch = '\032'; break;
            case '%': case '_':
                /* \% and \_ keep their backslash: LIKE patterns. */
                text[n++] = '\\';
                break;
            default: break;
            }
        }
        text[n++] = ch;
    }
    return n;
}

static void put_hex(rewrite_t *r, const char *bytes, size_t n)
{
    static const char digits[] = "0123456789ABCDEF";
    char pair[2];
    size_t i;
    db_sql_add(&r->out, "X'", 2);
    for (i = 0; i < n; i++) {
        pair[0] = digits[(unsigned char)bytes[i] >> 4];
        pair[1] = digits[(unsigned char)bytes[i] & 15];
        db_sql_add(&r->out, pair, 2);
    }
    db_sql_add(&r->out, "'", 1);
}

/* A decoded string as a standard literal: quotes doubled; binary (or one
 * holding a NUL) as X'...'. */
static void put_string(rewrite_t *r, const char *text, size_t n, int binary)
{
    size_t i, from;
    if (binary) { put_hex(r, text, n); return; }
    db_sql_add(&r->out, "'", 1);
    for (i = from = 0; i < n; i++)
        if (text[i] == '\'') {
            db_sql_add(&r->out, text + from, i + 1 - from);
            db_sql_add(&r->out, "'", 1);
            from = i + 1;
        }
    db_sql_add(&r->out, text + from, n - from);
    db_sql_add(&r->out, "'", 1);
}

/* The string at r->at rewritten: decoded, then written standard. */
static void string_literal(rewrite_t *r, char *scratch, int binary)
{
    size_t n;
    int nul;
    n = decode_string(r, scratch, &nul);
    put_string(r, scratch, n, binary || nul);
}

static int same_word(const char *text, size_t n, const char *word)
{
    size_t i;
    int ch;
    if (strlen(word) != n) return 0;
    for (i = 0; i < n; i++) {
        ch = (unsigned char)text[i];
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        if (ch != word[i]) return 0;
    }
    return 1;
}

/* MySQL's character set introducers: _binary, _utf8mb4, _latin1 ... */
static int introducer(const char *word, size_t n)
{
    static const char *const names[] = {
        "_binary", "_utf8", "_utf8mb3", "_utf8mb4", "_latin1", "_ascii", "_utf16", "_utf16le", "_utf32",
        "_ucs2", "_big5", "_gbk", "_sjis", "_euckr", "_cp1250", "_cp1251", "_cp1252", "_latin2", "_greek",
        "_hebrew", "_koi8r"
    };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (same_word(word, n, names[i])) return 1 + (i == 0);
    return 0;
}

/* An executable comment's marker at r->at: its length, 0 when it stays a
 * comment. */
static size_t executable(const rewrite_t *r)
{
    size_t at;
    unsigned long version;
    int digits;
    if (r->at + 2 >= r->size || r->sql[r->at + 2] != '!') return 0;
    at = r->at + 3;
    version = 0;
    digits = 0;
    while (at < r->size && r->sql[at] >= '0' && r->sql[at] <= '9') {
        if (version < 1000000UL) version = version * 10 + (unsigned long)(r->sql[at] - '0');
        at++;
        digits++;
    }
    if (digits && version > 50799UL) return 0;
    return at - r->at;
}

/* A block comment, nested ones included, copied. */
static void copy_comment(rewrite_t *r)
{
    size_t start, depth;
    start = r->at;
    r->at += 2;
    depth = 1;
    while (r->at < r->size && depth) {
        if (r->sql[r->at] == '/' && r->at + 1 < r->size && r->sql[r->at + 1] == '*') { depth++; r->at += 2; }
        else if (r->sql[r->at] == '*' && r->at + 1 < r->size && r->sql[r->at + 1] == '/') { depth--; r->at += 2; }
        else r->at++;
    }
    copy(r, start, r->at);
}

/* Whether the text needs the rewrite at all. */
static int needed(const char *sql, size_t size, int mode)
{
    const char *at;
    if (mode & (DB_TEXT_BACKSLASH | DB_TEXT_DQUOTE | DB_TEXT_MYSQL)) return 1;
    for (at = sql; (at = (const char *)memchr(at, '/', (size_t)(sql + size - at))) != NULL; at++)
        if (at + 2 < sql + size && at[1] == '*' && at[2] == '!') return 1;
    return 0;
}

db_status_t db_mysql_rewrite(db_t *db, const char *sql, size_t size, char **out)
{
    rewrite_t r;
    char *scratch;
    size_t start, n;
    int ch, kind;
    *out = NULL;
    if (!needed(sql, size, db->text_mode)) return DB_OK;
    memset(&r, 0, sizeof(r));
    r.sql = sql;
    r.size = size;
    r.mode = db->text_mode;
    r.out.db = db;
    scratch = (char *)db_alloc(db, size + 1);
    if (!scratch) return db_alloc_error(db);
    while (r.at < size) {
        ch = (unsigned char)sql[r.at];
        if (ch == '-' && r.at + 1 < size && sql[r.at + 1] == '-') {
            start = r.at;
            while (r.at < size && sql[r.at] != '\n') r.at++;
            copy(&r, start, r.at);
        } else if (ch == '#' && (r.mode & DB_TEXT_MYSQL)) {
            /* MySQL's # comment, to the end of the line. */
            db_sql_add(&r.out, "--", 2);
            start = ++r.at;
            while (r.at < size && sql[r.at] != '\n') r.at++;
            copy(&r, start, r.at);
        } else if (ch == '/' && r.at + 1 < size && sql[r.at + 1] == '*') {
            n = executable(&r);
            if (n) {
                /* Its marker becomes spaces; its text is read as SQL. */
                for (; n; n--, r.at++) db_sql_add(&r.out, " ", 1);
                r.depth++;
            } else copy_comment(&r);
        } else if (ch == '*' && r.depth && r.at + 1 < size && sql[r.at + 1] == '/') {
            db_sql_add(&r.out, "  ", 2);
            r.at += 2;
            r.depth--;
        } else if (ch == '\'') {
            if ((r.mode & DB_TEXT_BACKSLASH) && (r.mode & DB_TEXT_MYSQL)) string_literal(&r, scratch, 0);
            else if (r.mode & DB_TEXT_BACKSLASH) {
                /* PostgreSQL's standard_conforming_strings = off: a string
                 * with a backslash is an escape string, E'...'. */
                size_t look;
                int slash;
                look = r.at + 1;
                slash = 0;
                while (look < size) {
                    if (sql[look] == '\\' && look + 1 < size) { slash = 1; look += 2; continue; }
                    if (sql[look] == '\'') {
                        if (look + 1 < size && sql[look + 1] == '\'') { look += 2; continue; }
                        break;
                    }
                    look++;
                }
                if (slash) {
                    if (r.out.size && word_char((unsigned char)r.out.data[r.out.size - 1])) db_sql_add(&r.out, " ", 1);
                    db_sql_add(&r.out, "E", 1);
                    copy_quoted(&r, '\'', 1);
                } else copy_quoted(&r, '\'', 0);
            } else copy_quoted(&r, '\'', 0);
        } else if (ch == '"') {
            if (r.mode & DB_TEXT_DQUOTE) string_literal(&r, scratch, 0);
            else copy_quoted(&r, '"', 0);
        } else if (ch == '`') copy_quoted(&r, '`', 0);
        else if (ch == '$' && r.at + 1 < size && (sql[r.at + 1] == '$' || word_char((unsigned char)sql[r.at + 1]))) {
            /* PostgreSQL's dollar quoting: $tag$ ... $tag$ as it is. */
            size_t tag, end;
            tag = r.at + 1;
            while (tag < size && word_char((unsigned char)sql[tag]) && sql[tag] != '$') tag++;
            if (tag < size && sql[tag] == '$' && !(sql[r.at + 1] >= '0' && sql[r.at + 1] <= '9')) {
                n = tag + 1 - r.at;
                for (end = tag + 1; end + n <= size; end++)
                    if (!memcmp(sql + end, sql + r.at, n)) break;
                end = end + n <= size ? end + n : size;
                copy(&r, r.at, end);
                r.at = end;
            } else {
                copy(&r, r.at, r.at + 1);
                r.at++;
            }
        } else if (ch >= '0' && ch <= '9') {
            start = r.at;
            if ((r.mode & DB_TEXT_MYSQL) && ch == '0' && r.at + 2 < size && (sql[r.at + 1] == 'x' || sql[r.at + 1] == 'X') &&
                hex_digit((unsigned char)sql[r.at + 2])) {
                /* 0x4142: a binary string, X'4142'. */
                r.at += 2;
                while (r.at < size && hex_digit((unsigned char)sql[r.at])) r.at++;
                if (r.at < size && word_char((unsigned char)sql[r.at])) {
                    while (r.at < size && word_char((unsigned char)sql[r.at])) r.at++;
                    copy(&r, start, r.at);
                } else {
                    db_sql_add(&r.out, "X'", 2);
                    if ((r.at - start) % 2) db_sql_add(&r.out, "0", 1);
                    copy(&r, start + 2, r.at);
                    db_sql_add(&r.out, "'", 1);
                }
            } else {
                while (r.at < size && word_char((unsigned char)sql[r.at])) r.at++;
                copy(&r, start, r.at);
            }
        } else if (word_char(ch)) {
            start = r.at;
            while (r.at < size && word_char((unsigned char)sql[r.at])) r.at++;
            n = r.at - start;
            if (r.at < size && sql[r.at] == '\'' && n == 1 && (ch == 'e' || ch == 'E' || ch == 'x' || ch == 'X')) {
                /* E'...' keeps its escapes, X'...' its digits. */
                copy(&r, start, r.at);
                copy_quoted(&r, '\'', ch == 'e' || ch == 'E');
            } else if (r.at < size && sql[r.at] == '\'' && n == 1 && (ch == 'b' || ch == 'B') &&
                       (r.mode & DB_TEXT_MYSQL)) {
                /* b'0101': the bits as an integer. */
                unsigned long value;
                char digits[32];
                r.at++;
                value = 0;
                while (r.at < size && (sql[r.at] == '0' || sql[r.at] == '1')) value = value * 2 + (unsigned long)(sql[r.at++] - '0');
                if (r.at < size && sql[r.at] == '\'') r.at++;
                sprintf(digits, "%lu", value);
                db_sql_put(&r.out, digits);
            } else if (r.at < size && sql[r.at] == '\'' && n == 1 && (ch == 'n' || ch == 'N')) {
                /* N'...': a national character string is a string here. */
                if (r.mode & DB_TEXT_BACKSLASH) string_literal(&r, scratch, 0);
                else { copy(&r, start, r.at); copy_quoted(&r, '\'', 0); }
            } else if (r.at + 1 < size && n == 1 && (ch == 'u' || ch == 'U') && sql[r.at] == '&' &&
                       sql[r.at + 1] == '\'') {
                /* U&'...' keeps its own escapes. */
                copy(&r, start, r.at + 1);
                r.at++;
                copy_quoted(&r, '\'', 0);
            } else if ((r.mode & DB_TEXT_MYSQL) && ch == '_' && (kind = introducer(sql + start, n)) != 0) {
                /* _charset 'text' (and _binary 'bytes'): the string alone. */
                size_t look;
                look = r.at;
                while (look < size && (sql[look] == ' ' || sql[look] == '\t' || sql[look] == '\n' || sql[look] == '\r'))
                    look++;
                if (look < size && (sql[look] == '\'' || (sql[look] == '"' && (r.mode & DB_TEXT_DQUOTE)))) {
                    r.at = look;
                    string_literal(&r, scratch, kind == 2);
                } else if (look < size && (sql[look] == 'x' || sql[look] == 'X' || sql[look] == '0')) {
                    r.at = look;   /* _binary X'..' or 0x..: the hexadecimal string. */
                } else copy(&r, start, r.at);
            } else copy(&r, start, r.at);
        } else {
            copy(&r, r.at, r.at + 1);
            r.at++;
        }
    }
    db_free(db, scratch);
    if (r.out.failed || !r.out.data) {
        db_free(db, r.out.data);
        if (!r.out.failed && !r.out.data) {
            /* Nothing at all: an empty text. */
            *out = (char *)db_alloc(db, 1);
            if (!*out) return db_alloc_error(db);
            **out = '\0';
            return DB_OK;
        }
        return db_alloc_error(db);
    }
    *out = r.out.data;
    return DB_OK;
}
