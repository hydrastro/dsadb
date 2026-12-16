/* Standalone companion to src/graph.c. Built explicitly against the same
 * source tree for statement validation, cancellation and budget accounting. */
#include "internal.h"
#include <dsa/algorithms/graph_view.h>
#include <dsa/structures/disjoint_set.h>
#include "graph_projection.h"

typedef struct member {
    ds_disjoint_set_node_t node;
    long smallest;
} member_t;

static db_status_t weak(db_graph_projection_t *p, db_graph_partition_t *result)
{
    ds_disjoint_set_t *set;
    db_status_t status;
    member_t *members, *root;
    size_t i, a, b;
    status = DB_CANCELLED;
    members = (member_t *)db_graph_projection_calloc(p, result->count, sizeof(*members));
    if (!members) return db_alloc_error(p->db);
    set = ds_disjoint_set_create(&p->db->context);
    if (!set) {
        db_free(p->db, members);
        return db_alloc_error(p->db);
    }
    for (i = 0; i < result->count; i++) {
        if (DB_INTERRUPTED(p->db)) goto done;
        ds_disjoint_set_make(set, &members[i].node);
        members[i].smallest = result->rows[i].vertex;
    }
    for (i = 0; i < ds_vec_size(&p->edges); i++) {
        if (DB_INTERRUPTED(p->db)) goto done;
        if (db_graph_projection_endpoints(p, i, &a, &b))
            ds_disjoint_set_union(set, &members[a].node, &members[b].node);
    }
    result->groups = ds_disjoint_set_count(set);
    /* The first sorted vertex seen for each root fixes its label. */
    for (i = 0; i < result->count; i++) {
        if (DB_INTERRUPTED(p->db)) goto done;
        root = (member_t *)ds_disjoint_set_find(set, &members[i].node);
        if (result->rows[i].vertex < root->smallest) root->smallest = result->rows[i].vertex;
        result->rows[i].label = root->smallest;
    }
    status = DB_OK;
done:
    ds_disjoint_set_destroy(set);
    db_free(p->db, members);
    return status;
}

typedef struct adjacency {
    db_t *db;
    size_t *offset, *target;
    int stopped;
} adjacency_t;

/* Tarjan asks for the degree at every step. Once interrupted, unwind
 * pending frames without following further arcs and discard the result. */
static size_t degree(const void *graph, size_t v)
{
    adjacency_t *g;
    g = (adjacency_t *)graph;
    if (!g->stopped && DB_INTERRUPTED(g->db)) g->stopped = 1;
    return g->stopped ? 0 : g->offset[v+1] - g->offset[v];
}

static void target(const void *graph, size_t v, size_t i, size_t *to, double *weight)
{
    const adjacency_t *g;
    g = (const adjacency_t *)graph;
    *to = g->target[g->offset[v] + i];
    *weight = 1.0;
}

static db_status_t strong(db_graph_projection_t *p, db_graph_partition_t *result)
{
    adjacency_t g;
    size_t n, i, a, b, *component;
    ds_gview_t view;
    ds_status_t rc;
    db_status_t status;
    n = result->count;
    g.db = p->db;
    g.stopped = 0;
    g.target = NULL;
    g.offset = (size_t *)db_graph_projection_calloc(p, n + 1, sizeof(size_t));
    if (!g.offset) return db_alloc_error(p->db);
    component = (size_t *)db_graph_projection_calloc(p, n, sizeof(size_t));
    if (!component) {
        db_free(p->db, g.offset);
        return db_alloc_error(p->db);
    }
    status = DB_CANCELLED;
    for (i = 0; i < ds_vec_size(&p->edges); i++) {
        if (DB_INTERRUPTED(p->db)) goto done;
        if (db_graph_projection_endpoints(p, i, &a, &b)) g.offset[a+1]++;
    }
    for (i = 0; i < n; i++) {
        if (DB_INTERRUPTED(p->db)) goto done;
        component[i] = g.offset[i];
        g.offset[i+1] += g.offset[i];
    }
    if (g.offset[n]) {
        g.target = (size_t *)db_graph_projection_calloc(p, g.offset[n], sizeof(size_t));
        if (!g.target) {
            status = db_alloc_error(p->db);
            goto done;
        }
        for (i = 0; i < ds_vec_size(&p->edges); i++) {
            if (DB_INTERRUPTED(p->db)) goto done;
            if (db_graph_projection_endpoints(p, i, &a, &b)) g.target[component[a]++] = b;
        }
    }
    /* Release the edge list before Tarjan allocates its stacks. */
    db_graph_projection_release_edges(p);
    view.vertex_count = n;
    view.graph = &g;
    view.degree = degree;
    view.edge = target;
    rc = ds_gview_scc(&view, component, &result->groups, &p->db->context);
    if (g.stopped) goto done;
    if (rc != DS_OK) {
        status = rc == DS_ERR_ALLOC ? db_alloc_error(p->db) :
                 db_fail(p->db, DB_ERROR, 0, "DSA component traversal failed");
        goto done;
    }
    /* Repurpose offsets as a component-to-minimum map, in descending order. */
    for (i = n; i > 0; i--) {
        if (DB_INTERRUPTED(p->db)) goto done;
        g.offset[component[i-1]] = i-1;
    }
    for (i = 0; i < n; i++) {
        if (DB_INTERRUPTED(p->db)) goto done;
        result->rows[i].label = result->rows[g.offset[component[i]]].vertex;
    }
    status = DB_OK;
done:
    db_free(p->db, g.target);
    db_free(p->db, g.offset);
    db_free(p->db, component);
    return status;
}

