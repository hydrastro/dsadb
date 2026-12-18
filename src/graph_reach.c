#include "internal.h"
#include <dsa/algorithms/sort.h>

#include <string.h>

#ifdef DSADB_OMIT_NATIVE_GRAPH
/* This build leaves the native graph search out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

static db_status_t omitted(db_t *db)
{
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "native graph search is not in this build (OMIT=native_graph)");
}

db_status_t db_reach_materialize(db_stmt_t *s, db_derived_t *d)
{
    (void)d;
    return omitted(s->db);
}

#else

/* MATCH ANY's search, natively: the rows of a dsadb_graph_reach source
 * (sql.c, graph_reach_sql). Its query gives the starts; its edges query
 * every (source, destination) pair and its vertices query every
 * destination key, all read through the caller's privileges and policies.
 * An edge counts when its destination is a vertex the caller may read.
 * Keys are integers, numbered densely (directly by key when the keys are
 * compact, else after dsa's radix sort), and the edges laid out as a
 * compressed sparse row searched breadth first from each start.
 *
 * A state is (vertex, length), lengths capped at hi, or at lo for {lo,},
 * as in the recursive query this replaces. For lo = 1 the shortest length
 * to a vertex decides, so one state per vertex is enough and the search
 * stops at layer hi; a start is its own end when an edge comes back to it
 * in time. Stamps per search make each start cost its own reach, not the
 * graph's size. Each (start, end) pair is one row. */

typedef struct reach_graph {
    long *ids;                   /* Dense index -> key. */
    size_t n, edges;
    /* Key -> dense index: directly over [base, base + range) when keys
     * are compact, else by binary search over sorted ids. */
    size_t *direct, range;
    long base;
    int sorted;
    size_t *offsets, *targets;   /* CSR: targets[offsets[v] .. offsets[v + 1]). */
    size_t *queue;
    unsigned *stamp;             /* Per state: the search that reached it. */
    unsigned char *hit;          /* Per vertex, for the current start. */
    size_t states;
} reach_graph_t;

static int integer_cell(const db_value_t *v, long *out)
{
    if (v->type != DB_INTEGER && v->type != DB_BIGINT) return 0;
    *out = v->u.basic.integer;
    return 1;
}

static size_t find_sorted(const long *v, size_t n, long key)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = n;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (v[mid] < key) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && v[lo] == key ? lo : DB_NONE;
}

static size_t index_of(const reach_graph_t *g, long key)
{
    if (g->sorted) return find_sorted(g->ids, g->n, key);
    if (key < g->base || (unsigned long)(key - g->base) >= g->range) return DB_NONE;
    return g->direct[key - g->base];
}

#define BIAS(x) ((unsigned long)(x) ^ (~0UL ^ (~0UL >> 1)))

/* Sorted distinct values, by dsa's radix sort over biased keys. */
static db_status_t sort_unique(db_stmt_t *s, long *v, size_t *n)
{
    unsigned long *keys, *scratch;
    size_t i, k;
    if (*n < 2) return DB_OK;
    keys = (unsigned long *)db_alloc(s->db, *n * sizeof(unsigned long));
    scratch = (unsigned long *)db_alloc(s->db, *n * sizeof(unsigned long));
    if (!keys || !scratch) {
        db_free(s->db, keys);
        db_free(s->db, scratch);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < *n; i++) keys[i] = BIAS(v[i]);
    ds_radix_sort_ulong(keys, *n, scratch);
    for (i = k = 0; i < *n; i++)
        if (!k || keys[k - 1] != keys[i]) keys[k++] = keys[i];
    for (i = 0; i < k; i++) v[i] = (long)BIAS(keys[i]);
    *n = k;
    db_free(s->db, keys);
    db_free(s->db, scratch);
    return DB_OK;
}

