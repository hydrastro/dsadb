#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define ROWS 10000
#define TOP 10

typedef struct result { long values[TOP]; int count; } result_t;

static void fail(const char *message)
{
    fprintf(stderr, "%s\n", message);
    exit(EXIT_FAILURE);
}

static void collect(result_t *result, long value)
{
    if (!result || result->count == TOP) fail("unexpected result cardinality");
    result->values[result->count++] = value;
}

#ifdef USE_SQLITE
#include <sqlite3.h>
typedef sqlite3_stmt statement;
static sqlite3 *db;
#define ENGINE "sqlite"
#define VERSION sqlite3_libversion()

static void ok(int rc)
{
    if (rc != SQLITE_OK) fail(db ? sqlite3_errmsg(db) : "SQLite open failed");
}

static statement *prepare(const char *sql)
{
    statement *s;
    ok(sqlite3_prepare_v2(db, sql, -1, &s, NULL));
    return s;
}

static void bind(statement *s, int i, int n) { ok(sqlite3_bind_int(s, i, n)); }
static void finish(statement *s) { ok(sqlite3_finalize(s)); }

static void run(statement *s, result_t *result)
{
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        if (sqlite3_column_type(s, 0) != SQLITE_INTEGER) fail("expected INTEGER");
        collect(result, (long)sqlite3_column_int(s, 0));
    }
    if (rc != SQLITE_DONE) ok(rc);
    ok(sqlite3_reset(s));
}
#else
#include "db.h"
typedef db_stmt_t statement;
static db_t *db;
#define ENGINE "dsadb"
#define VERSION DB_VERSION

static void ok(int rc)
{
    if (rc != DB_OK) fail(db ? db_last_error(db)->message : db_status_name((db_status_t)rc));
}

static statement *prepare(const char *sql)
{
    statement *s;
    ok(db_prepare(db, sql, &s));
    return s;
}

static void bind(statement *s, int i, int n) { ok(db_bind_integer(s, i, n)); }
static void finish(statement *s) { db_finalize(s); }

static void run(statement *s, result_t *result)
{
    size_t i;
    int rc;
    const db_batch_t *b;
    ok(db_execute(s));
    while ((rc = db_next(s, &b)) == DB_ROW) {
        for (i = 0; i < b->row_count; i++) {
            if (b->columns[0].type != DB_INTEGER || !b->columns[0].valid[i]) fail("expected INTEGER");
            collect(result, b->columns[0].integers[i]);
        }
    }
    if (rc != DB_DONE) ok(rc);
}
#endif

static double now(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) fail("monotonic clock unavailable");
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int compare(const void *a, const void *b)
{
    double x, y;
    x = *(const double *)a;
    y = *(const double *)b;
    return (x > y) - (x < y);
}

static const char *names[] = {"point", "scan", "topn", "count"};
static const char *queries[] = {
    "SELECT v FROM t WHERE id=?", "SELECT SUM(v) FROM t",
    "SELECT id FROM t ORDER BY v LIMIT 10", "SELECT COUNT(*) FROM t"
};

static void measure(int kind, const int top[TOP])
{
    int i, j, r, n, key;
    unsigned long checksum;
    long expected;
    double start, elapsed, total, times[2000];
    result_t result;
    statement *s;
    s = prepare(queries[kind]);
    n = kind == 0 || kind == 3 ? 2000 : 1000;
    for (r = 0; r < 3; r++) {
        checksum = 0;
        total = 0;
        for (i = -10; i < n; i++) {
            key = ((i + 10) * 7919) % ROWS;
            result.count = 0;
            start = now();
            if (kind == 0) bind(s, 1, key);
            run(s, &result);
            elapsed = now() - start;
            if (result.count != (kind == 2 ? TOP : 1)) fail("wrong result count");
            for (j = 0; j < result.count; j++) {
                if (kind == 0) expected = (7919L * key) % ROWS;
                else if (kind == 1) expected = (long)ROWS * (ROWS-1) / 2;
                else if (kind == 2) expected = top[j];
                else expected = ROWS;
                if (result.values[j] != expected) fail("incorrect native benchmark result");
                if (i >= 0) checksum += (unsigned long)result.values[j];
            }
            if (i >= 0) { times[i] = elapsed * 1e6; total += elapsed; }
        }
        if (total <= 0) fail("elapsed time below clock resolution");
        qsort(times, (size_t)n, sizeof(*times), compare);
        printf("{\"engine\":\"%s\",\"version\":\"%s\",\"workload\":\"%s\","
               "\"repeat\":%d,\"samples\":%d,\"p50_us\":%.4f,\"p95_us\":%.4f,\"p99_us\":%.4f,"
               "\"ops_per_query_second\":%.4f,\"checksum\":%lu}\n",
               ENGINE, VERSION, names[kind], r, n, times[(50*n+99)/100-1], times[(95*n+99)/100-1],
               times[(99*n+99)/100-1], n/total, checksum);
    }
    finish(s);
}

int main(void)
{
    int i, value, top[TOP];
    statement *s;
#ifdef USE_SQLITE
    ok(sqlite3_open(":memory:", &db));
#else
    ok(db_open(NULL, &db));
#endif
    s = prepare("CREATE TABLE t(id INTEGER PRIMARY KEY,v INTEGER)");
    run(s, NULL); finish(s);
    s = prepare("INSERT INTO t VALUES(?,?)");
    for (i = 0; i < ROWS; i++) {
        value = (7919*i) % ROWS;
        if (value < TOP) top[value] = i;
        bind(s, 1, i); bind(s, 2, value); run(s, NULL);
    }
    finish(s);
    for (i = 0; i < 4; i++) measure(i, top);
#ifdef USE_SQLITE
    ok(sqlite3_close(db));
#else
    ok(db_close(db));
#endif
    return EXIT_SUCCESS;
}
