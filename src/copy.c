#include "internal.h"
#include <stdio.h>
#include <errno.h>

/* COPY (PostgreSQL), LOAD DATA and SELECT ... INTO OUTFILE (MySQL).
 *
 * COPY ... FROM and LOAD DATA are INSERT ... SELECT statements whose
 * source is a derived table declaring the target's columns (sql.c):
 * db_copy_read fills it from the file, each field converted to its
 * column's type, so the INSERT's checks, defaults, triggers and keys
 * apply as to any insert, and the statement inserts the whole file or
 * nothing. The file is read through a window that moves along it, and a
 * COPY's INSERT takes copy_rows rows at a time (piece_rows): the derived
 * table holds those, and the INSERT runs its source again for the next
 * ones, the reader keeping its place (db_copy_close lets it go). COPY ...
 * TO and INTO OUTFILE run their query and write each row
 * (db_copy_write).
 *
 * Formats: PostgreSQL's text (tab-separated, \N for NULL, backslash
 * escapes) and CSV (quoted fields, unquoted empty fields for NULL), and
 * MySQL's FIELDS TERMINATED BY, [OPTIONALLY] ENCLOSED BY and ESCAPED BY
 * with LINES STARTING BY and TERMINATED BY. */

void db_copy_defaults(db_copy_t *c, int format)
{
    memset(c, 0, sizeof(*c));
    c->format = format;
    c->delimiter = (char *)(format == DB_COPY_CSV ? "," : "\t");
    c->delimiter_size = 1;
    c->line_end = (char *)"\n";
    c->line_end_size = 1;
    c->line_start = (char *)"";
    c->quote = format == DB_COPY_CSV ? '"' : -1;
    c->escape = format == DB_COPY_CSV ? '"' : '\\';
    c->null_text = (char *)(format == DB_COPY_CSV ? "" : "\\N");
    c->null_size = format == DB_COPY_CSV ? 0 : 2;
}

static db_status_t file_error(db_t *db, const char *path, const char *what, int missing)
{
    char message[192];
    sprintf(message, "could not %s file \"%.100s\": %.40s", what, path, strerror(errno));
    return db_fail_state(db, missing ? "58P01" : "58030", DB_IO, 0, message);
}

/* ---- reading -------------------------------------------------------- */

typedef struct copy_field {
    size_t start, end;             /* Decoded bytes in reader.buf. */
    int null, quoted;
} copy_field_t;

#define COPY_WINDOW_FIRST 65536      /* The window's first size, in bytes. */
#define COPY_WINDOW_SIZE (1UL << 20) /* It grows to this as it moves, and further for a longer record. */

typedef struct copy_reader {
    db_t *db;
    const db_copy_t *c;
    const char *data;              /* The window: the file's bytes from offset on. */
    size_t size, at;
    FILE *file;
    char *window;
    size_t window_capacity;
    int eof;                       /* The window holds the file's end. */
    int ended;                     /* The text format's \. ended the data. */
    size_t skip;                   /* Lines yet to pass over: the header, IGNORE n LINES. */
    char *buf;
    size_t used, capacity;
    copy_field_t fields[DB_MAX_COLUMNS + 1];
    size_t count;                  /* Fields of the record, at most DB_MAX_COLUMNS + 1. */
    size_t line;                   /* The record's first line, from 1. */
    size_t lines;                  /* Lines read so far. */
} copy_reader_t;

/* The window moved to the record that starts at keep, and filled from
 * the file after it: it doubles while it is under COPY_WINDOW_SIZE, and
 * whenever that record fills it. */
static db_status_t refill(copy_reader_t *r, size_t keep)
{
    size_t rest, want, got;
    rest = r->size - keep;
    if (keep && rest) memmove(r->window, r->window + keep, rest);
    r->size = rest;
    r->at = 0;
    if (rest == r->window_capacity || r->window_capacity < COPY_WINDOW_SIZE) {
        char *bigger;
        if (r->window_capacity > DB_NONE / 4) return db_fail(r->db, DB_LIMIT, 0, "COPY record is too large");
        bigger = (char *)db_alloc(r->db, 2 * r->window_capacity + 1);
        if (!bigger) return db_alloc_error(r->db);
        if (rest) memcpy(bigger, r->window, rest);
        db_free(r->db, r->window);
        r->window = bigger;
        r->window_capacity *= 2;
    }
    want = r->window_capacity - r->size;
    got = fread(r->window + r->size, 1, want, r->file);
    r->size += got;
    if (got < want) {
        if (ferror(r->file)) return file_error(r->db, r->c->path, "read", 0);
        r->eof = 1;
    }
    r->window[r->size] = '\0';
    r->data = r->window;
    return DB_OK;
}

static db_status_t reader_open(db_t *db, db_copy_t *c)
{
    copy_reader_t *r;
    db_status_t status;
    r = (copy_reader_t *)db_calloc(db, 1, sizeof(*r));
    if (!r) return db_alloc_error(db);
    r->db = db;
    r->c = c;
    r->file = fopen(c->path, "rb");
    if (!r->file) {
        status = file_error(db, c->path, "open", errno == ENOENT);
        db_free(db, r);
        return status;
    }
    r->window_capacity = COPY_WINDOW_FIRST / 2;
    r->window = (char *)db_alloc(db, r->window_capacity + 1);
    r->skip = c->skip_lines + (c->header ? 1 : 0);
    c->reader = r;
    status = r->window ? refill(r, 0) : db_alloc_error(db);
    if (status != DB_OK) db_copy_close(db, c);
    return status;
}

void db_copy_close(db_t *db, db_copy_t *c)
{
    copy_reader_t *r;
    if (c->format == DB_COPY_ARROW) {
        db_arrow_close(db, c);
        return;
    }
    r = (copy_reader_t *)c->reader;
    c->more = 0;
    if (!r) return;
    if (r->file) fclose(r->file);
    db_free(db, r->window);
    db_free(db, r->buf);
    db_free(db, r);
    c->reader = NULL;
}

static db_status_t put_byte_grown(copy_reader_t *r, char ch)
{
    char *bigger;
    size_t capacity;
    capacity = r->capacity ? 2 * r->capacity : 256;
    bigger = (char *)db_alloc(r->db, capacity);
    if (!bigger) return db_alloc_error(r->db);
    if (r->used) memcpy(bigger, r->buf, r->used);
    db_free(r->db, r->buf);
    r->buf = bigger;
    r->capacity = capacity;
    r->buf[r->used++] = ch;
    return DB_OK;
}

