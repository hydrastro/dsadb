#include "db.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int checks;
static db_t *fixture;

static void check(int ok, const char *expression, int line)
{
    const db_error_t *error;
    ++checks;
    if (ok) return;
    error = fixture ? db_last_error(fixture) : NULL;
    fprintf(stderr, "vector ANN:%d: %s (%s)\n", line, expression,
            error ? error->message : "no db");
    exit(1);
}
#define CHECK(x) check(!!(x), #x, __LINE__)

static db_stmt_t *prepare(const char *sql)
{
    db_stmt_t *s;
    s = NULL;
    CHECK(db_prepare(fixture, sql, &s) == DB_OK);
    CHECK(s != NULL);
    return s;
}

static void execute(const char *sql)
{
    db_stmt_t *s;
    s = prepare(sql);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static db_vector_knn_t *build(const char *sql, size_t max_rows)
{
    db_stmt_t *s;
    db_vector_knn_t *index;
    db_status_t status;
    index = NULL;
    s = prepare(sql);
    status = db_vector_knn_build(s, 2, 8, max_rows, &index);
    CHECK(status == DB_OK);
    CHECK(index != NULL);
    db_finalize(s);
    return index;
}

static size_t search(db_vector_knn_t *index, const double *q, size_t k,
                     const db_vector_ann_options_t *opts, db_vector_neighbor_t *hits,
                     db_vector_knn_stats_t *stats)
{
    size_t count;
    CHECK(db_vector_knn_search(index, q, 2, k, opts, hits, &count, stats) == DB_OK);
    return count;
}

static int stopped(void *arg)
{
    (void)arg;
    return 1;
}

static void *fault_allocate(size_t size, void *arg)
{
    long *allow;
    allow = (long *)arg;
    if (*allow < 0) return malloc(size);
    if (*allow == 0) return NULL;
    --*allow;
    return malloc(size);
}

static void fault_release(void *pointer, void *arg)
{
    (void)arg;
    free(pointer);
}

static void limits(void)
{
    db_stmt_t *s;
    db_vector_knn_t *index;
    db_vector_knn_stats_t stats;
    db_vector_neighbor_t hits[6], oracle[6];
    db_vector_ann_options_t opts;
    db_session_t *session;
    const db_batch_t *batch;
    double q[2], zero[2];
    size_t count, i;
    db_memory_stats_t before, after;
    execute("CREATE TABLE v(id INTEGER PRIMARY KEY, vec VECTOR(2), mine BOOLEAN)");
    execute("INSERT INTO v VALUES (2,'[1,0]',TRUE), (1,'[1.75e308,0]',FALSE), (3,'[0,1e-300]',TRUE), "
            "(4,'[-1,0]',TRUE), (5,'[0,0]',TRUE), (6,NULL,TRUE)");
    index = build("SELECT id,vec FROM v", 6);
    CHECK(db_close(fixture) == DB_BUSY);
    q[0] = 1.0; q[1] = 0.0;
    zero[0] = zero[1] = 0.0;
    count = search(index, q, 6, NULL, oracle, &stats);
    CHECK(count == 4 && stats.indexed == 4 && stats.examined == 4 && stats.buckets_probed == 0);
    CHECK(oracle[0].id == 1 && oracle[1].id == 2 && oracle[2].id == 3 && oracle[3].id == 4);
    CHECK(oracle[0].distance == 0.0 && oracle[1].distance == 0.0 && oracle[2].distance == 1.0 &&
          oracle[3].distance == 2.0);
    /* Check exhaustive scores with independent SQL. Rebuild after that
     * SQL even though it was a read, as required by the v1 visibility fence. */
    s = prepare("SELECT id,vec <=> '[1,0]' AS dist FROM v "
                "WHERE vec IS NOT NULL AND VECTOR_NORM(vec)>0 ORDER BY dist,id");
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &batch) == DB_ROW && batch->row_count == count);
    for (i = 0; i < count; i++) {
        CHECK(batch->columns[0].integers[i] == oracle[i].id);
        CHECK(fabs(strtod(batch->columns[1].texts[i].data, NULL) - oracle[i].distance) < 1e-12);
    }
    db_finalize(s);
    CHECK(db_vector_knn_search(index, q, 2, 6, NULL, hits, &count, &stats) == DB_STATE && count == 0);
    db_vector_knn_free(index);
    index = build("SELECT id,vec FROM v", 6);
    opts.hamming_radius = 0; opts.max_candidates = 1;
    count = search(index, q, 6, &opts, hits, &stats);
    CHECK(count == 1 && stats.examined == 1 && stats.buckets_probed == 1 && hits[0].id == 1);
    opts.hamming_radius = 2; opts.max_candidates = 6;
    count = search(index, q, 1, &opts, hits, &stats);
    CHECK(count == 1 && hits[0].id == 1 && stats.examined <= 4 && stats.buckets_probed == 37);
    opts.hamming_radius = 3;
    CHECK(db_vector_knn_search(index, q, 2, 6, &opts, hits, &count, &stats) == DB_RANGE && count == 0);
    CHECK(db_vector_knn_search(index, zero, 2, 6, NULL, hits, &count, &stats) == DB_RANGE && count == 0);
    CHECK(db_vector_knn_search(index, q, 1, 6, NULL, hits, &count, &stats) == DB_RANGE && count == 0);
    CHECK(db_vector_knn_search(index, q, 2, (size_t)-1, NULL, hits, &count, &stats) == DB_RANGE && count == 0);
    db_memory_stats(fixture, &before);
    db_set_progress_handler(fixture, 1, stopped, NULL);
    CHECK(db_vector_knn_search(index, q, 2, 6, NULL, hits, &count, &stats) == DB_CANCELLED &&
          count == 0 && stats.examined == 0);
    db_set_progress_handler(fixture, 0, NULL, NULL);
    db_memory_stats(fixture, &after);
    CHECK(before.used == after.used);
    CHECK(db_session_new(fixture, &session) == DB_OK);
    CHECK(db_session_use(fixture, session) == DB_OK);
    CHECK(db_vector_knn_search(index, q, 2, 6, NULL, hits, &count, &stats) == DB_DENIED && count == 0);
    CHECK(db_session_use(fixture, NULL) == DB_OK);
    CHECK(db_session_free(fixture, session) == DB_OK);
    db_vector_knn_free(index);
    index = build("SELECT id,vec FROM v", 6);
    execute("UPDATE v SET vec='[0,-1]' WHERE id=2");
    CHECK(db_vector_knn_search(index, q, 2, 6, NULL, hits, &count, &stats) == DB_STATE && count == 0);
    db_memory_stats(fixture, &before);
    db_vector_knn_free(index);
    db_memory_stats(fixture, &after);
    CHECK(after.used < before.used);
    s = prepare("SELECT id,vec FROM v");
    CHECK(db_vector_knn_build(s, 2, 8, 2, &index) == DB_LIMIT && index == NULL);
    CHECK(db_vector_knn_build(s, 1, 8, 6, &index) == DB_TYPE && index == NULL);
    db_set_progress_handler(fixture, 1, stopped, NULL);
    CHECK(db_vector_knn_build(s, 2, 8, 6, &index) == DB_CANCELLED && index == NULL);
    db_set_progress_handler(fixture, 0, NULL, NULL);
    CHECK(db_vector_knn_build(s, 2, 8, 6, &index) == DB_OK && index != NULL);
    db_vector_knn_free(index);
    execute("BEGIN");
    CHECK(db_vector_knn_build(s, 2, 8, 6, &index) == DB_STATE && index == NULL);
    execute("ROLLBACK");
    db_finalize(s);
    s = prepare("SELECT 1,vec FROM v");
    CHECK(db_vector_knn_build(s, 2, 8, 6, &index) == DB_CONSTRAINT && index == NULL);
    db_finalize(s);
    s = prepare("SELECT id,CAST(ARRAY[NULL,CAST(1 AS DOUBLE PRECISION)] AS DOUBLE PRECISION ARRAY) FROM v");
    CHECK(db_vector_knn_build(s, 2, 8, 6, &index) == DB_TYPE && index == NULL);
    db_finalize(s);
    s = prepare("SELECT id,vec FROM v WHERE mine=?");
    CHECK(db_bind_boolean(s, 1, 1) == DB_OK);
    CHECK(db_vector_knn_build(s, 2, 8, 6, &index) == DB_OK && index != NULL);
    db_finalize(s);
    CHECK(search(index, q, 6, NULL, hits, &stats) == 3);
    CHECK(hits[0].id == 2 || hits[0].id == 3);
    db_vector_knn_free(index);
}

