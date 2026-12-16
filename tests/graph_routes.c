/* Native route ownership, exact costs, cancellation and retry. */
#include "db.h"
#include "graph_projection.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_routes.c:%d: %s\n", \
    __LINE__, #x); exit(EXIT_FAILURE); } } while (0)
#define CHAIN "SELECT 0,value*11,0,0,0 FROM generate_series(0,149) UNION ALL " \
    "SELECT 1,value,value*11,(value+1)*11,2147483647 FROM generate_series(0,148) UNION ALL " \
    "SELECT 1,-1-value,value*11,(value+1)*11,2147483647 FROM generate_series(0,148)"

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
    if (p) ++f->blocks;
    return p;
}

static void release(void *p, void *user)
{
    faults_t *f;
    f = (faults_t *)user;
    if (p) {
        CHECK(f->blocks);
        --f->blocks;
        free(p);
    }
}

static int stop(void *arg)
{
    size_t *left;
    left = (size_t *)arg;
    return --*left == 0;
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

static db_status_t closure_query(db_t *db, db_stmt_t *s, int mode)
{
    static const long seeds[] = {704, 1100, 0, 7};
    static const long targets[] = {1639, 693, 704, 1, 1639, 990};
    static const long vertices[] = {704, 9999};
    static const long edges[] = {-101, 9999};
    static const db_graph_closures_t closures = {vertices, edges, 2, 2};
    db_graph_nearest_t before, after;
    db_graph_route_options_t options;
    db_status_t status;
    size_t width = mode > 10 ? 2 : 1;
    db_graph_route_options_init(&options);
    options.paths = mode == 10 || mode == 12;
    options.closures = &closures;
    if (mode > 10)
        status = db_graph_compare_two(s, seeds, 4, targets, 6, &options, &before, &after);
    else status = db_graph_compare_closures(s, seeds, 4, targets, 6, &options, &before, &after);
    if (status != DB_OK) {
        CHECK(!before.rows && !before.paths && !before.count);
        CHECK(!after.rows && !after.paths && !after.count);
        return status;
    }
    if (mode > 10) {
        CHECK(before.count == 12 && after.count == 12);
        CHECK(before.rows[1].source == 704 && after.rows[1].hops == DB_GRAPH_UNREACHABLE);
        CHECK(before.rows[5].source == 0 && after.rows[5].hops == DB_GRAPH_UNREACHABLE);
        if (options.paths) CHECK(before.paths[1].count == 171 && !after.paths[1].count);
    } else CHECK(before.count == 6 && after.count == 6);
    CHECK(before.rows[0].source == 1100 && before.rows[0].hops == 49);
    CHECK(after.rows[0].source == 1100 && after.rows[0].hops == 49);
    CHECK(before.rows[width].source == 0 && after.rows[width].hops == 63);
    CHECK(before.rows[2 * width].hops == 0 && after.rows[2 * width].hops == DB_GRAPH_UNREACHABLE);
    CHECK(before.rows[3 * width].hops == DB_GRAPH_UNREACHABLE && after.rows[3 * width].hops == DB_GRAPH_UNREACHABLE);
    CHECK(before.rows[5 * width].source == 704 && after.rows[5 * width].hops == DB_GRAPH_UNREACHABLE);
    if (options.paths) {
        CHECK(before.paths[0].count == 99 && after.paths[0].count == 99);
        CHECK(before.paths[0].ids[1] == -101 && after.paths[0].ids[1] == 100);
        CHECK(before.paths[4 * width].ids != before.paths[0].ids);
        CHECK(after.paths[4 * width].ids != after.paths[0].ids);
        CHECK(before.paths[width].ids != after.paths[width].ids);
        CHECK(before.paths[2 * width].count == 1 && !after.paths[2 * width].ids);
    } else CHECK(!before.paths && !after.paths);
    db_graph_nearest_free(db, &before);
    db_graph_nearest_free(db, &after);
    return DB_OK;
}

static void closure_limits(void)
{
    static const long sources[] = {0, 704};
    static const long targets[] = {1639, 704};
    static const long bad[] = {4, 3};
    static const long removed[] = {704};
    db_graph_closures_t closed;
    db_graph_route_options_t options;
    db_graph_nearest_t a, b;
    db_stmt_t *s;
    db_t *db;
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, CHAIN);
    db_graph_route_options_init(&options);
    memset(&closed, 0, sizeof(closed));
    options.closures = &closed;
    closed.vertex_count = 1;
    CHECK(db_graph_compare_closures(s, sources, 2, targets, 2, &options, &a, &b) == DB_RANGE);
    CHECK(!a.count && !a.rows && !b.rows && !b.count);
    closed.vertices = bad;
    closed.vertex_count = 2;
    CHECK(db_graph_nearest_sources(s, sources, 2, targets, 2, &options, &b) == DB_RANGE);
    CHECK(!b.rows && !b.count);
    closed.vertices = NULL;
    closed.vertex_count = 0;
    options.max_output_ids = 343;
    CHECK(db_graph_compare_closures(s, sources, 2, targets, 2, &options, &a, &b) == DB_LIMIT);
    CHECK(!a.count && !a.rows && !a.paths && !b.rows && !b.count && !b.paths);
    options.max_output_ids = 344;
    CHECK(db_graph_compare_closures(s, sources, 2, targets, 2, &options, &a, &b) == DB_OK);
    CHECK(a.paths[0].count == 171 && b.paths[0].count == 171);
    db_graph_nearest_free(db, &a);
    db_graph_nearest_free(db, &b);
    closed.vertices = removed;
    closed.vertex_count = 1;
    options.max_output_ids = 172;
    CHECK(db_graph_compare_closures(s, sources, 2, targets, 2, &options, &a, &b) == DB_OK);
    CHECK(a.paths[1].count == 1 && !b.paths[0].count && !b.paths[1].count);
    db_graph_nearest_free(db, &a);
    db_graph_nearest_free(db, &b);
    CHECK(db_graph_compare_closures(s, sources, 2, NULL, 0, &options, &a, &b) == DB_OK);
    CHECK(!a.count && !b.count);
    CHECK(db_graph_compare_closures(s, NULL, 0, targets, 2, &options, &a, &b) == DB_OK);
    CHECK(a.count == 2 && b.count == 2 && b.rows[1].hops == DB_GRAPH_UNREACHABLE);
    db_graph_nearest_free(db, &a);
    db_graph_nearest_free(db, &b);
    CHECK(db_graph_compare_closures(s, sources, 2, targets, 2, &options, &a, &a) == DB_STATE);
    CHECK(!a.rows && !a.count && !a.paths);
    CHECK(closure_query(db, s, 10) == DB_OK);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    puts("PASS closure input, aggregate limits and distinct outputs");
}

