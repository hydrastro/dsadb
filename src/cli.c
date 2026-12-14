#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include "script.h"
#include "server.h"
#include "upstream.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* A statement may be as long as the engine takes (1 MiB, a dump's rows
 * included); the buffer grows to it. */
#define INPUT_LIMIT 1048576UL

static void report_error(db_t *db)
{
    const db_error_t *error;
    error = db_last_error(db);
    fprintf(stderr, "%s %s at byte %lu: %s\n", db_status_name(error->code),
            error->sqlstate[0] ? error->sqlstate : "XX000", (unsigned long)error->offset, error->message);
}

static void print_text(const db_text_t *text)
{
    size_t i;
    unsigned char ch;
    for (i = 0; i < text->size; i++) {
        ch = (unsigned char)text->data[i];
        if (ch == '\n') fputs("\\n", stdout);
        else if (ch == '\r') fputs("\\r", stdout);
        else if (ch == '\t') fputs("\\t", stdout);
        else if (ch == '\\') fputs("\\\\", stdout);
        else if (ch == 0) fputs("\\0", stdout);
        else putchar(ch);
    }
}

static void print_sort_stats(const db_stmt_t *s)
{
    static const char *const methods[] = { "none", "memory", "top-n", "external" };
    db_sort_stats_t stats;
    db_group_sort_stats(s, &stats);
    if (stats.method != DB_SORT_NONE)
        fprintf(stderr, "group_sort=%s input=%lu runs=%lu passes=%lu\n",
                methods[stats.method], (unsigned long)stats.input_rows,
                (unsigned long)stats.initial_runs, (unsigned long)stats.merge_passes);
    db_distinct_sort_stats(s, &stats);
    if (stats.method != DB_SORT_NONE)
        fprintf(stderr, "aggregate_distinct=%s input=%lu runs=%lu passes=%lu duplicates_removed=%lu\n",
                methods[stats.method], (unsigned long)stats.input_rows,
                (unsigned long)stats.initial_runs, (unsigned long)stats.merge_passes,
                (unsigned long)stats.duplicates_removed);
    db_sort_stats(s, &stats);
    if (stats.method == DB_SORT_NONE) return;
    fprintf(stderr, "sort=%s input=%lu runs=%lu passes=%lu duplicates_removed=%lu\n",
            methods[stats.method], (unsigned long)stats.input_rows,
            (unsigned long)stats.initial_runs, (unsigned long)stats.merge_passes,
            (unsigned long)stats.duplicates_removed);
}

static void print_join_stats(const db_stmt_t *s)
{
    size_t i;
    db_join_stats_t stats;
    for (i = 0; i < db_join_count(s); i++) {
        db_join_stats(s, i, &stats);
        fprintf(stderr, "join=%lu keys=%lu builds=%lu probes=%lu fallbacks=%lu candidates=%lu matches=%lu stream_scans=%lu\n",
                (unsigned long)(i + 1), (unsigned long)stats.key_columns,
                (unsigned long)stats.hash_builds, (unsigned long)stats.hash_probes,
                (unsigned long)stats.hash_fallbacks, (unsigned long)stats.candidates,
                (unsigned long)stats.matches, (unsigned long)db_join_stream_scans(s, i));
    }
}

/* A collection prints as its constructor: ARRAY[1, NULL, 'x'], with each
 * element as a literal of its type. */
static void print_collection(db_type_t type, const db_text_t *view)
{
    db_type_t element;
    db_text_t text;
    char buffer[DB_ELEMENT_BUFFER];
    size_t offset, i;
    long integer;
    int valid, first;
    element = (db_type_t)(type & 31);
    fputs(type >= DB_MULTISET ? "MULTISET[" : "ARRAY[", stdout);
    offset = 0;
    first = 1;
    while (db_collection_next(view, element, &offset, &valid, &integer, &text, buffer)) {
        if (!first) fputs(", ", stdout);
        first = 0;
        if (!valid) fputs("NULL", stdout);
        else if (element == DB_INTEGER) printf("%ld", integer);
        else if (element == DB_BOOLEAN) fputs(integer ? "TRUE" : "FALSE", stdout);
        else if (element == DB_BINARY) {
            fputs("X'", stdout);
            for (i = 0; i < text.size; i++) printf("%02X", (unsigned)(unsigned char)text.data[i]);
            putchar('\'');
        } else if (element == DB_TEXT || element == DB_DATE || element == DB_TIME || element == DB_TIMESTAMP ||
                   element == DB_TIME_TZ || element == DB_TIMESTAMP_TZ || element == DB_INTERVAL_YM ||
                   element == DB_INTERVAL_DT) {
            fputs(element == DB_DATE ? "DATE '" : element == DB_TIME || element == DB_TIME_TZ ? "TIME '" :
                  element == DB_TIMESTAMP || element == DB_TIMESTAMP_TZ ? "TIMESTAMP '" :
                  element == DB_TEXT ? "'" : "INTERVAL '", stdout);
            for (i = 0; i < text.size; i++) {
                if (text.data[i] == '\'') putchar('\'');
                putchar(text.data[i]);
            }
            fputs(element == DB_INTERVAL_YM ? "' YEAR TO MONTH" : element == DB_INTERVAL_DT ? "' DAY TO SECOND" : "'",
                  stdout);
        } else fwrite(text.data, 1, text.size, stdout);
    }
    putchar(']');
}

static void print_batch(const db_batch_t *batch)
{
    size_t row, col;
    const db_vector_t *vector;
    for (row = 0; row < batch->row_count; row++) {
        for (col = 0; col < batch->column_count; col++) {
            if (col != 0) putchar('\t');
            vector = &batch->columns[col];
            if (!vector->valid[row]) fputs("NULL", stdout);
            else if (vector->type >= DB_ARRAY) print_collection(vector->type, &vector->texts[row]);
            else if (vector->type == DB_BINARY) {
                /* Binary strings print as their literals, X'...'. */
                size_t i;
                fputs("X'", stdout);
                for (i = 0; i < vector->texts[row].size; i++)
                    printf("%02X", (unsigned)(unsigned char)vector->texts[row].data[i]);
                putchar('\'');
            } else if (vector->texts != NULL)
                print_text(&vector->texts[row]);
            else if (vector->type == DB_BOOLEAN) fputs(vector->integers[row] ? "TRUE" : "FALSE", stdout);
            else printf("%ld", vector->integers[row]);
        }
        putchar('\n');
    }
}