static void visibility(void)
{
    db_vector_knn_t *index, *rejected;
    db_vector_neighbor_t hits[6];
    db_vector_knn_stats_t stats;
    db_session_t *session;
    db_stmt_t *s;
    const db_batch_t *batch;
    double q[2];
    size_t count;
    q[0] = 1.; q[1] = 0.;
    execute("CREATE ROLE ann_reader");
    execute("GRANT SELECT ON v TO ann_reader");
    execute("SET SESSION AUTHORIZATION ann_reader");
    index = build("SELECT id,vec FROM v WHERE mine", 5);
    CHECK(search(index, q, 6, NULL, hits, &stats) == 3);
    CHECK(stats.indexed == 3 && hits[0].id != 1 && hits[1].id != 1 && hits[2].id != 1);
    CHECK(db_session_new(fixture, &session) == DB_OK);
    CHECK(db_session_use(fixture, session) == DB_OK);
    execute("SET SESSION AUTHORIZATION ann_reader");
    CHECK(db_vector_knn_search(index, q, 2, 6, NULL, hits, &count, &stats) == DB_DENIED && count == 0);
    CHECK(db_session_use(fixture, NULL) == DB_OK);
    CHECK(db_session_free(fixture, session) == DB_OK);
    execute("SET SESSION AUTHORIZATION DEFAULT");
    execute("ALTER TABLE v ENABLE ROW LEVEL SECURITY");
    execute("CREATE POLICY only_mine ON v FOR SELECT TO ann_reader USING (mine AND CURRENT_USER = 'ann_reader')");
    execute("SET SESSION AUTHORIZATION ann_reader");
    s = prepare("SELECT id,vec FROM v");
    CHECK(db_vector_knn_build(s, 2, 8, 6, &rejected) == DB_DENIED && rejected == NULL);
    /* The policy works for an ordinary read. Only retention is denied. */
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &batch) == DB_ROW && batch->row_count == 5);
    CHECK(db_next(s, &batch) == DB_DONE);
    db_finalize(s);
    execute("SET SESSION AUTHORIZATION DEFAULT");
    execute("REVOKE SELECT ON v FROM ann_reader");
    CHECK(db_vector_knn_search(index, q, 2, 6, NULL, hits, &count, &stats) == DB_DENIED && count == 0);
    db_vector_knn_free(index);
    index = build("SELECT id,vec FROM v", 6);
    CHECK(search(index, q, 6, NULL, hits, &stats) == 4);
    db_vector_knn_free(index);
}

