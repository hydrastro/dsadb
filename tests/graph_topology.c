/* Native topology contracts and cleanup tested independently of Python. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_topology.c:%d: %s\n", \
    __LINE__, #x); exit(EXIT_FAILURE); } } while (0)
#define CHAIN "SELECT 0,value,0,0 FROM generate_series(-5,58) UNION ALL " \
    "SELECT 1,0-value,value,value+1 FROM generate_series(-5,57)"
#define RING CHAIN " UNION ALL SELECT 1,300,58,-5"

static void empty(const db_graph_topology_t *r)
{
    CHECK(!r->rows && !r->count && !r->runnable && !r->layers && !r->cycle && !r->cycle_count);
}

static db_stmt_t *prepare(db_t *db, const char *sql)
{
    db_stmt_t *s;
    if (db_prepare(db, sql, &s) != DB_OK) {
        fprintf(stderr, "%s\n%s\n", db_last_error(db)->message, sql);
        exit(EXIT_FAILURE);
    }
    return s;
}

static void test_contract(void)
{
    db_t *db;
    db_stmt_t *s;
    db_graph_topology_t r;
    db_graph_closures_t closures;
    long id;
    size_t i;
    CHECK(db_open(NULL, &db) == DB_OK);
    CHECK(db_graph_topology_run(NULL, 0, NULL, &r) == DB_STATE);
    empty(&r);
    s = prepare(db, RING " WHERE ?=1");
    CHECK(db_bind_integer(s, 1, 1) == DB_OK);
    CHECK(db_graph_topology_run(s, 127, NULL, &r) == DB_LIMIT);
    empty(&r);
    CHECK(db_graph_topology_run(s, 128, NULL, &r) == DB_OK);
    CHECK(r.count == 64 && r.runnable == 0 && r.layers == 0 && r.cycle_count == 65);
    CHECK(r.cycle[0] == -5 && r.cycle[64] == -5);
    for (i = 0; i < r.count; ++i) {
        CHECK(r.rows[i].layer == DB_GRAPH_UNREACHABLE);
        CHECK(r.rows[i].vertex == (long)i-5 && r.cycle[i] == r.rows[i].vertex);
    }
    db_graph_topology_free(db, &r);
    empty(&r);
    memset(&closures, 0, sizeof(closures));
    id = 300;
    closures.edges = &id;
    closures.edge_count = 1;
    CHECK(db_graph_topology_run(s, 128, &closures, &r) == DB_OK);
    CHECK(r.count == 64 && r.runnable == 64 && r.layers == 64);
    CHECK(r.cycle == NULL && r.cycle_count == 0);
    for (i = 0; i < r.count; ++i) CHECK(r.rows[i].layer == i);
    db_graph_topology_free(db, &r);
    CHECK(db_bind_integer(s, 1, 0) == DB_OK);
    CHECK(db_graph_topology_run(s, 127, NULL, &r) == DB_OK);
    CHECK(r.runnable == 64 && r.layers == 64 && r.cycle == NULL);
    db_graph_topology_free(db, &r);
    db_finalize(s);
    s = prepare(db, "SELECT 0,1,1,'bad'");
    CHECK(db_graph_topology_run(s, (size_t)-1, NULL, &r) == DB_TYPE);
    empty(&r);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

typedef struct faults {
    size_t calls, blocks, fail;
} faults_t;

static void *allocate(size_t bytes, void *u)
{
    faults_t *f;
    void *p;
    f = (faults_t *)u;
    if (++f->calls == f->fail) return NULL;
    p = malloc(bytes);
    if (p) ++f->blocks;
    return p;
}

static void release(void *p, void *u)
{
    faults_t *f;
    f = (faults_t *)u;
    if (p) {
        CHECK(f->blocks);
        --f->blocks;
        free(p);
    }
}

static int interrupted(void *u)
{
    size_t *left;
    left = (size_t *)u;
    return !--*left;
}

static void test_failure(void)
{
    db_config_t config;
    db_graph_topology_t r;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, n, cancel_after;
    faults_t f;
    size_t killed;
    for (i = 0, n = 1; i <= n; ++i) {
        memset(&f, 0, sizeof(f));
        db_config_init(&config);
        config.allocate = allocate;
        config.release = release;
        config.allocator_user = &f;
        CHECK(db_open(&config, &db) == DB_OK);
        s = prepare(db, RING);
        if (i) f.fail = f.calls + i;
        f.calls = i ? f.calls : 0;
        status = db_graph_topology_run(s, (size_t)-1, NULL, &r);
        if (!i) n = f.calls;
        if (status == DB_OK) {
            CHECK(r.cycle_count == 65 && r.runnable == 0);
            db_graph_topology_free(db, &r);
        } else {
            CHECK(i && status == DB_NOMEM);
            empty(&r);
        }
        f.fail = 0;
        CHECK(db_graph_topology_run(s, (size_t)-1, NULL, &r) == DB_OK);
        CHECK(r.cycle_count == 65);
        db_graph_topology_free(db, &r);
        db_finalize(s);
        CHECK(db_close(db) == DB_OK);
        CHECK(f.blocks == 0);
    }
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, RING);
    killed = 0;
    for (i = 1; i <= 3500; i += 17) {
        cancel_after = i;
        db_set_progress_handler(db, 1, interrupted, &cancel_after);
        status = db_graph_topology_run(s, (size_t)-1, NULL, &r);
        if (status == DB_OK) db_graph_topology_free(db, &r);
        else { CHECK(status == DB_CANCELLED); empty(&r); ++killed; }
        db_set_progress_handler(db, 0, NULL, NULL);
    }
    CHECK(killed > 20);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    printf("topology: %lu allocation positions and %lu cancellation points checked\n",
           (unsigned long)n, (unsigned long)killed);
}

int main(void)
{
    test_contract();
    test_failure();
    return EXIT_SUCCESS;
}
