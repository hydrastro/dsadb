/* Exact nonnegative shortest paths over one visible graph. */
#include "internal.h"
#include "graph_projection.h"
#include <dsa/algorithms/sort.h>
#include <dsa/structures/indexed_heap.h>

#define DIGIT_MASK 0xffffffffUL

typedef struct distance {
    db_graph_cost_t cost;
    size_t hops;
} distance_t;

typedef struct arc {
    size_t to;
    long id;
    unsigned long weight;
} arc_t;

typedef struct link {
    size_t parent;
    long id;
} link_t;

typedef struct vertex {
    size_t head;          /* first job plus one, zero for none */
    size_t stamp, wanted; /* root plus one, to avoid clearing V per search */
    distance_t best;
    unsigned char flags;
} vertex_t;

typedef struct job {
    size_t goal;
    size_t next; /* source during planning, then one-based link or DB_NONE for self */
} job_t;

typedef struct routing {
    db_graph_projection_t projection;
    db_t *db;
    db_graph_route_options_t options;
    db_graph_route_t *out;
    size_t n, count, reached, width; /* one or two source slots per vertex */
    int reverse;
    vertex_t *vertices;
    job_t *jobs;
    size_t *offset, *queue, *owner;
    arc_t *arcs;
    link_t *links;
    ds_indexed_heap_t heap;
    /* Independent failures only. All other queries leave these NULL. */
    const db_graph_risk_row_t *blocked;
    size_t blocked_vertex;
    link_t *witness;
} routing_t;

static int cost_order(db_graph_cost_t a, db_graph_cost_t b)
{
    if (a.high != b.high) return a.high < b.high ? -1 : 1;
    return (a.low > b.low) - (a.low < b.low);
}

static int compare_distance(const void *x, const void *y, void *user)
{
    const distance_t *a, *b;
    int c;
    (void)user;
    a = (const distance_t *)x;
    b = (const distance_t *)y;
    c = cost_order(a->cost, b->cost);
    return c ? c : (a->hops > b->hops) - (a->hops < b->hops);
}

/* At most 2^32 distinct INTEGER vertices. An optimal simple path, even
 * with a final candidate edge, costs less than 2^63. */
static distance_t step(distance_t current, unsigned long weight)
{
    unsigned long low;
    low = (current.cost.low + weight) & DIGIT_MASK;
    if (low < current.cost.low) ++current.cost.high;
    current.cost.low = low;
    ++current.hops;
    return current;
}

static int compare_arc(const void *a, const void *b, void *user)
{
    long x, y;
    (void)user;
    x = ((const arc_t *)a)->id;
    y = ((const arc_t *)b)->id;
    return (x > y) - (x < y);
}

static db_status_t jobs(routing_t *r, const db_graph_pair_t *pairs)
{
    size_t i, sources, targets, a, b, root;
    job_t *j;
    r->vertices = (vertex_t *)db_graph_projection_calloc(&r->projection, r->n, sizeof(vertex_t));
    if (!r->vertices) return db_alloc_error(r->db);
    r->jobs = (job_t *)db_graph_projection_calloc(&r->projection, r->count, sizeof(job_t));
    if (!r->jobs) return db_alloc_error(r->db);
    sources = targets = 0;
    for (i = 0; i < r->count; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        j = r->jobs + i;
        a = j->next = db_graph_projection_vertex(&r->projection, pairs[i].start);
        b = j->goal = db_graph_projection_vertex(&r->projection, pairs[i].target);
        if (a == DB_NONE || b == DB_NONE || a == b) continue;
        if (!(r->vertices[a].flags & 1)) ++sources;
        if (!(r->vertices[b].flags & 2)) ++targets;
        r->vertices[a].flags |= 1;
        r->vertices[b].flags |= 2;
    }
    r->reverse = targets < sources;
    for (i = 0; i < r->count; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        j = r->jobs + i;
        a = j->next;
        b = j->goal;
        if (a == DB_NONE || b == DB_NONE) { j->goal = DB_NONE; continue; }
        if (a == b) { j->next = DB_NONE; continue; }
        root = r->reverse ? b : a;
        j->goal = r->reverse ? a : b;
        j->next = r->vertices[root].head;
        r->vertices[root].head = i+1;
    }
    if (sources) {
        r->offset = (size_t *)db_graph_projection_calloc(&r->projection, r->n + 1, sizeof(size_t));
        if (!r->offset) return db_alloc_error(r->db);
    }
    return DB_OK;
}