static db_status_t snapshot_header(void *user, const char *name, size_t width,
                                   const db_snapshot_column_t *columns, unsigned long rows)
{
    size_t i;
    if (user == NULL) {
        db_text_t text;
        text.data = name;
        text.size = strlen(name);
        print_text(&text);
        printf("\t%lu\t%lu\n", (unsigned long)width, rows);
    } else {
        for (i = 0; i < width; i++) {
            db_text_t text;
            if (i) putchar('\t');
            text.data = columns[i].name;
            text.size = strlen(text.data);
            print_text(&text);
        }
        putchar('\n');
    }
    return ferror(stdout) ? DB_IO : DB_OK;
}

static db_status_t snapshot_row(void *user, unsigned long row_id, const db_batch_t *row)
{
    (void)user;
    (void)row_id;
    print_batch(row);
    return ferror(stdout) ? DB_IO : DB_OK;
}

typedef struct query_timeout {
    struct timespec start;
    size_t milliseconds;
} query_timeout_t;

static int timeout_elapsed(void *user)
{
    query_timeout_t *limit;
    struct timespec now;
    double elapsed;
    limit = (query_timeout_t *)user;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 1;
    elapsed = (double)(now.tv_sec - limit->start.tv_sec) * 1000.0 +
              (double)(now.tv_nsec - limit->start.tv_nsec) / 1000000.0;
    return elapsed >= (double)limit->milliseconds;
}

static int run_statement(db_t *db, const char *sql, int show_stats, query_timeout_t *timeout)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_status_t status;
    size_t col;
    status = db_prepare(db, sql, &stmt);
    if (status != DB_OK) { report_error(db); return 0; }
    if (timeout->milliseconds && clock_gettime(CLOCK_MONOTONIC, &timeout->start) != 0) {
        fputs("cannot read timeout clock\n", stderr); db_finalize(stmt); return 0;
    }
    status = db_execute(stmt);
    if (status != DB_OK) { report_error(db); db_finalize(stmt); return 0; }
    if (db_column_count(stmt) == 0) printf("OK %lu\n", (unsigned long)db_changes(stmt));
    /* A CALL may return result sets after it: each with its heading. */
    do {
        if (!db_column_count(stmt)) continue;
        for (col = 0; col < db_column_count(stmt); col++)
            printf("%s%s", col == 0 ? "" : "\t", db_column_name(stmt, col));
        putchar('\n');
        while ((status = db_next(stmt, &batch)) == DB_ROW) {
            print_batch(batch);
        }
        if (status != DB_DONE) { report_error(db); db_finalize(stmt); return 0; }
    } while (db_next_result(stmt) == DB_OK);
    if (show_stats & 1) print_sort_stats(stmt);
    if (show_stats & 2) print_join_stats(stmt);
    if ((show_stats & 4) && db_column_count(stmt)) {
        db_page_scan_stats_t stats;
        db_page_scan_stats(stmt, &stats);
        fprintf(stderr, "page_ranges=%lu base_rows=%lu replacements=%lu page_reads=%lu\n",
                stats.ranges, stats.base_rows, stats.replacements, stats.page_reads);
    }
    db_finalize(stmt);
    return 1;
}

/* The script's characters, from -e's text or standard input. */
typedef struct source {
    const char *argument;
    size_t position;
} source_t;

static int next_char(source_t *in)
{
    if (in->argument != NULL)
        return in->argument[in->position] != '\0' ? (unsigned char)in->argument[in->position++] : EOF;
    return fgetc(stdin);
}

/* COPY ... FROM STDIN, as pg_dump writes it: the words outside quotes,
 * "copy" first and "from" then "stdin". *at: where "stdin" starts. */
