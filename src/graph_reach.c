#include "internal.h"
#include <dsa/algorithms/sort.h>

#include <stdio.h>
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

void db_reach_plan(db_t *db, const db_reach_t *r, char *out, size_t room)
{
    (void)db;
    (void)r;
    if (room) out[0] = '\0';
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
 * graph's size. Each (start, end) pair is one row.
 *
 * With an index on the edges' source column (graph_adjacency = index, the
 * default), the CSR is laid out from the index instead, as the searches
 * reach it: no edge is read that no search could follow (below). */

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

/* A set of vertex keys: a bitmap over their range when compact, else
 * the keys sorted. */
typedef struct key_set {
    unsigned char *bits;
    long lo, *keys;
    size_t range, n;
} key_set_t;

/* Takes keys (db_alloc'd, n of them): the set keeps them sorted, or
 * frees them once the bitmap has them; also on failure. */
static db_status_t key_set_make(db_stmt_t *s, key_set_t *k, long *keys, size_t n)
{
    long lo, hi;
    size_t i;
    db_status_t status;
    memset(k, 0, sizeof(*k));
    if (!n) {
        db_free(s->db, keys);
        return DB_OK;
    }
    lo = hi = keys[0];
    for (i = 1; i < n; i++) {
        if (keys[i] < lo) lo = keys[i];
        if (keys[i] > hi) hi = keys[i];
    }
    if ((unsigned long)(hi - lo) < 8 * (unsigned long)n + 4096) {
        k->range = (size_t)(hi - lo) + 1;
        k->lo = lo;
        k->bits = (unsigned char *)db_calloc(s->db, k->range, 1);
        if (k->bits)
            for (i = 0; i < n; i++) k->bits[keys[i] - lo] = 1;
        db_free(s->db, keys);
        return k->bits ? DB_OK : db_alloc_error(s->db);
    }
    status = sort_unique(s, keys, &n);
    if (status != DB_OK) {
        db_free(s->db, keys);
        return status;
    }
    k->keys = keys;
    k->n = n;
    return DB_OK;
}

static int key_set_has(const key_set_t *k, long key)
{
    if (k->bits) return key >= k->lo && (unsigned long)(key - k->lo) < k->range && k->bits[key - k->lo];
    return k->keys && find_sorted(k->keys, k->n, key) != DB_NONE;
}

static void key_set_free(db_t *db, key_set_t *k)
{
    db_free(db, k->bits);
    db_free(db, k->keys);
    memset(k, 0, sizeof(*k));
}

/* Keep the edges whose destination is a visible vertex. */
static void visible_edges(reach_graph_t *g, long *src, long *dst, const key_set_t *visible)
{
    size_t i, k;
    for (i = k = 0; i < g->edges; i++)
        if (key_set_has(visible, dst[i])) {
            src[k] = src[i];
            dst[k++] = dst[i];
        }
    g->edges = k;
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

/* ---- following an index --------------------------------------------------
 * An index on the edge table's source column is an adjacency list that
 * every write keeps: an insert links its row into the chain of its
 * source, a delete or an update unlinks it, a rollback or a parked
 * transaction undoes both, and opening the database links the rows again.
 * The search reads a vertex's edges from it the first time any search
 * could leave that vertex (at a distance under the upper bound from some
 * start), numbering vertices as it meets them. Vertices are read in the
 * order they are numbered, a breadth-first order from all the starts, so
 * the edges read form the CSR of the part of the graph the searches can
 * reach, and search() runs over it unchanged. An edge counts, as in the
 * build, when its destination is a key of the destination vertex table,
 * which its INTEGER PRIMARY KEY's map answers (a graph's vertex keys are
 * those). Edges read both ways need an index on the destination column
 * too. The tables must be resident and row security
 * must leave the session all their rows (the policies are in the
 * queries); otherwise, and with graph_adjacency = build, the edges are
 * all read and the CSR built. */

/* graph_adjacency's choices. */
#define GRAPH_AUTO 0
#define GRAPH_INDEX 1
#define GRAPH_BUILD 2

typedef struct adjacency {
    db_stmt_t *s;
    db_table_t *edges, *vertices;
    db_index_t *out, *in;          /* On the source column; on the destination, both ways. */
    size_t src, dst, key;          /* Columns. */
    db_map_t dense;                /* Vertex key -> its number. */
    int dense_ready;
    ds_vec_t ids, layers, offsets, targets;
    long from;                     /* The vertex whose edges are read, */
    size_t layer;                  /* and its distance from the starts plus one. */
    int backward;                  /* Reading in: the neighbour is the edge's source. */
    size_t read, limit;            /* Edges read; auto builds past limit (0: none). */
    int abandoned;
    int trusted;                   /* Every vertex numbered is a key (paths of several edges). */
} adjacency_t;

static db_table_t *resident_table(db_t *db, const char *key)
{
    db_table_t **found, *t;
    if (!key) return NULL;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    t = found ? *found : NULL;
    if (!t || t->detached || t->disk || t->info || t->view_text || t->sequence) return NULL;
    return db_foreign_present(db) && db_is_foreign_table(db, key) ? NULL : t;
}

static size_t integer_column(const db_table_t *t, const char *name)
{
    const db_column_t *c;
    size_t i;
    if (!name) return DB_NONE;
    for (i = 0; i < ds_vec_size(&t->columns); i++) {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        if (!strcmp(c->name, name)) return c->type == DB_INTEGER ? i : DB_NONE;
    }
    return DB_NONE;
}

/* An index of the column alone: its chains link the rows of each value. */
static db_index_t *index_on(const db_table_t *t, size_t column)
{
    db_index_t *ix;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (ix->count == 1 && ix->columns[0] == column) return ix;
    }
    return NULL;
}

