/* One projection, one adjacency and one indexed heap for every failure.
 * Keep only the baseline labels and the current search. A request can be
 * repeated, so costs summed across requests can be wider than one path. */
typedef struct risk_request {
    size_t vertex, source;
    db_graph_cost_t cost;
    int backup;
} risk_request_t;

static int risk_order(const void *left, const void *right, void *user)
{
    const db_graph_risk_row_t *a, *b;
    (void)user;
    a = (const db_graph_risk_row_t *)left;
    b = (const db_graph_risk_row_t *)right;
    if (a->is_vertex != b->is_vertex) return a->is_vertex ? -1 : 1;
    return (a->id > b->id) - (a->id < b->id);
}

static db_status_t risk_plan(routing_t *r, size_t sources, size_t targets,
                             size_t max_candidates, size_t max_work, db_graph_risk_t *out)
{
    const db_graph_closures_t *c;
    db_graph_weighted_edge_t *e;
    size_t i, n, a, b, arcs, count, per, j;
    c = r->options.closures;
    n = ds_vec_size(&r->projection.edges);
    count = c ? c->vertex_count + c->edge_count : 0;
    arcs = 0;
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        e = (db_graph_weighted_edge_t *)ds_vec_at(&r->projection.edges, i);
        if (e->weight == -1 || !db_graph_projection_endpoints(&r->projection, i, &a, &b)) continue;
        if (e->weight < 0) return db_fail(r->db, DB_RANGE, 0, "negative graph weight");
        if (!c) ++count;
        /* Self loops count once, even though routing never needs them. */
        arcs += (r->options.direction == DB_GRAPH_EITHER && a != b) ? 2 : 1;
    }
    if (count > max_candidates)
        return db_fail(r->db, DB_LIMIT, 0, "too many visible roads for max_candidates");
    /* Bound the product before multiplication. The edge vector bounds
     * arcs by twice the number of allocated weighted records. */
    if (count >= max_work) return db_fail(r->db, DB_LIMIT, 0, "closure ranking exceeds max_work");
    per = max_work / (1 + count);
    if (r->n > per || arcs > per - r->n || sources > per - r->n - arcs ||
        targets > per - r->n - arcs - sources)
        return db_fail(r->db, DB_LIMIT, 0, "closure ranking exceeds max_work");
    out->work = (r->n + arcs + sources + targets) * (1 + count);
    if (!count) return DB_OK;
    if (count > DB_NONE / sizeof(*out->rows))
        return db_fail(r->db, DB_LIMIT, 0, "too many graph results");
    out->rows = (db_graph_risk_row_t *)db_graph_projection_calloc(&r->projection, count, sizeof(*out->rows));
    if (!out->rows) return db_alloc_error(r->db);
    out->count = count;
    if (c) {
        for (i = 0; i < count; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            out->rows[i].is_vertex = i < c->vertex_count;
            out->rows[i].id = i < c->vertex_count ? c->vertices[i] : c->edges[i - c->vertex_count];
        }
    } else {
        j = 0;
        for (i = 0; i < n; ++i) {
            if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
            e = (db_graph_weighted_edge_t *)ds_vec_at(&r->projection.edges, i);
            if (e->weight >= 0 && db_graph_projection_endpoints(&r->projection, i, &a, &b))
                out->rows[j++].id = e->edge.id;
        }
        if (count > 1) ds_intro_sort(out->rows, count, sizeof(*out->rows), risk_order, NULL);
    }
    return DB_OK;
}

/* Removing anything outside one witness for each winning primary and
 * backup leaves both witnesses feasible. No competing route improves by
 * deletion. Follow each shared predecessor at most once across requests. */
static void risk_mark(db_graph_risk_t *out, int vertex, long id)
{
    db_graph_risk_row_t key;
    size_t lo, hi, mid;
    key.is_vertex = vertex;
    key.id = id;
    lo = 0;
    hi = out->count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (risk_order(out->rows + mid, &key, NULL) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo < out->count && !risk_order(out->rows + lo, &key, NULL)) out->rows[lo].evaluated = 1;
}

static db_status_t risk_trace(routing_t *r, db_graph_risk_t *out, size_t slot)
{
    const long *ids;
    ids = (const long *)ds_vec_data(&r->projection.ids);
    while (!r->vertices[slot].flags) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        r->vertices[slot].flags = 1;
        risk_mark(out, 1, ids[slot/2]);
        if (!r->vertices[slot].best.hops) break;
        risk_mark(out, 0, r->witness[slot].id);
        slot = r->witness[slot].parent;
    }
    return DB_OK;
}

/* A new nonzero stamp makes distances and wanted flags from prior runs
 * stale. Clear owners too, since an empty slot is identified by owner 0. */