static void add_arc(routing_t *r, size_t from, size_t to, db_graph_weighted_edge_t *e)
{
    arc_t *arc;
    if (!r->arcs) { ++r->offset[from+1]; return; }
    arc = r->arcs + r->vertices[from].stamp++;
    arc->to = to;
    arc->id = e->edge.id;
    arc->weight = (unsigned long)e->weight;
}

static db_status_t adjacency(routing_t *r)
{
    int either, flip, fill;
    size_t i, a, b, n;
    db_graph_weighted_edge_t *e;
    either = r->options.direction == DB_GRAPH_EITHER;
    flip = (r->options.direction == DB_GRAPH_IN) != r->reverse;
    n = ds_vec_size(&r->projection.edges);
    for (fill = 0; fill < 2; ++fill) {
        for (i = 0; i < n; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            e = (db_graph_weighted_edge_t *)ds_vec_at(&r->projection.edges, i);
            if (e->weight == -1 || !db_graph_projection_endpoints(&r->projection, i, &a, &b)) continue;
            /* Reject negative visible weights even in disconnected regions,
             * for self queries, and when all requested vertices are absent. */
            if (e->weight < 0) return db_fail(r->db, DB_RANGE, 0, "negative graph weight");
            if (!r->offset || a == b) continue;
            if (either || !flip) add_arc(r, a, b, e);
            if (either || flip) add_arc(r, b, a, e);
        }
        if (fill || !r->offset) break;
        for (i = 0; i < r->n; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            r->vertices[i].stamp = r->offset[i];
            r->offset[i+1] += r->offset[i];
        }
        if (!r->offset[r->n]) break;
        r->arcs = (arc_t *)db_graph_projection_calloc(&r->projection, r->offset[r->n], sizeof(arc_t));
        if (!r->arcs) return db_alloc_error(r->db);
    }
    for (i = 0; i < r->n; ++i) {
        r->vertices[i].stamp = 0;
        r->vertices[i].flags = 0;
    }
    return DB_OK;
}

/* Slot IDs are stable even if the second slot overtakes the first.
 * Only distances and hop counts are heap keys. Every candidate predecessor
 * has a strictly smaller key than its destination, even with zero weights.
 * Thus the best two distinct owners are final before either tied slot pops. */
static int precedes(routing_t *r, size_t a, size_t b)
{
    int order;
    order = compare_distance(&r->vertices[a].best, &r->vertices[b].best, NULL);
    return order ? order < 0 : r->owner[a] < r->owner[b];
}

static size_t destination_slot(routing_t *r, size_t vertex, size_t source)
{
    size_t i;
    i = 2*vertex;
    if (!r->owner[i] || r->owner[i] == source) return i;
    if (!r->owner[i+1] || r->owner[i+1] == source) return i+1;
    /* A third source can only improve the worse of the current pair.
     * Both better sources could follow any suffix from this vertex. */
    return precedes(r, i, i+1) ? i+1 : i;
}

static db_status_t frontier(routing_t *r, size_t stamp, size_t pending)
{
    size_t i, u, v, from;
    distance_t dist, alt;
    vertex_t *target;
    arc_t *a;
    int cmp;
    while (ds_indexed_heap_size(&r->heap)) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        if (ds_indexed_heap_pop(&r->heap, &u, &dist) != DS_OK)
            return db_fail(r->db, DB_ERROR, 0, "graph heap pop failed");
        if (pending && r->vertices[u].wanted == stamp) {
            if (dist.hops) ++r->reached;
            if (!--pending) break;
        }
        from = r->width == 2 ? u/2 : u;
        for (i = r->offset[from]; i < r->offset[from+1]; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            a = r->arcs + i;
            if (r->blocked && (r->blocked->is_vertex ? a->to == r->blocked_vertex
                                                     : a->id == r->blocked->id)) continue;
            alt = step(dist, a->weight);
            if (cost_order(alt.cost, r->options.max_cost) > 0) continue;
            v = r->width == 2 ? destination_slot(r, a->to, r->owner[u]) : a->to;
            target = r->vertices + v;
            cmp = target->stamp == stamp ? compare_distance(&alt, &target->best, NULL) : -1;
            if (cmp < 0) {
                target->best = alt;
                target->stamp = stamp;
                if (ds_indexed_heap_push_or_update(&r->heap, v, &alt) != DS_OK)
                    return db_fail(r->db, DB_ERROR, 0, "graph heap update failed");
                if (r->links && !r->reverse) r->links[v].parent = DB_NONE;
            }
            /* The heap key increases strictly even for a free edge.
             * Every equal-key predecessor therefore settles before v.
             * A smaller source can update the owner without a requeue.
             * Dense source numbers follow signed SQL ID order. */
            if (r->owner && (cmp < 0 || (!cmp && r->owner[u] < r->owner[v]))) {
                r->owner[v] = r->owner[u];
                /* One optimal predecessor suffices to prove a closure
                 * harmless. Keep it in sync on signed owner ties too. */
                if (r->witness) {
                    r->witness[v].parent = u;
                    r->witness[v].id = a->id;
                }
            }
            /* Reverse search chooses the first edge in the requested
             * direction. Equal optima through it have the same suffix. */
            if (r->links && r->reverse && (cmp < 0 || (!cmp && a->id < r->links[v].id))) {
                r->links[v].parent = u;
                r->links[v].id = a->id;
            }
        }
    }
    return DB_OK;
}

