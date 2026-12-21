#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#define VERSION db_version()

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

static const char *names[] = {"point", "scan", "topn", "count", "point_miss"};
static const char *queries[] = {
    "SELECT v FROM t WHERE id=?", "SELECT SUM(v) FROM t",
    "SELECT id FROM t ORDER BY v LIMIT 10", "SELECT COUNT(*) FROM t", "SELECT v FROM t WHERE id=?"
};

static void measure(int kind, const int top[TOP])
{
    int i, j, r, n, key;
    unsigned long checksum, rng;
    long expected;
    double start, elapsed, total, times[2000];
    result_t result;
    statement *s;
    s = prepare(queries[kind]);
    n = kind == 0 || kind == 3 || kind == 4 ? 2000 : 1000;
    for (r = 0; r < 3; r++) {
        checksum = 0;
        total = 0;
        /* A random key each time (the same sequence for every engine). */
        rng = 2463534242UL + (unsigned long)r * 7919UL + (unsigned long)kind;
        for (i = -10; i < n; i++) {
            rng = (rng * 1103515245UL + 12345UL) & 0xFFFFFFFFUL;
            key = (int)((rng >> 8) % (unsigned long)ROWS);
            result.count = 0;
            start = now();
            if (kind == 0 || kind == 4) bind(s, 1, kind == 4 ? key + ROWS : key);
            run(s, &result);
            elapsed = now() - start;
            if (result.count != (kind == 2 ? TOP : kind == 4 ? 0 : 1)) fail("wrong result count");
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

/* One clock interval per block. Verify each stored answer after stopping
 * the clock. Report the distribution of block averages separately. */
static void point_blocks(int rows, int miss, const char *api)
{
    enum { BLOCK=512, BLOCKS=100 };
    result_t results[BLOCK];
    long keys[BLOCK];
    int i,b;
#ifndef USE_SQLITE
    db_integer_hit_t hits[BLOCK];
    int scalar = !strcmp(api, "scalar"), bulk = !strcmp(api, "bulk");
#endif
    unsigned long rng=17;
    double start,times[BLOCKS],total=0;
    statement *s=prepare(queries[0]);
    for (b=-1;b<BLOCKS;b++) {
        for (i=0;i<BLOCK;i++) {
            rng=(1664525UL*rng+1013904223UL)&0xffffffffUL;
            keys[i]=(int)(rng%(unsigned long)rows)+(miss ? rows : 0);
            results[i].count=0;
        }
        start=now();
#ifndef USE_SQLITE
        if (bulk) ok(db_lookup_integers(s,keys,BLOCK,hits));
        else if (scalar) {
            for (i=0;i<BLOCK;i++) {
                int rc;
                rc=db_lookup_integer(s,keys[i],&hits[i].value,&hits[i].valid);
                if (rc!=DB_ROW && rc!=DB_DONE) ok(rc);
                hits[i].found=rc==DB_ROW;
            }
        } else
#endif
        for (i=0;i<BLOCK;i++) {
            bind(s,1,(int)keys[i]);
            run(s,results+i);
        }
        start=now()-start;
#ifndef USE_SQLITE
        if (scalar || bulk) {
            for (i=0;i<BLOCK;i++) {
                if (hits[i].found && !hits[i].valid) fail("unexpected NULL in point block");
                results[i].count=hits[i].found;
                results[i].values[0]=hits[i].value;
            }
        }
#endif
        if (b>=0) { times[b]=start*1e6/BLOCK; total+=start; }
        for (i=0;i<BLOCK;i++)
            if (results[i].count!=(miss ? 0 : 1) ||
                (!miss && results[i].values[0]!=(long)((7919UL*(unsigned long)keys[i])%(unsigned long)rows)))
                fail("wrong result in point block");
    }
    finish(s);
    qsort(times,BLOCKS,sizeof(*times),compare);
    printf("{\"engine\":\"%s\",\"version\":\"%s\",\"workload\":\"%s\","
           "\"interface\":\"%s\",\"rows\":%d,\"block_size\":%d,\"blocks\":%d,\"median_block_us_per_op\":%.5f,"
           "\"ops_per_second\":%.3f}\n",ENGINE,VERSION,miss?"point_miss":"point",
           api,rows,BLOCK,BLOCKS,times[(BLOCKS-1)/2],BLOCK*BLOCKS/total);
}

int main(int argc, char **argv)
{
    int i, value, top[TOP], rows=ROWS;
    long requested;
    char *end;
    statement *s;
#ifndef USE_SQLITE
    db_config_t config;
#endif
    if (argc!=1) {
        if (argc!=3 || strcmp(argv[1],"--point-blocks")) fail("usage: benchmark [--point-blocks rows]");
        requested=strtol(argv[2],&end,10);
        if (*end || requested<1 || requested>1000000) fail("rows must be 1 through 1000000");
        rows=(int)requested;
    }
#ifdef USE_SQLITE
    ok(sqlite3_open(":memory:", &db));
#else
    db_config_init(&config);
    if (argc>1) config.memory_limit+=(size_t)rows*512;
    ok(db_open(&config, &db));
#endif
    s = prepare("CREATE TABLE t(id INTEGER PRIMARY KEY,v INTEGER)");
    run(s, NULL); finish(s);
    s = prepare("INSERT INTO t VALUES(?,?)");
    for (i = 0; i < rows; i++) {
        value = (int)((7919UL*(unsigned long)i) % (unsigned long)rows);
        if (value < TOP) top[value] = i;
        bind(s, 1, i); bind(s, 2, value); run(s, NULL);
    }
    finish(s);
    if (argc>1) {
        point_blocks(rows,0,"cursor"); point_blocks(rows,1,"cursor");
#ifndef USE_SQLITE
        point_blocks(rows,0,"scalar"); point_blocks(rows,1,"scalar");
        point_blocks(rows,0,"bulk"); point_blocks(rows,1,"bulk");
#endif
    }
    else for (i = 0; i < 5; i++) measure(i, top);
#ifdef USE_SQLITE
    ok(sqlite3_close(db));
#else
    ok(db_close(db));
#endif
    return EXIT_SUCCESS;
}