/* A decoded byte: small enough to inline, the buffer's growth aside. */
static db_status_t put_byte(copy_reader_t *r, char ch)
{
    if (r->used == r->capacity) return put_byte_grown(r, ch);
    r->buf[r->used++] = ch;
    return DB_OK;
}

/* A run of bytes that decode as themselves, at once. */
static db_status_t put_bytes(copy_reader_t *r, const char *p, size_t n)
{
    if (r->capacity - r->used < n) {
        char *bigger;
        size_t capacity;
        capacity = r->capacity ? 2 * r->capacity : 256;
        if (capacity < r->used + n) capacity = r->used + n;
        bigger = (char *)db_alloc(r->db, capacity);
        if (!bigger) return db_alloc_error(r->db);
        if (r->used) memcpy(bigger, r->buf, r->used);
        db_free(r->db, r->buf);
        r->buf = bigger;
        r->capacity = capacity;
    }
    memcpy(r->buf + r->used, p, n);
    r->used += n;
    return DB_OK;
}

/* The end of the run of bytes from at that are none of a, b, c and e. */
static size_t plain_run(const char *d, size_t at, size_t size, int a, int b, int c, int e)
{
    int ch;
    for (; at < size; at++) {
        ch = (unsigned char)d[at];
        if (ch == a || ch == b || ch == c || ch == e) break;
    }
    return at;
}

static db_status_t format_error(copy_reader_t *r, const char *what)
{
    char message[192];
    sprintf(message, "COPY line %lu: %.150s", (unsigned long)r->line, what);
    return db_fail_state(r->db, "22P04", DB_FORMAT, 0, message);
}

/* A new field at the decoded end; past DB_MAX_COLUMNS the record is too
 * wide, which the caller reports. */
static void begin_field(copy_reader_t *r)
{
    copy_field_t *f;
    if (r->count > DB_MAX_COLUMNS) return;
    f = &r->fields[r->count++];
    f->start = f->end = r->used;
    f->null = f->quoted = 0;
}

static void end_field(copy_reader_t *r)
{
    if (r->count && r->count <= DB_MAX_COLUMNS + 1) r->fields[r->count - 1].end = r->used;
}

static int same_bytes(const char *a, size_t n, const char *b, size_t m)
{
    return n == m && (!n || !memcmp(a, b, n));
}

