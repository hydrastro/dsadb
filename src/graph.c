/* A graph is the visible result of one SQL statement. Dense vertex
 * numbers live for one search. External IDs are signed SQL integers. */
#include "internal.h"
#include <dsa/algorithms/graph_view.h>

typedef struct graph_edge {
    long id, src, dst;
} graph_edge_t;

typedef struct graph_arc {
    size_t to;
    long id;
} graph_arc_t;

typedef struct graph_search {
    db_t *db;
    ds_vec_t vertices, edges;
    size_t *offsets, *parents, *hops, *distances;
    graph_arc_t *arcs;
    long *incoming;
    unsigned char *wanted;
    size_t limit, remaining;
    int cancelled;
} graph_search_t;

/* A long is the first field of an edge as well as a vertex ID. */
static int compare_id(const void *a, const void *b, void *user)
{
    long x, y;
    (void)user;
    x = *(const long *)a;
    y = *(const long *)b;
    return (x > y) - (x < y);
}

static db_status_t graph_ids(graph_search_t *g, ds_vec_t *v)
{
    size_t i;
    for (i = 1; i < ds_vec_size(v); i++) {
        if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
        if (*(long *)ds_vec_at(v, i-1) >= *(long *)ds_vec_at(v, i)) break;
    }
    if (i >= ds_vec_size(v)) return DB_OK;
    ds_vec_sort(v, compare_id, NULL);
    for (i = 1; i < ds_vec_size(v); i++) {
        if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
        if (*(long *)ds_vec_at(v, i-1) == *(long *)ds_vec_at(v, i))
            return db_fail(g->db, DB_CONSTRAINT, 0, "duplicate graph vertex or edge ID");
    }
    return DB_OK;
}

static db_status_t graph_read(graph_search_t *g, db_stmt_t *s)
{
    const db_batch_t *batch;
    const db_vector_t *c;
    size_t i;
    long kind, id;
    graph_edge_t edge;
    db_status_t status;
    ds_status_t rc;
    status = db_execute(s);
    if (status != DB_OK) return status;
    while ((status = db_next(s, &batch)) == DB_ROW) {
        c = batch->columns;
        if (batch->column_count != 4 || c[0].type != DB_INTEGER || c[1].type != DB_INTEGER ||
            c[2].type != DB_INTEGER || c[3].type != DB_INTEGER)
            return db_fail(g->db, DB_TYPE, 0, "graph projection requires four INTEGER columns");
        for (i = 0; i < batch->row_count; i++) {
            if (!c[0].valid[i] || !c[1].valid[i])
                return db_fail(g->db, DB_TYPE, 0, "NULL graph kind or ID");
            kind = c[0].integers[i];
            id = c[1].integers[i];
            if (kind == 0) rc = ds_vec_push(&g->vertices, &id);
            else if (kind == 1) {
                if (!c[2].valid[i] || !c[3].valid[i])
                    return db_fail(g->db, DB_TYPE, 0, "NULL graph endpoint");
                edge.id = id;
                edge.src = c[2].integers[i];
                edge.dst = c[3].integers[i];
                rc = ds_vec_push(&g->edges, &edge);
            } else return db_fail(g->db, DB_TYPE, 0, "graph kind must be 0 or 1");
            if (rc != DS_OK) return db_alloc_error(g->db);
        }
    }
    return status == DB_DONE ? DB_OK : status;
}