static db_status_t dijkstra(routing_t *r, size_t root)
{
    size_t i, pending, stamp;
    distance_t dist;
    vertex_t *target;
    stamp = root + 1;
    r->reached = pending = 0;
    /* A head of zero means an all-destinations query. It exhausts the
     * cost-bounded frontier without constructing a synthetic pair list. */
    for (i = r->vertices[root].head; i; i = r->jobs[i-1].next) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        target = r->vertices + r->jobs[i-1].goal;
        if (target->wanted != stamp) { target->wanted = stamp; ++pending; }
    }
    ds_indexed_heap_clear(&r->heap);
    r->vertices[root].stamp = stamp;
    memset(&dist, 0, sizeof(dist));
    r->vertices[root].best = dist;
    if (ds_indexed_heap_push(&r->heap, root, &dist) != DS_OK)
        return db_fail(r->db, DB_ERROR, 0, "graph heap initialization failed");
    return frontier(r, stamp, pending);
}

/* Among optimal paths, ordered BFS discovers the lexicographically least
 * edge-ID sequence first. Sort each visited adjacency at most once across
 * the batch. Neither costs nor reverse routes require this pass. */
static db_status_t forward_links(routing_t *r, size_t stamp, size_t end)
{
    size_t first, i, u, v, lo, hi, from;
    arc_t *a;
    distance_t alt;
    first = 0;
    while (r->reached && first < end) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        u = r->queue[first++];
        from = r->width == 2 ? u/2 : u;
        lo = r->offset[from];
        hi = r->offset[from+1];
        if (!r->vertices[from].flags && hi-lo > 1) {
            for (i = lo+1; i < hi; ++i) {
                if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
                if (r->arcs[i].id < r->arcs[i-1].id) break;
            }
            if (i < hi) ds_intro_sort(r->arcs+lo, hi-lo, sizeof(arc_t), compare_arc, NULL);
            r->vertices[from].flags = 1;
        }
        for (i = lo; i < hi; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            a = r->arcs + i;
            v = a->to * r->width;
            if (r->width == 2 && r->owner[u] != r->owner[v]) ++v;
            if (r->vertices[v].stamp != stamp || r->links[v].parent != DB_NONE) continue;
            if (r->owner && r->owner[u] != r->owner[v]) continue;
            alt = step(r->vertices[u].best, a->weight);
            if (compare_distance(&alt, &r->vertices[v].best, NULL)) continue;
            r->links[v].parent = u;
            r->links[v].id = a->id;
            if (r->vertices[v].wanted == stamp && !--r->reached) return DB_OK;
            r->queue[end++] = v;
        }
    }
    return DB_OK;
}

static db_status_t save_ids(routing_t *r, size_t goal, size_t hops, db_graph_path_t *path)
{
    size_t i, pos, v, length;
    const long *ids;
    if (!r->options.max_output_ids || hops > (r->options.max_output_ids-1)/2)
        return db_fail(r->db, DB_LIMIT, 0, "graph exceeds max_output_ids");
    length = 2*hops+1;
    r->options.max_output_ids -= length;
    path->ids = (long *)db_calloc(r->db, length, sizeof(long));
    if (!path->ids) return db_alloc_error(r->db);
    path->count = length;
    ids = (const long *)ds_vec_data(&r->projection.ids);
    v = goal;
    for (i = 0; i <= hops; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        pos = r->reverse ? 2*i : length-1-2*i;
        path->ids[pos] = ids[r->width == 2 ? v/2 : v];
        if (i == hops) break;
        if (r->links[v].parent >= r->n * r->width)
            return db_fail(r->db, DB_ERROR, 0, "graph path reconstruction failed");
        path->ids[r->reverse ? pos+1 : pos-1] = r->links[v].id;
        v = r->links[v].parent;
    }
    return DB_OK;
}