static int hex_value(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* PostgreSQL's text format: one line a row, fields split by the
 * delimiter, a field equal to the NULL string (as written) NULL, and
 * backslash escapes. A line \. ends the data. 1 a record, 0 the end. */
static int text_record(copy_reader_t *r, db_status_t *status)
{
    const char *d;
    size_t raw;
    int delim, ch, next, k, v;
    d = r->data;
    delim = (unsigned char)r->c->delimiter[0];
    r->count = 0;
    r->used = 0;
    if (r->at >= r->size) return 0;
    r->line = ++r->lines;
    if (r->size - r->at >= 2 && d[r->at] == '\\' && d[r->at + 1] == '.' &&
        (r->size - r->at == 2 || d[r->at + 2] == '\n' || d[r->at + 2] == '\r')) {
        /* At the window's end it may yet go on: read again with more. */
        if (r->size - r->at > 2 || r->eof) r->ended = 1;
        r->at = r->size;
        return 0;
    }
    begin_field(r);
    raw = r->at;
    for (;;) {
        size_t end;
        if (r->at >= r->size) break;
        end = plain_run(d, r->at, r->size, '\n', '\r', delim, '\\');
        if (end > r->at) {
            *status = put_bytes(r, d + r->at, end - r->at);
            if (*status != DB_OK) return -1;
            r->at = end;
            continue;
        }
        ch = (unsigned char)d[r->at++];
        if (ch == '\n' || ch == '\r') {
            if (ch == '\r' && r->at < r->size && d[r->at] == '\n') r->at++;
            break;
        }
        if (ch == delim) {
            if (r->count <= DB_MAX_COLUMNS + 1)
                r->fields[r->count - 1].null = same_bytes(d + raw, r->at - 1 - raw, r->c->null_text, r->c->null_size);
            end_field(r);
            begin_field(r);
            raw = r->at;
            continue;
        }
        if (ch == '\\' && r->at < r->size) {
            next = (unsigned char)d[r->at++];
            switch (next) {
            case 'b': ch = 8; break;
            case 'f': ch = 12; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'v': ch = 11; break;
            case 'x':
                v = r->at < r->size ? hex_value((unsigned char)d[r->at]) : -1;
                if (v < 0) { ch = 'x'; break; }
                r->at++;
                if (r->at < r->size && hex_value((unsigned char)d[r->at]) >= 0)
                    v = v * 16 + hex_value((unsigned char)d[r->at++]);
                ch = v;
                break;
            default:
                if (next >= '0' && next <= '7') {
                    v = next - '0';
                    for (k = 0; k < 2 && r->at < r->size && d[r->at] >= '0' && d[r->at] <= '7'; k++)
                        v = v * 8 + (d[r->at++] - '0');
                    ch = v & 0xFF;
                } else {
                    /* \ before a newline is the newline itself. */
                    if (next == '\n' || next == '\r') r->lines++;
                    if (next == '\r' && r->at < r->size && d[r->at] == '\n') {
                        *status = put_byte(r, '\r');
                        if (*status != DB_OK) return -1;
                        r->at++;
                        ch = '\n';
                    } else ch = next;
                }
            }
        }
        *status = put_byte(r, (char)ch);
        if (*status != DB_OK) return -1;
    }
    if (r->count <= DB_MAX_COLUMNS + 1) {
        size_t stop;
        stop = r->at;
        while (stop > raw && (d[stop - 1] == '\n' || d[stop - 1] == '\r')) stop--;
        r->fields[r->count - 1].null = same_bytes(d + raw, stop - raw, r->c->null_text, r->c->null_size);
    }
    end_field(r);
    return 1;
}

/* CSV: quoted fields may hold delimiters, quotes (doubled, or after the
 * escape character) and newlines; an unquoted field equal to the NULL
 * string is NULL. */
static int csv_record(copy_reader_t *r, db_status_t *status)
{
    const char *d;
    size_t raw;
    int delim, quote, escape, ch;
    d = r->data;
    delim = (unsigned char)r->c->delimiter[0];
    quote = r->c->quote;
    escape = r->c->escape;
    r->count = 0;
    r->used = 0;
    if (r->at >= r->size) return 0;
    r->line = ++r->lines;
    for (;;) {
        int quoted;
        begin_field(r);
        raw = r->at;
        quoted = 0;
        for (;;) {
            if (r->at >= r->size) break;
            ch = (unsigned char)d[r->at];
            if (ch == quote) {
                /* A quoted section, which may hold anything. */
                quoted = 1;
                r->at++;
                for (;;) {
                    size_t end;
                    if (r->at >= r->size) {
                        *status = format_error(r, "unterminated CSV quoted field");
                        return -1;
                    }
                    end = plain_run(d, r->at, r->size, quote, escape, '\n', quote);
                    if (end > r->at) {
                        *status = put_bytes(r, d + r->at, end - r->at);
                        if (*status != DB_OK) return -1;
                        r->at = end;
                        continue;
                    }
                    ch = (unsigned char)d[r->at++];
                    if (ch == escape && escape != quote && r->at < r->size &&
                        ((unsigned char)d[r->at] == quote || (unsigned char)d[r->at] == escape)) {
                        ch = (unsigned char)d[r->at++];
                    } else if (ch == quote) {
                        if (escape == quote && r->at < r->size && (unsigned char)d[r->at] == quote) r->at++;
                        else break;
                    } else if (ch == '\n') r->lines++;
                    *status = put_byte(r, (char)ch);
                    if (*status != DB_OK) return -1;
                }
                continue;
            }
            if (ch == delim || ch == '\n' || ch == '\r') break;
            {
                size_t end;
                end = plain_run(d, r->at + 1, r->size, quote, delim, '\n', '\r');
                *status = put_bytes(r, d + r->at, end - r->at);
                if (*status != DB_OK) return -1;
                r->at = end;
            }
        }
        if (r->count <= DB_MAX_COLUMNS + 1) {
            r->fields[r->count - 1].quoted = quoted;
            r->fields[r->count - 1].null = !quoted &&
                same_bytes(d + raw, r->at - raw, r->c->null_text, r->c->null_size);
        }
        end_field(r);
        if (r->at >= r->size) break;
        ch = (unsigned char)d[r->at++];
        if (ch == delim) continue;
        if (ch == '\r' && r->at < r->size && d[r->at] == '\n') r->at++;
        break;
    }
    return 1;
}

/* MySQL: LINES STARTING BY skips through its prefix (lines without one
 * are skipped), FIELDS TERMINATED BY and LINES TERMINATED BY may be
 * strings, a field may be ENCLOSED BY a character, and the ESCAPED BY
 * character escapes \0 \b \n \r \t \Z and itself; \N is NULL, as is the
 * word NULL unenclosed when fields are enclosed or nothing escapes. */
static int mysql_record(copy_reader_t *r, db_status_t *status)
{
    const db_copy_t *c;
    const char *d;
    size_t raw;
    int ch, escaped_null;
    c = r->c;
    d = r->data;
    r->count = 0;
    r->used = 0;
    for (;;) {
        if (r->at >= r->size) return 0;
        if (!c->line_start_size) break;
        {
            /* The prefix on this line, else the line is skipped. */
            size_t k, stop;
            int found;
            found = 0;
            for (stop = r->at; stop < r->size; stop++) {
                if (stop + c->line_end_size <= r->size &&
                    !memcmp(d + stop, c->line_end, c->line_end_size)) break;
            }
            for (k = r->at; k + c->line_start_size <= stop; k++) {
                if (!memcmp(d + k, c->line_start, c->line_start_size)) { found = 1; break; }
            }
            if (found) {
                r->at = k + c->line_start_size;
                break;
            }
            r->lines++;
            r->at = stop + c->line_end_size;
        }
    }
    r->line = ++r->lines;
    for (;;) {
        int enclosed;
        begin_field(r);
        raw = r->at;
        enclosed = 0;
        escaped_null = 0;
        if (c->quote >= 0 && r->at < r->size && (unsigned char)d[r->at] == c->quote) {
            enclosed = 1;
            r->at++;
        }
        for (;;) {
            if (r->at >= r->size) {
                if (enclosed) {
                    *status = format_error(r, "unterminated enclosed field");
                    return -1;
                }
                break;
            }
            ch = (unsigned char)d[r->at];
            if (enclosed && ch == c->quote) {
                if (r->at + 1 < r->size && (unsigned char)d[r->at + 1] == c->quote) {
                    r->at += 2;
                    *status = put_byte(r, (char)ch);
                    if (*status != DB_OK) return -1;
                    continue;
                }
                /* The closing quote: a delimiter, a line end or the end follows. */
                if (r->at + 1 == r->size ||
                    (r->at + 1 + c->delimiter_size <= r->size &&
                     !memcmp(d + r->at + 1, c->delimiter, c->delimiter_size)) ||
                    (r->at + 1 + c->line_end_size <= r->size &&
                     !memcmp(d + r->at + 1, c->line_end, c->line_end_size))) {
                    r->at++;
                    break;
                }
            }
            if (!enclosed && c->delimiter_size && r->at + c->delimiter_size <= r->size &&
                !memcmp(d + r->at, c->delimiter, c->delimiter_size)) break;
            if (!enclosed && r->at + c->line_end_size <= r->size &&
                !memcmp(d + r->at, c->line_end, c->line_end_size)) break;
            if (c->escape >= 0 && ch == c->escape && r->at + 1 < r->size) {
                int next;
                next = (unsigned char)d[r->at + 1];
                r->at += 2;
                switch (next) {
                case '0': ch = 0; break;
                case 'b': ch = 8; break;
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                case 'Z': ch = 26; break;
                case 'N':
                    if (r->at - raw == 2) escaped_null = 1;
                    ch = 'N';
                    break;
                default:
                    if (next == '\n') r->lines++;
                    ch = next;
                }
                *status = put_byte(r, (char)ch);
                if (*status != DB_OK) return -1;
                continue;
            }
            if (ch == '\n') r->lines++;
            *status = put_byte(r, (char)ch);
            if (*status != DB_OK) return -1;
            r->at++;
        }
        if (r->count <= DB_MAX_COLUMNS + 1) {
            copy_field_t *f;
            f = &r->fields[r->count - 1];
            f->quoted = enclosed;
            f->null = (escaped_null && r->used - f->start == 1) ||
                      (!enclosed && (c->quote >= 0 || c->escape < 0) &&
                       same_bytes(r->buf + f->start, r->used - f->start, "NULL", 4));
        }
        end_field(r);
        if (r->at >= r->size) break;
        if (c->delimiter_size && r->at + c->delimiter_size <= r->size &&
            !memcmp(d + r->at, c->delimiter, c->delimiter_size)) {
            r->at += c->delimiter_size;
            continue;
        }
        if (r->at + c->line_end_size <= r->size && !memcmp(d + r->at, c->line_end, c->line_end_size)) {
            r->at += c->line_end_size;
            break;
        }
        /* Text after a closing quote runs to the next delimiter. */
        r->at++;
    }
    return 1;
}

static int parse_record(copy_reader_t *r, db_status_t *status)
{
    if (r->c->format == DB_COPY_CSV) return csv_record(r, status);
    if (r->c->format == DB_COPY_MYSQL) return mysql_record(r, status);
    return text_record(r, status);
}

/* The next record: one that reached the window's end while the file goes
 * on may go on too (its field, its line's end, a delimiter of several
 * bytes), so it is read again once the window moved to it and filled. 1
 * a record, 0 the end, -1 an error. */
static int next_record(copy_reader_t *r, db_status_t *status)
{
    size_t start, lines;
    int more;
    for (;;) {
        start = r->at;
        lines = r->lines;
        more = parse_record(r, status);
        if (r->eof || r->ended || r->at < r->size) return more;
        if (*status != DB_OK) {
            db_clear_error(r->db);
            *status = DB_OK;
        }
        r->lines = lines;
        *status = refill(r, start);
        if (*status != DB_OK) return -1;
    }
}

static int named(char **names, size_t count, int all, const char *name)
{
    size_t i;
    if (all) return 1;
    for (i = 0; i < count; i++) if (!strcmp(names[i], name)) return 1;
    return 0;
}

static int boolean_word(const char *text, size_t size, long *out)
{
    static const char *const words[] = { "t", "true", "y", "yes", "on", "1", "f", "false", "n", "no", "off", "0" };
    char word[8];
    size_t i;
    while (size && (*text == ' ' || *text == '\t')) { text++; size--; }
    while (size && (text[size - 1] == ' ' || text[size - 1] == '\t')) size--;
    if (!size || size > 5) return 0;
    for (i = 0; i < size; i++) {
        int ch;
        ch = (unsigned char)text[i];
        word[i] = (char)(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    }
    word[size] = '\0';
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (!strcmp(word, words[i])) { *out = i < 6; return 1; }
    return 0;
}

static db_status_t convert_field(db_stmt_t *scratch, const db_column_t *col, char *text, size_t size,
                                 db_value_t *out);

static db_status_t malformed_array(db_t *db)
{
    return db_fail_state(db, "22P02", DB_TYPE, 0, "malformed array literal");
}

/* PostgreSQL's array literal {a, "b c", NULL}: each element as the
 * element type, then the collection, in arena's text memory or owned
 * when arena is NULL. Elements are decoded in place. */
static db_status_t array_field(db_stmt_t *scratch, db_stmt_t *arena, const db_column_t *col, char *text,
                               size_t size, db_value_t *out)
{
    db_t *db;
    db_column_t element;
    db_value_t *items, *bigger;
    size_t count, capacity, i, end, n, limit;
    db_status_t status;
    db = scratch->db;
    while (size && (text[size - 1] == ' ' || text[size - 1] == '\t')) size--;
    i = 0;
    while (i < size && (text[i] == ' ' || text[i] == '\t')) i++;
    if (i == size || text[i] != '{' || text[size - 1] != '}' || size - i < 2) {
        /* Not {...}: as the vector type reads it, [1, 2, 3] among others. */
        db_value_t v, owned;
        char *copy;
        db_value_clear(&v);
        v.type = DB_TEXT;
        v.u.basic.text.data = text;
        v.u.basic.text.size = size;
        if (!arena) return db_copy_cell(db, col, &v, out);
        /* A string to cast or assign: '[1, 2]' as a vector, else {...}. */
        if (i == size || text[i] != '[') return malformed_array(db);
        status = db_copy_cell(db, col, &v, &owned);
        if (status != DB_OK) return status;
        copy = (char *)db_text_alloc(arena, owned.u.basic.text.size + 1);
        if (!copy) {
            db_value_release(db, &owned);
            return db_alloc_error(db);
        }
        memcpy(copy, owned.u.basic.text.data, owned.u.basic.text.size);
        copy[owned.u.basic.text.size] = '\0';
        *out = owned;
        out->u.basic.text.data = copy;
        db_value_release(db, &owned);
        return DB_OK;
    }
    element = *col;
    element.type = (db_type_t)db_element_type(col->type);
    element.not_null = element.primary = element.has_default = element.clock_default = 0;
    element.domain = NULL;
    element.cardinality = 0;
    i++;
    end = size - 1;
    items = NULL;
    count = capacity = 0;
    status = DB_OK;
    while (i < end && (text[i] == ' ' || text[i] == '\t')) i++;
    while (status == DB_OK && i < end) {
        char *piece;
        int quoted, null;
        if (count == capacity) {
            capacity = capacity ? 2 * capacity : 8;
            bigger = (db_value_t *)db_calloc(db, capacity, sizeof(*bigger));
            if (!bigger) { status = db_alloc_error(db); break; }
            if (count) memcpy(bigger, items, count * sizeof(*items));
            db_free(db, items);
            items = bigger;
        }
        while (i < end && (text[i] == ' ' || text[i] == '\t')) i++;
        if (i < end && text[i] == '{') {
            status = db_fail_state(db, "0A000", DB_TYPE, 0, "multidimensional arrays are not supported");
            break;
        }
        piece = text + i;
        n = 0;
        quoted = i < end && text[i] == '"';
        if (quoted) {
            i++;
            while (i < end && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < end) i++;
                piece[n++] = text[i++];
            }
            if (i == end) { status = malformed_array(db); break; }
            i++;
        } else {
            while (i < end && text[i] != ',') {
                if (text[i] == '\\' && i + 1 < end) i++;
                piece[n++] = text[i++];
            }
            while (n && (piece[n - 1] == ' ' || piece[n - 1] == '\t')) n--;
            if (!n) { status = malformed_array(db); break; }
        }
        null = !quoted && n == 4 && (piece[0] == 'N' || piece[0] == 'n') && (piece[1] == 'U' || piece[1] == 'u') &&
               (piece[2] == 'L' || piece[2] == 'l') && (piece[3] == 'L' || piece[3] == 'l');
        db_value_clear(&items[count]);
        if (!null) status = convert_field(scratch, &element, piece, n, &items[count]);
        if (status != DB_OK) break;
        count++;
        while (i < end && (text[i] == ' ' || text[i] == '\t')) i++;
        if (i < end) {
            if (text[i] != ',') { status = malformed_array(db); break; }
            i++;
            while (i < end && (text[i] == ' ' || text[i] == '\t')) i++;
            if (i == end) { status = malformed_array(db); break; }
        }
    }
    limit = col->cardinality ? (size_t)col->cardinality : (size_t)DB_MAX_CARDINALITY;
    if (status == DB_OK && count > limit)
        status = db_fail(db, DB_CONSTRAINT, 0, db_is_array(col->type) ? "array data, right truncation" :
                         "multiset exceeds its maximum cardinality");
    if (status == DB_OK) status = db_collection_pack(db, arena, col->type, items, count, out);
    for (i = 0; i < count; i++) db_value_release(db, &items[i]);
    db_free(db, items);
    return status;
}

static int record_space(int ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

static db_status_t malformed_record(db_t *db, const char *text, size_t size, const char *detail)
{
    char message[160];
    sprintf(message, "malformed record literal: \"%.*s\"", (int)(size > 100 ? 100 : size), text);
    return db_fail_detail(db, "22P02", DB_TYPE, 0, message, detail);
}

/* PostgreSQL's record literal (a,"b c",), as its record_in reads one:
 * each field as the composite type's column reads text, an empty one
 * NULL ("" an empty string), a backslash taking the next character, a
 * doubled quote one quote; then the record, in arena's text memory or
 * owned when arena is NULL. */
static db_status_t record_field(db_stmt_t *scratch, db_stmt_t *arena, const db_column_t *col, const char *text,
                                size_t size, db_value_t *out)
{
    db_t *db;
    db_table_t *shape;
    db_column_t field;
    db_value_t *items;
    char *piece;
    size_t i, at, n, width, next;
    db_status_t status;
    int quoted;
    db = scratch->db;
    db_value_clear(out);
    shape = col->domain ? db_composite_shape(db, col->domain) : NULL;
    if (!shape) {
        if (col->domain) return db_fail(db, DB_CORRUPT, 0, "unknown composite type of a column");
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "input of anonymous composite types is not implemented");
    }
    width = db_field_count(shape);
    at = next = 0;
    while (at < size && record_space((unsigned char)text[at])) at++;
    if (at == size || text[at] != '(') return malformed_record(db, text, size, "Missing left parenthesis.");
    at++;
    items = (db_value_t *)db_calloc(db, width + 1, sizeof(*items));
    piece = (char *)db_alloc(db, size + 1);
    if (!items || !piece) {
        db_free(db, items);
        db_free(db, piece);
        return db_alloc_error(db);
    }
    status = DB_OK;
    for (i = 0; i < width && status == DB_OK; i++) {
        field = *db_field_next(shape, &next);
        if (i) {
            if (at < size && text[at] == ',') at++;
            else {
                status = malformed_record(db, text, size, "Too few columns.");
                break;
            }
        }
        if (at < size && (text[at] == ',' || text[at] == ')')) continue;
        n = 0;
        quoted = 0;
        while (quoted || at == size || (text[at] != ',' && text[at] != ')')) {
            char ch;
            if (at == size) {
                status = malformed_record(db, text, size, "Unexpected end of input.");
                break;
            }
            ch = text[at++];
            if (ch == '\\') {
                if (at == size) {
                    status = malformed_record(db, text, size, "Unexpected end of input.");
                    break;
                }
                piece[n++] = text[at++];
            } else if (ch == '"') {
                if (!quoted) quoted = 1;
                else if (at < size && text[at] == '"') piece[n++] = text[at++];
                else quoted = 0;
            } else piece[n++] = ch;
        }
        if (status != DB_OK) break;
        field.not_null = field.primary = field.has_default = field.clock_default = 0;
        piece[n] = '\0';
        status = convert_field(scratch, &field, piece, n, &items[i]);
    }
    if (status == DB_OK) {
        if (at < size && text[at] == ')') at++;
        else status = malformed_record(db, text, size, "Too many columns.");
    }
    while (status == DB_OK && at < size && record_space((unsigned char)text[at])) at++;
    if (status == DB_OK && at < size) status = malformed_record(db, text, size, "Junk after right parenthesis.");
    if (status == DB_OK) status = db_record_pack(db, arena, items, width, out);
    for (i = 0; i < width; i++) db_value_release(db, &items[i]);
    db_free(db, items);
    db_free(db, piece);
    return status;
}

db_status_t db_record_literal(db_t *db, db_stmt_t *arena, const db_column_t *col, const char *text, size_t size,
                              db_value_t *out)
{
    db_stmt_t *scratch;
    db_status_t status;
    db_value_clear(out);
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) return status;
    status = record_field(scratch, arena, col, text, size, out);
    db_finalize(scratch);
    return status;
}