static db_status_t risk_search(routing_t *r, const size_t *seeds, size_t ns,
                               const risk_request_t *requests, size_t nt, size_t stamp)
{
    size_t i, v, roots, pending;
    distance_t zero;
    memset(&zero, 0, sizeof(zero));
    memset(r->owner, 0, 2 * r->n * sizeof(*r->owner));
    ds_indexed_heap_clear(&r->heap);
    r->reached = roots = pending = 0;
    for (i = 0; i < ns; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        v = seeds[i];
        if (v == DB_NONE || v == r->blocked_vertex || r->owner[2*v]) continue;
        ++roots;
        r->owner[2*v] = v+1;
        r->vertices[2*v].stamp = stamp;
        r->vertices[2*v].best = zero;
        if (ds_indexed_heap_push(&r->heap, 2*v, &zero) != DS_OK)
            return db_fail(r->db, DB_ERROR, 0, "graph source insertion failed");
    }
    if (!roots) return DB_OK;
    for (i = 0; i < nt; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        v = requests[i].vertex;
        if (v == DB_NONE || v == r->blocked_vertex || r->vertices[2*v].wanted == stamp) continue;
        r->vertices[2*v].wanted = stamp;
        ++pending;
        if (roots > 1) {
            r->vertices[2*v+1].wanted = stamp;
            ++pending;
        }
    }
    return pending ? frontier(r, stamp, pending) : DB_OK;
}

static void risk_charge(db_graph_risk_row_t *row, db_graph_cost_t old, db_graph_cost_t now)
{
    unsigned long low, high, carry;
    low = (now.low - old.low) & DIGIT_MASK;
    high = now.high - old.high - (now.low < old.low);
    row->extra_cost.low = (row->extra_cost.low + low) & DIGIT_MASK;
    carry = row->extra_cost.low < low;
    high += carry; /* each path is below 2^63 */
    row->extra_cost.high = (row->extra_cost.high + high) & DIGIT_MASK;
    if (row->extra_cost.high < high) ++row->extra_high;
}

static db_status_t risk_collect(routing_t *r, risk_request_t *requests, size_t n,
                                db_graph_risk_t *out, db_graph_risk_row_t *row)
{
    size_t i, first, winner;
    db_graph_cost_t cost;
    risk_request_t *q;
    int backup;
    db_status_t status;
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(r->db)) return DB_CANCELLED;
        q = requests + i;
        if (q->vertex == DB_NONE) continue;
        first = 2 * q->vertex;
        if (!r->owner[first]) {
            if (row) {
                ++row->lost;
                if (q->backup) ++row->lost_both;
            }
            continue;
        }
        backup = r->owner[first+1] != 0;
        winner = backup && precedes(r, first+1, first) ? first+1 : first;
        cost = r->vertices[winner].best.cost;
        if (!row) {
            if (r->witness) {
                status = risk_trace(r, out, first);
                if (status == DB_OK && backup) status = risk_trace(r, out, first+1);
                if (status != DB_OK) return status;
            }
            /* Compact in place. Unassigned requests cannot gain service. */
            q = requests + out->assigned_before++;
            q->vertex = first/2;
            q->source = r->owner[winner];
            q->cost = cost;
            q->backup = backup;
            if (backup) ++out->protected_before;
        } else {
            if (q->backup && !backup) ++row->newly_exposed;
            if (q->source != r->owner[winner]) ++row->changed_source;
            if (cost_order(cost, q->cost) > 0) {
                ++row->higher_cost;
                risk_charge(row, q->cost, cost);
            }
        }
    }
    return DB_OK;
}