static db_status_t save_route(routing_t *r, size_t index, size_t goal, distance_t best)
{
    db_graph_route_t *out;
    out = r->out + index;
    out->found = 1;
    out->cost = best.cost;
    if (!r->options.paths) return DB_OK;
    return save_ids(r, goal, best.hops, &out->path);
}

static db_status_t init_heap(routing_t *r)
{
    ds_indexed_heap_config_t config;
    ds_indexed_heap_config_init(&config);
    config.context = &r->db->context;
    config.key_size = sizeof(distance_t);
    config.compare = compare_distance;
    config.arity = 4;
    if (ds_indexed_heap_init(&r->heap, &config, r->n * r->width) != DS_OK) return db_alloc_error(r->db);
    return DB_OK;
}

static db_status_t init_links(routing_t *r)
{
    r->links = (link_t *)db_calloc(r->db, r->n * r->width, sizeof(link_t));
    if (!r->links) return db_alloc_error(r->db);
    if (!r->reverse) {
        r->queue = (size_t *)db_calloc(r->db, r->n * r->width, sizeof(size_t));
        if (!r->queue) return db_alloc_error(r->db);
    }
    return DB_OK;
}

static db_status_t searches(routing_t *r)
{
    size_t i, root, goal;
    distance_t zero;
    db_status_t status;
    memset(&zero, 0, sizeof(zero));
    for (i = 0; i < r->count; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        if (r->jobs[i].goal == DB_NONE || r->jobs[i].next != DB_NONE) continue;
        status = save_route(r, i, r->jobs[i].goal, zero);
        if (status != DB_OK) return status;
    }
    if (!r->arcs) return DB_OK;
    if (r->options.paths) {
        status = init_links(r);
        if (status != DB_OK) return status;
    }
    status = init_heap(r);
    if (status != DB_OK) return status;
    for (root = 0; root < r->n; ++root) {
        if (DB_INTERRUPTED(r->db)) { status = DB_CANCELLED; break; }
        if (!r->vertices[root].head) continue;
        status = dijkstra(r, root);
        if (status == DB_OK && r->queue) {
            r->queue[0] = root;
            r->links[root].parent = root;
            status = forward_links(r, root+1, 1);
        }
        if (status != DB_OK) break;
        for (i = r->vertices[root].head; i; i = r->jobs[i-1].next) {
            if (DB_INTERRUPTED(r->db)) { status = DB_CANCELLED; break; }
            goal = r->jobs[i-1].goal;
            if (r->vertices[goal].stamp != root+1) continue;
            status = save_route(r, i-1, goal, r->vertices[goal].best);
            if (status != DB_OK) break;
        }
        if (status != DB_OK) break;
    }
    ds_indexed_heap_destroy(&r->heap);
    return status;
}

void db_graph_route_options_init(db_graph_route_options_t *options)
{
    options->direction = DB_GRAPH_OUT;
    options->max_cost.high = options->max_cost.low = DIGIT_MASK;
    options->max_rows = options->max_output_ids = options->max_targets = DB_NONE;
    options->paths = 1;
    options->closures = NULL;
}

void db_graph_routes_free(db_t *db, db_graph_route_t *out, size_t count)
{
    size_t i;
    if (!out) return;
    for (i = 0; i < count; ++i) db_graph_path_destroy(db, &out[i].path);
    db_free(db, out);
}

static db_status_t initialize(routing_t *r, db_stmt_t *s, const db_graph_route_options_t *options)
{
    memset(r, 0, sizeof(*r));
    r->db = s->db;
    r->width = 1;
    if (options) r->options = *options;
    else db_graph_route_options_init(&r->options);
    if (r->options.direction < DB_GRAPH_OUT || r->options.direction > DB_GRAPH_EITHER)
        return db_fail(r->db, DB_RANGE, 0, "invalid graph direction");
#if ULONG_MAX > DIGIT_MASK
    if (r->options.max_cost.high > DIGIT_MASK || r->options.max_cost.low > DIGIT_MASK)
        return db_fail(r->db, DB_RANGE, 0, "invalid graph cost digits");
#endif
    return DB_OK;
}

