/* Dependency rounds and one cycle witness over the shared graph projection. */
#include "graph_projection.h"

typedef struct topology {
    size_t *offset, *dest, *indegree, *cursor, *queue;
} topology_t;

static db_status_t adjacency(db_graph_projection_t *p, topology_t *t, size_t n)
{
    size_t i, a, b, m;
    t->offset = (size_t *)db_graph_projection_calloc(p, n + 1, sizeof(size_t));
    if (!t->offset) return db_alloc_error(p->db);
    t->indegree = (size_t *)db_graph_projection_calloc(p, n, sizeof(size_t));
    if (!t->indegree) return db_alloc_error(p->db);
    t->cursor = (size_t *)db_graph_projection_calloc(p, n, sizeof(size_t));
    if (!t->cursor) return db_alloc_error(p->db);
    t->queue = (size_t *)db_graph_projection_calloc(p, n, sizeof(size_t));
    if (!t->queue) return db_alloc_error(p->db);
    m = ds_vec_size(&p->edges);
    for (i = 0; i < m; ++i) {
        if (DB_INTERRUPTED(p->db)) return DB_CANCELLED;
        if (!db_graph_projection_endpoints(p, i, &a, &b)) continue;
        ++t->offset[a+1];
        ++t->indegree[b];
    }
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(p->db)) return DB_CANCELLED;
        t->cursor[i] = t->offset[i];
        t->offset[i+1] += t->offset[i];
    }
    if (t->offset[n]) {
        t->dest = (size_t *)db_graph_projection_calloc(p, t->offset[n], sizeof(size_t));
        if (!t->dest) return db_alloc_error(p->db);
        for (i = 0; i < m; ++i) {
            if (DB_INTERRUPTED(p->db)) return DB_CANCELLED;
            if (db_graph_projection_endpoints(p, i, &a, &b)) t->dest[t->cursor[a]++] = b;
        }
    }
    db_graph_projection_release_edges(p);
    return DB_OK;
}

static db_status_t rounds(db_t *db, const long *ids, topology_t *t, db_graph_topology_t *out)
{
    size_t v, to, j, head, tail, end;
    head = tail = 0;
    for (v = 0; v < out->count; ++v) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        out->rows[v].vertex = ids[v];
        out->rows[v].layer = DB_GRAPH_UNREACHABLE;
        if (!t->indegree[v]) t->queue[tail++] = v;
    }
    while (head < tail) {
        end = tail;
        for (; head < end; ++head) {
            if (DB_INTERRUPTED(db)) return DB_CANCELLED;
            v = t->queue[head];
            out->rows[v].layer = out->layers;
            for (j = t->offset[v]; j < t->offset[v+1]; ++j) {
                if (DB_INTERRUPTED(db)) return DB_CANCELLED;
                to = t->dest[j];
                if (!--t->indegree[to]) t->queue[tail++] = to;
            }
        }
        ++out->layers;
    }
    out->runnable = tail;
    return DB_OK;
}

static db_status_t witness(db_t *db, const long *ids, topology_t *t, db_graph_topology_t *out)
{
    size_t n, i, j, to, start, v, step, len, least, *previous, *seen;
    n = out->count;
    start = n;
    previous = t->cursor; /* no more CSR writes */
    seen = t->queue; /* no more scheduling */
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        previous[i] = n;
        seen[i] = 0;
    }
    /* Every remaining vertex has at least one remaining predecessor.
     * Choose the lowest signed predecessor independent of edge order. */
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        if (!t->indegree[i]) continue;
        if (start == n) start = i;
        for (j = t->offset[i]; j < t->offset[i+1]; ++j) {
            if (DB_INTERRUPTED(db)) return DB_CANCELLED;
            to = t->dest[j];
            if (t->indegree[to] && previous[to] == n) previous[to] = i;
        }
    }
    v = start;
    step = 1;
    while (v != n && !seen[v]) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        seen[v] = step++;
        v = previous[v];
    }
    if (v == n) return db_fail(db, DB_ERROR, 0, "missing residual graph predecessor");
    len = step - seen[v];
    least = v;
    for (i = previous[v]; i != v; i = previous[i]) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        if (i < least) least = i;
    }
    out->cycle = (long *)db_calloc(db, len + 1, sizeof(*out->cycle));
    if (!out->cycle) return db_alloc_error(db);
    out->cycle_count = len + 1;
    out->cycle[0] = ids[least];
    for (i = len, v = least; i > 0; --i, v = previous[v]) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        out->cycle[i] = ids[v];
    }
    return DB_OK;
}

void db_graph_topology_free(db_t *db, db_graph_topology_t *out)
{
    if (!out) return;
    db_free(db, out->cycle);
    db_free(db, out->rows);
    memset(out, 0, sizeof(*out));
}

db_status_t db_graph_topology_run(db_stmt_t *s, size_t max_rows,
                                  const db_graph_closures_t *closures, db_graph_topology_t *out)
{
    db_graph_projection_t p;
    db_status_t status;
    topology_t t;
    const long *ids;
    if (!out) return DB_STATE;
    memset(out, 0, sizeof(*out));
    if (!s) return DB_STATE;
    memset(&t, 0, sizeof(t));
    status = db_graph_projection_select(&p, s, 0, max_rows, closures);
    if (status == DB_OK && (out->count = ds_vec_size(&p.ids)) != 0) {
        status = adjacency(&p, &t, out->count);
        if (status == DB_OK) {
            out->rows = (db_graph_layer_t *)db_calloc(p.db, out->count, sizeof(*out->rows));
            if (!out->rows) status = db_alloc_error(p.db);
            else {
                ids = (const long *)ds_vec_data(&p.ids);
                status = rounds(p.db, ids, &t, out);
                if (status == DB_OK && out->runnable != out->count)
                    status = witness(p.db, ids, &t, out);
            }
        }
    }
    db_free(p.db, t.queue);
    db_free(p.db, t.cursor);
    db_free(p.db, t.indegree);
    db_free(p.db, t.dest);
    db_free(p.db, t.offset);
    db_graph_projection_destroy(&p);
    if (status != DB_OK) db_graph_topology_free(p.db, out);
    return status;
}