db_status_t db_text_input(db_t *db, const db_column_t *col, const char *text, size_t size, db_value_t *out)
{
    db_stmt_t *scratch;
    db_status_t status;
    db_value_clear(out);
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) return status;
    status = db_text_input_with(scratch, col, text, size, out);
    db_finalize(scratch);
    return status;
}

db_status_t db_text_input_with(db_stmt_t *scratch, const db_column_t *col, const char *text, size_t size,
                               db_value_t *out)
{
    char *copy;
    db_status_t status;
    db_value_clear(out);
    copy = db_copy(scratch->db, text, size);
    if (!copy) return db_alloc_error(scratch->db);
    status = convert_field(scratch, col, copy, size, out);
    db_free(scratch->db, copy);
    return status;
}

db_status_t db_collection_literal(db_stmt_t *arena, const db_column_t *col, const char *text, size_t size,
                                  db_value_t *out)
{
    db_stmt_t *scratch;
    char *copy;
    db_status_t status;
    db_value_clear(out);
    copy = db_copy(arena->db, text, size);
    if (!copy) return db_alloc_error(arena->db);
    status = db_statement_new(arena->db, &scratch);
    if (status == DB_OK) {
        status = array_field(scratch, arena, col, copy, size, out);
        db_finalize(scratch);
    }
    db_free(arena->db, copy);
    return status;
}