static db_status_t two_query(db_t *db, db_stmt_t *s, int mode)
{
    static const long seeds[] = {704, 704, 0, 7};
    static const long targets[] = {1639, 693, 704, 1, 1639};
    db_graph_nearest_t result;
    db_graph_route_options_t options;
    db_status_t status;
    size_t i;
    db_graph_route_options_init(&options);
    options.paths = mode == 7;
    status = db_graph_nearest_two(s, seeds, 4, mode == 6 ? NULL : targets, mode == 6 ? 0 : 5,
                                  &options, &result);
    if (status != DB_OK) {
        CHECK(!result.rows && !result.paths && !result.count);
        return status;
    }
    if (mode == 6) {
        CHECK(result.count == 300 && !result.paths);
        for (i = 0; i < 150; ++i) {
            CHECK(result.rows[2*i].vertex == (long)i * 11);
            CHECK(result.rows[2*i+1].vertex == (long)i * 11);
            CHECK(result.rows[2*i].source == (i < 64 ? 0 : 704));
            CHECK(result.rows[2*i].hops == (i < 64 ? i : i-64));
            CHECK(result.rows[2*i+1].hops == (i < 64 ? DB_GRAPH_UNREACHABLE : i));
            if (i >= 64) CHECK(result.rows[2*i+1].source == 0);
        }
    } else {
        CHECK(result.count == 10 && result.rows[0].source == 704 && result.rows[1].source == 0);
        CHECK(result.rows[0].hops == 85 && result.rows[1].hops == 149);
        CHECK(result.rows[1].cost.high == 74 && result.rows[1].cost.low == 0x80000000UL - 149);
        CHECK(result.rows[2].hops == 63 && result.rows[3].hops == DB_GRAPH_UNREACHABLE);
        CHECK(!result.rows[4].hops && result.rows[5].hops == 64);
        CHECK(result.rows[6].hops == DB_GRAPH_UNREACHABLE && result.rows[7].hops == DB_GRAPH_UNREACHABLE);
        if (mode == 7) {
            CHECK(result.paths[0].count == 171 && result.paths[1].count == 299);
            CHECK(result.paths[1].ids[0] == 0 && result.paths[1].ids[298] == 1639);
            for (i = 0; i < 149; ++i) CHECK(result.paths[1].ids[2*i+1] == -(long)i - 1);
            CHECK(!result.paths[3].ids && result.paths[4].count == 1 && result.paths[5].count == 129);
            CHECK(result.paths[0].ids != result.paths[8].ids && result.paths[1].ids != result.paths[9].ids);
        } else CHECK(!result.paths);
    }
    db_graph_nearest_free(db, &result);
    CHECK(!result.rows && !result.paths && !result.count);
    db_graph_nearest_free(db, &result);
    return DB_OK;
}

