/* Interrupt real stdio operations during run generation, merge and fetch. */
#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "sort_io.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

enum operation { OPEN, BUFFER, PUT, WRITE, GET, READ, FLUSH, SEEK, NOPS };
static unsigned long visits[NOPS], fail_at;
static int armed, target;

static int interrupt(int op)
{
    if (!armed) return 0;
    visits[op]++;
    if (op != target || visits[op] != fail_at) return 0;
    errno = op == OPEN ? EACCES : EIO;
    return 1;
}

FILE *__real_tmpfile(void);
FILE *__wrap_tmpfile(void);
FILE *__wrap_tmpfile(void)
{
    return interrupt(OPEN) ? NULL : __real_tmpfile();
}

int __real_setvbuf(FILE *, char *, int, size_t);
int __wrap_setvbuf(FILE *, char *, int, size_t);
int __wrap_setvbuf(FILE *f, char *b, int mode, size_t n)
{
    return interrupt(BUFFER) ? -1 : __real_setvbuf(f, b, mode, n);
}

int __real_fputc(int, FILE *);
int __wrap_fputc(int, FILE *);
int __wrap_fputc(int ch, FILE *f)
{
    return interrupt(PUT) ? EOF : __real_fputc(ch, f);
}

size_t __real_fwrite(const void *, size_t, size_t, FILE *);
size_t __wrap_fwrite(const void *, size_t, size_t, FILE *);
size_t __wrap_fwrite(const void *p, size_t width, size_t n, FILE *f)
{
    if (interrupt(WRITE)) return n > 1 ? __real_fwrite(p, width, n-1, f) : 0;
    return __real_fwrite(p, width, n, f);
}

int __real_fgetc(FILE *);
int __wrap_fgetc(FILE *);
int __wrap_fgetc(FILE *f)
{
    return interrupt(GET) ? EOF : __real_fgetc(f);
}

size_t __real_fread(void *, size_t, size_t, FILE *);
size_t __wrap_fread(void *, size_t, size_t, FILE *);
size_t __wrap_fread(void *p, size_t width, size_t n, FILE *f)
{
    if (interrupt(READ)) return n > 1 ? __real_fread(p, width, n-1, f) : 0;
    return __real_fread(p, width, n, f);
}

int __real_fflush(FILE *);
int __wrap_fflush(FILE *);
int __wrap_fflush(FILE *f)
{
    return interrupt(FLUSH) ? EOF : __real_fflush(f);
}

int __real_fseek(FILE *, long, int);
int __wrap_fseek(FILE *, long, int);
int __wrap_fseek(FILE *f, long n, int whence)
{
    return interrupt(SEEK) ? -1 : __real_fseek(f, n, whence);
}

static size_t open_files(void)
{
    DIR *dir;
    struct dirent *entry;
    size_t n;
    dir = opendir("/proc/self/fd");
    CHECK(dir != NULL);
    n = 0;
    while ((entry = readdir(dir)) != NULL) if (entry->d_name[0] != '.') n++;
    CHECK(closedir(dir) == 0);
    return n;
}

static db_status_t consume(db_stmt_t *s, size_t *count)
{
    const db_batch_t *b;
    db_status_t rc;
    *count = 0;
    rc = db_execute(s);
    if (rc != DB_OK) return rc;
    while ((rc = db_next(s, &b)) == DB_ROW) *count += b->row_count;
    return rc;
}

static void sql(db_t *db, const char *text)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, text, &s) == DB_OK && db_execute(s) == DB_OK);
    db_finalize(s);
}

static unsigned long fault_sweep(db_t *db, const char *query, size_t expected, int check_output)
{
    unsigned long totals[NOPS], n, trials;
    size_t count, files;
    db_sort_stats_t stats;
    db_stmt_t *s;
    CHECK(db_prepare(db, query, &s) == DB_OK);
    files = open_files();
    memset(visits, 0, sizeof(visits)); target = -1; armed = 1;
    CHECK(consume(s, &count) == DB_DONE && count == expected);
    armed = 0;
    if (check_output) {
        db_sort_stats(s, &stats);
        CHECK(stats.method == DB_SORT_EXTERNAL && stats.input_rows == 6 &&
              stats.initial_runs == 6 && stats.merge_passes == 3 && stats.duplicates_removed == 2);
    }
    memcpy(totals, visits, sizeof(visits)); trials = 0;
    for (target = 0; target < NOPS; target++) {
        CHECK(totals[target] > 0);
        for (n = 1; n <= totals[target]; n++) {
            memset(visits, 0, sizeof(visits)); fail_at = n; armed = 1;
            CHECK(consume(s, &count) == DB_IO);
            armed = 0;
            CHECK(open_files() == files);
            sql(db, "UPDATE t SET k=k WHERE k=0");
            CHECK(consume(s, &count) == DB_DONE && count == expected);
            CHECK(open_files() == files);
            trials++;
        }
    }
    db_finalize(s);
    return trials;
}