/* A field as its column's type: text as it is, a bytea's \x hex as its
 * octets, PostgreSQL's boolean words, an array's {...}, and the rest as
 * CAST reads a character string. */
/* A field of plain decimal digits (a sign before them) into an INTEGER,
 * SMALLINT or BIGINT column, as the cast would read it: 0 for any other
 * text, or one out of range, which the cast reads (and reports). */
static int integer_field(const db_column_t *col, const char *text, size_t size, db_value_t *v)
{
    size_t i, start, k;
    unsigned long n, limit, d;
    int negative, nonzero;
    negative = size && text[0] == '-';
    start = size && (text[0] == '-' || text[0] == '+') ? 1 : 0;
    if (start == size || size - start > (col->type == DB_BIGINT ? 18 : 10)) return 0;
    for (i = start; i < size; i++)
        if (text[i] < '0' || text[i] > '9') return 0;
    db_value_clear(v);
    if (col->type == DB_BIGINT) {
        /* Its digits as base-100 pairs, the lowest first (numeric.c). */
        nonzero = 0;
        for (k = 0, i = size; i > start; k++) {
            d = (unsigned long)(text[--i] - '0');
            nonzero |= d != 0;
            v->u.num.pair[k / 2] = (unsigned char)(v->u.num.pair[k / 2] + d * (k % 2 ? 10 : 1));
        }
        v->type = DB_BIGINT;
        v->u.num.negative = (unsigned char)(negative && nonzero);
        return 1;
    }
    limit = (col->smallint ? 32767UL : 2147483647UL) + (negative ? 1UL : 0UL);
    n = 0;
    for (i = start; i < size; i++) {
        d = (unsigned long)(text[i] - '0');
        if (n > (limit - d) / 10UL) return 0;
        n = n * 10UL + d;
    }
    v->type = DB_INTEGER;
    v->u.basic.integer = negative && n ? -(long)(n - 1) - 1 : (long)n;
    return 1;
}