static db_status_t emit(db_stmt_t *s, db_table_t *t, long start, long end)
{
    db_row_slot_t slot;
    size_t i;
    if (t->last_id == DB_ROW_ID_MAX) return db_fail(s->db, DB_LIMIT, 0, "too many derived rows");
    slot.id = ++t->last_id;
    slot.stored = (db_value_t *)db_calloc(s->db, 2, sizeof(*slot.stored));
    if (!slot.stored) return db_alloc_error(s->db);
    if (ds_vec_push(&t->rows, &slot) != DS_OK) {
        db_free(s->db, slot.stored);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < 2; i++) {
        slot.stored[i].type = DB_INTEGER;
        slot.stored[i].u.basic.integer = i ? end : start;
        db_widen(&slot.stored[i], ((db_column_t *)ds_vec_at(&t->columns, i))->type);
    }
    return DB_OK;
}

/* A query's two integer columns, streamed into arrays (dst NULL: the
 * first column only); rows with a NULL or another type are left out. */
static db_status_t read_pairs(db_stmt_t *s, db_stmt_t *q, long **src_out, long **dst_out, size_t *count)
{
    const db_batch_t *batch;
    const db_vector_t *a, *b;
    db_value_t va, vb;
    long *src, *dst, x, y, *grown;
    size_t i, capacity, n;
    int fast;
    db_status_t status;
    src = dst = NULL;
    capacity = n = 0;
    status = db_execute_at(q, &s->clock_value);
    while (status == DB_OK && (status = db_next(q, &batch)) == DB_ROW) {
        status = DB_OK;
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        if (n + batch->row_count > capacity) {
            capacity = (n + batch->row_count) * 2;
            grown = (long *)db_alloc(s->db, capacity * sizeof(long));
            if (!grown) { status = db_alloc_error(s->db); break; }
            if (n) memcpy(grown, src, n * sizeof(long));
            db_free(s->db, src);
            src = grown;
            if (dst_out) {
                grown = (long *)db_alloc(s->db, capacity * sizeof(long));
                if (!grown) { status = db_alloc_error(s->db); break; }
                if (n) memcpy(grown, dst, n * sizeof(long));
                db_free(s->db, dst);
                dst = grown;
            }
        }
        a = &batch->columns[0];
        b = &batch->columns[1];
        fast = a->integers && b->integers && (a->type == DB_INTEGER || a->type == DB_BIGINT) &&
               (b->type == DB_INTEGER || b->type == DB_BIGINT);
        for (i = 0; i < batch->row_count && status == DB_OK; i++) {
            if (fast) {
                if ((a->valid && !a->valid[i]) || (b->valid && !b->valid[i])) continue;
                x = a->integers[i];
                y = b->integers[i];
            } else {
                status = db_vector_cell(s->db, a, i, &va);
                if (status == DB_OK) status = db_vector_cell(s->db, b, i, &vb);
                if (status != DB_OK || !integer_cell(&va, &x) || !integer_cell(&vb, &y)) continue;
            }
            src[n] = x;
            if (dst_out) dst[n] = y;
            n++;
        }
    }
    db_reset(q);
    if (status == DB_DONE) status = DB_OK;
    if (status != DB_OK) {
        db_free(s->db, src);
        db_free(s->db, dst);
        return status;
    }
    *src_out = src;
    if (dst_out) *dst_out = dst;
    *count = n;
    return DB_OK;
}

/* Keep the edges whose destination is a visible vertex: a bitmap over
 * the keys' range when compact, else binary search over sorted keys. */
static db_status_t visible_edges(db_stmt_t *s, reach_graph_t *g, long *src, long *dst, long *visible, size_t nvisible)
{
    unsigned char *seen;
    long lo, hi;
    size_t i, k, range;
    db_status_t status;
    if (!nvisible) {
        g->edges = 0;
        return DB_OK;
    }
    lo = hi = visible[0];
    for (i = 1; i < nvisible; i++) {
        if (visible[i] < lo) lo = visible[i];
        if (visible[i] > hi) hi = visible[i];
    }
    if ((unsigned long)(hi - lo) < 8 * (unsigned long)nvisible + 4096) {
        range = (size_t)(hi - lo) + 1;
        seen = (unsigned char *)db_calloc(s->db, range, 1);
        if (!seen) return db_alloc_error(s->db);
        for (i = 0; i < nvisible; i++) seen[visible[i] - lo] = 1;
        for (i = k = 0; i < g->edges; i++)
            if (dst[i] >= lo && dst[i] <= hi && seen[dst[i] - lo]) {
                src[k] = src[i];
                dst[k++] = dst[i];
            }
        db_free(s->db, seen);
    } else {
        status = sort_unique(s, visible, &nvisible);
        if (status != DB_OK) return status;
        for (i = k = 0; i < g->edges; i++)
            if (find_sorted(visible, nvisible, dst[i]) != DB_NONE) {
                src[k] = src[i];
                dst[k++] = dst[i];
            }
    }
    g->edges = k;
    return DB_OK;
}