static void release_adjacency(routing_t *r)
{
    db_free(r->db, r->queue);
    db_free(r->db, r->arcs);
    db_free(r->db, r->offset);
    r->queue = r->offset = NULL;
    r->arcs = NULL;
}

static void release_workspace(routing_t *r)
{
    release_adjacency(r);
    db_free(r->db, r->owner);
    db_free(r->db, r->witness);
    r->witness = NULL;
    db_free(r->db, r->links);
    db_free(r->db, r->jobs);
    db_free(r->db, r->vertices);
    r->owner = NULL;
    r->links = NULL;
    r->jobs = NULL;
    r->vertices = NULL;
    r->reached = 0;
}

static void destroy_routing(routing_t *r)
{
    release_workspace(r);
    db_graph_projection_destroy(&r->projection);
}

db_status_t db_graph_routes(db_stmt_t *s, const db_graph_pair_t *pairs, size_t count,
                            const db_graph_route_options_t *options, db_graph_route_t **out)
{
    routing_t r;
    db_status_t status;
    size_t i;
    if (!out) return DB_STATE;
    *out = NULL;
    if (!s || (count && !pairs)) return DB_STATE;
    if (!count) return DB_OK;
    status = initialize(&r, s, options);
    if (status != DB_OK) return status;
    r.count = count;
    if (count > DB_NONE / sizeof(*pairs) || count > DB_NONE / sizeof(*r.out))
        return db_fail(r.db, DB_LIMIT, 0, "too many graph requests");
    for (i = 0; i < count; ++i)
        if (pairs[i].start < DB_INTEGER_MIN || pairs[i].start > DB_INTEGER_MAX ||
            pairs[i].target < DB_INTEGER_MIN || pairs[i].target > DB_INTEGER_MAX)
            return db_fail(r.db, DB_RANGE, 0, "invalid graph endpoint");
    status = db_graph_projection_select(&r.projection, s, 1, r.options.max_rows, r.options.closures);
    if (status == DB_OK) r.n = ds_vec_size(&r.projection.ids);
    if (status == DB_OK && r.n) status = jobs(&r, pairs);
    if (status == DB_OK && r.n) status = adjacency(&r);
    db_graph_projection_release_edges(&r.projection);
    /* A large batch must not pay for input edges and output rows at once. */
    if (status == DB_OK) {
        r.out = (db_graph_route_t *)db_calloc(r.db, count, sizeof(*r.out));
        if (!r.out) status = db_alloc_error(r.db);
    }
    if (status == DB_OK && r.n) status = searches(&r);
    destroy_routing(&r);
    if (status != DB_OK) db_graph_routes_free(r.db, r.out, count);
    else *out = r.out;
    return status;
}

static db_status_t all_costs(routing_t *r, long start, db_graph_cost_row_t **out, size_t *count)
{
    size_t i, n, root;
    long *ids;
    db_graph_cost_row_t *rows;
    db_status_t status;
    root = db_graph_projection_vertex(&r->projection, start);
    r->vertices = (vertex_t *)db_graph_projection_calloc(&r->projection, r->n, sizeof(vertex_t));
    if (!r->vertices) return db_alloc_error(r->db);
    if (root != DB_NONE) {
        r->offset = (size_t *)db_graph_projection_calloc(&r->projection, r->n+1, sizeof(size_t));
        if (!r->offset) return db_alloc_error(r->db);
    }
    status = adjacency(r);
    db_graph_projection_release_edges(&r->projection);
    if (status != DB_OK || root == DB_NONE) return status;
    if (r->arcs) {
        status = init_heap(r);
        if (status != DB_OK) return status;
        status = dijkstra(r, root);
        ds_indexed_heap_destroy(&r->heap);
        if (status != DB_OK) return status;
    } else r->vertices[root].stamp = root+1;
    release_adjacency(r);
    n = 0;
    for (i = 0; i < r->n; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        if (r->vertices[i].stamp == root+1) ++n;
    }
    rows = (db_graph_cost_row_t *)db_calloc(r->db, n, sizeof(*rows));
    if (!rows) return db_alloc_error(r->db);
    ids = (long *)ds_vec_data(&r->projection.ids);
    n = 0;
    for (i = 0; i < r->n; ++i) {
        if (DB_INTERRUPTED(r->db)) { db_free(r->db, rows); return DB_CANCELLED; }
        if (r->vertices[i].stamp != root+1) continue;
        rows[n].vertex = ids[i];
        rows[n++].cost = r->vertices[i].best.cost;
    }
    *out = rows;
    *count = n;
    return DB_OK;
}