static db_status_t convert_field(db_stmt_t *scratch, const db_column_t *col, char *text, size_t size,
                                 db_value_t *out)
{
    db_value_t v;
    db_text_t view;
    size_t n;
    if ((col->type == DB_INTEGER || col->type == DB_BIGINT) && integer_field(col, text, size, &v))
        return db_copy_cell(scratch->db, col, &v, out);
    db_value_clear(&v);
    v.type = DB_TEXT;
    v.u.basic.text.data = text;
    v.u.basic.text.size = size;
    if (col->type == DB_TEXT) {
        view.data = text;
        view.size = size;
        if (!db_utf8_length(&view, &n))
            return db_fail_state(scratch->db, "22021", DB_TYPE, 0, "invalid byte sequence for encoding UTF8");
        return db_copy_cell(scratch->db, col, &v, out);
    }
    if (db_is_collection(col->type)) return array_field(scratch, NULL, col, text, size, out);
    if (col->type == DB_RECORD) return record_field(scratch, NULL, col, text, size, out);
    if (col->type == DB_BINARY) {
        v.type = DB_BINARY;
        if (size >= 2 && text[0] == '\\' && (text[1] == 'x' || text[1] == 'X')) {
            size_t i;
            int high, low;
            if (size % 2) return db_fail_state(scratch->db, "22P02", DB_TYPE, 0, "invalid hexadecimal data: odd number of digits");
            for (i = 2, n = 0; i < size; i += 2) {
                high = hex_value((unsigned char)text[i]);
                low = hex_value((unsigned char)text[i + 1]);
                if (high < 0 || low < 0) return db_fail_state(scratch->db, "22P02", DB_TYPE, 0, "invalid hexadecimal digit");
                text[n++] = (char)(high * 16 + low);
            }
            v.u.basic.text.size = n;
        }
        return db_copy_cell(scratch->db, col, &v, out);
    }
    if (col->type == DB_BOOLEAN) {
        long bit;
        if (boolean_word(text, size, &bit)) {
            v.type = DB_BOOLEAN;
            v.u.basic.integer = bit;
            return db_copy_cell(scratch->db, col, &v, out);
        }
    }
    return db_convert_value(scratch, col, &v, out);
}

/* The error as COPY's: where it happened, then what. */
static db_status_t locate(db_t *db, db_status_t status, size_t line, const char *column)
{
    char message[192];
    if (status == DB_NOMEM || status == DB_CANCELLED) return status;
    sprintf(message, "COPY line %lu, column %.40s: %.120s", (unsigned long)line, column, db->error.message);
    db_error_retext(db, message);
    return status;
}

static db_status_t check_header(copy_reader_t *r, const db_table_t *t)
{
    const db_column_t *col;
    size_t i, width;
    char message[160];
    width = ds_vec_size(&t->columns);
    if (r->count != width) return format_error(r, "the header has the wrong number of columns");
    for (i = 0; i < width; i++) {
        col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        if (!same_bytes(r->buf + r->fields[i].start, r->fields[i].end - r->fields[i].start, col->name,
                        strlen(col->name))) {
            sprintf(message, "column name mismatch in header: expected \"%.60s\"", col->name);
            return format_error(r, message);
        }
    }
    return DB_OK;
}

/* Fill the derived table d from its file: each record one row of d's
 * columns, piece_rows of them when that is set (more, then, while the
 * file goes on: the reader keeps its place until it ends or fails). */
db_status_t db_copy_read(db_stmt_t *s, db_derived_t *d)
{
    db_t *db;
    db_copy_t *c;
    db_table_t *t;
    copy_reader_t *r;
    db_stmt_t *scratch;
    db_row_slot_t slot;
    const db_column_t *col;
    size_t width, i, rows;
    db_status_t status;
    int more, full;
    db = s->db;
    c = d->file;
    if (c->format == DB_COPY_ARROW) return db_arrow_read(s, d);
    t = d->table;
    t->rows_in_blocks = 0;
    if (!c->reader) {
        if (!c->foreign && !db_is_owner_user(db_current_user(db)))
            return db_fail_state(db, "42501", DB_DENIED, 0, "COPY from a file needs the database owner");
        c->skipped = 0;
        status = reader_open(db, c);
        if (status != DB_OK) return status;
    }
    r = (copy_reader_t *)c->reader;
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) {
        db_copy_close(db, c);
        return status;
    }
    width = ds_vec_size(&t->columns);
    rows = 0;
    full = 0;
    slot.stored = NULL;
    while (status == DB_OK) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        if (c->piece_rows && rows == c->piece_rows) {
            /* As many as the INSERT takes at a time: the rest later. */
            full = 1;
            break;
        }
        more = next_record(r, &status);
        if (more <= 0) break;
        if (r->skip) {
            if (c->header == 2 && r->line == 1) status = check_header(r, t);
            r->skip--;
            continue;
        }
        if (r->count > width) { status = format_error(r, "extra data after last expected column"); break; }
        if (r->count < width) {
            /* An empty line where one column is expected is an empty field. */
            char message[120];
            col = (const db_column_t *)ds_vec_at(&t->columns, r->count);
            sprintf(message, "missing data for column \"%.60s\"", col->name);
            status = format_error(r, message);
            break;
        }
        if (t->last_id == DB_ROW_ID_MAX) { status = db_fail(db, DB_LIMIT, 0, "too many rows to copy"); break; }
        slot.stored = (db_value_t *)db_calloc(db, width, sizeof(*slot.stored));
        if (!slot.stored) { status = db_alloc_error(db); break; }
        for (i = 0; i < width && status == DB_OK; i++) {
            copy_field_t *f;
            int null;
            f = &r->fields[i];
            col = (const db_column_t *)ds_vec_at(&t->columns, i);
            null = f->null;
            if (c->format == DB_COPY_CSV) {
                if (null && named(c->force_not_null, c->force_not_null_count, c->force_not_null_all, col->name))
                    null = 0;
                else if (!null && f->quoted &&
                         named(c->force_null, c->force_null_count, c->force_null_all, col->name) &&
                         same_bytes(r->buf + f->start, f->end - f->start, c->null_text, c->null_size))
                    null = 1;
            }
            if (null) {
                db_value_clear(&slot.stored[i]);
                continue;
            }
            status = convert_field(scratch, col, r->buf + f->start, f->end - f->start, &slot.stored[i]);
            if (status != DB_OK) status = locate(db, status, r->line, col->name);
        }
        if (status != DB_OK && c->on_error_ignore && status != DB_NOMEM && status != DB_CANCELLED &&
            status != DB_FORMAT) {
            /* ON_ERROR ignore: the row is left out. */
            db_clear_error(db);
            db_row_destroy(db, slot.stored, width);
            slot.stored = NULL;
            c->skipped++;
            status = DB_OK;
            continue;
        }
        if (status != DB_OK) break;
        slot.id = ++t->last_id;
        if (ds_vec_push(&t->rows, &slot) != DS_OK) { status = db_alloc_error(db); break; }
        slot.stored = NULL;
        rows++;
    }
    if (slot.stored) db_row_destroy(db, slot.stored, width);
    db_finalize(scratch);
    if (status != DB_OK || !full) db_copy_close(db, c);
    else c->more = 1;
    if (status != DB_OK) return status;
    d->ready = 1;
    return DB_OK;
}