static void memory_limit(void)
{
    db_config_t config;
    db_stmt_t *s;
    db_vector_knn_t *index;
    db_status_t status;
    long allow;
    db_config_init(&config);
    config.allocator_user = &allow;
    config.allocate = fault_allocate;
    config.release = fault_release;
    allow = -1;
    CHECK(db_open(&config, &fixture) == DB_OK);
    execute("CREATE TABLE v(id INTEGER PRIMARY KEY, vec VECTOR(2))");
    execute("INSERT INTO v VALUES(1,'[1,0]'),(2,'[0,1]')");
    s = prepare("SELECT id,vec FROM v");
    for (allow = 0; allow < 30;) {
        long initial;
        initial = allow;
        status = db_vector_knn_build(s, 2, 8, 20, &index);
        allow = -1;
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status == DB_OK) {
            CHECK(index != NULL);
            db_vector_knn_free(index);
        } else CHECK(index == NULL);
        allow = initial + 1;
    }
    allow = -1;
    db_finalize(s);
    CHECK(db_close(fixture) == DB_OK);
    fixture = NULL;
}

static void allocator_budget(void)
{
    db_config_t config;
    db_stmt_t *s;
    db_vector_knn_t *index;
    db_memory_stats_t before, after;
    db_config_init(&config);
    config.memory_limit = 64 * 1024;
    CHECK(db_open(&config, &fixture) == DB_OK);
    /* A streaming projection is small, but copying its full candidate set
     * needs more than the entire engine budget. */
    s = prepare("SELECT value,CAST(ARRAY[1,2] AS DOUBLE PRECISION ARRAY) FROM generate_series(1,10000)");
    db_memory_stats(fixture, &before);
    CHECK(db_vector_knn_build(s, (size_t)-1, 8, 10000, &index) == DB_RANGE && index == NULL);
    CHECK(db_vector_knn_build(s, 2, 8, 10000, &index) == DB_LIMIT && index == NULL);
    db_memory_stats(fixture, &after);
    CHECK(after.peak <= config.memory_limit && after.used == before.used);
    db_finalize(s);
    CHECK(db_close(fixture) == DB_OK);
    fixture = NULL;
}