/* Whether row security leaves the session every row of the table. */
static int unlimited(db_t *db, const char *key)
{
    char *visible, *accepted;
    int all;
    if (db_rls_conditions(db, key, 1, &visible, &accepted) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    all = visible == NULL;
    db_free(db, visible);
    db_free(db, accepted);
    return all;
}

/* Whether the search can follow indexes: a's tables, columns, indexes. */
static int adjacency_find(db_t *db, const db_reach_t *r, adjacency_t *a)
{
    if (db->settings[DB_SETTING_GRAPH_ADJACENCY] == GRAPH_BUILD || !r->edge_table) return 0;
    a->edges = resident_table(db, r->edge_table);
    a->vertices = resident_table(db, r->vertex_table);
    if (!a->edges || !a->vertices) return 0;
    a->src = integer_column(a->edges, r->edge_src);
    a->dst = integer_column(a->edges, r->edge_dst);
    a->key = integer_column(a->vertices, r->vertex_key);
    if (a->src == DB_NONE || a->dst == DB_NONE || a->key == DB_NONE) return 0;
    a->out = index_on(a->edges, a->src);
    a->in = r->both ? index_on(a->edges, a->dst) : NULL;
    if (!a->out || (r->both && !a->in) || a->vertices->primary != a->key) return 0;
    return unlimited(db, r->edge_table) && unlimited(db, r->vertex_table);
}

void db_reach_plan(db_t *db, const db_reach_t *r, char *out, size_t room)
{
    adjacency_t a;
    char text[256];
    memset(&a, 0, sizeof(a));
    if (adjacency_find(db, r, &a)) {
        sprintf(text, " | NATIVE BREADTH FIRST SEARCH OVER INDEX%s %.63s", a.in ? "ES" : "", a.out->name);
        if (a.in) sprintf(text + strlen(text), ", %.63s", a.in->name);
        if (db->settings[DB_SETTING_GRAPH_ADJACENCY] == GRAPH_AUTO) strcat(text, " OR CSR");
    } else strcpy(text, " | NATIVE BREADTH FIRST SEARCH OVER CSR");
    if (!room) return;
    strncpy(out, text, room - 1);
    out[room - 1] = '\0';
}

static unsigned long vertex_hash(const void *key, void *user)
{
    (void)user;
    return DB_LONG_HASH(*(const long *)key);
}

static bool vertex_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const long *)a == *(const long *)b;
}