/* ---- writing -------------------------------------------------------- */

typedef struct copy_writer {
    db_t *db;
    const db_copy_t *c;
    FILE *file;
    const char *path;
    char *buf;
    size_t used, capacity;
} copy_writer_t;

static db_status_t flush(copy_writer_t *w)
{
    if (w->used && fwrite(w->buf, 1, w->used, w->file) != w->used) return file_error(w->db, w->path, "write", 0);
    w->used = 0;
    return DB_OK;
}

static db_status_t put(copy_writer_t *w, const char *bytes, size_t n)
{
    db_status_t status;
    if (w->used + n > w->capacity) {
        status = flush(w);
        if (status != DB_OK) return status;
        if (n > w->capacity) return fwrite(bytes, 1, n, w->file) == n ? DB_OK : file_error(w->db, w->path, "write", 0);
    }
    memcpy(w->buf + w->used, bytes, n);
    w->used += n;
    return DB_OK;
}

static db_status_t put_char(copy_writer_t *w, int ch)
{
    char b;
    b = (char)ch;
    return put(w, &b, 1);
}

static int is_text_type(db_type_t type)
{
    return type == DB_TEXT || type == DB_BINARY || type == DB_DATE || type == DB_TIME || type == DB_TIMESTAMP ||
           type == DB_TIME_TZ || type == DB_TIMESTAMP_TZ;
}

/* A field's text in the format: escaped (text, MySQL) or quoted (CSV,
 * MySQL's ENCLOSED BY) as needed. */
static db_status_t put_field(copy_writer_t *w, const char *text, size_t n, int force_quote, db_type_t type)
{
    const db_copy_t *c;
    size_t i;
    db_status_t status;
    int ch;
    c = w->c;
    status = DB_OK;
    if (c->format == DB_COPY_TEXT) {
        int delim;
        delim = (unsigned char)c->delimiter[0];
        for (i = 0; i < n && status == DB_OK; i++) {
            ch = (unsigned char)text[i];
            switch (ch) {
            case '\\': status = put(w, "\\\\", 2); break;
            case '\n': status = put(w, "\\n", 2); break;
            case '\r': status = put(w, "\\r", 2); break;
            case '\t': status = put(w, "\\t", 2); break;
            case 8: status = put(w, "\\b", 2); break;
            case 12: status = put(w, "\\f", 2); break;
            case 11: status = put(w, "\\v", 2); break;
            default:
                if (ch == delim) {
                    status = put_char(w, '\\');
                    if (status == DB_OK) status = put_char(w, ch);
                } else status = put_char(w, ch);
            }
        }
        return status;
    }
    if (c->format == DB_COPY_CSV) {
        int quote, delim;
        quote = c->quote;
        delim = (unsigned char)c->delimiter[0];
        if (!force_quote) {
            /* Quoted when it holds the delimiter, a quote, a line break,
             * or reads as the NULL string; \. alone too. */
            force_quote = same_bytes(text, n, c->null_text, c->null_size) || same_bytes(text, n, "\\.", 2);
            for (i = 0; i < n && !force_quote; i++) {
                ch = (unsigned char)text[i];
                force_quote = ch == delim || ch == quote || ch == '\n' || ch == '\r' ||
                              (c->escape != quote && ch == c->escape);
            }
        }
        if (!force_quote) return put(w, text, n);
        status = put_char(w, quote);
        for (i = 0; i < n && status == DB_OK; i++) {
            ch = (unsigned char)text[i];
            if (ch == quote || (c->escape != quote && ch == c->escape)) status = put_char(w, c->escape);
            if (status == DB_OK) status = put_char(w, ch);
        }
        if (status == DB_OK) status = put_char(w, quote);
        return status;
    }
    /* MySQL: the escape character before itself, the enclosing quote and
     * the first characters of the separators; NUL as \0. */
    {
        int enclose;
        enclose = c->quote >= 0 && (!c->optionally || is_text_type(type));
        if (enclose) status = put_char(w, c->quote);
        for (i = 0; i < n && status == DB_OK; i++) {
            ch = (unsigned char)text[i];
            if (c->escape >= 0 && (ch == c->escape || (c->quote >= 0 && ch == c->quote) ||
                                   (!enclose && c->delimiter_size && ch == (unsigned char)c->delimiter[0]) ||
                                   (!enclose && ch == (unsigned char)c->line_end[0]))) {
                status = put_char(w, c->escape);
                if (status == DB_OK) status = put_char(w, ch);
            } else if (c->escape >= 0 && ch == 0) status = put(w, "\\0", 2);
            else if (c->escape < 0 && enclose && ch == c->quote) {
                status = put_char(w, ch);
                if (status == DB_OK) status = put_char(w, ch);
            } else status = put_char(w, ch);
        }
        if (enclose && status == DB_OK) status = put_char(w, c->quote);
        return status;
    }
}

static db_status_t put_null(copy_writer_t *w)
{
    const db_copy_t *c;
    c = w->c;
    if (c->format == DB_COPY_MYSQL) return c->escape >= 0 ? put(w, "\\N", 2) : put(w, "NULL", 4);
    return put(w, c->null_text, c->null_size);
}