static db_status_t nearest_query(db_t *db, db_stmt_t *s, int mode)
{
    static const long seeds[] = {704, 704, 0, 7};
    static const long targets[] = {1639, 693, 704, 1, 1639};
    db_graph_nearest_t result;
    db_graph_route_options_t options;
    db_status_t status;
    size_t i;
    db_graph_route_options_init(&options);
    options.paths = mode == 4;
    status = db_graph_nearest_sources(s, seeds, 4, mode == 3 ? NULL : targets, mode == 3 ? 0 : 5,
                                      &options, &result);
    if (status != DB_OK) {
        CHECK(!result.rows && !result.paths && !result.count);
        return status;
    }
    if (mode == 3) {
        CHECK(result.count == 150 && !result.paths);
        for (i = 0; i < result.count; ++i) {
            CHECK(result.rows[i].vertex == (long)i * 11);
            CHECK(result.rows[i].source == (i < 64 ? 0 : 704));
            CHECK(result.rows[i].hops == (i < 64 ? i : i-64));
        }
    } else {
        CHECK(result.count == 5 && result.rows[0].source == 704 && result.rows[1].source == 0);
        CHECK(result.rows[0].hops == 85 && result.rows[0].cost.high == 42);
        CHECK(result.rows[0].cost.low == 0x80000000UL - 85);
        CHECK(result.rows[2].hops == 0 && result.rows[3].hops == DB_GRAPH_UNREACHABLE);
        CHECK(result.rows[4].hops == 85);
        if (mode == 4) {
            CHECK(result.paths[0].count == 171 && result.paths[1].count == 127);
            CHECK(result.paths[0].ids[0] == 704 && result.paths[0].ids[1] == -65);
            CHECK(result.paths[0].ids[170] == 1639 && result.paths[2].ids[0] == 704);
            CHECK(!result.paths[3].ids && result.paths[0].ids != result.paths[4].ids);
        } else CHECK(!result.paths);
    }
    db_graph_nearest_free(db, &result);
    CHECK(!result.rows && !result.paths && !result.count);
    db_graph_nearest_free(db, &result);
    return DB_OK;
}