db_status_t db_graph_costs_from(db_stmt_t *s, long start, const db_graph_route_options_t *options,
                                db_graph_cost_row_t **out, size_t *count)
{
    routing_t r;
    db_status_t status;
    if (!out || !count) return DB_STATE;
    *out = NULL;
    *count = 0;
    if (!s) return DB_STATE;
    if (start < DB_INTEGER_MIN || start > DB_INTEGER_MAX)
        return db_fail(s->db, DB_RANGE, 0, "invalid graph start");
    status = initialize(&r, s, options);
    if (status != DB_OK) return status;
    status = db_graph_projection_select(&r.projection, s, 1, r.options.max_rows, r.options.closures);
    if (status == DB_OK) {
        r.n = ds_vec_size(&r.projection.ids);
        if (r.n) status = all_costs(&r, start, out, count);
    }
    destroy_routing(&r);
    return status;
}

void db_graph_nearest_free(db_t *db, db_graph_nearest_t *out)
{
    size_t i;
    if (!out) return;
    if (out->paths) for (i = 0; i < out->count; ++i)
        db_graph_path_destroy(db, out->paths+i);
    db_free(db, out->paths);
    db_free(db, out->rows);
    memset(out, 0, sizeof(*out));
}

static db_status_t nearest_alloc(routing_t *r, size_t n, db_graph_nearest_t *out)
{
    if (!n) return DB_OK;
    if (n > r->options.max_targets)
        return db_fail(r->db, DB_LIMIT, 0, "graph exceeds max_targets");
    if (n > DB_NONE / r->width / sizeof(*out->rows))
        return db_fail(r->db, DB_LIMIT, 0, "too many graph results");
    n *= r->width;
    out->rows = (db_graph_nearest_row_t *)db_calloc(r->db, n, sizeof(*out->rows));
    if (!out->rows) return db_alloc_error(r->db);
    out->count = n;
    return DB_OK;
}

/* No sources, or the statement returned no vertices. No path or vertex
 * arrays are needed, but explicit targets still have an answer each. */
static db_status_t nearest_empty(routing_t *r, const long *targets, size_t count,
                                 db_graph_nearest_t *out)
{
    size_t i;
    db_status_t status;
    status = nearest_alloc(r, count, out);
    if (status != DB_OK) return status;
    for (i = 0; i < out->count; ++i) {
        if (DB_INTERRUPTED(r->db)) {
            db_graph_nearest_free(r->db, out);
            return DB_CANCELLED;
        }
        out->rows[i].vertex = targets[i / r->width];
        out->rows[i].hops = DB_GRAPH_UNREACHABLE;
    }
    return DB_OK;
}

/* Source marks are dense indices plus one. The duplicate check also
 * prevents repeated inputs from occupying multiple heap/queue slots. */