/* Dense numbering of the endpoints, then the CSR. */
static db_status_t build(db_stmt_t *s, reach_graph_t *g, const long *src, const long *dst)
{
    size_t i, k, a, *fill;
    long lo, hi;
    db_status_t status;
    lo = hi = 0;
    for (i = 0; i < g->edges; i++) {
        if (!i || src[i] < lo) lo = src[i];
        if (!i || src[i] > hi) hi = src[i];
        if (dst[i] < lo) lo = dst[i];
        if (dst[i] > hi) hi = dst[i];
    }
    g->base = lo;
    g->sorted = !g->edges || (unsigned long)(hi - lo) >= 8 * (unsigned long)g->edges + 4096;
    g->ids = (long *)db_alloc(s->db, (2 * g->edges + 1) * sizeof(long));
    if (!g->ids) return db_alloc_error(s->db);
    if (!g->sorted) {
        g->range = (size_t)(hi - lo) + 1;
        g->direct = (size_t *)db_alloc(s->db, g->range * sizeof(size_t));
        if (!g->direct) return db_alloc_error(s->db);
        for (i = 0; i < g->range; i++) g->direct[i] = DB_NONE;
        for (i = 0; i < g->edges; i++) {
            g->direct[src[i] - lo] = 0;
            g->direct[dst[i] - lo] = 0;
        }
        for (i = k = 0; i < g->range; i++)
            if (g->direct[i] != DB_NONE) {
                g->direct[i] = k;
                g->ids[k++] = lo + (long)i;
            }
        g->n = k;
    } else {
        for (i = 0; i < g->edges; i++) {
            g->ids[2 * i] = src[i];
            g->ids[2 * i + 1] = dst[i];
        }
        g->n = 2 * g->edges;
        status = sort_unique(s, g->ids, &g->n);
        if (status != DB_OK) return status;
    }
    g->offsets = (size_t *)db_calloc(s->db, g->n + 1, sizeof(size_t));
    g->targets = (size_t *)db_alloc(s->db, (g->edges ? g->edges : 1) * sizeof(size_t));
    fill = (size_t *)db_alloc(s->db, (g->n + 1) * sizeof(size_t));
    if (!g->offsets || !g->targets || !fill) {
        db_free(s->db, fill);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < g->edges; i++) g->offsets[index_of(g, src[i]) + 1]++;
    for (i = 0; i < g->n; i++) g->offsets[i + 1] += g->offsets[i];
    memcpy(fill, g->offsets, (g->n + 1) * sizeof(size_t));
    for (i = 0; i < g->edges; i++) {
        a = index_of(g, src[i]);
        g->targets[fill[a]++] = index_of(g, dst[i]);
    }
    db_free(s->db, fill);
    return DB_OK;
}