/* The same faults where the tapes are sealed: an encrypted live store's. */
static unsigned long sealed_sweeps(void)
{
    static const char key[] = "sort tapes";
    char directory[] = "sort-sealed-XXXXXX", name[600];
    unsigned long trials;
    db_config_t config;
    db_t *db;
    DIR *d;
    struct dirent *e;
    CHECK(mkdtemp(directory) != NULL);
    db_config_init(&config);
    config.batch_rows = 1;
    config.encryption_key = key;
    config.encryption_key_size = sizeof(key) - 1;
    config.encryption_iterations = 100;
    CHECK(db_open_live(&config, directory, &db) == DB_OK && db_encrypted(db));
    db_set_sort_memory(db, 1);
    sql(db, "CREATE TABLE t(k INT,v TEXT)");
    sql(db, "INSERT INTO t VALUES (1,'alpha'),(2,'beta'),(3,NULL),(4,''),(2,'beta'),(1,'alpha')");
    trials = fault_sweep(db, "SELECT DISTINCT k,v FROM t ORDER BY v,k OFFSET 1 ROW", 3, 1);
    trials += fault_sweep(db, "SELECT v,COUNT(DISTINCT k) FROM t GROUP BY v ORDER BY v", 4, 0);
    CHECK(db_close(db) == DB_OK);
    CHECK((d = opendir(directory)) != NULL);
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        sprintf(name, "%.200s/%.300s", directory, e->d_name);
        CHECK(unlink(name) == 0 || rmdir(name) == 0);
    }
    CHECK(closedir(d) == 0 && rmdir(directory) == 0);
    return trials;
}

int main(void)
{
    static const char query[] = "SELECT DISTINCT k,v FROM t ORDER BY v,k OFFSET 1 ROW";
    unsigned long trials;
    size_t count, files;
    db_t *db;
    db_stmt_t *s;
    db_config_t config;
    char path[] = "sort-directory-XXXXXX";
    db_config_init(&config); config.batch_rows = 1;
    CHECK(db_open(&config, &db) == DB_OK);
    db_set_sort_memory(db, 1);
    sql(db, "CREATE TABLE t(k INT,v TEXT)");
    sql(db, "INSERT INTO t VALUES (1,'alpha'),(2,'beta'),(3,NULL),(4,''),(2,'beta'),(1,'alpha')");
    files = open_files();
    trials = fault_sweep(db, query, 3, 1);
    trials += fault_sweep(db, "SELECT v,COUNT(DISTINCT k) FROM t GROUP BY v ORDER BY v", 4, 0);
    trials += fault_sweep(db, "SELECT v,SUM(DISTINCT k) FROM t GROUP BY v", 4, 0);
    trials += fault_sweep(db, "SELECT SUM(DISTINCT k),COUNT(DISTINCT v) FROM t", 1, 0);
    CHECK(mkdtemp(path) != NULL && rmdir(path) == 0);
    CHECK(db_set_temp_directory(db, path) == DB_OK && db_prepare(db, query, &s) == DB_OK);
    CHECK(db_set_temp_directory(db, NULL) == DB_OK);
    CHECK(consume(s, &count) == DB_IO && open_files() == files);
    sql(db, "UPDATE t SET k=k WHERE k=0");
    CHECK(mkdir(path, 0700) == 0);
    if (geteuid() != 0) {
        CHECK(chmod(path, 0500) == 0 && consume(s, &count) == DB_IO);
        CHECK(open_files() == files && chmod(path, 0700) == 0);
    }
    CHECK(consume(s, &count) == DB_DONE && count == 3);
    CHECK(rmdir(path) == 0 && open_files() == files);
    db_finalize(s); CHECK(db_close(db) == DB_OK);
    trials += sealed_sweeps();
    printf("Temporary sort I/O failures checked: %lu, plain and sealed\n", trials);
    return EXIT_SUCCESS;
}