static void traversal_order(void)
{
    db_vector_knn_t *index;
    db_vector_neighbor_t hits[9];
    db_vector_knn_stats_t stats;
    db_vector_ann_options_t options;
    double query[2] = {1., 0.};
    CHECK(db_open(NULL, &fixture) == DB_OK);
    execute("CREATE TABLE order_probe(id INTEGER PRIMARY KEY, vec VECTOR(2))");
    execute("INSERT INTO order_probe VALUES(-2,'[1,0]'),(3,'[1,0]'),(7,'[1,0]'),"
            "(10,'[0,1]'),(12,'[-1,0]'),(13,'[0,0]'),(14,NULL)");
    /* The exhaustive stream sees larger IDs first. The heap and final
     * ordering must still use the same smaller-ID tie break. */
    index = build("SELECT id,vec FROM order_probe ORDER BY id DESC", 7);
    CHECK(search(index, query, 2, NULL, hits, &stats) == 2);
    CHECK(hits[0].id == -2 && hits[1].id == 3 && hits[0].distance == 0.0 && hits[1].distance == 0.0);
    CHECK(stats.indexed == 5 && stats.examined == 5 && stats.buckets_probed == 0);
    CHECK(search(index, query, 9, NULL, hits, &stats) == 5);
    CHECK(hits[0].id == -2 && hits[1].id == 3 && hits[2].id == 7 &&
          hits[3].id == 10 && hits[3].distance == 1.0 && hits[4].id == 12 && hits[4].distance == 2.0);
    options.hamming_radius = 0;
    options.max_candidates = 1;
    CHECK(search(index, query, 9, &options, hits, &stats) == 1);
    /* Capped bucket order remains by ID, not SQL projection order. */
    CHECK(hits[0].id == -2 && stats.examined == 1 && stats.buckets_probed == 1);
    db_vector_knn_free(index);
    CHECK(db_close(fixture) == DB_OK);
    fixture = NULL;
}

typedef struct probe_progress {
    unsigned calls, stop_at;
} probe_progress_t;

static int probe_poll(void *user)
{
    probe_progress_t *progress;
    progress = (probe_progress_t *)user;
    return ++progress->calls == progress->stop_at;
}

static void probe_cap(void)
{
    db_vector_knn_t *index;
    db_stmt_t *s;
    db_vector_neighbor_t hits[3];
    db_vector_knn_stats_t stats;
    db_vector_ann_options_t options;
    probe_progress_t progress;
    double query[2] = {1., 0.};
    size_t count;
    CHECK(db_open(NULL, &fixture) == DB_OK);
    s = prepare("SELECT value,CAST(ARRAY[1,0] AS DOUBLE PRECISION ARRAY) FROM generate_series(1,3)");
    CHECK(db_vector_knn_build(s, 2, 16, 3, &index) == DB_OK);
    db_finalize(s);
    options.hamming_radius = 2;
    options.max_candidates = 1;
    progress.calls = progress.stop_at = 0;
    db_set_progress_handler(fixture, 1, probe_poll, &progress);
    CHECK(search(index, query, 3, &options, hits, &stats) == 1);
    CHECK(hits[0].id == 1 && stats.examined == 1 && stats.buckets_probed == 1);
    /* Setup, the matching bucket and one candidate. Do not touch the 136
     * remaining masks once the cap is met, even just to poll cancellation. */
    CHECK(progress.calls == 3);
    progress.calls = 0; progress.stop_at = 4;
    options.max_candidates = 3;
    CHECK(db_vector_knn_search(index, query, 2, 3, &options, hits, &count, &stats) == DB_CANCELLED);
    CHECK(progress.calls == 4 && count == 0 && stats.examined == 0 && stats.buckets_probed == 0);
    db_set_progress_handler(fixture, 0, NULL, NULL);
    CHECK(search(index, query, 3, &options, hits, &stats) == 3);
    CHECK(hits[0].id == 1 && hits[1].id == 2 && hits[2].id == 3);
    db_vector_knn_free(index);
    CHECK(db_close(fixture) == DB_OK);
    fixture = NULL;
}

static void first_read(void)
{
    db_vector_knn_t *index;
    db_vector_neighbor_t hits[2];
    db_vector_knn_stats_t stats;
    double query[2] = {1., 2.};
    CHECK(db_open(NULL, &fixture) == DB_OK);
    /* There was no prior SQL execution to initialize the auth generation. */
    index = build("SELECT value,CAST(ARRAY[1,2] AS DOUBLE PRECISION ARRAY) FROM generate_series(1,2)", 2);
    CHECK(search(index, query, 2, NULL, hits, &stats) == 2 && stats.examined == 2);
    CHECK(hits[0].id == 1 && hits[1].id == 2);
    db_vector_knn_free(index);
    CHECK(db_close(fixture) == DB_OK);
    fixture = NULL;
}

int main(void)
{
    CHECK(db_open(NULL, &fixture) == DB_OK);
    limits();
    visibility();
    CHECK(db_close(fixture) == DB_OK);
    fixture = NULL;
    memory_limit();
    allocator_budget();
    first_read();
    traversal_order();
    probe_cap();
    printf("vector ANN: %d checks passed\n", checks);
    return 0;
}