static db_status_t risk_query(db_t *db, db_stmt_t *s)
{
    static const long seeds[] = {704, 1100, 0, 7};
    static const long targets[] = {1639, 693, 704, 1, 1639, 990};
    static const long vertices[] = {0, 704, 1100, 9999};
    static const long edges[] = {-101, 100, 9999};
    static const db_graph_closures_t candidates = {vertices, edges, 4, 3};
    db_graph_risk_t risk;
    db_graph_route_options_t options;
    db_status_t status;
    db_graph_route_options_init(&options);
    options.closures = &candidates;
    status = db_graph_closure_impacts(s, seeds, 4, targets, 6, &options, 7, 3664, &risk);
    if (status != DB_OK) {
        CHECK(!risk.rows && !risk.count && !risk.work && !risk.assigned_before && !risk.protected_before);
        return status;
    }
    CHECK(risk.count == 7 && risk.work == 3664 && risk.assigned_before == 5 && risk.protected_before == 4);
    CHECK(risk.rows[0].is_vertex && risk.rows[0].id == 0 && risk.rows[0].lost == 1);
    CHECK(risk.rows[1].evaluated && risk.rows[1].lost == 2 && risk.rows[1].lost_both == 2);
    CHECK(risk.rows[1].newly_exposed == 2 && !risk.rows[1].changed_source);
    CHECK(risk.rows[2].lost == 2 && !risk.rows[2].newly_exposed);
    CHECK(!risk.rows[3].evaluated && !risk.rows[6].evaluated);
    /* Only one of the tied parallel edges is needed as a witness. */
    CHECK(!risk.rows[4].is_vertex && risk.rows[4].id == -101 && risk.rows[5].id == 100);
    CHECK(risk.rows[4].evaluated + risk.rows[5].evaluated == 1);
    CHECK(!risk.rows[4].lost && !risk.rows[5].lost && !risk.rows[5].higher_cost);
    db_graph_risk_free(db, &risk);
    CHECK(!risk.count && !risk.rows && !risk.work);
    db_graph_risk_free(db, &risk);
    return DB_OK;
}

static void risk_limits(void)
{
    static const long ids[] = {0, 1639};
    static const long bad[] = {42, 42};
    db_graph_closures_t c;
    db_graph_risk_t risk;
    db_graph_route_options_t options;
    db_stmt_t *s;
    db_t *db;
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, CHAIN);
    db_graph_route_options_init(&options);
    CHECK(db_graph_closure_impacts(s, ids, 1, ids+1, 1, NULL, 297, DB_NONE, &risk) == DB_LIMIT);
    CHECK(!risk.rows && !risk.work && !risk.count);
    CHECK(db_graph_closure_impacts(s, ids, 1, ids+1, 1, NULL, 298, 134549, &risk) == DB_LIMIT);
    CHECK(!risk.rows && !risk.work && !risk.count);
    CHECK(db_graph_closure_impacts(s, ids, 1, ids+1, 1, NULL, 298, 134550, &risk) == DB_OK);
    CHECK(risk.work == 134550 && risk.count == 298 && risk.rows[0].id == -149 && risk.rows[297].id == 148);
    db_graph_risk_free(db, &risk);
    memset(&c, 0, sizeof(c));
    c.edges = bad;
    c.edge_count = 2;
    options.closures = &c;
    CHECK(db_graph_closure_impacts(s, ids, 1, ids+1, 1, &options, 2, DB_NONE, &risk) == DB_RANGE);
    c.edge_count = DB_NONE;
    c.vertex_count = 1;
    CHECK(db_graph_closure_impacts(s, ids, 1, ids+1, 1, &options, DB_NONE, DB_NONE, &risk) == DB_LIMIT);
    CHECK(db_graph_closure_impacts(s, ids, DB_NONE, ids, 1, NULL, 1, 1, &risk) == DB_LIMIT);
    CHECK(db_graph_closure_impacts(s, NULL, 0, ids, 1, NULL, 1, 1, &risk) == DB_STATE);
    CHECK(!risk.rows && !risk.work && !risk.count);
    CHECK(risk_query(db, s) == DB_OK);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    puts("PASS closure ranking limits and witness pruning");
}

