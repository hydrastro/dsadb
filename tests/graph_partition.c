/* Exercise the standalone component adapter through DSADB's public API. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_partition.c:%d: %s\n", \
    __LINE__, #x); exit(EXIT_FAILURE); } } while (0)

#define SELECT_GRAPH "SELECT 0,id,0,0 FROM gv UNION ALL SELECT 1,id,src,dst FROM ge"

static db_stmt_t *prepare(db_t *db, const char *sql)
{
    db_stmt_t *s;
    if (db_prepare(db, sql, &s) != DB_OK) {
        fprintf(stderr, "%s\n%s\n", db_last_error(db)->message, sql);
        exit(EXIT_FAILURE);
    }
    return s;
}

static void execute(db_t *db, const char *sql)
{
    db_stmt_t *s;
    s = prepare(db, sql);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static void tables(db_t *db)
{
    execute(db, "CREATE TABLE gv(id INT PRIMARY KEY)");
    execute(db, "CREATE TABLE ge(id INT PRIMARY KEY,src INT,dst INT)");
}

static void empty(db_graph_partition_t *r)
{
    CHECK(!r->rows && !r->count && !r->groups);
}

static void invalid(db_t *db, const char *sql, db_status_t error)
{
    db_graph_partition_t r;
    db_stmt_t *s;
    s = prepare(db, sql);
    CHECK(db_graph_partition_run(s, DB_GRAPH_STRONG, &r) == error);
    empty(&r);
    db_finalize(s);
}

static void test_validation(void)
{
    db_t *db;
    db_stmt_t *s;
    db_graph_partition_t r;
    CHECK(db_open(NULL, &db) == DB_OK);
    tables(db);
    invalid(db, "SELECT 0,1,1", DB_STATE);
    invalid(db, "SELECT 0,1,1,'bad'", DB_TYPE);
    invalid(db, "SELECT 2,1,1,1", DB_TYPE);
    invalid(db, "SELECT 1,1,1,CAST(NULL AS INTEGER)", DB_TYPE);
    invalid(db, "SELECT 0,CAST(NULL AS INTEGER),1,1", DB_TYPE);
    invalid(db, "SELECT 0,4,0,0 UNION ALL SELECT 0,4,0,0", DB_CONSTRAINT);
    invalid(db, "SELECT 1,4,0,0 UNION ALL SELECT 1,4,0,0", DB_CONSTRAINT);
    invalid(db, "SELECT 1,2147483647,0,0 UNION ALL SELECT 1,-2147483648,0,0 "
                "UNION ALL SELECT 1,2147483647,1,1", DB_CONSTRAINT);
    invalid(db, "INSERT INTO gv VALUES(8)", DB_STATE);
    s = prepare(db, SELECT_GRAPH);
    CHECK(db_graph_partition_run(s, (db_graph_connectivity_t)9, &r) == DB_RANGE);
    empty(&r);
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_OK);
    empty(&r);
    db_finalize(s);
    execute(db, "INSERT INTO gv VALUES(0),(2147483647),(-2147483648)");
    execute(db, "INSERT INTO ge VALUES(0,0,-2147483648),(-1,0,2147483647),(1,-2147483648,0)");
    s = prepare(db, "SELECT 1,id,src,dst FROM ge WHERE id>=? UNION ALL SELECT 0,id,0,0 FROM gv");
    CHECK(db_bind_integer(s, 1, 0) == DB_OK);
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_OK);
    CHECK(r.groups == 2 && r.count == 3 && r.rows[0].vertex == DB_INTEGER_MIN);
    CHECK(r.rows[1].label == DB_INTEGER_MIN && r.rows[2].label == DB_INTEGER_MAX);
    db_graph_partition_free(db, &r);
    CHECK(db_bind_integer(s, 1, -1) == DB_OK);
    CHECK(db_graph_partition_run(s, DB_GRAPH_STRONG, &r) == DB_OK);
    CHECK(r.groups == 2 && r.rows[1].label == DB_INTEGER_MIN && r.rows[2].label == DB_INTEGER_MAX);
    db_graph_partition_free(db, &r);
    execute(db, "BEGIN");
    execute(db, "DELETE FROM gv WHERE id=0");
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_OK);
    CHECK(r.count == 2 && r.groups == 2);
    db_graph_partition_free(db, &r);
    execute(db, "ROLLBACK");
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_OK);
    CHECK(r.count == 3 && r.groups == 1 && r.rows[2].label == DB_INTEGER_MIN);
    db_graph_partition_free(db, &r);
    db_graph_partition_free(db, &r);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

static void test_deep(void)
{
    db_t *db;
    db_stmt_t *s;
    db_graph_partition_t r;
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, "SELECT 0,value,0,0 FROM generate_series(1,50000) UNION ALL "
                    "SELECT 1,value,value,value+1 FROM generate_series(1,49999) UNION ALL "
                    "SELECT 1,0,50000,1");
    CHECK(db_graph_partition_run(s, DB_GRAPH_STRONG, &r) == DB_OK);
    CHECK(r.count == 50000 && r.groups == 1 && r.rows[49999].label == 1);
    db_graph_partition_free(db, &r);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

static void test_role(void)
{
    db_t *db;
    db_graph_partition_t r;
    db_stmt_t *s;
    CHECK(db_open(NULL, &db) == DB_OK);
    tables(db);
    execute(db, "INSERT INTO gv VALUES(1),(2),(3),(4)");
    execute(db, "INSERT INTO ge VALUES(1,1,2),(2,2,3),(3,3,1),(4,1,3),(5,3,4)");
    execute(db, "CREATE ROLE ann");
    execute(db, "GRANT SELECT ON gv TO ann");
    execute(db, "GRANT SELECT ON ge TO ann");
    execute(db, "ALTER TABLE gv ENABLE ROW LEVEL SECURITY");
    execute(db, "ALTER TABLE ge ENABLE ROW LEVEL SECURITY");
    execute(db, "CREATE POLICY vs ON gv USING (id<>2)");
    execute(db, "CREATE POLICY es ON ge USING (id<>4)");
    s = prepare(db, SELECT_GRAPH);
    CHECK(db_graph_partition_run(s, DB_GRAPH_STRONG, &r) == DB_OK);
    CHECK(r.count == 4 && r.groups == 2);
    db_graph_partition_free(db, &r);
    execute(db, "SET SESSION AUTHORIZATION ann");
    /* Role changes invalidate the prepared projection. No previous
     * result may survive the failure or be reused under the new role. */
    CHECK(db_graph_partition_run(s, DB_GRAPH_STRONG, &r) == DB_STATE);
    empty(&r);
    db_finalize(s);
    s = prepare(db, SELECT_GRAPH);
    CHECK(db_graph_partition_run(s, DB_GRAPH_STRONG, &r) == DB_OK);
    CHECK(r.count == 3 && r.groups == 3 && r.rows[1].vertex == 3);
    db_graph_partition_free(db, &r);
    execute(db, "SET SESSION AUTHORIZATION DEFAULT");
    execute(db, "REVOKE SELECT ON ge FROM ann");
    execute(db, "SET SESSION AUTHORIZATION ann");
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_STATE);
    empty(&r);
    db_finalize(s);
    s = prepare(db, SELECT_GRAPH);
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_DENIED);
    empty(&r);
    execute(db, "SET SESSION AUTHORIZATION DEFAULT");
    db_finalize(s);
    s = prepare(db, SELECT_GRAPH);
    CHECK(db_graph_partition_run(s, DB_GRAPH_WEAK, &r) == DB_OK);
    CHECK(r.count == 4 && r.groups == 1);
    db_graph_partition_free(db, &r);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