static db_status_t nearest_search(routing_t *r, const long *sources, size_t count,
                                  const long *targets, size_t target_count, int retain)
{
    size_t i, v, roots, pending, end, slots;
    db_status_t status;
    if (r->n > DB_NONE / r->width / sizeof(vertex_t))
        return db_fail(r->db, DB_LIMIT, 0, "too many graph vertices");
    slots = r->n * r->width;
    r->vertices = (vertex_t *)db_graph_projection_calloc(&r->projection, slots, sizeof(vertex_t));
    if (!r->vertices) return db_alloc_error(r->db);
    r->owner = (size_t *)db_graph_projection_calloc(&r->projection, slots, sizeof(size_t));
    if (!r->owner) return db_alloc_error(r->db);
    roots = pending = 0;
    for (i = 0; i < count; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        v = db_graph_projection_vertex(&r->projection, sources[i]);
        if (v == DB_NONE || r->owner[v * r->width]) continue;
        r->owner[v * r->width] = v+1;
        ++roots;
    }
    for (i = 0; i < target_count; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        v = db_graph_projection_vertex(&r->projection, targets[i]);
        if (v == DB_NONE) continue;
        v *= r->width;
        if (r->vertices[v].wanted) continue;
        if (!r->owner[v]) {
            r->vertices[v].wanted = 1;
            ++pending;
        }
        /* Even a source can have a backup. Its own zero-hop answer never
         * needs to be settled to establish the winning path. */
        if (r->width == 2 && roots > 1 && !r->vertices[v+1].wanted) {
            r->vertices[v+1].wanted = 1;
            ++pending;
        }
    }
    if (roots && (!targets || pending)) {
        r->offset = (size_t *)db_graph_projection_calloc(&r->projection, r->n+1, sizeof(size_t));
        if (!r->offset) return db_alloc_error(r->db);
    }
    /* Preserve input edges only between the two passes of a comparison. */
    status = adjacency(r);
    if (retain) db_graph_projection_release_map(&r->projection);
    else db_graph_projection_release_edges(&r->projection);
    if (status != DB_OK) return status;
    if (r->arcs && r->options.paths) {
        status = init_links(r);
        if (status != DB_OK) return status;
    }
    if (r->arcs) {
        status = init_heap(r);
        if (status != DB_OK) return status;
    }
    end = 0;
    for (i = 0; i < slots; i += r->width) {
        if (DB_INTERRUPTED(r->db)) { status = DB_CANCELLED; break; }
        if (!r->owner[i]) continue;
        r->vertices[i].stamp = 1;
        if (r->queue) {
            r->queue[end++] = i;
            r->links[i].parent = i;
        }
        if (r->arcs && ds_indexed_heap_push(&r->heap, i, &r->vertices[i].best) != DS_OK) {
            status = db_fail(r->db, DB_ERROR, 0, "graph source insertion failed");
            break;
        }
    }
    if (r->arcs) {
        if (status == DB_OK) status = frontier(r, 1, pending);
        ds_indexed_heap_destroy(&r->heap);
    }
    if (status == DB_OK && r->queue) status = forward_links(r, 1, end);
    return status;
}

static db_status_t nearest_results(routing_t *r, const long *targets, size_t target_count,
                                   db_graph_nearest_t *out)
{
    size_t i, n, v, first, slot, dest, j;
    int swap;
    const long *ids;
    db_graph_nearest_row_t *row;
    db_status_t status;
    /* The search is finished. Only labels and predecessor links remain
     * needed. Re-resolve explicit target IDs in the sorted vertex vector
     * to avoid a request-sized auxiliary array during graph construction. */
    release_adjacency(r);
    ids = (const long *)ds_vec_data(&r->projection.ids);
    n = target_count;
    if (!targets) {
        for (i = 0; i < r->n; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            if (r->owner[i * r->width]) ++n;
        }
    }
    status = nearest_alloc(r, n, out);
    if (status != DB_OK) return status;
    if (targets && r->options.paths) {
        out->paths = (db_graph_path_t *)db_calloc(r->db, out->count, sizeof(*out->paths));
        if (!out->paths) return db_alloc_error(r->db);
    }
    n = 0;
    for (i = 0; i < (targets ? target_count : r->n); ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        v = targets ? db_graph_projection_vertex(&r->projection, targets[i]) : i;
        first = v == DB_NONE ? DB_NONE : v * r->width;
        if (!targets && !r->owner[first]) continue;
        dest = (targets ? i : n++) * r->width;
        swap = first != DB_NONE && r->width == 2 && r->owner[first+1] &&
               precedes(r, first+1, first);
        for (j = 0; j < r->width; ++j) {
            row = out->rows + dest+j;
            row->vertex = targets ? targets[i] : ids[v];
            slot = first == DB_NONE ? DB_NONE : first + (swap ? 1-j : j);
            if (slot == DB_NONE || !r->owner[slot]) {
                row->hops = DB_GRAPH_UNREACHABLE;
                continue;
            }
            row->source = ids[r->owner[slot]-1];
            row->cost = r->vertices[slot].best.cost;
            row->hops = r->vertices[slot].best.hops;
            if (out->paths) {
                status = save_ids(r, slot, row->hops, out->paths+dest+j);
                if (status != DB_OK) return status;
            }
        }
    }
    return DB_OK;
}

static db_status_t nearest_pass(routing_t *r, const long *sources, size_t source_count,
                                const long *targets, size_t target_count, int retain,
                                db_graph_nearest_t *out)
{
    db_status_t status;
    r->n = ds_vec_size(&r->projection.ids);
    if (!r->n) {
        if (!retain) db_graph_projection_release_edges(&r->projection);
        return nearest_empty(r, targets, target_count, out);
    }
    status = nearest_search(r, sources, source_count, targets, target_count, retain);
    if (status != DB_OK) return status;
    return nearest_results(r, targets, target_count, out);
}