/* The vertex's number; a new one is numbered at the given layer. */
static db_status_t vertex_number(adjacency_t *a, long key, size_t layer, size_t *out)
{
    size_t *slot;
    bool inserted;
    slot = (size_t *)db_map_emplace(&a->dense, &key, &inserted);
    if (!slot) return db_alloc_error(a->s->db);
    if (inserted) {
        *slot = ds_vec_size(&a->ids);
        if (ds_vec_push(&a->ids, &key) != DS_OK || ds_vec_push(&a->layers, &layer) != DS_OK)
            return db_alloc_error(a->s->db);
    }
    *out = *slot;
    return DB_OK;
}

/* An INTEGER key's eight bytes are its value's, as db_primary_key writes them. */
static int vertex_visible(const adjacency_t *a, long key)
{
    db_key_t k;
    db_long_key(key, &k);
    return db_keymap_get(&a->vertices->index, &k) != NULL;
}

/* One edge of the vertex being read: its other end, numbered, if visible. */
static db_status_t follow_edge(void *user, const db_value_t *row)
{
    adjacency_t *a;
    const db_value_t *end;
    size_t w;
    db_status_t status;
    const size_t *known;
    long key;
    a = (adjacency_t *)user;
    if (a->limit && ++a->read > a->limit) {
        a->abandoned = 1;
        return DB_DONE;
    }
    end = &row[a->backward ? a->src : a->dst];
    if (end->type != DB_INTEGER) return DB_OK;
    key = end->u.basic.integer;
    /* Read backward, a loop is the forward edge again, which the build's
     * backward arm leaves out too. */
    if (a->backward && key == a->from) return DB_OK;
    /* A vertex met before is a key of the table: a start of a path of
     * several edges is one of its rows (one table holds both ends). */
    known = (const size_t *)db_map_get(&a->dense, &key);
    if (known && a->trusted) w = *known;
    else if (!vertex_visible(a, key)) return DB_OK;
    else if (known) w = *known;
    else {
        status = vertex_number(a, key, a->layer, &w);
        if (status != DB_OK) return status;
    }
    if (ds_vec_push(&a->targets, &w) != DS_OK) return db_alloc_error(a->s->db);
    return DB_OK;
}

static void adjacency_release(adjacency_t *a)
{
    if (a->dense_ready) db_map_destroy(&a->dense);
    ds_vec_destroy(&a->ids);
    ds_vec_destroy(&a->layers);
    ds_vec_destroy(&a->offsets);
    ds_vec_destroy(&a->targets);
}

/* The CSR from the indexes, for the starts (keys, nstarts of them): the
 * distinct ones are its first vertices, *count of them. Past a's limit
 * of edges read it stops, abandoned, for the build. */
static db_status_t adjacency_build(db_stmt_t *s, const db_reach_t *r, adjacency_t *a, reach_graph_t *g,
                                   const long *starts, size_t nstarts, size_t *count)
{
    db_value_t probe;
    size_t i, v, n, layer, zero;
    db_status_t status;
    a->s = s;
    a->trusted = r->unbounded || r->hi > 1;
    ds_vec_init(&a->ids, sizeof(long), &s->db->context);
    ds_vec_init(&a->layers, sizeof(size_t), &s->db->context);
    ds_vec_init(&a->offsets, sizeof(size_t), &s->db->context);
    ds_vec_init(&a->targets, sizeof(size_t), &s->db->context);
    if (db_map_init_spec(&a->dense, 0, sizeof(long), sizeof(size_t), vertex_hash, vertex_equal, NULL,
                         &s->db->context) != DS_OK)
        return db_alloc_error(s->db);
    a->dense_ready = 1;
    for (i = 0; i < nstarts; i++) {
        status = vertex_number(a, starts[i], 0, &v);
        if (status != DB_OK) return status;
    }
    *count = ds_vec_size(&a->ids);
    zero = 0;
    if (ds_vec_push(&a->offsets, &zero) != DS_OK) return db_alloc_error(s->db);
    memset(&probe, 0, sizeof(probe));
    probe.type = DB_INTEGER;
    status = DB_OK;
    for (v = 0; status == DB_OK && v < ds_vec_size(&a->ids); v++) {
        layer = *(size_t *)ds_vec_at(&a->layers, v);
        if (r->unbounded || layer < r->hi) {
            a->from = probe.u.basic.integer = *(long *)ds_vec_at(&a->ids, v);
            a->layer = layer + 1;
            a->backward = 0;
            status = db_index_each(s->db, a->out, a->edges, &probe, follow_edge, a);
            if (status == DB_OK && a->in) {
                a->backward = 1;
                status = db_index_each(s->db, a->in, a->edges, &probe, follow_edge, a);
            }
        }
        n = ds_vec_size(&a->targets);
        if (status == DB_OK && ds_vec_push(&a->offsets, &n) != DS_OK) status = db_alloc_error(s->db);
        if (status == DB_OK && !(v & 1023) && DB_INTERRUPTED(s->db)) status = DB_CANCELLED;
    }
    if (status == DB_DONE && a->abandoned) return DB_OK;
    if (status != DB_OK) return status;
    g->n = ds_vec_size(&a->ids);
    g->edges = ds_vec_size(&a->targets);
    g->ids = (long *)ds_vec_data(&a->ids);
    g->offsets = (size_t *)ds_vec_data(&a->offsets);
    g->targets = (size_t *)ds_vec_data(&a->targets);
    return DB_OK;
}