static db_status_t query(db_t *db, db_stmt_t *s, int reverse, int paths)
{
    static const db_graph_pair_t forward[] = {{0,1639}, {0,1628}, {0,1639}, {22,22}, {1,1}};
    static const db_graph_pair_t backward[] = {{0,1639}, {11,1639}, {0,1639}, {22,22}, {1,1}};
    db_graph_route_options_t options;
    db_status_t status;
    db_graph_route_t *out;
    db_graph_cost_row_t *rows;
    size_t i, n;
    db_graph_route_options_init(&options);
    if (paths == 13) return risk_query(db, s);
    if (paths >= 9) return closure_query(db, s, paths);
    if (paths >= 6) return two_query(db, s, paths);
    if (paths >= 3) return nearest_query(db, s, paths);
    if (paths == 2) {
        status = db_graph_costs_from(s, 0, &options, &rows, &n);
        if (status != DB_OK) { CHECK(!rows && !n); return status; }
        CHECK(n == 150 && rows[0].vertex == 0 && rows[149].vertex == 1639);
        CHECK(rows[149].cost.high == 74 && rows[149].cost.low == 0x80000000UL - 149);
        db_free_bytes(db, rows);
        return DB_OK;
    }
    options.paths = paths;
    status = db_graph_routes(s, reverse ? backward : forward, 5, &options, &out);
    if (status != DB_OK) { CHECK(!out); return status; }
    CHECK(out && out[0].found && out[1].found && out[2].found && out[3].found && !out[4].found);
    CHECK(out[0].cost.high == 74 && out[0].cost.low == 0x80000000UL - 149);
    CHECK(out[1].cost.high == 73 && out[1].cost.low == 0xffffffffUL - 147);
    CHECK(!out[3].cost.high && !out[3].cost.low && !out[4].path.ids);
    if (paths) {
        CHECK(out[0].path.count == 299 && out[1].path.count == 297 && out[3].path.count == 1);
        CHECK(out[0].path.ids != out[2].path.ids);
        for (i = 0; i < 149; ++i) {
            CHECK(out[0].path.ids[2*i] == (long)i * 11);
            CHECK(out[0].path.ids[2*i+1] == -(long)i - 1);
        }
        CHECK(out[0].path.ids[298] == 1639 && out[3].path.ids[0] == 22);
    } else for (i = 0; i < 5; ++i) CHECK(!out[i].path.ids && !out[i].path.count);
    db_graph_routes_free(db, out, 5);
    return DB_OK;
}

static void failures(int reverse, int paths)
{
    db_config_t config;
    faults_t f;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, n, failed, left;
    static const char *names[] = {"costs", "paths", "all destinations", "nearest all",
                                  "nearest paths", "nearest selected", "two sources all",
                                  "two sources paths", "two sources selected",
                                  "closure labels", "closure paths", "closure backup labels", "closure backup paths",
                                  "independent closures"};
    failed = 0;
    for (i = 1; i < 1024; ++i) {
        memset(&f, 0, sizeof(f));
        db_config_init(&config);
        config.allocate = allocate;
        config.release = release;
        config.allocator_user = &f;
        CHECK(db_open(&config, &db) == DB_OK);
        s = prepare(db, CHAIN);
        f.calls = 0;
        f.fail = i;
        status = query(db, s, reverse, paths);
        n = f.calls;
        f.fail = 0;
        /* Optional scratch allocations can fall back to an in-place sort. */
        if (status != DB_OK) { CHECK(status == DB_NOMEM); ++failed; }
        CHECK(query(db, s, reverse, paths) == DB_OK);
        db_finalize(s);
        CHECK(db_close(db) == DB_OK && f.blocks == 0);
        if (i > n) break;
    }
    CHECK(i < 1024 && failed > 0);
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, CHAIN);
    for (i = 1; i < 100000; i += 29) {
        left = i;
        db_set_progress_handler(db, 1, stop, &left);
        status = query(db, s, reverse, paths);
        db_set_progress_handler(db, 0, NULL, NULL);
        if (status == DB_OK) break;
        CHECK(status == DB_CANCELLED);
        CHECK(query(db, s, reverse, paths) == DB_OK);
    }
    CHECK(i > 1 && i < 100000);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    printf("%s %s: %lu allocation failures, %lu cancellations, clean retries\n",
           reverse ? "reverse" : "forward", names[paths],
           (unsigned long)failed, (unsigned long)((i-1)/29));
}