static int copy_from_stdin(const char *sql, size_t *at)
{
    size_t i, start;
    int words, quote, from;
    char word[8];
    words = from = 0;
    quote = 0;
    for (i = 0; sql[i]; ) {
        if (quote) { if (sql[i] == quote) quote = 0; i++; continue; }
        if (sql[i] == '\'' || sql[i] == '"') { quote = sql[i++]; continue; }
        if (sql[i] == '-' && sql[i + 1] == '-') {
            while (sql[i] && sql[i] != '\n') i++;
            continue;
        }
        if (sql[i] == '/' && sql[i + 1] == '*') {
            for (i += 2; sql[i] && !(sql[i] == '*' && sql[i + 1] == '/'); i++) {}
            if (sql[i]) i += 2;
            continue;
        }
        if (!((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') || sql[i] == '_')) { i++; continue; }
        start = i;
        while ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') || sql[i] == '_' ||
               (sql[i] >= '0' && sql[i] <= '9')) i++;
        if (i - start < sizeof(word)) {
            size_t k;
            for (k = 0; k < i - start; k++) word[k] = (char)(sql[start + k] | 32);
            word[k] = '\0';
        } else word[0] = '\0';
        if (!words && strcmp(word, "copy")) return 0;
        words++;
        if (from && !strcmp(word, "stdin")) { *at = start; return 1; }
        from = !strcmp(word, "from");
    }
    return 0;
}

/* The lines after COPY ... FROM STDIN up to "\." (or the end) into a
 * temporary file; the statement then reads that file. */
static int run_copy_data(db_t *db, source_t *in, const char *sql, size_t at, int show_stats,
                         query_timeout_t *timeout)
{
    char path[] = "/tmp/dsadb-copy-XXXXXX";
    char *statement, line[4];
    FILE *data;
    int fd, ch, ok;
    size_t n, length;
    fd = mkstemp(path);
    if (fd < 0) { fputs("cannot make a temporary file for COPY data\n", stderr); return 0; }
    data = fdopen(fd, "wb");
    if (!data) { close(fd); unlink(path); fputs("cannot write COPY data\n", stderr); return 0; }
    /* The rest of the COPY statement's line is not data. */
    do ch = next_char(in); while (ch != EOF && ch != '\n');
    ok = 1;
    n = 0;
    while (ok && ch != EOF) {
        ch = next_char(in);
        if (ch == EOF) break;
        if (n < sizeof(line)) line[n] = (char)ch;
        n++;
        if (ch == '\n') {
            if ((n == 3 && line[0] == '\\' && line[1] == '.') ||
                (n == 4 && line[0] == '\\' && line[1] == '.' && line[2] == '\r')) break;
            if (n <= sizeof(line) ? fwrite(line, 1, n, data) != n : fputc('\n', data) == EOF) ok = 0;
            n = 0;
            continue;
        }
        if (n == sizeof(line) && fwrite(line, 1, n, data) != n) ok = 0;
        if (n > sizeof(line) && fputc(ch, data) == EOF) ok = 0;
    }
    if (ok && n && n <= sizeof(line) && !(n == 2 && line[0] == '\\' && line[1] == '.') &&
        fwrite(line, 1, n, data) != n) ok = 0;
    if (fclose(data) != 0) ok = 0;
    if (!ok) { unlink(path); fputs("cannot write COPY data\n", stderr); return 0; }
    length = strlen(sql);
    statement = (char *)malloc(length + sizeof(path) + 4);
    if (!statement) { unlink(path); fputs("cannot allocate the COPY statement\n", stderr); return 0; }
    memcpy(statement, sql, at);
    sprintf(statement + at, "'%s'%s", path, sql + at + 5);
    ok = run_statement(db, statement, show_stats, timeout);
    free(statement);
    unlink(path);
    return ok;
}

/* MySQL's DELIMITER command at the start of a statement: "delimiter",
 * white space, then the new terminator up to the end of the line. 1 when
 * buffer[0 .. used - 1] holds the word and white space so far. */
static int delimiter_command(const char *buffer, size_t used)
{
    static const char word[] = "delimiter";
    size_t i, k;
    for (i = 0; i < used && (buffer[i] == ' ' || buffer[i] == '\t' || buffer[i] == '\r' || buffer[i] == '\n'); i++) {}
    for (k = 0; k < 9 && i < used; k++, i++)
        if (buffer[i] != word[k] && buffer[i] != word[k] - 32) return 0;
    if (k < 9 || i >= used || (buffer[i] != ' ' && buffer[i] != '\t')) return 0;
    return 1;
}

/* The terminator a DELIMITER line names: its first word. 0 when none. */
static int read_delimiter(const char *buffer, size_t used, char *out, size_t size)
{
    size_t i, n;
    for (i = 0; i < used && (buffer[i] == ' ' || buffer[i] == '\t' || buffer[i] == '\r' || buffer[i] == '\n'); i++) {}
    i += 9;
    while (i < used && (buffer[i] == ' ' || buffer[i] == '\t')) i++;
    for (n = 0; i < used && n + 1 < size && buffer[i] != ' ' && buffer[i] != '\t' && buffer[i] != '\r' &&
                buffer[i] != '\n'; i++)
        out[n++] = buffer[i];
    out[n] = '\0';
    return n != 0;
}

static int run_script(db_t *db, const char *argument, int show_stats, query_timeout_t *timeout)
{
    source_t in;
    script_block_t block;
    char *buffer, *grown;
    char delimiter[16];
    size_t used, capacity, delimiter_length;
    int command;
    size_t position;
    int ch;
    int previous;
    int quote;
    int comment;
    int meaningful;
    int before;
    int previous_meaningful;
    int ok;
    int escaped;
    int opened;
    unsigned long depth;
    capacity = 65536;
    buffer = (char *)malloc(capacity + 1);
    if (buffer == NULL) { fputs("cannot allocate input buffer\n", stderr); return 0; }
    strcpy(delimiter, ";");
    delimiter_length = 1;
    command = 0;
    used = position = 0;
    quote = comment = meaningful = previous = escaped = opened = 0;
    previous_meaningful = 0;
    depth = 0;
    ok = 1;
    memset(&block, 0, sizeof(block));
    in.argument = argument;
    in.position = 0;
    (void)position;
    for (;;) {
        ch = next_char(&in);
        if (ch == EOF) break;
        if (ch == '\\' && !quote && !comment && !command && !meaningful) {
            /* A psql meta-command (\connect, \restrict, \set ...) where a
             * statement would start: its line is not SQL. */
            do ch = next_char(&in); while (ch != EOF && ch != '\n');
            used = 0;
            previous = '\n';
            continue;
        }
        if (ch == 0) { fputs("NUL byte in SQL input\n", stderr); ok = 0; break; }
        if (used == INPUT_LIMIT) { fputs("SQL statement too long\n", stderr); ok = 0; break; }
        if (used == capacity) {
            capacity = capacity * 2 > INPUT_LIMIT ? INPUT_LIMIT : capacity * 2;
            grown = (char *)realloc(buffer, capacity + 1);
            if (grown == NULL) { fputs("cannot allocate input buffer\n", stderr); ok = 0; break; }
            buffer = grown;
        }
        buffer[used++] = (char)ch;
        before = meaningful;
        if (command) {
            /* DELIMITER x: the rest of the line names the terminator. */
            if (ch == '\n') {
                if (!read_delimiter(buffer, used, delimiter, sizeof(delimiter))) {
                    fputs("DELIMITER needs a terminator\n", stderr); ok = 0; break;
                }
                delimiter_length = strlen(delimiter);
                used = 0; meaningful = 0; command = 0;
                memset(&block, 0, sizeof(block));
            }
            previous = ch;
            continue;
        }
        if (comment == 1) { if (ch == '\n') comment = 0; }
        else if (comment == 2) {
            /* Bracketed comments nest. MySQL's executable comment, slash
             * star bang, holds SQL: the statement has content. */
            if (opened && ch == '!' && depth == 1) meaningful = 1;
            opened = 0;
            if (previous == '/' && ch == '*') { depth++; ch = 0; }
            else if (previous == '*' && ch == '/' && !--depth) { comment = 0; ch = 0; }
            else if (previous == '*' && ch == '/') ch = 0;
        }
        else if (quote != 0) {
            /* After SET sql_mode (MySQL) a backslash escapes the next
             * character of a string. */
            if (escaped) escaped = 0;
            else if (ch == '\\' && quote != '`' && (db_string_escapes(db) & 1)) escaped = 1;
            else if (ch == quote) quote = 0;
        }
        else if (previous == '-' && ch == '-') { comment = 1; meaningful = previous_meaningful; }
        else if (previous == '/' && ch == '*') {
            comment = 2; depth = 1; meaningful = previous_meaningful; ch = 0; opened = 1;
        }
        else if ((ch == ' ' || ch == '\t') && delimiter_command(buffer, used)) command = 1;
        else if (ch == '\'' || ch == '"' || ch == '`') { quote = ch; meaningful = 1; script_block_word(&block); }
        else if (delimiter_length != 1 || delimiter[0] != ';' ?
                 used >= delimiter_length && !memcmp(buffer + used - delimiter_length, delimiter, delimiter_length) :
                 ch == ';' && !script_block_open(&block)) {
            /* The terminator ends the statement; ";" not inside a block. */
            size_t at;
            buffer[used - delimiter_length] = '\0';
            if (meaningful && copy_from_stdin(buffer, &at)) {
                if (!run_copy_data(db, &in, buffer, at, show_stats, timeout)) { ok = 0; break; }
            } else if (meaningful && !run_statement(db, buffer, show_stats, timeout)) { ok = 0; break; }
            used = 0; meaningful = 0;
            memset(&block, 0, sizeof(block));
        } else {
            script_block_char(&block, ch);
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\f') meaningful = 1;
        }
        previous = ch;
        previous_meaningful = before;
    }
    if (ok && argument == NULL && ferror(stdin)) { fputs("input error\n", stderr); ok = 0; }
    if (ok && command) {
        if (read_delimiter(buffer, used, delimiter, sizeof(delimiter))) used = 0;
        else { fputs("DELIMITER needs a terminator\n", stderr); ok = 0; }
    }
    if (ok && used != 0 && (meaningful || quote || comment == 2)) {
        buffer[used] = '\0'; ok = run_statement(db, buffer, show_stats, timeout);
    }
    free(buffer);
    return ok;
}

static int parse_bytes(const char *text, size_t *out)
{
    size_t value, digit;
    value = 0;
    if (!*text) return 0;
    while (*text) {
        if (*text < '0' || *text > '9') return 0;
        digit = (size_t)(*text++ - '0');
        if (value > ((size_t)-1 - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    *out = value;
    return 1;
}

/* Bytes with an optional unit, as PostgreSQL reads memory settings: kB,
 * MB, GB or TB (1024-based; the B and the case optional). */
static int parse_size(const char *text, size_t *out)
{
    char digits[32];
    size_t n, value, unit;
    for (n = 0; text[n] >= '0' && text[n] <= '9' && n < sizeof(digits) - 1; n++) digits[n] = text[n];
    digits[n] = '\0';
    if (!n || !parse_bytes(digits, &value)) return 0;
    text += n;
    unit = 1;
    if (*text == 'k' || *text == 'K') unit = 1024;
    else if (*text == 'm' || *text == 'M') unit = 1024UL * 1024UL;
    else if (*text == 'g' || *text == 'G') unit = 1024UL * 1024UL * 1024UL;
    else if (*text == 't' || *text == 'T') unit = (size_t)1024UL * 1024UL * 1024UL * 1024UL;
    else if (*text) return 0;
    if (*text) text++;
    if (*text == 'b' || *text == 'B') text++;
    if (*text || value > (size_t)-1 / unit) return 0;
    *out = value * unit;
    return 1;
}

/* ---- replicas, base backups, recovery ------------------------------------ */

/* No database in directory yet: missing, empty, or a base backup that did
 * not finish (its files are removed). */
static int store_absent(const char *directory)
{
    static const char *const members[] = {
        "dsadb.pages", "dsadb.wal", "dsadb.identity", "dsadb.instance", "dsadb.history", "dsadb.restoring",
        "backup_label", NULL
    };
    DIR *d;
    struct dirent *e;
    char path[1100];
    int entries, restoring;
    size_t k;
    d = opendir(directory);
    if (!d) return errno == ENOENT;
    entries = restoring = 0;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        entries++;
        if (!strcmp(e->d_name, "dsadb.restoring")) restoring = 1;
    }
    closedir(d);
    if (!entries) return 1;
    if (!restoring) return 0;
    fprintf(stderr, "dsadb: %s holds a base backup that did not finish: removing it\n", directory);
    for (k = 0; members[k]; k++) {
        sprintf(path, "%.1000s/%s", directory, members[k]);
        (void)unlink(path);
    }
    sprintf(path, "%.1000s/dsadb.ready", directory);
    (void)rmdir(path);
    sprintf(path, "%.1000s/dsadb.initializing", directory);
    (void)rmdir(path);
    return 1;
}

/* A base backup from a running server (pg_basebackup's way) into
 * directory: its pages, its identity, a backup_label. incremental: a base
 * backup there already is refreshed, the server sending only the pages
 * from its label's last on when neither store was rewritten since. */
static int fetch_base_backup(const db_config_t *config, const char *conninfo, const char *directory, int incremental)
{
    upstream_conninfo_t ci;
    upstream_backup_t backup;
    db_backup_label_t label;
    char error[256], check[9], kept[9];
    db_t *db;
    db_status_t status;
    int refresh;
    if (!upstream_parse(conninfo, &ci, error, sizeof(error))) {
        fprintf(stderr, "dsadb: %s\n", error);
        return 0;
    }
    memset(&backup, 0, sizeof(backup));
    refresh = incremental && db_backup_label_read(directory, &label) && db_open_live_store(directory, &db) == DB_OK;
    if (refresh) {
        unsigned char head[4096];
        /* The refresh asks for the pages from the label's last on while
         * the backup is still the store the label wrote: the server
         * compares page 0 and the last page kept. */
        if (label.source[0] && label.pages > 1 && !strcmp(label.store, db_store_instance(db)) &&
            db_store_pages(db) >= label.pages && db_store_read(db, 0, head) == DB_OK) {
            sprintf(check, "%02x%02x%02x%02x", head[4092], head[4093], head[4094], head[4095]);
            if (db_store_read(db, label.pages - 2, head) == DB_OK) {
                sprintf(kept, "%02x%02x%02x%02x", head[4092], head[4093], head[4094], head[4095]);
                backup.since = label.source;
                backup.since_page = label.pages - 1;
                backup.since_check = check;
                backup.since_kept = kept;
            }
        }
        if (db_store_refresh_begin(db) != DB_OK) {
            report_error(db);
            db_close(db);
            return 0;
        }
    } else {
        status = db_open_live(config, directory, &db);
        if (status != DB_OK) {
            fprintf(stderr, "%s: cannot make %s\n", db_status_name(status), directory);
            return 0;
        }
        if (db_store_pages(db) != 0) {
            fprintf(stderr, "dsadb: %s holds a database already%s\n", directory,
                    incremental ? " (without a backup_label)" : " (--incremental refreshes a base backup)");
            db_close(db);
            return 0;
        }
    }
    if (!upstream_base_backup(&ci, db, &backup, error, sizeof(error))) {
        fprintf(stderr, "dsadb: base backup from %s:%d: %s\n", ci.host, ci.port, error);
        db_close(db);
        return 0;
    }
    if (db_adopt_identity(db, backup.identity) != DB_OK) {
        fprintf(stderr, "dsadb: %s\n", db_last_error(db)->message);
        db_close(db);
        return 0;
    }
    memset(&label, 0, sizeof(label));
    memcpy(label.identity, backup.identity, 17);
    memcpy(label.source, backup.instance, 17);
    memcpy(label.store, db_store_instance(db), 17);
    label.serial = backup.serial;
    label.pages = backup.pages;
    label.first = backup.first;
    db_close(db);
    if (!db_backup_label_write(directory, &label)) {
        fprintf(stderr, "dsadb: cannot write %s/backup_label\n", directory);
        return 0;
    }
    if (backup.first)
        fprintf(stderr, "dsadb: base backup refreshed with %lu of %lu pages at serial %lu from %s:%d into %s\n",
                backup.pages - backup.first, backup.pages, backup.serial, ci.host, ci.port, directory);
    else
        fprintf(stderr, "dsadb: base backup of %lu pages at serial %lu from %s:%d into %s\n", backup.pages,
                backup.serial, ci.host, ci.port, directory);
    return 1;
}

/* dsadb --database DIR --rewind-from CONNINFO (pg_rewind's way): a store
 * the server's history left (an old primary, after its replica was
 * promoted) cut back to the serial where it did, and put on the server's
 * history, so it follows the server as a replica (--replica-of). */
static int rewind_store(const db_config_t *config, const char *conninfo, const char *directory)
{
    upstream_conninfo_t ci;
    char error[256], identity[17], ours[17];
    static char history[4096];
    unsigned long serial, fork, at;
    db_t *db;
    db_status_t status;
    if (!upstream_parse(conninfo, &ci, error, sizeof(error))) {
        fprintf(stderr, "dsadb: %s\n", error);
        return 0;
    }
    if (!upstream_identify(&ci, identity, &serial, history, sizeof(history), error, sizeof(error))) {
        fprintf(stderr, "dsadb: %s:%d: %s\n", ci.host, ci.port, error);
        return 0;
    }
    status = db_open_live(config, directory, &db);
    if (status != DB_OK) {
        fprintf(stderr, "%s: cannot open %s\n", db_status_name(status), directory);
        return 0;
    }
    if (!db_store_pages(db)) {
        fprintf(stderr, "dsadb: %s holds no database\n", directory);
        db_close(db);
        return 0;
    }
    memcpy(ours, db_identity(db), 16);
    ours[16] = '\0';
    at = db_stream_serial(db);
    if (!strcmp(ours, identity)) {
        db_close(db);
        fprintf(stderr, "dsadb: %s is on the history of %s:%d already (%s, serial %lu)\n", directory, ci.host,
                ci.port, identity, at);
        return 1;
    }
    if (!db_history_find(history, ours, &fork)) {
        db_close(db);
        fprintf(stderr, "dsadb: the history of %s:%d (%s) did not begin from this store's (%s): make it anew from "
                "a base backup\n", ci.host, ci.port, identity, ours);
        return 0;
    }
    if (at > fork) {
        db_close(db);
        status = db_open_live_rewound(config, directory, fork, &db, error, sizeof(error));
        if (status != DB_OK) {
            fprintf(stderr, "%s: cannot rewind %s to serial %lu: %s\n", db_status_name(status), directory, fork,
                    error);
            return 0;
        }
    }
    if (db_adopt_history(db, history) != DB_OK || db_adopt_identity(db, identity) != DB_OK) {
        report_error(db);
        db_close(db);
        return 0;
    }
    if (at > fork)
        fprintf(stderr, "dsadb: %s rewound from serial %lu to %lu, where the history of %s:%d (%s) left it; "
                "it follows that server with --replica-of\n", directory, at, fork, ci.host, ci.port, identity);
    else
        fprintf(stderr, "dsadb: %s (serial %lu) put on the history of %s:%d (%s), which left it at %lu; "
                "it follows that server with --replica-of\n", directory, at, ci.host, ci.port, identity, fork);
    return db_close(db) == DB_OK;
}

static void print_memory(const db_memory_stats_t *stats)
{
    fprintf(stderr, "memory_used=%lu memory_peak=%lu memory_limit=%lu\n",
            (unsigned long)stats->used, (unsigned long)stats->peak,
            (unsigned long)stats->limit);
}

static db_status_t dump_out(void *user, const char *text, size_t size)
{
    (void)user;
    return fwrite(text, 1, size, stdout) == size ? DB_OK : DB_IO;
}

int main(int argc, char **argv)
{
    db_t *db;
    const char *argument;
    const char *load_path, *save_path, *directory;
    db_status_t status;
    size_t sort_memory;
    db_config_t config;
    query_timeout_t timeout;
    db_memory_stats_t memory;
    const char *visit_path, *visit_table;
    int memory_set, show_memory, paged, integrity, dump;
    int ok, i, sort_set, show_stats;
    const char *temp_directory;
    const char *setting[16];
    size_t settings;
    db_server_options_t serve;
    int serving;
    const char *archive_dir, *base_backup_dir, *recover_from, *target_time, *rewind_from;
    size_t target_serial;
    int target_exclusive, incremental;
    size_t max_prepared;
    db_config_init(&config);
    archive_dir = base_backup_dir = recover_from = target_time = rewind_from = NULL;
    target_serial = 0;
    target_exclusive = 0;
    incremental = 0;
    max_prepared = 0;
    settings = 0;
    db_server_options_init(&serve);
    serving = 0;
    /* A script, a dump's included, may hold the largest statements. */
    config.max_sql_bytes = INPUT_LIMIT;
    config.max_expression_nodes = 65536;
    timeout.milliseconds = 0;
    memory_set = show_memory = paged = integrity = dump = 0;
    visit_path = visit_table = NULL;
    temp_directory = NULL; show_stats = 0;
    sort_set = 0; sort_memory = 0;
    argument = load_path = save_path = directory = NULL;
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        puts("dsadb " DB_VERSION " (C89; snapshot format 1)"); return EXIT_SUCCESS;
    }
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sort-stats") == 0) { show_stats |= 1; continue; }
        if (!strcmp(argv[i], "--integrity-check")) { integrity = 1; continue; }
        if (!strcmp(argv[i], "--dump")) { dump = 1; continue; }
        if (!strcmp(argv[i], "--scan-stats")) { show_stats |= 4; continue; }
        if (strcmp(argv[i], "--join-stats") == 0) { show_stats |= 2; continue; }
        if (!strcmp(argv[i], "--paged") && !paged) { paged = 1; continue; }
        if (!strcmp(argv[i], "--memory-stats")) { show_memory = 1; continue; }
        if (!strcmp(argv[i], "--serve")) { serving = 1; continue; }
        if (!strcmp(argv[i], "--verbose")) { serve.verbose = 1; continue; }
        if (!strcmp(argv[i], "--no-tcp")) { serve.host = NULL; continue; }
        if (!strcmp(argv[i], "--no-socket")) { serve.socket_directory = NULL; continue; }
        if (!strcmp(argv[i], "--no-shapes")) { serve.shapes = 0; continue; }
        if (!strcmp(argv[i], "--require-tls")) { serve.require_tls = 1; continue; }
        if (!strcmp(argv[i], "--recovery-target-exclusive")) { target_exclusive = 1; continue; }
        if (!strcmp(argv[i], "--incremental")) { incremental = 1; continue; }
        if (i + 1 == argc) goto usage;
        if (strcmp(argv[i], "-e") == 0 && argument == NULL) argument = argv[++i];
        else if (!strcmp(argv[i], "--timeout-ms")) {
            if (!parse_bytes(argv[++i], &timeout.milliseconds)) goto usage;
        }
        else if (strcmp(argv[i], "--database") == 0 && directory == NULL) directory = argv[++i];
        else if (strcmp(argv[i], "--load") == 0 && load_path == NULL) load_path = argv[++i];
        else if (strcmp(argv[i], "--save") == 0 && save_path == NULL) save_path = argv[++i];
        else if (strcmp(argv[i], "--temp-dir") == 0 && !temp_directory) temp_directory = argv[++i];
        else if (!strcmp(argv[i], "--host")) serve.host = argv[++i];
        else if (!strcmp(argv[i], "--port")) {
            size_t port;
            if (!parse_bytes(argv[++i], &port) || port == 0 || port > 65535) goto usage;
            serve.port = (int)port;
        } else if (!strcmp(argv[i], "--socket-dir")) serve.socket_directory = argv[++i];
        else if (!strcmp(argv[i], "--tls-cert")) serve.tls_cert = argv[++i];
        else if (!strcmp(argv[i], "--tls-key")) serve.tls_key = argv[++i];
        else if (!strcmp(argv[i], "--max-connections")) {
            size_t count;
            if (!parse_bytes(argv[++i], &count) || count == 0 || count > 100000) goto usage;
            serve.max_connections = (int)count;
        } else if (!strcmp(argv[i], "--idle-transaction-timeout")) {
            size_t ms;
            if (!parse_bytes(argv[++i], &ms)) goto usage;
            serve.idle_transaction_ms = (long)ms;
        } else if (!strcmp(argv[i], "--auth") || !strcmp(argv[i], "--auth-local")) {
            int method;
            method = db_server_auth_method(argv[i + 1]);
            if (method < 0) {
                fprintf(stderr, "dsadb: unknown authentication method %s (trust, password, md5, scram-sha-256)\n",
                        argv[i + 1]);
                return 2;
            }
            if (!strcmp(argv[i], "--auth")) serve.auth = method;
            else serve.auth_local = method;
            i++;
        }
        else if (!strcmp(argv[i], "--archive")) archive_dir = serve.archive = argv[++i];
        else if (!strcmp(argv[i], "--wal-keep-size")) {
            size_t bytes;
            if (!parse_bytes(argv[++i], &bytes)) goto usage;
            serve.wal_keep_bytes = (long)bytes;
            serve.given |= DB_SERVER_GIVEN_WAL_KEEP;
        } else if (!strcmp(argv[i], "--replica-of")) {
            serve.replica_of = argv[++i];
            serve.given |= DB_SERVER_GIVEN_PRIMARY;
        }
        else if (!strcmp(argv[i], "--max-standby-streaming-delay")) {
            size_t ms;
            if (!strcmp(argv[i + 1], "-1")) serve.standby_delay_ms = -1;
            else if (!parse_bytes(argv[i + 1], &ms)) goto usage;
            else serve.standby_delay_ms = (long)ms;
            serve.given |= DB_SERVER_GIVEN_STANDBY_DELAY;
            i++;
        } else if (!strcmp(argv[i], "--wal-sender-timeout") || !strcmp(argv[i], "--wal-receiver-timeout") ||
                   !strcmp(argv[i], "--recovery-min-apply-delay")) {
            size_t ms;
            if (!parse_bytes(argv[i + 1], &ms) || ms > 2147483647UL) goto usage;
            if (!strcmp(argv[i], "--wal-sender-timeout")) {
                serve.sender_timeout_ms = (long)ms;
                serve.given |= DB_SERVER_GIVEN_SENDER_TIMEOUT;
            } else if (!strcmp(argv[i], "--wal-receiver-timeout")) {
                serve.receiver_timeout_ms = (long)ms;
                serve.given |= DB_SERVER_GIVEN_RECEIVER_TIMEOUT;
            } else {
                serve.apply_delay_ms = (long)ms;
                serve.given |= DB_SERVER_GIVEN_APPLY_DELAY;
            }
            i++;
        } else if (!strcmp(argv[i], "--synchronous-standby-names")) {
            serve.synchronous_standby_names = argv[++i];
            serve.given |= DB_SERVER_GIVEN_SYNC_NAMES;
        } else if (!strcmp(argv[i], "--base-backup")) base_backup_dir = argv[++i];
        else if (!strcmp(argv[i], "--recover-from")) recover_from = argv[++i];
        else if (!strcmp(argv[i], "--rewind-from")) rewind_from = argv[++i];
        else if (!strcmp(argv[i], "--max-prepared-transactions")) {
            if (!parse_bytes(argv[++i], &max_prepared) || max_prepared > 1000000) goto usage;
        }
        else if (!strcmp(argv[i], "--recovery-target-time")) target_time = argv[++i];
        else if (!strcmp(argv[i], "--recovery-target-serial")) {
            if (!parse_bytes(argv[++i], &target_serial) || !target_serial) goto usage;
        }
        else if (!strcmp(argv[i], "--set") && settings < sizeof(setting) / sizeof(setting[0]) &&
                 strchr(argv[i + 1], '=')) setting[settings++] = argv[++i];
        else if (strcmp(argv[i], "--sort-memory") == 0 && !sort_set) {
            if (!parse_bytes(argv[++i], &sort_memory)) goto usage;
            sort_set = 1;
        } else if (!strcmp(argv[i], "--memory-limit") && !memory_set) {
            if (!parse_size(argv[++i], &config.memory_limit) || !config.memory_limit) goto usage;
            memory_set = 1;
        } else if (!strcmp(argv[i], "--buffer-pool") && !config.buffer_pool_size) {
            if (!parse_size(argv[++i], &config.buffer_pool_size) || !config.buffer_pool_size) goto usage;
        } else if (!strcmp(argv[i], "--list-snapshot") && !visit_path) {
            visit_path = argv[++i];
        } else if (!strcmp(argv[i], "--scan-snapshot") && !visit_path && i + 2 < argc) {
            visit_path = argv[++i];
            visit_table = argv[++i];
        } else goto usage;
    }
    if (visit_path) {
        if (timeout.milliseconds || integrity || dump || paged || argument || directory || load_path || save_path || sort_set || temp_directory || show_stats || settings)
            goto usage;
        if (!visit_table) puts("table\tcolumns\trows");
        status = db_visit_snapshot_stats(&config, visit_path, visit_table,
                    snapshot_header, visit_table ? snapshot_row : NULL,
                    visit_table ? (void *)&memory : NULL, &memory);
        if (show_memory && memory.limit) print_memory(&memory);
        if (status == DB_OK && fflush(stdout) == EOF) status = DB_IO;
        if (status != DB_OK) fprintf(stderr, "%s: snapshot scan failed for %s\n",
                                     db_status_name(status), visit_path);
        return status == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (base_backup_dir) {
        /* --base-backup DIR: from a running server (--replica-of CONNINFO),
         * or from a database not in use (--database SRC). */
        if (serve.replica_of && !directory && !serving && !load_path)
            return fetch_base_backup(&config, serve.replica_of, base_backup_dir, incremental) ? EXIT_SUCCESS :
                   EXIT_FAILURE;
        if (!directory || serve.replica_of || serving || load_path) goto usage;
        status = db_open_live(&config, directory, &db);
        if (status != DB_OK) {
            fprintf(stderr, "%s: cannot open %s\n", db_status_name(status), directory);
            return EXIT_FAILURE;
        }
        {
            unsigned long first;
            first = 0;
            if ((incremental ? db_backup_refresh(db, base_backup_dir, &first) : db_backup(db, base_backup_dir)) !=
                DB_OK) {
                report_error(db);
                db_close(db);
                return EXIT_FAILURE;
            }
            if (first)
                fprintf(stderr, "dsadb: base backup refreshed with %lu of %lu pages at serial %lu into %s\n",
                        db_store_pages(db) - first, db_store_pages(db), db_stream_serial(db), base_backup_dir);
            else
                fprintf(stderr, "dsadb: base backup of %lu pages at serial %lu into %s\n", db_store_pages(db),
                        db_stream_serial(db), base_backup_dir);
        }
        return db_close(db) == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (rewind_from) {
        /* --database DIR --rewind-from CONNINFO: an old primary cut back
         * to where the server's history left it. */
        if (!directory || serving || load_path || paged || recover_from || serve.replica_of) goto usage;
        return rewind_store(&config, rewind_from, directory) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (serve.replica_of) {
        /* A replica: a new one starts from its primary's base backup. */
        if (!serving || !directory || load_path || paged) goto usage;
        if (store_absent(directory) && !fetch_base_backup(&config, serve.replica_of, directory, 0)) return EXIT_FAILURE;
    }
    if ((recover_from || target_time || target_serial || target_exclusive) && (!directory || !recover_from))
        goto usage;
    if (serving && !memory_set) {
        /* A server's database may use half the machine's memory. */
        long pages, size;
        pages = sysconf(_SC_PHYS_PAGES);
        size = sysconf(_SC_PAGE_SIZE);
        if (pages > 0 && size > 0) {
            size_t half;
            half = (size_t)pages / 2 * (size_t)size;
            if (half > config.memory_limit) config.memory_limit = half;
        }
    }
    if (paged) {
        if ((!directory && !load_path) || (directory && load_path) || save_path) goto usage;
        status = directory ? db_open_live_reader(&config, directory, &db) :
                             db_open_snapshot_reader(&config, load_path, &db);
    } else if (directory != NULL)
        status = load_path ? db_seed_live(&config, directory, load_path, &db) : db_open_live(&config, directory, &db);
    else status = load_path ? db_open_snapshot(&config, load_path, &db) : db_open(&config, &db);
    if (status != DB_OK) {
        fprintf(stderr, "%s: cannot open %s\n", db_status_name(status),
                directory ? directory : (load_path ? load_path : "database"));
        return EXIT_FAILURE;
    }
    db_set_max_prepared_transactions(db, (long)max_prepared);
    if (recover_from) {
        /* Point-in-time recovery: the archive's records applied to the
         * backup in --database, up to the target. */
        unsigned long applied;
        char before[17];
        sprintf(before, "%.16s", db_identity(db));
        if (db_recover(db, recover_from, target_time, (unsigned long)target_serial, !target_exclusive, &applied) !=
            DB_OK) {
            report_error(db);
            db_close(db);
            return EXIT_FAILURE;
        }
        fprintf(stderr, "dsadb: recovered %lu records from %s: the database is at serial %lu\n", applied, recover_from,
                db_stream_serial(db));
        if (strcmp(before, db_identity(db)))
            fprintf(stderr, "dsadb: the archive goes on past the target: a new history (identity %s) begins here; "
                    "archive it to another directory\n", db_identity(db));
        if (!serving && !argument) return db_close(db) == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (archive_dir && !serving && db_set_archive(db, archive_dir) != DB_OK) {
        report_error(db);
        db_close(db);
        return EXIT_FAILURE;
    }
    if (sort_set) db_set_sort_memory(db, sort_memory);
    if (temp_directory && db_set_temp_directory(db, temp_directory) != DB_OK) {
        report_error(db); db_close(db); return EXIT_FAILURE;
    }
    /* A server counts its statements (pg_stat_statements) unless --set says not to. */
    if (serving) (void)db_set_setting(db, "track_statements", "on");
    /* --set name=value: an engine setting, as SET name = value. */
    for (i = 0; i < (int)settings; i++) {
        char name[64];
        size_t length;
        length = (size_t)(strchr(setting[i], '=') - setting[i]);
        if (length >= sizeof(name)) length = sizeof(name) - 1;
        memcpy(name, setting[i], length);
        name[length] = '\0';
        if (db_set_setting(db, name, setting[i] + length + 1) != DB_OK) {
            report_error(db); db_close(db); return EXIT_FAILURE;
        }
    }
    if (serving) {
        /* --serve: PostgreSQL's protocol until SIGINT or SIGTERM. */
        int failed;
        if (argument || dump || integrity || save_path || paged) { db_close(db); goto usage; }
        serve.directory = directory;
        failed = db_serve(db, &serve);
        status = db_close(db);
        if (status != DB_OK) fprintf(stderr, "%s: closing the database\n", db_status_name(status));
        return failed || status != DB_OK ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    if (timeout.milliseconds) db_set_progress_handler(db, 128, timeout_elapsed, &timeout);
    /* --dump and --integrity-check alone read no script. */
    ok = (integrity || dump) && !argument && (dump || isatty(STDIN_FILENO)) ? 1 :
         run_script(db, argument, show_stats, &timeout);
    db_set_progress_handler(db, 0, NULL, NULL);
    if (ok && db_in_transaction(db)) {
        fputs("uncommitted transaction at end of script; rolled back\n", stderr); ok = 0;
    }
    if (ok && integrity) {
        if (db_integrity_check(db) != DB_OK) { report_error(db); ok = 0; }
        else puts("integrity_check: ok");
    }
    if (ok && save_path && db_save_snapshot(db, save_path) != DB_OK) {
        report_error(db); ok = 0;
    }
    if (ok && dump && db_dump(db, dump_out, NULL) != DB_OK) {
        report_error(db); ok = 0;
    }
    if (show_memory) { db_memory_stats(db, &memory); print_memory(&memory); }
    if (fflush(stdout) == EOF) { fputs("output error\n", stderr); ok = 0; }
    db_close(db);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
usage:
    fputs("usage: dsadb [--timeout-ms MS] [--memory-limit BYTES] [--memory-stats] [--integrity-check] [--dump] [--paged] [--database DIR] [--load FILE] [--save FILE] [--sort-memory BYTES] [--temp-dir DIR] [--set NAME=VALUE]...\n", stderr);
    fputs("             [--sort-stats] [--join-stats] [--scan-stats] [-e 'SQL; ...']\n", stderr);
    fputs("       dsadb [--database DIR | --load FILE] [--set NAME=VALUE]... --serve [--host ADDR] [--port N] [--socket-dir DIR] [--no-tcp] [--no-socket] [--max-connections N] [--idle-transaction-timeout MS] [--auth METHOD] [--auth-local METHOD] [--tls-cert FILE --tls-key FILE [--require-tls]] [--no-shapes] [--verbose]\n", stderr);
    fputs("       dsadb ... --serve [--archive DIR] [--wal-keep-size BYTES] [--wal-sender-timeout MS] [--synchronous-standby-names NAMES]\n", stderr);
    fputs("             [--replica-of CONNINFO [--max-standby-streaming-delay MS] [--wal-receiver-timeout MS] [--recovery-min-apply-delay MS]]\n", stderr);
    fputs("       dsadb --base-backup DIR (--replica-of CONNINFO | --database SRC) [--incremental]\n", stderr);
    fputs("       dsadb --database DIR --rewind-from CONNINFO\n", stderr);
    fputs("       dsadb ... [--max-prepared-transactions N]   (two-phase commit: PREPARE TRANSACTION)\n", stderr);
    fputs("       dsadb ... [--buffer-pool BYTES]   (rows past memory leave for a heap file this pool caches)\n", stderr);
    fputs("       dsadb --database DIR --recover-from ARCHIVE [--recovery-target-time TIME | --recovery-target-serial N] [--recovery-target-exclusive] [--serve ...]\n", stderr);
    fputs("       dsadb [--memory-limit BYTES] [--memory-stats] (--list-snapshot FILE | --scan-snapshot FILE TABLE) | --version\n", stderr);
    return EXIT_FAILURE;
}