/* One start's search; its ends are marked in hit[] and appended. */
static db_status_t search(db_stmt_t *s, db_derived_t *d, reach_graph_t *g, size_t start, unsigned epoch)
{
    const db_reach_t *r;
    size_t head, tail, state, v, c, cap, width, i, w, next, layer, layer_end, length;
    db_status_t status;
    r = d->reach;
    cap = r->lo == 1 ? 1 : (r->unbounded ? r->lo : r->hi);
    width = cap + 1;
    head = tail = 0;
    g->queue[tail++] = start * width;
    g->stamp[start * width] = epoch;
    layer = 0;
    layer_end = tail;
    while (head < tail) {
        if (head == layer_end) {
            /* lo = 1: vertices of layer L give ends of length L + 1. */
            layer++;
            layer_end = tail;
            if (r->lo == 1 && !r->unbounded && layer >= r->hi) break;
        }
        state = g->queue[head++];
        v = state / width;
        c = state % width;
        if (!(head & 1023) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        for (i = g->offsets[v]; i < g->offsets[v + 1]; i++) {
            w = g->targets[i];
            if (r->lo == 1) {
                if (!g->hit[w]) {
                    g->hit[w] = 1;
                    status = emit(s, d->table, g->ids[start], g->ids[w]);
                    if (status != DB_OK) return status;
                }
                next = w * width + 1;
                if (w == start || g->stamp[next] == epoch) continue;
                g->stamp[next] = epoch;
                g->queue[tail++] = next;
                continue;
            }
            if (!r->unbounded && c + 1 > r->hi) continue;
            length = c + 1 > cap ? cap : c + 1;
            next = w * width + length;
            if (g->stamp[next] == epoch) continue;
            g->stamp[next] = epoch;
            g->queue[tail++] = next;
            if (length >= r->lo && !g->hit[w]) {
                g->hit[w] = 1;
                status = emit(s, d->table, g->ids[start], g->ids[w]);
                if (status != DB_OK) return status;
            }
        }
    }
    /* Clear this start's marks: only the vertices it reached. */
    for (i = 0; i < tail; i++) g->hit[g->queue[i] / width] = 0;
    return DB_OK;
}

db_status_t db_reach_materialize(db_stmt_t *s, db_derived_t *d)
{
    reach_graph_t g;
    db_reach_t *r;
    long *src, *dst, *starts, *visible;
    unsigned char *seen;
    size_t i, k, v, nstarts, nvisible, cap, width;
    unsigned epoch;
    db_status_t status;
    r = d->reach;
    memset(&g, 0, sizeof(g));
    src = dst = starts = visible = NULL;
    nstarts = nvisible = 0;
    status = read_pairs(s, r->edges->query, &src, &dst, &g.edges);
    if (status == DB_OK) status = read_pairs(s, r->vertices->query, &visible, NULL, &nvisible);
    if (status == DB_OK) status = visible_edges(s, &g, src, dst, visible, nvisible);
    if (status == DB_OK) status = build(s, &g, src, dst);
    db_free(s->db, src);
    db_free(s->db, dst);
    db_free(s->db, visible);
    /* The starts: visible vertices that some edge leaves, each once. */
    if (status == DB_OK) status = read_pairs(s, d->query, &starts, NULL, &nstarts);
    if (status == DB_OK && nstarts) {
        seen = (unsigned char *)db_calloc(s->db, g.n + 1, 1);
        if (!seen) status = db_alloc_error(s->db);
        for (i = k = 0; status == DB_OK && i < nstarts; i++) {
            v = index_of(&g, starts[i]);
            if (v == DB_NONE || seen[v]) continue;
            seen[v] = 1;
            starts[k++] = (long)v;
        }
        nstarts = k;
        db_free(s->db, seen);
    }
    cap = r->lo == 1 ? 1 : (r->unbounded ? r->lo : r->hi);
    width = cap + 1;
    if (status == DB_OK && nstarts) {
        if (g.n && width > (DB_NONE / 4) / g.n) status = db_fail(s->db, DB_LIMIT, 0, "MATCH ANY search too large");
        else {
            g.states = g.n * width;
            g.stamp = (unsigned *)db_calloc(s->db, g.states, sizeof(unsigned));
            g.queue = (size_t *)db_alloc(s->db, (g.states + 1) * sizeof(size_t));
            g.hit = (unsigned char *)db_calloc(s->db, g.n + 1, 1);
            if (!g.stamp || !g.queue || !g.hit) status = db_alloc_error(s->db);
        }
    }
    for (i = 0, epoch = 0; status == DB_OK && i < nstarts; i++) {
        if (++epoch == 0) {
            memset(g.stamp, 0, g.states * sizeof(unsigned));
            epoch = 1;
        }
        status = search(s, d, &g, (size_t)starts[i], epoch);
    }
    db_free(s->db, starts);
    db_free(s->db, g.ids);
    db_free(s->db, g.direct);
    db_free(s->db, g.offsets);
    db_free(s->db, g.targets);
    db_free(s->db, g.queue);
    db_free(s->db, g.stamp);
    db_free(s->db, g.hit);
    if (status != DB_OK) return status;
    d->ready = 1;
    return DB_OK;
}
#endif /* DSADB_OMIT_NATIVE_GRAPH */