static void sparse_fallback(void)
{
    db_config_t config;
    db_graph_projection_t projection;
    db_stmt_t *s;
    db_t *db;
    void *block;
    size_t room;
    db_status_t previous;
    db_config_init(&config);
    config.memory_limit = 512UL * 1024UL;
    CHECK(db_open(&config, &db) == DB_OK);
    s = prepare(db, CHAIN);
    CHECK(db_graph_projection_read(&projection, s, 1, DB_NONE) == DB_OK);
    CHECK(projection.mapped && db_graph_projection_vertex(&projection, 704) == 64);
    previous = db->allocation_error;
    room = db_memory_room(db);
    /* A block this large only fits after dropping the optional map. */
    block = db_graph_projection_calloc(&projection, 1, room + 1);
    CHECK(block && !projection.mapped && db->allocation_error == previous);
    CHECK(db_graph_projection_vertex(&projection, 704) == 64);
    CHECK(db_graph_projection_vertex(&projection, 705) == DB_NONE);
    db_free(db, block);
    db_graph_projection_destroy(&projection);
    CHECK(nearest_query(db, s, 4) == DB_OK);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    puts("PASS sparse ID map fallback and statement reuse");
}

static void nearest_limits(void)
{
    static const long sources[] = {0, 704};
    static const long targets[] = {0, 1639, 1};
    db_graph_route_options_t options;
    db_graph_nearest_t result;
    db_t *db;
    db_stmt_t *s;
    CHECK(db_open(NULL, &db) == DB_OK);
    s = prepare(db, CHAIN);
    db_graph_route_options_init(&options);
    options.max_targets = 149;
    CHECK(db_graph_nearest_two(s, sources, 2, NULL, 0, &options, &result) == DB_LIMIT);
    CHECK(!result.rows && !result.count && !result.paths);
    options.max_targets = 150;
    CHECK(db_graph_nearest_two(s, sources, 2, NULL, 0, &options, &result) == DB_OK);
    CHECK(result.count == 300 && !result.paths);
    db_graph_nearest_free(db, &result);
    options.max_targets = 3;
    options.max_output_ids = 470;
    CHECK(db_graph_nearest_two(s, sources, 2, targets, 3, &options, &result) == DB_LIMIT);
    CHECK(!result.rows && !result.count && !result.paths);
    options.max_output_ids = 471;
    CHECK(db_graph_nearest_two(s, sources, 2, targets, 3, &options, &result) == DB_OK);
    CHECK(result.count == 6 && result.paths[2].count == 171 && result.paths[3].count == 299);
    db_graph_nearest_free(db, &result);
    CHECK(db_graph_nearest_two(s, NULL, 0, targets, 3, &options, &result) == DB_OK);
    CHECK(result.count == 6 && !result.paths && result.rows[3].hops == DB_GRAPH_UNREACHABLE);
    CHECK(result.rows[3].vertex == 1639);
    db_graph_nearest_free(db, &result);
    CHECK(db_graph_nearest_two(s, sources, 2, targets, 0, NULL, &result) == DB_OK);
    CHECK(!result.rows && !result.count && !result.paths);
    CHECK(db_graph_nearest_two(s, sources, 2, targets, DB_NONE, NULL, &result) == DB_LIMIT);
    CHECK(!result.rows && !result.count && !result.paths);
    options.max_targets = 149;
    CHECK(db_graph_nearest_sources(s, sources, 2, NULL, 0, &options, &result) == DB_LIMIT);
    CHECK(!result.rows && !result.count && !result.paths);
    options.max_targets = 3;
    options.max_output_ids = 171;
    CHECK(db_graph_nearest_sources(s, sources, 2, targets, 3, &options, &result) == DB_LIMIT);
    CHECK(!result.rows && !result.count && !result.paths);
    options.max_output_ids = 172;
    CHECK(db_graph_nearest_sources(s, sources, 2, targets, 3, &options, &result) == DB_OK);
    CHECK(result.count == 3 && result.paths[0].count == 1 && result.paths[1].count == 171);
    db_graph_nearest_free(db, &result);
    CHECK(db_graph_nearest_sources(s, sources, 2, targets, 0, NULL, &result) == DB_OK);
    CHECK(!result.count && !result.rows && !result.paths);
    CHECK(db_graph_nearest_sources(s, NULL, 0, targets, 3, NULL, &result) == DB_OK);
    CHECK(result.count == 3 && result.rows[1].hops == DB_GRAPH_UNREACHABLE);
    db_graph_nearest_free(db, &result);
    CHECK(db_graph_nearest_sources(s, sources, 2, NULL, 1, NULL, &result) == DB_STATE);
    CHECK(db_graph_nearest_sources(s, sources, 2, targets, 3, NULL, &result) == DB_OK);
    CHECK(!result.paths && result.rows[1].source == 704);
    db_graph_nearest_free(db, &result);
    CHECK(nearest_query(db, s, 4) == DB_OK);
    db_finalize(s);
    s = prepare(db, "SELECT 1,1,1,2,-1");
    CHECK(db_graph_nearest_sources(s, sources, 2, targets, 3, &options, &result) == DB_OK);
    CHECK(result.count == 3 && !result.paths && result.rows[1].vertex == 1639);
    CHECK(result.rows[1].hops == DB_GRAPH_UNREACHABLE);
    db_graph_nearest_free(db, &result);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

static void limits(void)
{
    static const db_graph_pair_t pairs[] = {{0,1639}, {0,1639}, {0,0}};
    db_t *db;
    db_config_t config;
    db_graph_route_options_t options;
    db_stmt_t *s;
    db_graph_route_t *out;
    db_config_init(&config);
    config.memory_limit = 512UL*1024UL;
    CHECK(db_open(&config, &db) == DB_OK);
    s = prepare(db, "SELECT 0,value,0,0,0 FROM generate_series(1,100000)");
    CHECK(db_graph_routes(s, pairs, 3, NULL, &out) == DB_LIMIT && !out);
    db_finalize(s);
    s = prepare(db, CHAIN);
    db_graph_route_options_init(&options);
    options.max_rows = 447;
    CHECK(db_graph_routes(s, pairs, 3, &options, &out) == DB_LIMIT && !out);
    options.max_rows = 448;
    options.max_output_ids = 598;
    CHECK(db_graph_routes(s, pairs, 3, &options, &out) == DB_LIMIT && !out);
    options.max_output_ids = 599;
    CHECK(db_graph_routes(s, pairs, 3, &options, &out) == DB_OK);
    CHECK(out[0].path.count == 299 && out[2].path.count == 1);
    db_graph_routes_free(db, out, 3);
    options.max_cost.high = 74;
    options.max_cost.low = 0x80000000UL - 150;
    CHECK(db_graph_routes(s, pairs, 3, &options, &out) == DB_OK);
    CHECK(!out[0].found && !out[1].found && out[2].found);
    db_graph_routes_free(db, out, 3);
    CHECK(db_graph_routes(s, NULL, 0, NULL, &out) == DB_OK && !out);
    CHECK(query(db, s, 0, 1) == DB_OK);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

int main(void)
{
    limits();
    sparse_fallback();
    nearest_limits();
    failures(0, 1);
    failures(1, 1);
    failures(0, 0);
    failures(1, 0);
    failures(0, 2);
    failures(0, 3);
    failures(0, 4);
    failures(0, 5);
    failures(0, 6);
    failures(0, 7);
    failures(0, 8);
    closure_limits();
    failures(0, 9);
    failures(0, 10);
    failures(0, 11);
    failures(0, 12);
    risk_limits();
    failures(0, 13);
    puts("PASS native weighted graph routes");
    return EXIT_SUCCESS;
}