void db_graph_partition_free(db_t *db, db_graph_partition_t *result)
{
    if (!result) return;
    db_free(db, result->rows);
    memset(result, 0, sizeof(*result));
}

db_status_t db_graph_partition_bounded(db_stmt_t *statement, db_graph_connectivity_t mode,
                                       size_t max_rows, db_graph_partition_t *out)
{
    return db_graph_partition_filtered(statement, mode, max_rows, NULL, out);
}

db_status_t db_graph_partition_filtered(db_stmt_t *statement, db_graph_connectivity_t mode,
                                        size_t max_rows, const db_graph_closures_t *closures,
                                        db_graph_partition_t *out)
{
    db_graph_projection_t p;
    db_status_t status;
    size_t i;
    if (!out) return DB_STATE;
    memset(out, 0, sizeof(*out));
    if (!statement) return DB_STATE;
    if (mode != DB_GRAPH_WEAK && mode != DB_GRAPH_STRONG)
        return db_fail(statement->db, DB_RANGE, 0, "invalid connectivity mode");
    status = db_graph_projection_select(&p, statement, 0, max_rows, closures);
    if (status == DB_OK && ds_vec_size(&p.ids)) {
        out->count = ds_vec_size(&p.ids);
        out->rows = (db_graph_label_t *)db_graph_projection_calloc(&p, out->count, sizeof(*out->rows));
        if (!out->rows) status = db_alloc_error(p.db);
        for (i = 0; status == DB_OK && i < out->count; i++) {
            if (DB_INTERRUPTED(p.db)) status = DB_CANCELLED;
            else out->rows[i].vertex = *(long *)ds_vec_at(&p.ids, i);
        }
        if (status == DB_OK)
            status = mode == DB_GRAPH_WEAK ? weak(&p, out) : strong(&p, out);
    }
    db_graph_projection_destroy(&p);
    if (status != DB_OK) db_graph_partition_free(p.db, out);
    return status;
}

db_status_t db_graph_partition_run(db_stmt_t *statement, db_graph_connectivity_t mode,
                                   db_graph_partition_t *out)
{
    return db_graph_partition_bounded(statement, mode, DB_NONE, out);
}

size_t db_graph_partition_find(const db_graph_partition_t *p, long vertex)
{
    size_t i, lo, hi;
    unsigned long delta;
    if (!p) return DB_NONE;
    if (!p->count) return 0;
    delta = (unsigned long)vertex - (unsigned long)p->rows[0].vertex;
    if (delta < p->count && p->rows[delta].vertex == vertex) return (size_t)delta;
    lo = 0;
    hi = p->count;
    while (lo < hi) {
        i = lo + (hi-lo)/2;
        if (p->rows[i].vertex == vertex) return i;
        if (p->rows[i].vertex < vertex) lo = i+1;
        else hi = i;
    }
    return p->count;
}

db_status_t db_graph_partition_sizes(db_t *db, const db_graph_partition_t *p, size_t **out)
{
    size_t i, j, *counts;
    if (!out) return DB_STATE;
    *out = NULL;
    if (!db || !p) return DB_STATE;
    if (!p->count) return DB_OK;
    counts = (size_t *)db_calloc(db, p->count, sizeof(size_t));
    if (!counts) return db_alloc_error(db);
    for (i = 0; i < p->count; ++i) {
        if (DB_INTERRUPTED(db)) { db_free(db, counts); return DB_CANCELLED; }
        j = db_graph_partition_find(p, p->rows[i].label);
        if (j == p->count) {
            db_free(db, counts);
            return db_fail(db, DB_STATE, 0, "missing graph component label");
        }
        ++counts[j];
    }
    *out = counts;
    return DB_OK;
}
