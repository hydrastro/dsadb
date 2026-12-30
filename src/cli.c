#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include "dump_file.h"
#include "script.h"
#include "pgtext.h"
#include "server.h"
#include "shell.h"
#include "upstream.h"
#include "failover.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* A statement may be as long as the engine takes (1 MiB, a dump's rows
 * included); the buffer grows to it. */
#define INPUT_LIMIT 1048576UL

static void report_error(db_t *db)
{
    const db_error_t *error;
    const char *detail;
    error = db_last_error(db);
    fprintf(stderr, "%s %s at byte %lu: %s\n", db_status_name(error->code),
            error->sqlstate[0] ? error->sqlstate : "XX000", (unsigned long)error->offset, error->message);
    /* psql's second line. */
    detail = db_last_error_field(db, 'D');
    if (detail) fprintf(stderr, "DETAIL:  %s\n", detail);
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
            else if (vector->type == DB_RECORD) {
                /* A composite value as PostgreSQL writes it, (1,x). */
                db_text_t text;
                char *bytes;
                text.size = db_record_pg_text(&vector->texts[row], NULL, 0);
                bytes = (char *)malloc(text.size + 1);
                if (bytes) {
                    text.size = db_record_pg_text(&vector->texts[row], bytes, text.size);
                    text.data = bytes;
                    print_text(&text);
                    free(bytes);
                }
            } else if (vector->type == DB_JSONB) {
                /* A document as JSON text. */
                db_text_t text;
                char *bytes;
                text.size = db_jsonb_view_text(&vector->texts[row], NULL, 0);
                bytes = (char *)malloc(text.size + 1);
                if (bytes) {
                    text.size = db_jsonb_view_text(&vector->texts[row], bytes, text.size + 1);
                    text.data = bytes;
                    print_text(&text);
                    free(bytes);
                }
            }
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
    if ((show_stats & 4) && (db_column_count(stmt) || (db_paged_write_stats(db, NULL) && db_changes(stmt)))) {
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
    char *path;
    char *statement, line[4];
    FILE *data;
    int fd, ch, ok;
    size_t n;
    fd = pgtext_temp_file(&path, 0);
    if (fd < 0) { fputs("cannot make a temporary file for COPY data\n", stderr); return 0; }
    data = fdopen(fd, "wb");
    if (!data) { close(fd); pgtext_remove_temp(&path); fputs("cannot write COPY data\n", stderr); return 0; }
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
    if (!ok) { pgtext_remove_temp(&path); fputs("cannot write COPY data\n", stderr); return 0; }
    statement = pgtext_copy_statement(sql, at, 1, path);
    if (!statement) { pgtext_remove_temp(&path); fputs("cannot allocate the COPY statement\n", stderr); return 0; }
    ok = run_statement(db, statement, show_stats, timeout);
    free(statement);
    pgtext_remove_temp(&path);
    return ok;
}

static int run_script(db_t *db, const char *argument, int show_stats, query_timeout_t *timeout)
{
    source_t in;
    script_scan_t scan;
    char *buffer, *grown;
    size_t used, capacity;
    int ch, ok, event;
    capacity = 65536;
    buffer = (char *)malloc(capacity + 1);
    if (buffer == NULL) { fputs("cannot allocate input buffer\n", stderr); return 0; }
    script_scan_init(&scan);
    used = 0;
    ok = 1;
    in.argument = argument;
    in.position = 0;
    for (;;) {
        ch = next_char(&in);
        if (ch == EOF) break;
        if (ch == '\\' && !scan.quote && !scan.comment && !scan.command && !scan.meaningful) {
            /* A psql meta-command (\connect, \restrict, \set ...) where a
             * statement would start: its line is not SQL. */
            do ch = next_char(&in); while (ch != EOF && ch != '\n');
            used = 0;
            scan.previous = '\n';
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
        event = script_scan_char(&scan, buffer, used, db_string_escapes(db) & 1);
        if (event == SCRIPT_DELIMITER) {
            if (!script_scan_delimiter(&scan, buffer, used)) {
                fputs("DELIMITER needs a terminator\n", stderr); ok = 0; break;
            }
            used = 0;
        } else if (event == SCRIPT_STATEMENT) {
            size_t at;
            buffer[used - scan.delimiter_length] = '\0';
            if (scan.meaningful && copy_from_stdin(buffer, &at)) {
                if (!run_copy_data(db, &in, buffer, at, show_stats, timeout)) { ok = 0; break; }
            } else if (scan.meaningful && !run_statement(db, buffer, show_stats, timeout)) { ok = 0; break; }
            used = 0;
            script_scan_next(&scan);
        }
    }
    if (ok && argument == NULL && ferror(stdin)) { fputs("input error\n", stderr); ok = 0; }
    if (ok && scan.command) {
        if (script_scan_delimiter(&scan, buffer, used)) used = 0;
        else { fputs("DELIMITER needs a terminator\n", stderr); ok = 0; }
    }
    if (ok && used != 0 && script_scan_pending(&scan)) {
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

/* ---- encrypted databases ------------------------------------------------- */

/* Why an open failed, with the key's part in it. */
static void open_error(db_status_t status, const char *what, int key_given)
{
    fprintf(stderr, "%s: cannot open %s\n", db_status_name(status), what);
    if (status == DB_DENIED)
        fputs(key_given ? "dsadb: the key does not open this encrypted database\n" :
                          "dsadb: the database is encrypted: give its key with --key-file FILE\n", stderr);
}

/* A key file's bytes, one final newline (or CR LF) dropped: 1, or 0 for
 * an unreadable, empty or larger than 64 kB file. *out is the caller's. */
static int read_key_file(const char *path, unsigned char **out, size_t *size)
{
    FILE *f;
    unsigned char *bytes;
    size_t n;
    f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "dsadb: cannot read the key file %s\n", path);
        return 0;
    }
    bytes = (unsigned char *)malloc(65537);
    n = bytes ? fread(bytes, 1, 65537, f) : 0;
    (void)fclose(f);
    if (n && bytes[n - 1] == '\n') n--;
    if (n && bytes[n - 1] == '\r') n--;
    if (!bytes || !n || n > 65536) {
        fprintf(stderr, "dsadb: the key file %s is empty or larger than 64 kB\n", path);
        free(bytes);
        return 0;
    }
    *out = bytes;
    *size = n;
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
    refresh = incremental && db_backup_label_read(directory, &label) &&
              db_open_live_store_keyed(config, directory, &db) == DB_OK;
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

/* What dsadb takes. */
static void usage(FILE *out)
{
    static const char *const text[] = {
        "dsadb: an embedded SQL database, its shell, and a server for PostgreSQL's protocol.\n\n",
        "usage:\n",
        "  dsadb [DIR] [OPTION]...          the shell on the database in DIR (in memory without one)\n",
        "  dsadb URL | -h HOST [-p PORT] [-U USER] [-d DBNAME]\n",
        "                                   the shell, connected to a server (dsadb's or PostgreSQL's)\n",
        "  dsadb [DIR] -e 'SQL; ...'        statements run, tab-separated output (also from stdin)\n",
        "  dsadb [DIR] --serve [OPTION]...  PostgreSQL's protocol for the database\n",
        "\nThe shell (psql's options; a terminal on stdin starts it alone):\n",
        "  -c COMMAND        run SQL or a \\command, then quit (repeatable)\n",
        "  -f FILE           run the commands in FILE, then quit (repeatable; - for stdin)\n",
        "  -v NAME=VALUE     set a variable, as \\set does\n",
        "  -A, -t, -x, --csv unaligned, rows only, expanded, CSV output\n",
        "  -F SEP, -P N=V    the field separator; a printing option, as \\pset does\n",
        "  -1                -c and -f in one transaction\n",
        "  -q, -X            quiet; no ~/.dsadbrc\n",
        "  -W, -w            ask for a password first; never ask\n",
        "  --shell           the shell even when stdin is no terminal\n",
        "  URL               postgresql://[user[:password]@][host][:port][/dbname][?sslmode=...],\n",
        "                    or key=value pairs (host=... port=... user=... dbname=...)\n",
        "\nThe database:\n",
        "  --database DIR    a live database in DIR (as DIR alone)\n",
        "  --load FILE       start from a snapshot; --save FILE writes one at the end\n",
        "  --save-indexed FILE  write a snapshot with an embedded primary key index\n",
        "  --paged           read only, pages read as needed (with --database or --load)\n",
        "  --paged-write     write to an indexed live database as pages are needed\n",
        "     --write-memory BYTES  --write-spill-limit BYTES\n",
        "  --vacuum-indexed  compact a live database and build an index after SQL\n",
        "  --rebuild-live-index  rebuild a closed database's index from a compacted base\n",
        "  --compact-paged   compact a closed live database and build a new index\n",
        "                    both offline builds accept --set paged_secondary=on|entries|off\n",
        "  --memory-limit BYTES  --buffer-pool BYTES  --sort-memory BYTES  --temp-dir DIR\n",
        "  --set NAME=VALUE  an engine setting, as SET does it\n",
        "  --timeout-ms MS   each statement's time limit\n",
        "  --dump            the database as SQL on stdout\n",
        "  --dump-to FILE    publish a complete SQL dump at a new file\n",
        "  --integrity-check\n",
        "  --key-file FILE   the key (any bytes; one final newline ignored) of an encrypted\n",
        "                    database: a new one made with it is encrypted, an existing one needs it\n",
        "  --key-iterations N  PBKDF2 rounds for a key a store is made or rekeyed with (256000)\n",
        "  --new-key-file FILE  give an encrypted database (--database DIR --key-file OLD) a new key\n",
        "  --page-compression lz4|off  a new live database's data file compressed (or not)\n",
        "  --memory-stats  --sort-stats  --join-stats  --scan-stats\n",
        "\nThe server (--serve):\n",
        "  --host ADDR --port N --socket-dir DIR --no-tcp --no-socket --max-connections N\n",
        "  --cql-port N      Cassandra's native protocol (v4) for CQL on port N too (9042, say)\n",
        "  --mongo-port N    MongoDB's wire protocol for the Document API on port N too (27017, say)\n",
        "  --redis-port N    Redis's protocol (RESP) for keys in tables on port N too (6379, say)\n",
        "  --redis-appendfsync always|everysec|no  whether a Redis write waits for its sync (always)\n",
        "  --auth METHOD --auth-local METHOD    trust, password, md5, scram-sha-256\n",
        "  --tls-cert FILE --tls-key FILE [--require-tls]\n",
        "  --idle-transaction-timeout MS  --max-prepared-transactions N  --no-shapes  --verbose\n",
        "  --io-threads N|auto  sockets read and written on N threads beside the engine's\n",
        "                    (auto: one per core but one; 0, the default: none)\n",
        "  --io-min-ready N  ready connections a round shares with them at the least (2 per thread)\n",
        "  --io-spin N       times a thread looks for work before it sleeps (10000; 0: sleeps at once)\n",
        "  --engine-threads N|auto  reads answered by N copies of the database on their own threads\n",
        "                    (a live --database; each copy takes the memory the database does;\n",
        "                    auto: one per core but the server's and the I/O threads'; 0, the default: none)\n",
        "  --engine-min-us N  statements quicker than N microseconds there run on the server's own engine\n",
        "                    (measured as they run; 50 by default; 0: every statement that can go goes)\n",
        "  --engine-writes on|off  writes too run on the copies, the server applying the rows they\n",
        "                    changed (on by default)\n",
        "  --sync-thread on|off  the log's sync on a thread of its own, the server going on meanwhile\n",
        "  --write-behind on|off  a round's commits share one write of the log's last page (on)\n",
        "                    (on by default)\n",
        "\nReplication and recovery:\n",
        "  --serve --archive DIR [--wal-keep-size BYTES] [--wal-sender-timeout MS]\n",
        "          [--synchronous-standby-names NAMES]\n",
        "  --serve --replica-of CONNINFO [--max-standby-streaming-delay MS] [--wal-receiver-timeout MS]\n",
        "          [--recovery-min-apply-delay MS]\n",
        "  --serve --name NAME --member NAME=CONNINFO ... [--failover-timeout MS]\n",
        "          automatic failover between three members or more, each listed with how\n",
        "          the others reach it; the first one started without --replica-of leads\n",
        "  --base-backup DIR (--replica-of CONNINFO | --database SRC) [--incremental]\n",
        "          [--backup-key-file FILE | --backup-plain]   the copy under its own key, or plain\n",
        "          [--backup-compression lz4|off]              the copy's pages compressed, or not\n",
        "  --database DIR --rewind-from CONNINFO\n",
        "  --database DIR --recover-from ARCHIVE [--recovery-target-time TIME |\n",
        "          --recovery-target-serial N] [--recovery-target-exclusive] [--serve ...]\n",
        "          [--archive-key-file FILE]   the archiving store's key, for an archive it sealed\n",
        "\nSnapshots:\n",
        "  --list-snapshot FILE    --scan-snapshot FILE TABLE    (with --memory-limit, --memory-stats)\n",
        "\n  --version, --help\n"
    };
    size_t i;
    for (i = 0; i < sizeof(text) / sizeof(text[0]); i++) fputs(text[i], out);
}

int main(int argc, char **argv)
{
    db_t *db;
    const char *argument;
    const char *load_path, *save_path, *directory, *dump_path;
    db_status_t status;
    size_t sort_memory, write_memory, spill_limit;
    db_config_t config;
    query_timeout_t timeout;
    db_memory_stats_t memory;
    const char *visit_path, *visit_table;
    int memory_set, show_memory, paged, integrity, dump, indexed, vacuum_indexed, rebuild_index;
    int ok, i, sort_set, show_stats, write_set, spill_set;
    const char *temp_directory;
    const char *setting[16];
    size_t settings;
    db_server_options_t serve;
    int serving;
    const char *archive_dir, *base_backup_dir, *recover_from, *target_time, *rewind_from;
    const char *key_file, *new_key_file, *backup_key_file, *archive_key_file;
    unsigned char *key, *new_key, *backup_key, *archive_key;
    size_t key_size, new_key_size, backup_key_size, archive_key_size;
    int backup_plain, backup_compression;
    size_t target_serial;
    int target_exclusive, incremental;
    size_t max_prepared;
    /* The shell: psql's options, and a database or a server's address. */
    shell_options_t shell;
    const char *commands[16], *files[16], *variables[32], *psets[32], *positional;
    char separator[32];
    int shell_wanted, shell_status;
    db_config_init(&config);
    memset(&shell, 0, sizeof(shell));
    shell.commands = commands;
    shell.files = files;
    shell.variables = variables;
    shell.psets = psets;
    positional = NULL;
    shell_wanted = 0;
    shell_status = 0;
    archive_dir = base_backup_dir = recover_from = target_time = rewind_from = NULL;
    key_file = new_key_file = backup_key_file = archive_key_file = NULL;
    key = new_key = backup_key = archive_key = NULL;
    key_size = new_key_size = backup_key_size = archive_key_size = 0;
    backup_plain = 0;
    backup_compression = -1;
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
    write_set = 0; write_memory = 0;
    spill_set = 0; spill_limit = 0;
    indexed = vacuum_indexed = rebuild_index = 0;
    argument = load_path = save_path = directory = dump_path = NULL;
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        printf("dsadb %s (C89; snapshot format 1)\n", db_version()); return EXIT_SUCCESS;
    }
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-?"))) {
        usage(stdout);
        return EXIT_SUCCESS;
    }
    for (i = 1; i < argc; i++) {
        /* The shell's options, as psql spells them; its switches bundle (-At). */
        if (argv[i][0] == '-' && argv[i][1] && argv[i][1] != '-' && argv[i][2] &&
            strspn(argv[i] + 1, "AtxqXWw1") == strlen(argv[i] + 1)) {
            const char *f;
            for (f = argv[i] + 1; *f; f++) {
                if (shell.pset_count + 1 >= sizeof(psets) / sizeof(psets[0])) goto usage;
                if (*f == 'A') psets[shell.pset_count++] = "format=unaligned";
                else if (*f == 't') psets[shell.pset_count++] = "tuples_only=on";
                else if (*f == 'x') psets[shell.pset_count++] = "expanded=on";
                else if (*f == 'q') shell.quiet = 1;
                else if (*f == 'X') shell.no_rc = 1;
                else if (*f == '1') shell.single_transaction = 1;
                else if (*f == 'W') shell.password_prompt = 1;
                else shell.no_password = 1;
            }
            shell_wanted = 1;
            continue;
        }
        if (!strcmp(argv[i], "--shell")) { shell_wanted = 1; continue; }
        if (!strcmp(argv[i], "-X") || !strcmp(argv[i], "--no-rc")) { shell.no_rc = shell_wanted = 1; continue; }
        if (!strcmp(argv[i], "-q") || !strcmp(argv[i], "--quiet")) { shell.quiet = shell_wanted = 1; continue; }
        if (!strcmp(argv[i], "-1") || !strcmp(argv[i], "--single-transaction")) {
            shell.single_transaction = shell_wanted = 1;
            continue;
        }
        if (!strcmp(argv[i], "-W") || !strcmp(argv[i], "--password")) { shell.password_prompt = 1; continue; }
        if (!strcmp(argv[i], "-w") || !strcmp(argv[i], "--no-password")) { shell.no_password = 1; continue; }
        if (argv[i][0] != '-' && !positional) { positional = argv[i]; continue; }
        /* psql's output options: as \pset does them. */
        if (shell.pset_count + 1 < sizeof(psets) / sizeof(psets[0])) {
            const char *pset;
            pset = !strcmp(argv[i], "-A") || !strcmp(argv[i], "--no-align") ? "format=unaligned" :
                   !strcmp(argv[i], "-t") || !strcmp(argv[i], "--tuples-only") ? "tuples_only=on" :
                   !strcmp(argv[i], "-x") || !strcmp(argv[i], "--expanded") ? "expanded=on" :
                   !strcmp(argv[i], "--csv") ? "format=csv" : NULL;
            if (pset) { psets[shell.pset_count++] = pset; shell_wanted = 1; continue; }
            if (i + 1 < argc && (!strcmp(argv[i], "-P") || !strcmp(argv[i], "--pset"))) {
                psets[shell.pset_count++] = argv[++i];
                shell_wanted = 1;
                continue;
            }
            if (i + 1 < argc && (!strcmp(argv[i], "-F") || !strcmp(argv[i], "--field-separator"))) {
                sprintf(separator, "fieldsep=%.15s", argv[++i]);
                psets[shell.pset_count++] = separator;
                shell_wanted = 1;
                continue;
            }
        }
        if (i + 1 < argc && (!strcmp(argv[i], "-c") || !strcmp(argv[i], "--command"))) {
            if (shell.command_count == sizeof(commands) / sizeof(commands[0])) goto usage;
            commands[shell.command_count++] = argv[++i];
            continue;
        }
        if (i + 1 < argc && (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--file"))) {
            if (shell.file_count == sizeof(files) / sizeof(files[0])) goto usage;
            files[shell.file_count++] = argv[++i];
            continue;
        }
        if (i + 1 < argc && (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--variable"))) {
            if (shell.variable_count == sizeof(variables) / sizeof(variables[0])) goto usage;
            variables[shell.variable_count++] = argv[++i];
            shell_wanted = 1;
            continue;
        }
        if (i + 1 < argc && !strcmp(argv[i], "-h")) { shell.host = argv[++i]; continue; }
        if (i + 1 < argc && !strcmp(argv[i], "-p")) { shell.port = argv[++i]; continue; }
        if (i + 1 < argc && (!strcmp(argv[i], "-U") || !strcmp(argv[i], "--username"))) { shell.user = argv[++i]; continue; }
        if (i + 1 < argc && (!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dbname"))) { shell.dbname = argv[++i]; continue; }
        if (i + 1 < argc && !strcmp(argv[i], "--connect")) { shell.conninfo = argv[++i]; continue; }
        if (strcmp(argv[i], "--sort-stats") == 0) { show_stats |= 1; continue; }
        if (!strcmp(argv[i], "--rebuild-live-index") && !rebuild_index) { rebuild_index = 1; continue; }
        if (!strcmp(argv[i], "--compact-paged") && !rebuild_index) { rebuild_index = 2; continue; }
        if (!strcmp(argv[i], "--vacuum-indexed")) { vacuum_indexed = 1; continue; }
        if (!strcmp(argv[i], "--integrity-check")) { integrity = 1; continue; }
        if (!strcmp(argv[i], "--dump")) {
            if (dump_path) goto usage;
            dump = 1;
            continue;
        }
        if (!strcmp(argv[i], "--dump-to")) {
            if (dump || i + 1 >= argc) goto usage;
            dump_path = argv[++i];
            dump = 1;
            continue;
        }
        if (!strcmp(argv[i], "--scan-stats")) { show_stats |= 4; continue; }
        if (strcmp(argv[i], "--join-stats") == 0) { show_stats |= 2; continue; }
        if (!strcmp(argv[i], "--paged-write") && !paged) { paged = 2; continue; }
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
        if (!strcmp(argv[i], "--backup-plain") && !backup_key_file) { backup_plain = 1; continue; }
        if (i + 1 == argc) goto usage;
        if (strcmp(argv[i], "-e") == 0 && argument == NULL) argument = argv[++i];
        else if (!strcmp(argv[i], "--timeout-ms")) {
            if (!parse_bytes(argv[++i], &timeout.milliseconds)) goto usage;
        }
        else if (strcmp(argv[i], "--database") == 0 && directory == NULL) directory = argv[++i];
        else if (strcmp(argv[i], "--load") == 0 && load_path == NULL) load_path = argv[++i];
        else if (strcmp(argv[i], "--save") == 0 && save_path == NULL) save_path = argv[++i];
        else if (!strcmp(argv[i], "--save-indexed") && !save_path) {
            indexed = 1;
            save_path = argv[++i];
        }
        else if (strcmp(argv[i], "--temp-dir") == 0 && !temp_directory) temp_directory = argv[++i];
        else if (!strcmp(argv[i], "--host")) serve.host = argv[++i];
        else if (!strcmp(argv[i], "--port")) {
            size_t port;
            if (!parse_bytes(argv[++i], &port) || port == 0 || port > 65535) goto usage;
            serve.port = (int)port;
        } else if (!strcmp(argv[i], "--cql-port")) {
            size_t port;
            if (!parse_bytes(argv[++i], &port) || port == 0 || port > 65535) goto usage;
            serve.cql_port = (int)port;
        } else if (!strcmp(argv[i], "--mongo-port")) {
            size_t port;
            if (!parse_bytes(argv[++i], &port) || port == 0 || port > 65535) goto usage;
            serve.mongo_port = (int)port;
        } else if (!strcmp(argv[i], "--redis-port")) {
            size_t port;
            if (!parse_bytes(argv[++i], &port) || port == 0 || port > 65535) goto usage;
            serve.redis_port = (int)port;
        } else if (!strcmp(argv[i], "--redis-appendfsync")) {
            const char *v;
            v = argv[++i];
            if (!strcmp(v, "always")) serve.redis_fsync = 0;
            else if (!strcmp(v, "everysec")) serve.redis_fsync = 1;
            else if (!strcmp(v, "no")) serve.redis_fsync = 2;
            else goto usage;
        } else if (!strcmp(argv[i], "--socket-dir")) serve.socket_directory = argv[++i];
        else if (!strcmp(argv[i], "--tls-cert")) serve.tls_cert = argv[++i];
        else if (!strcmp(argv[i], "--tls-key")) serve.tls_key = argv[++i];
        else if (!strcmp(argv[i], "--max-connections")) {
            size_t count;
            if (!parse_bytes(argv[++i], &count) || count == 0 || count > 100000) goto usage;
            serve.max_connections = (int)count;
        } else if (!strcmp(argv[i], "--io-threads")) {
            size_t count;
            if (!strcmp(argv[i + 1], "auto")) serve.io_threads = -1;
            else if (!parse_bytes(argv[i + 1], &count) || count > 64) goto usage;
            else serve.io_threads = (int)count;
            i++;
        } else if (!strcmp(argv[i], "--engine-threads")) {
            size_t count;
            if (i + 1 >= argc) goto usage;
            if (!strcmp(argv[i + 1], "auto")) serve.engine_threads = -1;
            else if (!parse_bytes(argv[i + 1], &count) || count > 64) goto usage;
            else serve.engine_threads = (int)count;
            i++;
        } else if (!strcmp(argv[i], "--engine-writes")) {
            if (i + 1 >= argc) goto usage;
            if (!strcmp(argv[i + 1], "on")) serve.engine_writes = 1;
            else if (!strcmp(argv[i + 1], "off")) serve.engine_writes = 0;
            else goto usage;
            i++;
        } else if (!strcmp(argv[i], "--sync-thread")) {
            if (i + 1 >= argc) goto usage;
            if (!strcmp(argv[i + 1], "on")) serve.sync_thread = 1;
            else if (!strcmp(argv[i + 1], "off")) serve.sync_thread = 0;
            else goto usage;
            i++;
        } else if (!strcmp(argv[i], "--write-behind")) {
            if (i + 1 >= argc) goto usage;
            if (!strcmp(argv[i + 1], "on")) serve.write_behind = 1;
            else if (!strcmp(argv[i + 1], "off")) serve.write_behind = 0;
            else goto usage;
            i++;
        } else if (!strcmp(argv[i], "--engine-min-us")) {
            size_t count;
            if (!parse_bytes(argv[++i], &count) || count > 100000000UL) goto usage;
            serve.engine_min_us = (long)count;
        } else if (!strcmp(argv[i], "--io-min-ready")) {
            size_t count;
            if (!parse_bytes(argv[++i], &count) || count > 100000) goto usage;
            serve.io_min_ready = (int)count;
        } else if (!strcmp(argv[i], "--io-spin")) {
            size_t count;
            if (!parse_bytes(argv[++i], &count) || count > 1000000000UL) goto usage;
            serve.io_spin = (long)count;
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
        } else if (!strcmp(argv[i], "--member")) {
            /* NAME=CONNINFO: a member of the cluster, for automatic failover. */
            const char *at;
            size_t length;
            char *name;
            at = strchr(argv[i + 1], '=');
            if (!at || at == argv[i + 1] || serve.member_count == DB_SERVER_MEMBERS) goto usage;
            length = (size_t)(at - argv[i + 1]);
            name = (char *)malloc(length + 1);
            if (!name) goto usage;
            memcpy(name, argv[i + 1], length);
            name[length] = '\0';
            serve.member_names[serve.member_count] = name;
            serve.member_conninfos[serve.member_count++] = at + 1;
            i++;
        } else if (!strcmp(argv[i], "--name")) serve.name = argv[++i];
        else if (!strcmp(argv[i], "--failover-timeout")) {
            size_t ms;
            if (!parse_bytes(argv[++i], &ms) || ms < 100 || ms > 3600000UL) goto usage;
            serve.failover_timeout_ms = (long)ms;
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
        else if (!strcmp(argv[i], "--write-spill-limit") && !spill_set) {
            if (!parse_size(argv[++i], &spill_limit)) goto usage;
            spill_set = 1;
        }
        else if (!strcmp(argv[i], "--write-memory") && !write_set) {
            if (!parse_size(argv[++i], &write_memory)) goto usage;
            write_set = 1;
        }
        else if (strcmp(argv[i], "--sort-memory") == 0 && !sort_set) {
            if (!parse_bytes(argv[++i], &sort_memory)) goto usage;
            sort_set = 1;
        } else if (!strcmp(argv[i], "--memory-limit") && !memory_set) {
            if (!parse_size(argv[++i], &config.memory_limit) || !config.memory_limit) goto usage;
            memory_set = 1;
        } else if (!strcmp(argv[i], "--buffer-pool") && !config.buffer_pool_size) {
            if (!parse_size(argv[++i], &config.buffer_pool_size) || !config.buffer_pool_size) goto usage;
        } else if (!strcmp(argv[i], "--key-file") && !key_file) {
            key_file = argv[++i];
        } else if (!strcmp(argv[i], "--new-key-file") && !new_key_file) {
            new_key_file = argv[++i];
        } else if (!strcmp(argv[i], "--backup-key-file") && !backup_key_file && !backup_plain) {
            backup_key_file = argv[++i];
        } else if (!strcmp(argv[i], "--archive-key-file") && !archive_key_file) {
            archive_key_file = argv[++i];
        } else if (!strcmp(argv[i], "--page-compression") || !strcmp(argv[i], "--backup-compression")) {
            int lz4;
            lz4 = !strcasecmp(argv[i + 1], "lz4") || !strcasecmp(argv[i + 1], "on");
            if (!lz4 && strcasecmp(argv[i + 1], "off") && strcasecmp(argv[i + 1], "none")) goto usage;
            if (argv[i][2] == 'p') config.page_compression = lz4;
            else backup_compression = lz4;
            i++;
        } else if (!strcmp(argv[i], "--key-iterations") && !config.encryption_iterations) {
            size_t rounds;
            if (!parse_size(argv[++i], &rounds) || !rounds || rounds > 0xFFFFFFFFUL) goto usage;
            config.encryption_iterations = (unsigned long)rounds;
        } else if (!strcmp(argv[i], "--list-snapshot") && !visit_path) {
            visit_path = argv[++i];
        } else if (!strcmp(argv[i], "--scan-snapshot") && !visit_path && i + 2 < argc) {
            visit_path = argv[++i];
            visit_table = argv[++i];
        } else goto usage;
    }
    /* A URL or key=value pairs: a server to connect to; else a directory:
     * the database, as --database names it. */
    if (positional) {
        if (!strncmp(positional, "postgresql://", 13) || !strncmp(positional, "postgres://", 11) || strchr(positional, '=')) {
            if (shell.conninfo) goto usage;
            shell.conninfo = positional;
        } else if (!directory) directory = positional;
        else goto usage;
    }
    if (shell.conninfo || shell.host || shell.port || shell.user || shell.dbname || shell.password_prompt) {
        /* The shell, connected to a server: no database here. */
        if (directory || load_path || save_path || serving || paged || dump || integrity || visit_path || argument ||
            base_backup_dir || recover_from || rewind_from || serve.replica_of ||
            vacuum_indexed || rebuild_index || write_set || spill_set)
            goto usage;
        shell.interactive = !shell.command_count && !shell.file_count && isatty(STDIN_FILENO);
        return shell_main(&shell);
    }
    if (shell.command_count || shell.file_count) shell_wanted = 1;
    if ((backup_key_file || backup_plain || backup_compression >= 0) && (!base_backup_dir || !directory || incremental))
        goto usage;
    if (new_key_file && (!directory || !key_file || serving || shell_wanted || base_backup_dir || paged ||
                         argument || load_path || save_path || dump || rewind_from || recover_from)) goto usage;
    if (key_file) {
        if (!read_key_file(key_file, &key, &key_size)) return EXIT_FAILURE;
        config.encryption_key = key;
        config.encryption_key_size = key_size;
    }
    if (new_key_file && !read_key_file(new_key_file, &new_key, &new_key_size)) return EXIT_FAILURE;
    if (backup_key_file && !read_key_file(backup_key_file, &backup_key, &backup_key_size)) return EXIT_FAILURE;
    if (archive_key_file && !recover_from) goto usage;
    if (archive_key_file && !read_key_file(archive_key_file, &archive_key, &archive_key_size)) return EXIT_FAILURE;
    if (new_key) {
        /* --new-key-file: the database's key sealed again, nothing else. */
        status = db_open_live(&config, directory, &db);
        if (status != DB_OK) {
            open_error(status, directory, 1);
            return EXIT_FAILURE;
        }
        if (db_rekey(db, new_key, new_key_size, config.encryption_iterations) != DB_OK) {
            report_error(db);
            db_close(db);
            return EXIT_FAILURE;
        }
        fprintf(stderr, "dsadb: %s has a new key\n", directory);
        return db_close(db) == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (dump_path && (serving || shell_wanted || base_backup_dir || recover_from || rewind_from ||
                     save_path || vacuum_indexed)) goto usage;
    if ((write_set || spill_set) && paged != 2) goto usage;
    if (paged && (recover_from || base_backup_dir || rewind_from || serving || serve.replica_of)) goto usage;
    if (paged == 2 && (!directory || load_path || save_path || dump)) goto usage;
    if (vacuum_indexed && (!directory || paged || serving || base_backup_dir || rewind_from || recover_from))
        goto usage;
    if (indexed && (serving || base_backup_dir || rewind_from || (recover_from && !argument))) goto usage;
    if (rebuild_index) {
        if (!directory || serving || shell_wanted || visit_path || vacuum_indexed || base_backup_dir || rewind_from ||
            recover_from || serve.replica_of || target_time || target_serial || target_exclusive ||
            paged || argument || load_path || save_path || sort_set || temp_directory ||
            show_stats || integrity || dump || timeout.milliseconds || (show_memory && rebuild_index == 1)) goto usage;
        /* Validate every argument before opening or modifying the store. */
        for (i = 0; i < (int)settings; i++) {
            const char *value;
            if (strncasecmp(setting[i], "paged_secondary=", 16)) goto usage;
            value = setting[i] + 16;
            if (!strcasecmp(value, "on") || !strcasecmp(value, "true") ||
                !strcasecmp(value, "yes") || !strcmp(value, "1")) config.paged_secondary = 1;
            else if (!strcasecmp(value, "off") || !strcasecmp(value, "false") ||
                     !strcasecmp(value, "no") || !strcmp(value, "0")) config.paged_secondary = 0;
            else if (!strcasecmp(value, "entries")) config.paged_secondary = 2;
            else goto usage;
        }
        if (rebuild_index == 2) {
            db_paged_compact_stats_t stats;
            status = db_compact_paged(&config, directory, archive_dir, &stats);
            if (show_memory && stats.memory.limit) print_memory(&stats.memory);
            if (status != DB_OK) {
                fprintf(stderr, "%s: cannot compact paged database %s. Check the recovered generation and index.\n",
                        db_status_name(status), directory);
                return EXIT_FAILURE;
            }
            fprintf(stderr, "pages_before=%lu pages_after=%lu serial_before=%lu serial_after=%lu "
                    "segments=%lu changed_slots=%lu indexed_before=%d\n", stats.pages_before, stats.pages_after,
                    stats.serial_before, stats.serial_after, stats.segments, stats.changed_slots, stats.indexed_before);
            return EXIT_SUCCESS;
        }
        status = db_rebuild_live_index(&config, directory);
        if (status != DB_OK)
            fprintf(stderr, "%s: cannot rebuild live index for %s%s\n", db_status_name(status), directory,
                    status == DB_STATE ? " (requires an existing VACUUM image)" : "");
        return status == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (visit_path) {
        if (vacuum_indexed || timeout.milliseconds || integrity || dump || paged || argument || directory || load_path || save_path || sort_set || temp_directory || show_stats || settings)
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
            open_error(status, directory, key != NULL);
            return EXIT_FAILURE;
        }
        {
            unsigned long first;
            db_config_t target;
            first = 0;
            db_config_init(&target);
            target.encryption_iterations = config.encryption_iterations;
            /* The copy's key and compression: as asked, else the source's. */
            if (backup_key) {
                target.encryption_key = backup_key;
                target.encryption_key_size = backup_key_size;
            }
            target.page_compression = backup_compression >= 0 ? backup_compression : db_compressed(db);
            if (backup_compression >= 0 && !backup_key && !backup_plain && db_encrypted(db)) {
                fputs("dsadb: an encrypted database's copy with other compression needs --backup-key-file "
                      "(the same key will do) or --backup-plain\n", stderr);
                db_close(db);
                return EXIT_FAILURE;
            }
            if ((incremental ? db_backup_refresh(db, base_backup_dir, &first) :
                 backup_key || backup_plain || backup_compression >= 0 ? db_backup_as(db, base_backup_dir, &target) :
                 db_backup(db, base_backup_dir)) != DB_OK) {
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
    if (serve.member_count) {
        /* Automatic failover: the members say which one leads; this one
         * follows it, cut back first if its store went past where the
         * leader's history left it. With none leading, the first start
         * without --replica-of leads, and a member that has been one
         * waits for an election. */
        static char leader_conninfo[1024];
        failover_state_t st;
        failover_member_t m;
        char error[256];
        unsigned long best;
        int k, leader, known;
        if (!serving || !directory || load_path || paged || !serve.name || failover_member(&serve, serve.name) < 0 ||
            serve.member_count < 3)
            goto usage;
        known = failover_load(directory, &st, error, sizeof(error));
        if (known < 0) {
            fprintf(stderr, "dsadb: failover: %s\n", error);
            return EXIT_FAILURE;
        }
        for (k = 0, leader = -1, best = 0; k < serve.member_count; k++) {
            if (!strcmp(serve.member_names[k], serve.name)) continue;
            failover_ask_state(&serve, k, 1000, &m);
            /* A primary that holds its majority, or a fenced one of a
             * term as recent as this member's. */
            if (m.reached && (!strcmp(m.role, "primary") || (!strcmp(m.role, "fenced") && m.term >= st.term)) &&
                (leader < 0 || m.term > best)) {
                leader = k;
                best = m.term;
            }
        }
        if (leader >= 0) {
            failover_conninfo_text(&serve, leader, leader_conninfo);
            fprintf(stderr, "dsadb: failover: %s leads term %lu: %s follows it\n", serve.member_names[leader], best,
                    serve.name);
            if (!store_absent(directory) && !rewind_store(&config, leader_conninfo, directory)) return EXIT_FAILURE;
            serve.replica_of = leader_conninfo;
        } else if (known) {
            serve.replica_of = NULL;
            serve.failover_standby = 1;
        }
    }
    if (serve.replica_of) {
        /* A replica: a new one starts from its primary's base backup. */
        if (!serving || !directory || load_path || paged) goto usage;
        if (store_absent(directory) && !fetch_base_backup(&config, serve.replica_of, directory, 0)) return EXIT_FAILURE;
    }
    if ((recover_from || target_time || target_serial || target_exclusive) && (!directory || !recover_from))
        goto usage;
    /* A terminal with nothing else to do: the shell. */
    if (!argument && !integrity && !dump && !vacuum_indexed && !serving && isatty(STDIN_FILENO)) shell_wanted = 1;
    if (shell_wanted && (argument || serving)) goto usage;
    if ((serving || shell_wanted) && !memory_set) {
        /* A server's database, or the shell's, may use half the machine's memory. */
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
        status = paged == 2 ? db_open_paged_writer(&config, directory, &db) :
                 directory ? db_open_live_reader(&config, directory, &db) :
                             db_open_snapshot_reader(&config, load_path, &db);
    } else if (directory != NULL)
        status = load_path ? db_seed_live(&config, directory, load_path, &db) : db_open_live(&config, directory, &db);
    else status = load_path ? db_open_snapshot(&config, load_path, &db) : db_open(&config, &db);
    if (status != DB_OK) {
        open_error(status, directory ? directory : (load_path ? load_path : "database"), key != NULL);
        if (paged == 2 && status == DB_STATE)
            fputs("paged writes require an existing live index and a supported catalog\n", stderr);
        if (paged && directory && status == DB_UNSUPPORTED)
            fputs("paged replay cannot apply a column layout change; close readers and run "
                  "resident VACUUM (INDEXED), then reopen\n", stderr);
        return EXIT_FAILURE;
    }
    db_set_max_prepared_transactions(db, (long)max_prepared);
    if (recover_from) {
        /* Point-in-time recovery: the archive's records applied to the
         * backup in --database, up to the target. */
        unsigned long applied;
        char before[17];
        sprintf(before, "%.16s", db_identity(db));
        /* An archive an encrypted store sealed: read with this store's
         * keys, or else that store's key file and --archive-key-file's
         * key (by default --key-file's). */
        if (!archive_key) {
            archive_key = key;
            archive_key_size = key_size;
        }
        if (db_recover_with_key(db, recover_from, archive_key, archive_key_size, target_time,
                                (unsigned long)target_serial, !target_exclusive, &applied) != DB_OK) {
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
    if (spill_set && db_set_paged_spill_limit(db, spill_limit) != DB_OK) {
        report_error(db); db_close(db); return EXIT_FAILURE;
    }
    if (write_set && db_set_paged_write_memory(db, write_memory) != DB_OK) {
        report_error(db); db_close(db); return EXIT_FAILURE;
    }
    if (sort_set) db_set_sort_memory(db, sort_memory);
    if (temp_directory && db_set_temp_directory(db, temp_directory) != DB_OK) {
        report_error(db); db_close(db); return EXIT_FAILURE;
    }
    /* A server counts its statements (pg_stat_statements) unless --set says not to. */
    if (serving) (void)db_set_setting(db, "track_statements", "on");
    /* A server sorts NULLs above every value, reads timestamptz in the
     * session's zone and AT TIME ZONE, writes booleans as text and keeps
     * intervals of months, days and time, as PostgreSQL does. */
    if (serving) {
        (void)db_set_setting(db, "default_null_order", "nulls_last_on_asc_first_on_desc");
        (void)db_set_setting(db, "timestamptz_model", "postgresql");
        (void)db_set_setting(db, "at_time_zone", "postgresql");
        (void)db_set_setting(db, "boolean_text", "postgresql");
        (void)db_set_setting(db, "interval_model", "postgresql");
    }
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
        if (argument || dump || integrity || save_path) { db_close(db); goto usage; }
        serve.directory = directory;
        serve.engine_config = &config;
        failed = db_serve(db, &serve);
        status = db_close(db);
        if (status != DB_OK) fprintf(stderr, "%s: closing the database\n", db_status_name(status));
        /* Another member leads now: exit 3, to be started again. */
        if (failed == DB_SERVE_SUPERSEDED && status == DB_OK) return DB_SERVE_SUPERSEDED;
        return failed || status != DB_OK ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    if (timeout.milliseconds) db_set_progress_handler(db, 128, timeout_elapsed, &timeout);
    if (shell_wanted) {
        char name[256];
        const char *from;
        size_t length;
        /* The prompt names the database: its directory's or snapshot's last part. */
        from = directory ? directory : load_path;
        strcpy(name, "dsadb");
        if (from) {
            const char *base;
            length = strlen(from);
            while (length > 1 && from[length - 1] == '/') length--;
            base = from + length;
            while (base > from && base[-1] != '/') base--;
            length = (size_t)(from + length - base);
            if (!directory && memchr(base, '.', length)) length = (size_t)((const char *)memchr(base, '.', length) - base);
            if (length && length < sizeof(name)) {
                memcpy(name, base, length);
                name[length] = '\0';
            }
        }
        db_set_progress_handler(db, 0, NULL, NULL);
        shell.db = db;
        shell.name = name;
        shell.where = from;
        shell.timeout_ms = timeout.milliseconds;
        shell.interactive = !shell.command_count && !shell.file_count && isatty(STDIN_FILENO);
        shell_status = shell_main(&shell);
        ok = shell_status == 0;
    } else {
        /* Standalone maintenance must not wait for terminal input. */
        ok = (integrity || dump || vacuum_indexed) && !argument && (dump || isatty(STDIN_FILENO)) ? 1 :
             run_script(db, argument, show_stats, &timeout);
    }
    db_set_progress_handler(db, 0, NULL, NULL);
    if (ok && db_in_transaction(db)) {
        fputs("uncommitted transaction at end of script; rolled back\n", stderr); ok = 0;
    }
    if (ok && vacuum_indexed && db_vacuum_indexed(db) != DB_OK) {
        report_error(db); ok = 0;
    }
    if (ok && integrity) {
        if (db_integrity_check(db) != DB_OK) { report_error(db); ok = 0; }
        else puts("integrity_check: ok");
    }
    if (ok && save_path && (indexed ? db_save_indexed_snapshot(db, save_path) :
                            db_save_snapshot(db, save_path)) != DB_OK) {
        report_error(db); ok = 0;
    }
    if (ok && dump_path) {
        /* Do not publish when preceding SQL output already failed. */
        if (fflush(stdout) == EOF) { fputs("output error\n", stderr); ok = 0; }
        else ok = cli_dump_file(db, dump_path);
    } else if (ok && dump && db_dump(db, dump_out, NULL) != DB_OK) {
        report_error(db); ok = 0;
    }
    if (show_memory || (show_stats & 4)) {
        db_paged_spill_stats_t spill;
        if (db_paged_spill_stats(db, &spill))
            fprintf(stderr, "write_memory=%lu spill_limit=%lu spill_files=%lu spill_active=%lu spill_peak=%lu "
                    "spill_read=%lu spill_written=%lu undo_memory=%lu undo_pages=%lu undo_peak_pages=%lu\n",
                    (unsigned long)spill.memory_threshold, (unsigned long)spill.file_limit, spill.files,
                    (unsigned long)spill.active_bytes, (unsigned long)spill.peak_bytes,
                    (unsigned long)spill.bytes_read, (unsigned long)spill.bytes_written,
                    (unsigned long)spill.undo_memory, spill.undo_pages, spill.undo_peak_pages);
    }
    if (show_stats & 4) {
        db_indexed_stats_t ix;
        db_live_index_stats_t live;
        db_live_tail_stats_t tail;
        db_paged_write_stats_t writes;
        db_live_view_stats_t view;
        if (db_live_view_stats(db, &view))
            fprintf(stderr, "view_reader=%d view_serial=%lu wal_epoch=%lu wal_pages=%lu mapped_pages=%lu "
                    "view_checkpoints=%lu deferred_checkpoints=%lu store_generation=%lu online_compactions=%lu\n",
                    view.reader, view.serial, view.epoch, view.wal_pages, view.mapped_pages, view.checkpoints,
                    view.deferred, view.generation, view.compactions);
        if (db_paged_write_stats(db, &writes))
            fprintf(stderr, "paged_commits=%lu write_records=%lu inserted=%lu updated=%lu deleted=%lu "
                    "pending_records=%lu pending_bytes=%lu\n", writes.commits, writes.records,
                    writes.inserts, writes.updates, writes.deletes, writes.pending_records,
                    (unsigned long)writes.pending_bytes);
        if (db_live_index_stats(db, &live))
            fprintf(stderr, "index_base_serial=%lu tail_segments=%lu tail_inserts=%lu tail_updates=%lu "
                    "tail_deletes=%lu changed_slots=%lu changed_blocks=%lu\n",
                    live.base_serial, live.tail_segments, live.inserts, live.updates, live.deletes,
                    live.changed_slots, live.changed_blocks);
        if (db_live_tail_stats(db, &tail))
            fprintf(stderr, "tail_memory_slots=%lu tail_page_slots=%lu tail_page_keys=%lu tail_moves=%lu "
                    "tail_pages=%lu tail_codes=%lu tail_codes_dropped=%lu tail_runs=%lu tail_run_slots=%lu "
                    "run_flushes=%lu run_merges=%lu run_merging=%lu run_flushing=%lu run_failures=%lu\n",
                    tail.memory_slots, tail.page_slots, tail.page_keys, tail.moves, tail.pages, tail.codes,
                    tail.codes_dropped, tail.runs, tail.run_slots, tail.flushes, tail.merges, tail.merging,
                    tail.flushing, tail.failures);
        db_indexed_stats(db, &ix);
        if (ix.index_pages)
            fprintf(stderr, "indexed_data_pages=%lu index_pages=%lu index_height=%lu index_entries=%lu "
                    "data_reads=%lu index_reads=%lu key_probes=%lu id_probes=%lu\n",
                    ix.data_pages, ix.index_pages, ix.height, ix.entries, ix.data_reads, ix.index_reads,
                    ix.key_probes, ix.id_probes);
    }
    if (show_memory) { db_memory_stats(db, &memory); print_memory(&memory); }
    if (fflush(stdout) == EOF) { fputs("output error\n", stderr); ok = 0; }
    db_close(db);
    if (shell_status) return shell_status;
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
usage:
    usage(stderr);
    return EXIT_FAILURE;
}