static size_t live_rows(const db_table_t *t)
{
    return ds_vec_size(&t->rows) - t->holes;
}

db_status_t db_reach_materialize(db_stmt_t *s, db_derived_t *d)
{
    reach_graph_t g;
    adjacency_t a;
    key_set_t visible;
    db_reach_t *r;
    long *src, *dst, *starts, *keys;
    unsigned char *seen;
    size_t i, k, v, nstarts, nkeys, cap, width;
    unsigned epoch;
    int follow, mode;
    db_status_t status;
    r = d->reach;
    memset(&g, 0, sizeof(g));
    memset(&a, 0, sizeof(a));
    memset(&visible, 0, sizeof(visible));
    src = dst = starts = keys = NULL;
    nstarts = nkeys = k = 0;
    a.s = s;
    mode = (int)s->db->settings[DB_SETTING_GRAPH_ADJACENCY];
    follow = adjacency_find(s->db, r, &a);
    status = read_pairs(s, d->query, &starts, NULL, &nstarts);
    /* auto: many starts reach most of the graph, which the build reads
     * faster; so does a search that has read a quarter of the edges. */
    if (follow && mode == GRAPH_AUTO) {
        if (nstarts >= live_rows(a.vertices) / 4) follow = 0;
        a.limit = live_rows(a.edges) / 4 + 1;
    }
    if (status == DB_OK && follow) {
        /* The distinct starts are the first vertices. */
        status = adjacency_build(s, r, &a, &g, starts, nstarts, &k);
        if (a.abandoned) {
            adjacency_release(&a);
            memset(&g, 0, sizeof(g));
            follow = 0;
        } else nstarts = k;
    }
    if (status == DB_OK && !follow) {
        status = read_pairs(s, r->edges->query, &src, &dst, &g.edges);
        if (status == DB_OK) status = read_pairs(s, r->vertices->query, &keys, NULL, &nkeys);
        if (status == DB_OK) status = key_set_make(s, &visible, keys, nkeys);
        if (status == DB_OK) visible_edges(&g, src, dst, &visible);
        if (status == DB_OK) status = build(s, &g, src, dst);
        key_set_free(s->db, &visible);
        db_free(s->db, src);
        db_free(s->db, dst);
        /* The starts: visible vertices that some edge leaves, each once. */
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
        status = search(s, d, &g, follow ? i : (size_t)starts[i], epoch);
    }
    db_free(s->db, starts);
    if (follow) adjacency_release(&a);
    else {
        db_free(s->db, g.ids);
        db_free(s->db, g.offsets);
        db_free(s->db, g.targets);
    }
    db_free(s->db, g.direct);
    db_free(s->db, g.queue);
    db_free(s->db, g.stamp);
    db_free(s->db, g.hit);
    if (status != DB_OK) return status;
    d->ready = 1;
    return DB_OK;
}
#endif /* DSADB_OMIT_NATIVE_GRAPH */