#define N 15
static unsigned long seed = 121UL;

static int pick(int n)
{
    seed = (1664525UL * seed + 1013904223UL) & 0xffffffffUL;
    return (int)((seed >> 8) % (unsigned long)n);
}

static void test_random(int stride)
{
    db_graph_partition_t r;
    db_t *db;
    db_stmt_t *s;
    int trial, k, i, j, m, a, b, mode;
    int connected[N][N], reach[N][N];
    size_t groups;
    char sql[100];
    CHECK(db_open(NULL, &db) == DB_OK);
    tables(db);
    sprintf(sql, "INSERT INTO gv SELECT value*%d FROM generate_series(-7,7)", stride);
    execute(db, sql);
    s = prepare(db, SELECT_GRAPH);
    for (trial = 0; trial < 120; trial++) {
        memset(connected, 0, sizeof(connected));
        m = pick(65);
        execute(db, "BEGIN");
        for (i = 0; i < m; i++) {
            a = pick(N+2);
            b = pick(N+2);
            if (a < N && b < N) connected[a][b] = 1;
            sprintf(sql, "INSERT INTO ge VALUES(%d,%d,%d)", (m-i)*stride, (a-7)*stride, (b-7)*stride);
            execute(db, sql);
        }
        for (mode = 0; mode <= 1; mode++) {
            for (i = 0; i < N; i++)
                for (j = 0; j < N; j++)
                    reach[i][j] = i == j || connected[i][j] || (!mode && connected[j][i]);
            for (k = 0; k < N; k++)
                for (i = 0; i < N; i++)
                    for (j = 0; j < N; j++)
                        if (reach[i][k] && reach[k][j]) reach[i][j] = 1;
            CHECK(db_graph_partition_run(s, mode ? DB_GRAPH_STRONG : DB_GRAPH_WEAK, &r) == DB_OK);
            CHECK(r.count == N);
            groups = 0;
            for (i = 0; i < N; i++) {
                for (j = 0; j < i; j++) if (reach[i][j] && reach[j][i]) break;
                CHECK(r.rows[i].vertex == (i-7)*stride && r.rows[i].label == (j-7)*stride);
                if (i == j) groups++;
            }
            CHECK(r.groups == groups);
            db_graph_partition_free(db, &r);
        }
        execute(db, "ROLLBACK");
    }
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

typedef struct faults {
    size_t calls, blocks, fail;
} faults_t;

static void *allocate(size_t bytes, void *user)
{
    faults_t *f;
    void *p;
    f = (faults_t *)user;
    if (++f->calls == f->fail) return NULL;
    p = malloc(bytes);
    if (p) f->blocks++;
    return p;
}

static void release(void *p, void *user)
{
    faults_t *f;
    f = (faults_t *)user;
    if (p) {
        CHECK(f->blocks);
        f->blocks--;
        free(p);
    }
}

#define CHAIN "SELECT 0,value,0,0 FROM generate_series(-5,58) UNION ALL " \
    "SELECT 1,0-value,value,value+1 FROM generate_series(-5,57)"

static void check_chain(db_graph_partition_t *r, db_graph_connectivity_t mode)
{
    CHECK(r->count == 64 && r->groups == (mode == DB_GRAPH_WEAK ? 1 : 64));
    CHECK(r->rows[63].vertex == 58 && r->rows[63].label == (mode == DB_GRAPH_WEAK ? -5 : 58));
}

static int stop(void *user)
{
    size_t *left;
    left = (size_t *)user;
    return --*left == 0;
}

static void test_failures(db_graph_connectivity_t mode)
{
    db_graph_partition_t r;
    db_config_t config;
    faults_t f;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, n, failed, left;
    failed = 0;
    for (i = 1; i < 512; i++) {
        memset(&f, 0, sizeof(f));
        db_config_init(&config);
        config.allocate = allocate;
        config.release = release;
        config.allocator_user = &f;
        CHECK(db_open(&config, &db) == DB_OK);
        s = prepare(db, CHAIN);
        f.calls = 0;
        f.fail = i;
        status = db_graph_partition_run(s, mode, &r);
        n = f.calls;
        f.fail = 0;
        if (status == DB_OK) check_chain(&r, mode);
        else {
            CHECK(status == DB_NOMEM);
            empty(&r);
            failed++;
        }
        db_graph_partition_free(db, &r);
        CHECK(db_graph_partition_run(s, mode, &r) == DB_OK);
        check_chain(&r, mode);
        db_graph_partition_free(db, &r);
        db_finalize(s);
        CHECK(db_close(db) == DB_OK && f.blocks == 0);
        if (i > n) break;
    }
    CHECK(i < 512 && failed > 0);
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, CHAIN);
    for (i = 1; i < 20000; i += 13) {
        left = i;
        db_set_progress_handler(db, 1, stop, &left);
        status = db_graph_partition_run(s, mode, &r);
        db_set_progress_handler(db, 0, NULL, NULL);
        if (status == DB_OK) {
            check_chain(&r, mode);
            db_graph_partition_free(db, &r);
            break;
        }
        CHECK(status == DB_CANCELLED);
        empty(&r);
        CHECK(db_graph_partition_run(s, mode, &r) == DB_OK);
        check_chain(&r, mode);
        db_graph_partition_free(db, &r);
    }
    CHECK(i > 1 && i < 20000);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    db_config_init(&config);
    config.memory_limit = 512UL * 1024UL;
    CHECK(db_open(&config, &db) == DB_OK);
    s = prepare(db, "SELECT 0,value,0,0 FROM generate_series(1,100000)");
    CHECK(db_graph_partition_run(s, mode, &r) == DB_LIMIT);
    empty(&r);
    db_finalize(s);
    s = prepare(db, CHAIN);
    CHECK(db_graph_partition_run(s, mode, &r) == DB_OK);
    check_chain(&r, mode);
    db_graph_partition_free(db, &r);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    printf("%s: %lu allocation failures, %lu cancellations and a budget rejection\n",
           mode == DB_GRAPH_WEAK ? "weak" : "strong", (unsigned long)failed, (unsigned long)((i-1)/13));
}

int main(void)
{
    test_validation();
    test_role();
    test_deep();
    test_random(1);
    test_random(7919);
    test_failures(DB_GRAPH_WEAK);
    test_failures(DB_GRAPH_STRONG);
    puts("PASS native graph components, including 240 random graphs in both modes");
    return EXIT_SUCCESS;
}