static db_status_t risk_run(routing_t *r, const long *sources, size_t ns,
                            const long *targets, size_t nt, db_graph_risk_t *out)
{
    size_t i, slots, *seeds;
    risk_request_t *requests;
    db_graph_risk_row_t *row;
    db_status_t status;
    if (r->n > DB_NONE / 2 / sizeof(vertex_t))
        return db_fail(r->db, DB_LIMIT, 0, "too many graph vertices");
    slots = 2 * r->n;
    r->vertices = (vertex_t *)db_graph_projection_calloc(&r->projection, slots, sizeof(vertex_t));
    if (!r->vertices) return db_alloc_error(r->db);
    r->offset = (size_t *)db_graph_projection_calloc(&r->projection, r->n+1, sizeof(size_t));
    if (!r->offset) return db_alloc_error(r->db);
    status = adjacency(r);
    if (status != DB_OK) return status;
    db_graph_projection_release_edges(&r->projection);
    r->owner = (size_t *)db_calloc(r->db, slots, sizeof(*r->owner));
    if (!r->owner) return db_alloc_error(r->db);
    if (out->count) {
        r->witness = (link_t *)db_calloc(r->db, slots, sizeof(*r->witness));
        if (!r->witness) return db_alloc_error(r->db);
    }
    seeds = (size_t *)db_calloc(r->db, ns, sizeof(*seeds));
    if (!seeds) return db_alloc_error(r->db);
    requests = (risk_request_t *)db_calloc(r->db, nt, sizeof(*requests));
    if (!requests) { db_free(r->db, seeds); return db_alloc_error(r->db); }
    for (i = 0; i < ns; ++i) {
        if (DB_INTERRUPTED(r->db)) { status = DB_CANCELLED; goto done; }
        seeds[i] = db_graph_projection_vertex(&r->projection, sources[i]);
    }
    for (i = 0; i < nt; ++i) {
        if (DB_INTERRUPTED(r->db)) { status = DB_CANCELLED; goto done; }
        requests[i].vertex = db_graph_projection_vertex(&r->projection, targets[i]);
    }
    status = init_heap(r);
    if (status != DB_OK) goto done;
    r->blocked_vertex = DB_NONE;
    status = risk_search(r, seeds, ns, requests, nt, 1);
    if (status == DB_OK) status = risk_collect(r, requests, nt, out, NULL);
    db_free(r->db, r->witness);
    r->witness = NULL;
    for (i = 0; status == DB_OK && i < out->count; ++i) {
        if (DB_INTERRUPTED(r->db)) { status = DB_CANCELLED; break; }
        row = out->rows + i;
        if (!row->evaluated) continue;
        r->blocked = row;
        r->blocked_vertex = row->is_vertex ? db_graph_projection_vertex(&r->projection, row->id) : DB_NONE;
        status = risk_search(r, seeds, ns, requests, out->assigned_before, i+2);
        if (status == DB_OK) status = risk_collect(r, requests, out->assigned_before, out, row);
    }
    ds_indexed_heap_destroy(&r->heap);
done:
    db_free(r->db, requests);
    db_free(r->db, seeds);
    return status;
}

void db_graph_risk_free(db_t *db, db_graph_risk_t *out)
{
    if (!out) return;
    db_free(db, out->rows);
    memset(out, 0, sizeof(*out));
}

db_status_t db_graph_closure_impacts(db_stmt_t *s, const long *sources, size_t source_count,
                                     const long *targets, size_t target_count,
                                     const db_graph_route_options_t *options,
                                     size_t max_candidates, size_t max_work, db_graph_risk_t *out)
{
    routing_t r;
    const db_graph_closures_t *c;
    db_status_t status;
    size_t i;
    if (!out) return DB_STATE;
    memset(out, 0, sizeof(*out));
    if (!s || !sources || !source_count || !targets || !target_count) return DB_STATE;
    status = initialize(&r, s, options);
    if (status != DB_OK) return status;
    r.width = 2;
    r.options.paths = 0;
    c = r.options.closures;
    if (!max_candidates || !max_work)
        return db_fail(r.db, DB_RANGE, 0, "ranking limits must be positive");
    if (source_count > DB_NONE / sizeof(long) || source_count > DB_NONE / sizeof(size_t) ||
        target_count > DB_NONE / sizeof(risk_request_t))
        return db_fail(r.db, DB_LIMIT, 0, "too many graph IDs");
    if (target_count > r.options.max_targets)
        return db_fail(r.db, DB_LIMIT, 0, "graph exceeds max_targets");
    if (c) {
        if (c->vertex_count > max_candidates || c->edge_count > max_candidates - c->vertex_count)
            return db_fail(r.db, DB_LIMIT, 0, "too many candidates for max_candidates");
        status = db_graph_projection_check_ids(r.db, c->vertices, c->vertex_count);
        if (status == DB_OK) status = db_graph_projection_check_ids(r.db, c->edges, c->edge_count);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < source_count; ++i) {
        if (DB_INTERRUPTED(r.db)) return DB_CANCELLED;
        if (sources[i] < DB_INTEGER_MIN || sources[i] > DB_INTEGER_MAX)
            return db_fail(r.db, DB_RANGE, 0, "invalid graph source");
    }
    for (i = 0; i < target_count; ++i) {
        if (DB_INTERRUPTED(r.db)) return DB_CANCELLED;
        if (targets[i] < DB_INTEGER_MIN || targets[i] > DB_INTEGER_MAX)
            return db_fail(r.db, DB_RANGE, 0, "invalid graph target");
    }
    status = db_graph_projection_read(&r.projection, s, 1, r.options.max_rows);
    if (status == DB_OK) {
        r.n = ds_vec_size(&r.projection.ids);
        status = risk_plan(&r, source_count, target_count, max_candidates, max_work, out);
        if (status == DB_OK && r.n) status = risk_run(&r, sources, source_count, targets, target_count, out);
    }
    destroy_routing(&r);
    if (status != DB_OK) db_graph_risk_free(r.db, out);
    return status;
}