static db_status_t put_value(copy_writer_t *w, const db_vector_t *v, size_t row, int force_quote)
{
    char number[48], *text;
    size_t size;
    db_status_t status;
    text = NULL;
    size = 0;
    if (v->valid && !v->valid[row]) return put_null(w);
    if (v->type == DB_INTEGER) {
        sprintf(number, "%ld", v->integers[row]);
        return put_field(w, number, strlen(number), force_quote, v->type);
    }
    if (v->type == DB_BOOLEAN) {
        if (w->c->format == DB_COPY_MYSQL) return put_field(w, v->integers[row] ? "1" : "0", 1, force_quote, v->type);
        return put_field(w, v->integers[row] ? "t" : "f", 1, force_quote, v->type);
    }
    if (v->type == DB_BINARY && w->c->format != DB_COPY_MYSQL) {
        /* bytea's hex output: \x and two digits an octet. */
        static const char digits[] = "0123456789abcdef";
        const db_text_t *octets;
        size_t i;
        octets = &v->texts[row];
        text = (char *)db_alloc(w->db, 2 * octets->size + 3);
        if (!text) return db_alloc_error(w->db);
        text[0] = '\\';
        text[1] = 'x';
        for (i = 0; i < octets->size; i++) {
            text[2 + 2 * i] = digits[((unsigned char)octets->data[i]) >> 4];
            text[3 + 2 * i] = digits[((unsigned char)octets->data[i]) & 15];
        }
        status = put_field(w, text, 2 + 2 * octets->size, force_quote, v->type);
        db_free(w->db, text);
        return status;
    }
    if ((v->type == DB_INTERVAL_YM || v->type == DB_INTERVAL_DT) && w->c->format != DB_COPY_MYSQL) {
        /* PostgreSQL's interval text, as its interval input reads it: its
         * own reading of '-4 22:00:00' is -4 days +22 hours. */
        char span[DB_INTERVAL_TEXT];
        size = db_interval_pg_text(v->type, v->texts[row].data, v->texts[row].size, span);
        return put_field(w, span, size, force_quote, v->type);
    }
    if (db_is_collection(v->type)) {
        status = db_collection_text(w->db, v->type, &v->texts[row], &text, &size);
        if (status != DB_OK) return status;
        status = put_field(w, text, size, force_quote, v->type);
        db_free(w->db, text);
        return status;
    }
    if (v->type == DB_RECORD) {
        /* A composite value as PostgreSQL's record_out writes it. */
        size = db_record_pg_text(&v->texts[row], NULL, 0);
        text = (char *)db_alloc(w->db, size + 1);
        if (!text) return db_alloc_error(w->db);
        (void)db_record_pg_text(&v->texts[row], text, size);
        status = put_field(w, text, size, force_quote, DB_TEXT);
        db_free(w->db, text);
        return status;
    }
    if (v->type == DB_JSONB) {
        /* A document as its JSON text, a string. */
        size = db_jsonb_view_text(&v->texts[row], NULL, 0);
        text = (char *)db_alloc(w->db, size + 1);
        if (!text) return db_alloc_error(w->db);
        (void)db_jsonb_view_text(&v->texts[row], text, size);
        status = put_field(w, text, size, force_quote, DB_TEXT);
        db_free(w->db, text);
        return status;
    }
    return put_field(w, v->texts[row].data, v->texts[row].size, force_quote, v->type);
}

/* COPY ... TO, SELECT ... INTO OUTFILE: copy_query's rows into the file.
 * The statement's change count is the number of rows written. */
db_status_t db_copy_write(db_stmt_t *s)
{
    db_t *db;
    const db_copy_t *c;
    copy_writer_t w;
    db_stmt_t *q;
    const db_batch_t *batch;
    unsigned char force[DB_MAX_COLUMNS];
    size_t i, j, rows;
    db_status_t status;
    db = s->db;
    c = s->copy;
    q = s->copy_query;
    if (!db_is_owner_user(db_current_user(db)))
        return db_fail_state(db, "42501", DB_DENIED, 0, "COPY to a file needs the database owner");
    status = db_execute_at(q, NULL);
    if (status != DB_OK) return status;
    memset(&w, 0, sizeof(w));
    w.db = db;
    w.c = c;
    w.path = c->path;
    w.capacity = 65536;
    w.buf = (char *)db_alloc(db, w.capacity);
    if (!w.buf) { db_reset(q); return db_alloc_error(db); }
    w.file = fopen(c->path, "wb");
    if (!w.file) {
        status = file_error(db, c->path, "open", errno == ENOENT);
        db_free(db, w.buf);
        db_reset(q);
        return status;
    }
    for (j = 0; j < q->batch.column_count && j < DB_MAX_COLUMNS; j++)
        force[j] = (unsigned char)(c->format == DB_COPY_CSV &&
                                   named(c->force_quote, c->force_quote_count, c->force_quote_all,
                                         db_column_name(q, j)));
    if (c->header) {
        for (j = 0; j < q->batch.column_count && status == DB_OK; j++) {
            const char *name;
            if (j) status = put(&w, c->delimiter, c->delimiter_size);
            name = db_column_name(q, j);
            if (status == DB_OK) status = put_field(&w, name, strlen(name), 0, DB_TEXT);
        }
        if (status == DB_OK) status = put(&w, c->line_end, c->line_end_size);
    }
    rows = 0;
    while (status == DB_OK && (status = db_next(q, &batch)) == DB_ROW) {
        status = DB_OK;
        if (c->dump && rows + batch->row_count > 1) {
            status = db_fail_state(db, "21000", DB_CONSTRAINT, 0, "INTO DUMPFILE takes one row");
            break;
        }
        for (i = 0; i < batch->row_count && status == DB_OK; i++) {
            if (c->format == DB_COPY_MYSQL && c->line_start_size) status = put(&w, c->line_start, c->line_start_size);
            for (j = 0; j < batch->column_count && status == DB_OK; j++) {
                if (j) status = put(&w, c->delimiter, c->delimiter_size);
                if (status == DB_OK) status = put_value(&w, &batch->columns[j], i, j < DB_MAX_COLUMNS && force[j]);
            }
            if (status == DB_OK) status = put(&w, c->line_end, c->line_end_size);
            rows++;
        }
    }
    if (status == DB_DONE) status = flush(&w);
    if (fclose(w.file) != 0 && status == DB_OK) status = file_error(db, c->path, "write", 0);
    db_free(db, w.buf);
    db_reset(q);
    if (status != DB_OK) return status;
    s->changes = rows;
    return DB_OK;
}