static db_status_t nearest(db_stmt_t *s, const long *sources, size_t source_count,
                           const long *targets, size_t target_count, size_t width,
                           const db_graph_route_options_t *options, db_graph_nearest_t *before,
                           db_graph_nearest_t *out)
{
    routing_t r;
    size_t i;
    db_status_t status;
    if (before) memset(before, 0, sizeof(*before));
    if (!out || out == before) return DB_STATE;
    memset(out, 0, sizeof(*out));
    if (!s || (source_count && !sources) || (target_count && !targets)) return DB_STATE;
    status = initialize(&r, s, options);
    if (status != DB_OK) return status;
    r.width = width;
    r.options.paths = targets && options && options->paths;
    if (source_count > DB_NONE / sizeof(long) || target_count > DB_NONE / width / sizeof(*out->rows))
        return db_fail(r.db, DB_LIMIT, 0, "too many graph IDs");
    for (i = 0; i < source_count; ++i)
        if (sources[i] < DB_INTEGER_MIN || sources[i] > DB_INTEGER_MAX)
            return db_fail(r.db, DB_RANGE, 0, "invalid graph source");
    for (i = 0; i < target_count; ++i)
        if (targets[i] < DB_INTEGER_MIN || targets[i] > DB_INTEGER_MAX)
            return db_fail(r.db, DB_RANGE, 0, "invalid graph target");
    if ((targets || before) && !target_count) return DB_OK;
    if (target_count > r.options.max_targets)
        return db_fail(r.db, DB_LIMIT, 0, "graph exceeds max_targets");
    if (!source_count) {
        if (before) status = nearest_empty(&r, targets, target_count, before);
        if (status == DB_OK) status = nearest_empty(&r, targets, target_count, out);
    } else {
        status = db_graph_projection_select(&r.projection, s, 1, r.options.max_rows,
                                            before ? NULL : r.options.closures);
        if (status == DB_OK && before) {
            /* One statement and one set of raw records. Release scratch
             * arrays between passes. Keep the remaining path-ID budget. */
            status = nearest_pass(&r, sources, source_count, targets, target_count, 1, before);
            release_workspace(&r);
            if (status == DB_OK) status = db_graph_projection_filter(&r.projection, r.options.closures);
        }
        if (status == DB_OK)
            status = nearest_pass(&r, sources, source_count, targets, target_count, 0, out);
        destroy_routing(&r);
    }
    if (status != DB_OK) {
        db_graph_nearest_free(s->db, before);
        db_graph_nearest_free(s->db, out);
    }
    return status;
}

db_status_t db_graph_nearest_sources(db_stmt_t *s, const long *sources, size_t source_count,
                                     const long *targets, size_t target_count,
                                     const db_graph_route_options_t *options, db_graph_nearest_t *out)
{
    return nearest(s, sources, source_count, targets, target_count, 1, options, NULL, out);
}

db_status_t db_graph_nearest_two(db_stmt_t *s, const long *sources, size_t source_count,
                                 const long *targets, size_t target_count,
                                 const db_graph_route_options_t *options, db_graph_nearest_t *out)
{
    return nearest(s, sources, source_count, targets, target_count, 2, options, NULL, out);
}

db_status_t db_graph_compare_closures(db_stmt_t *s, const long *sources, size_t source_count,
                                      const long *targets, size_t target_count,
                                      const db_graph_route_options_t *options,
                                      db_graph_nearest_t *before, db_graph_nearest_t *after)
{
    if (!before) {
        if (after) memset(after, 0, sizeof(*after));
        return DB_STATE;
    }
    return nearest(s, sources, source_count, targets, target_count, 1, options, before, after);
}

db_status_t db_graph_compare_two(db_stmt_t *s, const long *sources, size_t source_count,
                                 const long *targets, size_t target_count,
                                 const db_graph_route_options_t *options,
                                 db_graph_nearest_t *before, db_graph_nearest_t *after)
{
    if (!before) {
        if (after) memset(after, 0, sizeof(*after));
        return DB_STATE;
    }
    return nearest(s, sources, source_count, targets, target_count, 2, options, before, after);
}

/* Shares the private frontier, projection and indexed heap above. */
#include "graph_risk.inc"