static size_t vertex_number(graph_search_t *g, long id)
{
    size_t lo, hi, mid;
    long *ids;
    ids = (long *)ds_vec_data(&g->vertices);
    lo = 0;
    hi = ds_vec_size(&g->vertices);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (ids[mid] == id) return mid;
        if (ids[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    return DB_NONE;
}

static void graph_arc(graph_search_t *g, size_t from, size_t to, long id, int fill)
{
    graph_arc_t *a;
    if (!fill) { g->offsets[from+1]++; return; }
    a = g->arcs + g->parents[from]++;
    a->to = to;
    a->id = id;
}

/* Count, prefix sum, fill. The parent array doubles as a write cursor.
 * Processing edges by ID gives stable ties regardless of scan order. */
static db_status_t graph_adjacency(graph_search_t *g, db_graph_direction_t direction)
{
    size_t i, n, u, v;
    int fill;
    graph_edge_t *e;
    n = ds_vec_size(&g->vertices);
    g->offsets = (size_t *)db_calloc(g->db, n + 1, sizeof(size_t));
    if (!g->offsets) return db_alloc_error(g->db);
    g->parents = (size_t *)db_calloc(g->db, n, sizeof(size_t));
    if (!g->parents) return db_alloc_error(g->db);
    for (fill = 0; fill < 2; fill++) {
        for (i = 0; i < ds_vec_size(&g->edges); i++) {
            if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
            e = (graph_edge_t *)ds_vec_at(&g->edges, i);
            u = vertex_number(g, e->src);
            v = vertex_number(g, e->dst);
            if (u == DB_NONE || v == DB_NONE) continue;
            if (direction != DB_GRAPH_IN) graph_arc(g, u, v, e->id, fill);
            if (direction == DB_GRAPH_IN || (direction == DB_GRAPH_EITHER && u != v))
                graph_arc(g, v, u, e->id, fill);
        }
        if (fill) break;
        for (i = 0; i < n; i++) {
            g->parents[i] = g->offsets[i];
            g->offsets[i+1] += g->offsets[i];
        }
        if (!g->offsets[n]) return DB_OK;
        g->arcs = (graph_arc_t *)db_calloc(g->db, g->offsets[n], sizeof(*g->arcs));
        if (!g->arcs) return db_alloc_error(g->db);
    }
    return DB_OK;
}

/* Each distinct source gets one traversal of the same visible projection.
 * The pinned DSA BFS marks a vertex when the first arc discovers it, so
 * record that arc's ID before returning its target. This retains parallel
 * edge identity without scanning the parent's adjacency for every path. */
typedef struct graph_job {
    size_t source, goal, position;
} graph_job_t;

static int graph_job_order(const void *a, const void *b, void *user)
{
    size_t x, y;
    (void)user;
    x = ((const graph_job_t *)a)->source;
    y = ((const graph_job_t *)b)->source;
    return (x > y) - (x < y);
}

static size_t graph_degree(const void *data, size_t v)
{
    graph_search_t *g;
    g = (graph_search_t *)data;
    if (!g->cancelled && DB_INTERRUPTED(g->db)) g->cancelled = 1;
    if (g->cancelled || g->hops[v] >= g->limit || !g->remaining) return 0;
    return g->offsets[v+1] - g->offsets[v];
}

static void graph_target(const void *data, size_t v, size_t i, size_t *to, double *weight)
{
    graph_search_t *g;
    graph_arc_t *arc;
    g = (graph_search_t *)data;
    *weight = 1.0;
    if (!g->cancelled && DB_INTERRUPTED(g->db)) g->cancelled = 1;
    if (g->cancelled || !g->remaining) { *to = DS_GVIEW_NONE; return; }
    arc = g->arcs + g->offsets[v] + i;
    *to = arc->to;
    if (g->hops[*to] == DS_GVIEW_NONE) {
        if (g->incoming) g->incoming[*to] = arc->id;
        if (g->wanted[*to]) {
            g->wanted[*to] = 0;
            g->remaining--;
        }
    }
}

static db_status_t graph_result(graph_search_t *g, size_t v, db_graph_path_t *out)
{
    size_t n, i;
    long *vertices, *path;
    if (g->hops[v] == DS_GVIEW_NONE) return DB_OK;
    vertices = (long *)ds_vec_data(&g->vertices);
    n = 2 * g->hops[v] + 1;
    path = (long *)db_calloc(g->db, n, sizeof(long));
    if (!path) return db_alloc_error(g->db);
    for (i = n - 1; i; i -= 2) {
        if (DB_INTERRUPTED(g->db)) { db_free(g->db, path); return DB_CANCELLED; }
        path[i] = vertices[v];
        path[i-1] = g->incoming[v];
        v = g->parents[v];
    }
    path[0] = vertices[v];
    out->ids = path;
    out->count = n;
    return DB_OK;
}

static db_status_t graph_walks(graph_search_t *g, ds_vec_t *jobs, db_graph_path_t *out)
{
    ds_gview_t view;
    ds_status_t rc;
    db_status_t status;
    graph_job_t *job;
    size_t i, first, end, n;
    n = ds_vec_size(&g->vertices);
    view.vertex_count = n;
    view.graph = g;
    view.degree = graph_degree;
    view.edge = graph_target;
    g->hops = (size_t *)db_calloc(g->db, n, sizeof(size_t));
    if (!g->hops) return db_alloc_error(g->db);
    if (!g->distances) {
        g->incoming = (long *)db_calloc(g->db, n, sizeof(long));
        if (!g->incoming) return db_alloc_error(g->db);
    }
    ds_vec_sort(jobs, graph_job_order, NULL);
    job = (graph_job_t *)ds_vec_data(jobs);
    for (first = 0; first < ds_vec_size(jobs); first = end) {
        g->remaining = 0;
        for (end = first; end < ds_vec_size(jobs) && job[end].source == job[first].source; end++) {
            if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
            if (!g->wanted[job[end].goal]) g->remaining++;
            g->wanted[job[end].goal] = 1;
        }
        rc = ds_gview_bfs(&view, job[first].source, g->hops, g->parents, &g->db->context);
        if (rc == DS_ERR_ALLOC) return db_alloc_error(g->db);
        if (rc != DS_OK) return db_fail(g->db, DB_ERROR, 0, "graph traversal failed");
        if (g->cancelled) return DB_CANCELLED;
        for (i = first; i < end; i++) {
            /* Unreachable targets were never visited. Clear those too. */
            g->wanted[job[i].goal] = 0;
            if (g->distances) g->distances[job[i].position] = g->hops[job[i].goal];
            else {
                status = graph_result(g, job[i].goal, &out[job[i].position]);
                if (status != DB_OK) return status;
            }
        }
    }
    return DB_OK;
}

static db_status_t graph_requests(graph_search_t *g, ds_vec_t *jobs, const db_graph_pair_t *pairs,
                                   size_t count, db_graph_path_t *out)
{
    graph_job_t job;
    size_t i;
    for (i = 0; i < count; i++) {
        if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
        job.source = vertex_number(g, pairs[i].start);
        job.goal = vertex_number(g, pairs[i].target);
        if (job.source == DB_NONE || job.goal == DB_NONE) continue;
        if (job.source == job.goal) {
            if (g->distances) { g->distances[i] = 0; continue; }
            out[i].ids = (long *)db_alloc(g->db, sizeof(long));
            if (!out[i].ids) return db_alloc_error(g->db);
            out[i].ids[0] = pairs[i].start;
            out[i].count = 1;
        } else if (g->limit) {
            job.position = i;
            if (ds_vec_push(jobs, &job) != DS_OK) return db_alloc_error(g->db);
        }
    }
    return DB_OK;
}

/* Reversing every request and every arc preserves hop counts. For
 * distances choose the direction with fewer searches. Paths keep their
 * original direction because reversal could change the winning tie. */
static db_status_t graph_plan(graph_search_t *g, ds_vec_t *jobs, db_graph_direction_t direction)
{
    size_t i, n, sources, goals, tmp;
    graph_job_t *job;
    db_status_t status;
    n = ds_vec_size(&g->vertices);
    g->wanted = (unsigned char *)db_calloc(g->db, n, sizeof(unsigned char));
    if (!g->wanted) return db_alloc_error(g->db);
    if (g->distances && ds_vec_size(jobs) > 1) {
        job = (graph_job_t *)ds_vec_data(jobs);
        sources = goals = 0;
        for (i = 0; i < ds_vec_size(jobs); i++) {
            if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
            if (!(g->wanted[job[i].source] & 1)) sources++;
            if (!(g->wanted[job[i].goal] & 2)) goals++;
            g->wanted[job[i].source] |= 1;
            g->wanted[job[i].goal] |= 2;
        }
        memset(g->wanted, 0, n);
        if (goals < sources) {
            for (i = 0; i < ds_vec_size(jobs); i++) {
                if (DB_INTERRUPTED(g->db)) return DB_CANCELLED;
                tmp = job[i].source;
                job[i].source = job[i].goal;
                job[i].goal = tmp;
            }
            if (direction == DB_GRAPH_OUT) direction = DB_GRAPH_IN;
            else if (direction == DB_GRAPH_IN) direction = DB_GRAPH_OUT;
        }
    }
    status = graph_adjacency(g, direction);
    if (g->distances) {
        /* The CSR write cursor is no longer needed. DSA accepts NULL
         * for the parent array when only distances are required. */
        db_free(g->db, g->parents);
        g->parents = NULL;
    }
    return status;
}

static db_status_t graph_query(db_stmt_t *s, const db_graph_pair_t *pairs, size_t count,
                               db_graph_direction_t direction, size_t max_hops,
                               db_graph_path_t *out, size_t *distances)
{
    graph_search_t g;
    ds_vec_t jobs;
    graph_job_t single;
    db_status_t status;
    size_t i;
    if (!s || (count && ((!out && !distances) || !pairs))) return DB_STATE;
    if (!count) return DB_OK;
    if (count > DB_NONE / (out ? sizeof(*out) : sizeof(*distances)) || count > DB_NONE / sizeof(*pairs))
        return db_fail(s->db, DB_LIMIT, 0, "too many graph requests");
    if (out) memset(out, 0, count * sizeof(*out));
    else for (i = 0; i < count; i++) distances[i] = DB_GRAPH_UNREACHABLE;
    if (s->kind != ST_SELECT || s->has_delta || s->lock_mode || s->explain_only ||
        db_column_count(s) != 4)
        return db_fail(s->db, DB_STATE, 0, "expected a four-column graph SELECT");
    for (i = 0; i < 4; i++)
        if (db_column_type(s, i) != DB_INTEGER)
            return db_fail(s->db, DB_TYPE, 0, "graph projection requires four INTEGER columns");
    if (direction < DB_GRAPH_OUT || direction > DB_GRAPH_EITHER)
        return db_fail(s->db, DB_RANGE, 0, "invalid graph direction");
    for (i = 0; i < count; i++)
        if (pairs[i].start < DB_INTEGER_MIN || pairs[i].start > DB_INTEGER_MAX ||
            pairs[i].target < DB_INTEGER_MIN || pairs[i].target > DB_INTEGER_MAX)
            return db_fail(s->db, DB_RANGE, 0, "invalid graph vertex ID");
    memset(&g, 0, sizeof(g));
    g.db = s->db;
    g.limit = max_hops;
    g.distances = distances;
    ds_vec_init(&g.vertices, sizeof(long), &g.db->context);
    ds_vec_init(&g.edges, sizeof(graph_edge_t), &g.db->context);
    if (count == 1) ds_vec_init_buffer(&jobs, sizeof(single), &single, 1);
    else ds_vec_init(&jobs, sizeof(single), &g.db->context);
    status = graph_read(&g, s);
    db_reset(s);
    if (status == DB_OK) status = graph_ids(&g, &g.vertices);
    if (status == DB_OK) status = graph_ids(&g, &g.edges);
    if (status == DB_OK) status = graph_requests(&g, &jobs, pairs, count, out);
    if (status == DB_OK && ds_vec_size(&jobs)) status = graph_plan(&g, &jobs, direction);
    ds_vec_destroy(&g.edges);
    if (status == DB_OK && g.arcs) status = graph_walks(&g, &jobs, out);
    db_free(g.db, g.hops);
    db_free(g.db, g.parents);
    db_free(g.db, g.incoming);
    db_free(g.db, g.wanted);
    db_free(g.db, g.offsets);
    db_free(g.db, g.arcs);
    ds_vec_destroy(&g.vertices);
    ds_vec_destroy(&jobs);
    if (status != DB_OK) {
        for (i = 0; i < count; i++) {
            if (out) db_graph_path_destroy(g.db, out + i);
            else distances[i] = DB_GRAPH_UNREACHABLE;
        }
    }
    return status;
}

db_status_t db_graph_distances(db_stmt_t *s, const db_graph_pair_t *pairs, size_t count,
                                db_graph_direction_t direction, size_t max_hops, size_t *distances)
{
    return graph_query(s, pairs, count, direction, max_hops, NULL, distances);
}

db_status_t db_graph_shortest_paths(db_stmt_t *s, const db_graph_pair_t *pairs, size_t count,
                                     db_graph_direction_t direction, size_t max_hops, db_graph_path_t *out)
{
    return graph_query(s, pairs, count, direction, max_hops, out, NULL);
}

db_status_t db_graph_shortest_path(db_stmt_t *s, long start, long target,
                                    db_graph_direction_t direction, size_t max_hops, db_graph_path_t *out)
{
    db_graph_pair_t pair;
    pair.start = start;
    pair.target = target;
    return db_graph_shortest_paths(s, &pair, 1, direction, max_hops, out);
}

void db_graph_path_destroy(db_t *db, db_graph_path_t *path)
{
    if (!db || !path) return;
    db_free(db, path->ids);
    path->ids = NULL;
    path->count = 0;
}
