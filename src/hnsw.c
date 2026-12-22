/* HNSW indexes on vectors: CREATE INDEX ... USING hnsw (column opclass).
 *
 * The graph is Malkov and Yashunin's hierarchical navigable small world:
 * every node sits on layer 0 and, with falling probability, on layers
 * above it, each layer linking a node to a few near ones, so a search
 * walks down from a sparse top layer to the dense bottom one. It is made
 * from the table's rows when a nearest-neighbour query first wants it,
 * with hnsw_m links a layer (twice that on layer 0) and hnsw_ef_construction
 * candidates weighed for each insertion, and kept as rows change.
 *
 * Nodes copy their row's vector in single precision (unit length for the
 * cosine distance), so the graph only proposes rows: the statement reads
 * each one it proposes, under its own snapshot and WHERE, and ranks it by
 * the exact distance (db.c's vector_access). A row written since the last
 * search is noted and folded in by the next: a row whose vector changed,
 * or that left, leaves a dead node that searches pass through but never
 * return. Past as many dead nodes or noted rows as live ones the graph is
 * made again when next wanted; VACUUM's moves keep it, renumbered. A
 * vector of another dimension than the first one indexed, a NULL, a zero
 * vector under the cosine distance or one with a non-finite element is
 * not in the graph: a query the graph cannot answer ranks every row. */
#include "internal.h"
#include "simd.h"
#include <math.h>
#include <float.h>

#ifdef DSADB_OMIT_VECTOR

/* This build leaves vectors out (make OMIT=...): an HNSW index is an
 * ordinary one, and nearest-neighbour queries rank every row. */
db_status_t db_hnsw_ready(db_t *db, db_table_t *t, db_index_t *ix)
{
    (void)db; (void)t; (void)ix;
    return DB_OK;
}
db_status_t db_hnsw_search(db_t *db, db_index_t *ix, const double *query, size_t dimensions, size_t ef,
                           size_t **slots, size_t *capacity, size_t *count, int *usable)
{
    (void)db; (void)ix; (void)query; (void)dimensions; (void)ef; (void)slots; (void)capacity;
    *count = 0;
    *usable = 0;
    return DB_OK;
}
size_t db_hnsw_live(const db_index_t *ix) { (void)ix; return 0; }
size_t db_hnsw_dimensions(const db_index_t *ix) { (void)ix; return 0; }
void db_hnsw_note(db_index_t *ix, size_t slot) { (void)ix; (void)slot; }
void db_hnsw_repoint(db_index_t *ix, size_t from, size_t to) { (void)ix; (void)from; (void)to; }
void db_hnsw_drop(db_index_t *ix) { (void)ix; }
void db_hnsw_excluded(const db_index_t *ix, size_t *nulls, size_t *odd)
{
    (void)ix;
    *nulls = *odd = 0;
}
int db_hnsw_state(const db_index_t *ix, size_t *nodes, size_t *live, size_t *dead, size_t *pending, int *levels)
{
    (void)ix;
    *nodes = *live = *dead = *pending = 0;
    *levels = 0;
    return 0;
}
int db_hnsw_keepable(const db_index_t *ix) { (void)ix; return 0; }
const char *db_hnsw_quantization(const db_index_t *ix) { (void)ix; return NULL; }
db_status_t db_hnsw_save(db_t *db, const db_table_t *t, const db_index_t *ix, size_t slots, db_hnsw_emit_fn emit,
                         void *context)
{
    (void)db; (void)t; (void)ix; (void)slots; (void)emit; (void)context;
    return DB_OK;
}
/* Another build's graph: its bytes are passed over. */
db_status_t db_hnsw_load(db_t *db, db_hnsw_take_fn take, void *context, size_t size,
                         struct db_index_vector **out)
{
    unsigned char bytes[256];
    size_t n;
    *out = NULL;
    while (size) {
        n = size < sizeof(bytes) ? size : sizeof(bytes);
        if (!take(context, bytes, n)) return db->error.code != DB_OK ? db->error.code : DB_CORRUPT;
        size -= n;
    }
    return DB_OK;
}
void db_hnsw_attach(db_t *db, db_table_t *t, db_index_t *ix, struct db_index_vector *image)
{
    (void)db; (void)t; (void)ix; (void)image;
}
void db_hnsw_discard(struct db_index_vector *image) { (void)image; }

#else

/* Node numbers are 32 bits: the links take half the room of size_t's. */
typedef unsigned int hnsw_id_t;
/* A slot's state beside a live node: no row, a NULL vector, or a vector
 * the graph cannot hold. */
#define NO_NODE ((hnsw_id_t)-1)
#define NULL_ROW ((hnsw_id_t)-2)
#define ODD_ROW ((hnsw_id_t)-3)
#define NODE_LIMIT ((size_t)(hnsw_id_t)-16)
#define IS_NODE(x) ((size_t)(x) < NODE_LIMIT)
#define TOP_LEVEL 16
/* Rows noted before a rebuild costs less than folding them in. */
#define PENDING_FLOOR 4096

typedef struct hnsw_pair {
    float distance;
    hnsw_id_t node;
} hnsw_pair_t;

/* A binary heap of pairs: the nearest on top (near) or the farthest. */
typedef struct hnsw_heap {
    hnsw_pair_t *items;
    size_t size, capacity;
    int farthest;
} hnsw_heap_t;

struct db_index_vector {
    db_t *db;
    int metric;
    size_t dimensions;              /* Set by the first vector indexed. */
    size_t m, m0, ef_construction;
    double level_factor;            /* 1 / ln(m) */
    size_t count, capacity;         /* Nodes, dead ones too. */
    int precision;                  /* PRECISION_FLOAT, or PRECISION_INT8 (hnsw_quantization). */
    size_t node_bytes;              /* A node's vector: its floats, or a byte each and their scale. */
    unsigned char *vectors;         /* count * node_bytes */
    float *decoded;                 /* A node's vector as floats, for the distance between two nodes. */
    unsigned char *encoded;         /* A vector as a node keeps it, to compare with one. */
    size_t *slots;                  /* Each node's row slot, DB_NONE once dead. */
    unsigned char *levels;
    hnsw_id_t **links;              /* Each node's lists, layer 0 first: a count, then its neighbours. */
    hnsw_id_t entry;                /* NO_NODE while the graph is empty. */
    int top;
    hnsw_id_t *node_of;             /* A slot's live node, or NO_NODE, NULL_ROW, ODD_ROW. */
    size_t node_of_size;
    ds_vec_t pending;               /* size_t: slots noted since the last search. */
    size_t live, dead;
    size_t nulls, odd;              /* Rows with a NULL vector, rows with one the graph cannot hold. */
    unsigned long seed;
    hnsw_id_t *marks;               /* A node's last visit, by epoch. */
    size_t marks_size;
    hnsw_id_t epoch;
    hnsw_heap_t near, far;          /* Search scratch. */
    hnsw_pair_t *chosen;            /* Neighbour selection scratch. */
    size_t chosen_capacity;
    float *query;                   /* The query's vector, converted. */
    float *scratch;
};

/* ---- heaps ----------------------------------------------------------- */

static int above(const hnsw_heap_t *h, size_t a, size_t b)
{
    return h->farthest ? h->items[a].distance > h->items[b].distance : h->items[a].distance < h->items[b].distance;
}

static int heap_push(db_t *db, hnsw_heap_t *h, float distance, hnsw_id_t node)
{
    size_t i, parent;
    hnsw_pair_t swap;
    if (h->size == h->capacity) {
        hnsw_pair_t *grown;
        size_t capacity;
        capacity = h->capacity ? h->capacity * 2 : 64;
        grown = (hnsw_pair_t *)db_alloc(db, capacity * sizeof(*grown));
        if (!grown) return 0;
        if (h->size) memcpy(grown, h->items, h->size * sizeof(*grown));
        db_free(db, h->items);
        h->items = grown;
        h->capacity = capacity;
    }
    i = h->size++;
    h->items[i].distance = distance;
    h->items[i].node = node;
    while (i) {
        parent = (i - 1) / 2;
        if (!above(h, i, parent)) break;
        swap = h->items[i];
        h->items[i] = h->items[parent];
        h->items[parent] = swap;
        i = parent;
    }
    return 1;
}

static hnsw_pair_t heap_pop(hnsw_heap_t *h)
{
    hnsw_pair_t top, swap;
    size_t i, child;
    top = h->items[0];
    h->items[0] = h->items[--h->size];
    i = 0;
    for (;;) {
        child = 2 * i + 1;
        if (child >= h->size) break;
        if (child + 1 < h->size && above(h, child + 1, child)) child++;
        if (!above(h, child, i)) break;
        swap = h->items[i];
        h->items[i] = h->items[child];
        h->items[child] = swap;
        i = child;
    }
    return top;
}

/* ---- distances ------------------------------------------------------- */

/* The graph's distance: squared L2, L1, or the negated inner product
 * (of unit vectors for the cosine distance): each orders pairs as the
 * SQL distance does. */
static float distance(const struct db_index_vector *v, const float *a, const float *b)
{
    if (v->metric == DB_VECTOR_L2) return simd_l2sq_float(a, b, v->dimensions);
    if (v->metric == DB_VECTOR_L1) return simd_l1_float(a, b, v->dimensions);
    return -simd_dot_float(a, b, v->dimensions);
}

#define NODE_AT(v, node) ((v)->vectors + (size_t)(node) * (v)->node_bytes)
#define PRECISION_FLOAT 0
#define PRECISION_INT8 1

/* A vector as a node keeps it: its floats, or in 8 bits, each element
 * c * s with c in [-127, 127] and s, the largest magnitude over 127,
 * after them. */
static void encode(const struct db_index_vector *v, const float *in, unsigned char *out)
{
    float largest, scale, x;
    size_t i;
    int c;
    if (v->precision == PRECISION_FLOAT) {
        memcpy(out, in, v->dimensions * sizeof(float));
        return;
    }
    largest = 0.0f;
    for (i = 0; i < v->dimensions; i++) if ((float)fabs(in[i]) > largest) largest = (float)fabs(in[i]);
    scale = largest / 127.0f;
    for (i = 0; i < v->dimensions; i++) {
        x = scale > 0.0f ? in[i] / scale : 0.0f;
        c = (int)floor(x + 0.5f);
        if (c > 127) c = 127;
        if (c < -127) c = -127;
        out[i] = (unsigned char)(signed char)c;
    }
    memcpy(out + v->dimensions, &scale, sizeof(scale));
}

static void decode(const struct db_index_vector *v, const unsigned char *in, float *out)
{
    float scale;
    size_t i;
    if (v->precision == PRECISION_FLOAT) {
        memcpy(out, in, v->dimensions * sizeof(float));
        return;
    }
    memcpy(&scale, in + v->dimensions, sizeof(scale));
    for (i = 0; i < v->dimensions; i++) out[i] = scale * (float)(signed char)in[i];
}

/* A float vector's distance to a node. */
static float node_distance(const struct db_index_vector *v, const float *q, hnsw_id_t node)
{
    const unsigned char *p;
    float scale;
    p = NODE_AT(v, node);
    if (v->precision == PRECISION_FLOAT) return distance(v, q, (const float *)p);
    memcpy(&scale, p + v->dimensions, sizeof(scale));
    if (v->metric == DB_VECTOR_L2) return simd_l2sq_q8(q, (const signed char *)p, scale, v->dimensions);
    if (v->metric == DB_VECTOR_L1) return simd_l1_q8(q, (const signed char *)p, scale, v->dimensions);
    return -simd_dot_q8(q, (const signed char *)p, scale, v->dimensions);
}

/* What a precision needs beside the nodes: a node's size, and buffers. */
static int set_precision(struct db_index_vector *v, int precision)
{
    v->precision = precision;
    v->node_bytes = precision == PRECISION_INT8 ? v->dimensions + sizeof(float) : v->dimensions * sizeof(float);
    v->decoded = (float *)db_alloc(v->db, v->dimensions * sizeof(float));
    v->encoded = (unsigned char *)db_alloc(v->db, v->node_bytes);
    return v->decoded && v->encoded;
}

/* A vector of doubles as the graph keeps it, in out: 0 when it has a
 * non-finite element or does not fit single precision, or is a zero
 * vector under the cosine distance. */
static int convert(const struct db_index_vector *v, const double *in, float *out)
{
    size_t i;
    double norm;
    norm = 0.0;
    for (i = 0; i < v->dimensions; i++) {
        if (in[i] != in[i] || in[i] > FLT_MAX || in[i] < -FLT_MAX) return 0;
        out[i] = (float)in[i];
        norm += in[i] * in[i];
    }
    if (v->metric != DB_VECTOR_COSINE) return 1;
    if (!(norm > 0.0) || norm > DBL_MAX) {
        /* Large elements: the norm of the scaled vector. */
        double largest;
        largest = 0.0;
        for (i = 0; i < v->dimensions; i++) if (fabs(in[i]) > largest) largest = fabs(in[i]);
        if (!(largest > 0.0)) return 0;
        norm = 0.0;
        for (i = 0; i < v->dimensions; i++) norm += (in[i] / largest) * (in[i] / largest);
        norm = sqrt(norm) * largest;
    } else norm = sqrt(norm);
    for (i = 0; i < v->dimensions; i++) out[i] = (float)(in[i] / norm);
    return 1;
}

/* ---- nodes ----------------------------------------------------------- */

static hnsw_id_t *links_at(const struct db_index_vector *v, hnsw_id_t node, int layer)
{
    return v->links[node] + (layer ? (1 + v->m0) + (size_t)(layer - 1) * (1 + v->m) : 0);
}

static size_t layer_room(const struct db_index_vector *v, int layer)
{
    return layer ? v->m : v->m0;
}

static unsigned long next_random(struct db_index_vector *v)
{
    /* Marsaglia's xorshift32: fixed, so a graph made twice is the same. */
    unsigned long x;
    x = v->seed;
    x ^= (x << 13) & 0xFFFFFFFFUL;
    x ^= x >> 17;
    x ^= (x << 5) & 0xFFFFFFFFUL;
    v->seed = x;
    return x;
}

static int random_level(struct db_index_vector *v)
{
    double u;
    int level;
    u = ((double)next_random(v) + 1.0) / 4294967297.0;
    level = (int)(-log(u) * v->level_factor);
    return level > TOP_LEVEL ? TOP_LEVEL : level;
}

static int grow_nodes(struct db_index_vector *v)
{
    db_t *db;
    size_t capacity;
    unsigned char *vectors;
    size_t *slots;
    unsigned char *levels;
    hnsw_id_t **links, *marks;
    db = v->db;
    if (v->count < v->capacity) return 1;
    if (v->count >= NODE_LIMIT) {
        db_fail(db, DB_LIMIT, 0, "an HNSW index holds at most 4294967280 nodes");
        return 0;
    }
    capacity = v->capacity ? v->capacity * 2 : 256;
    vectors = (unsigned char *)db_alloc(db, capacity * v->node_bytes);
    slots = (size_t *)db_alloc(db, capacity * sizeof(size_t));
    levels = (unsigned char *)db_alloc(db, capacity);
    links = (hnsw_id_t **)db_alloc(db, capacity * sizeof(*links));
    marks = (hnsw_id_t *)db_calloc(db, capacity, sizeof(*marks));
    if (!vectors || !slots || !levels || !links || !marks) {
        db_free(db, vectors);
        db_free(db, slots);
        db_free(db, levels);
        db_free(db, links);
        db_free(db, marks);
        db_alloc_error(db);
        return 0;
    }
    if (v->count) {
        memcpy(vectors, v->vectors, v->count * v->node_bytes);
        memcpy(slots, v->slots, v->count * sizeof(size_t));
        memcpy(levels, v->levels, v->count);
        memcpy(links, v->links, v->count * sizeof(*links));
        memcpy(marks, v->marks, v->count * sizeof(*marks));
    }
    db_free(db, v->vectors);
    db_free(db, v->slots);
    db_free(db, v->levels);
    db_free(db, v->links);
    db_free(db, v->marks);
    v->vectors = vectors;
    v->slots = slots;
    v->levels = levels;
    v->links = links;
    v->marks = marks;
    v->capacity = v->marks_size = capacity;
    return 1;
}

static int map_slot(struct db_index_vector *v, size_t slot, hnsw_id_t node)
{
    if (slot >= v->node_of_size) {
        hnsw_id_t *grown;
        size_t size, i;
        size = v->node_of_size ? v->node_of_size : 256;
        while (size <= slot) size *= 2;
        grown = (hnsw_id_t *)db_alloc(v->db, size * sizeof(*grown));
        if (!grown) {
            db_alloc_error(v->db);
            return 0;
        }
        if (v->node_of_size) memcpy(grown, v->node_of, v->node_of_size * sizeof(*grown));
        for (i = v->node_of_size; i < size; i++) grown[i] = NO_NODE;
        db_free(v->db, v->node_of);
        v->node_of = grown;
        v->node_of_size = size;
    }
    v->node_of[slot] = node;
    return 1;
}

static hnsw_id_t node_at(const struct db_index_vector *v, size_t slot)
{
    return slot < v->node_of_size ? v->node_of[slot] : NO_NODE;
}

static void kill_node(struct db_index_vector *v, hnsw_id_t node)
{
    if (v->slots[node] == DB_NONE) return;
    if (node_at(v, v->slots[node]) == node) v->node_of[v->slots[node]] = NO_NODE;
    v->slots[node] = DB_NONE;
    v->live--;
    v->dead++;
}

/* ---- search ---------------------------------------------------------- */

static void new_epoch(struct db_index_vector *v)
{
    v->epoch++;
    if (!v->epoch) {
        memset(v->marks, 0, v->marks_size * sizeof(*v->marks));
        v->epoch = 1;
    }
}

/* The ef nodes nearest q found at `layer` from the entry points in
 * v->far, left in v->far (the farthest on top). */
static int search_layer(struct db_index_vector *v, const float *q, size_t ef, int layer, int live_only)
{
    hnsw_pair_t c;
    hnsw_id_t *list, e;
    size_t i, n;
    float d;
    v->near.size = 0;
    for (i = 0; i < v->far.size; i++)
        if (!heap_push(v->db, &v->near, v->far.items[i].distance, v->far.items[i].node)) return 0;
    /* Query descent seeds one entry. A tombstone remains a route
     * through the graph but must not take up a result slot. */
    if (live_only && v->far.size == 1 && v->slots[v->far.items[0].node] == DB_NONE) v->far.size = 0;
    while (v->near.size) {
        c = heap_pop(&v->near);
        if (v->far.size >= ef && c.distance > v->far.items[0].distance) break;
        list = links_at(v, c.node, layer);
        n = list[0];
        for (i = 1; i <= n; i++) {
            e = list[i];
            if (v->marks[e] == v->epoch) continue;
            v->marks[e] = v->epoch;
            d = node_distance(v, q, e);
            if (v->far.size < ef || d < v->far.items[0].distance) {
                if (!heap_push(v->db, &v->near, d, e)) return 0;
                if (live_only && v->slots[e] == DB_NONE) continue;
                if (!heap_push(v->db, &v->far, d, e)) return 0;
                if (v->far.size > ef) heap_pop(&v->far);
            }
        }
    }
    return 1;
}

/* From the entry point down to layer `stop` + 1, one nearest node a
 * layer: the entry of layer `stop`, left alone in v->far. */
static int descend(struct db_index_vector *v, const float *q, int stop)
{
    hnsw_id_t best, *list;
    float best_distance, d;
    size_t i;
    int layer, changed;
    best = v->entry;
    best_distance = node_distance(v, q, best);
    for (layer = v->top; layer > stop; layer--) {
        do {
            changed = 0;
            list = links_at(v, best, layer);
            for (i = 1; i <= list[0]; i++) {
                d = node_distance(v, q, list[i]);
                if (d < best_distance) {
                    best_distance = d;
                    best = list[i];
                    changed = 1;
                }
            }
        } while (changed);
    }
    new_epoch(v);
    v->marks[best] = v->epoch;
    v->far.size = 0;
    return heap_push(v->db, &v->far, best_distance, best);
}

/* v->far emptied into v->chosen, nearest first; its count. */
static size_t drain(struct db_index_vector *v)
{
    size_t n;
    n = v->far.size;
    if (n > v->chosen_capacity) {
        hnsw_pair_t *grown;
        grown = (hnsw_pair_t *)db_alloc(v->db, n * sizeof(*grown));
        if (!grown) return DB_NONE;
        db_free(v->db, v->chosen);
        v->chosen = grown;
        v->chosen_capacity = n;
    }
    while (v->far.size) v->chosen[v->far.size - 1] = heap_pop(&v->far);
    return n;
}

/* ---- insertion ------------------------------------------------------- */

/* Of the candidates in pairs (nearest first, distances to the node at
 * `base`), at most `room` that are nearer to the node than to any kept
 * before them (the paper's heuristic), moved to the front; their count. */
static size_t select_neighbours(struct db_index_vector *v, hnsw_pair_t *pairs, size_t n, size_t room)
{
    size_t i, j, kept;
    int good;
    kept = 0;
    for (i = 0; i < n && kept < room; i++) {
        const float *at;
        good = 1;
        /* The candidate's vector as floats once, for its distances to
         * every kept one. */
        at = v->precision == PRECISION_FLOAT ? (const float *)NODE_AT(v, pairs[i].node) : v->decoded;
        if (kept && v->precision != PRECISION_FLOAT) decode(v, NODE_AT(v, pairs[i].node), v->decoded);
        for (j = 0; j < kept && good; j++)
            if (node_distance(v, at, pairs[j].node) < pairs[i].distance) good = 0;
        if (good) pairs[kept++] = pairs[i];
    }
    return kept;
}

/* Node `from` gains a link to `to` at `layer`; a full list keeps the best
 * of its links and the new one by the heuristic. */
static int link_back(struct db_index_vector *v, hnsw_id_t from, hnsw_id_t to, float d, int layer)
{
    hnsw_id_t *list;
    hnsw_pair_t *pairs;
    size_t room, n, i, kept;
    list = links_at(v, from, layer);
    room = layer_room(v, layer);
    n = list[0];
    for (i = 1; i <= n; i++) if (list[i] == to) return 1;
    if (n < room) {
        list[n + 1] = to;
        list[0] = (hnsw_id_t)(n + 1);
        return 1;
    }
    pairs = (hnsw_pair_t *)db_alloc(v->db, (n + 1) * sizeof(*pairs));
    if (!pairs) return 0;
    if (v->precision != PRECISION_FLOAT) decode(v, NODE_AT(v, from), v->decoded);
    for (i = 0; i < n; i++) {
        pairs[i].node = list[i + 1];
        pairs[i].distance = node_distance(v, v->precision == PRECISION_FLOAT ? (const float *)NODE_AT(v, from) :
                                             v->decoded, list[i + 1]);
    }
    pairs[n].node = to;
    pairs[n].distance = d;
    /* Nearest first: an insertion sort over a list of m0 + 1 at most. */
    for (i = 1; i <= n; i++) {
        hnsw_pair_t x;
        size_t j;
        x = pairs[i];
        for (j = i; j > 0 && pairs[j - 1].distance > x.distance; j--) pairs[j] = pairs[j - 1];
        pairs[j] = x;
    }
    kept = select_neighbours(v, pairs, n + 1, room);
    for (i = 0; i < kept; i++) list[i + 1] = pairs[i].node;
    list[0] = (hnsw_id_t)kept;
    db_free(v->db, pairs);
    return 1;
}

static int insert_node(struct db_index_vector *v, size_t slot, const float *vector)
{
    hnsw_id_t node, *list;
    size_t i, n, kept, words;
    int level, layer;
    hnsw_pair_t nearest;
    if (!grow_nodes(v)) return 0;
    node = (hnsw_id_t)v->count;
    level = random_level(v);
    words = (1 + v->m0) + (size_t)level * (1 + v->m);
    v->links[node] = (hnsw_id_t *)db_alloc(v->db, words * sizeof(hnsw_id_t));
    if (!v->links[node]) {
        db_alloc_error(v->db);
        return 0;
    }
    for (layer = 0; layer <= level; layer++) links_at(v, node, layer)[0] = 0;
    if (!map_slot(v, slot, node)) {
        db_free(v->db, v->links[node]);
        return 0;
    }
    encode(v, vector, NODE_AT(v, node));
    v->slots[node] = slot;
    v->levels[node] = (unsigned char)level;
    v->marks[node] = 0;
    v->count++;
    v->live++;
    if (v->entry == NO_NODE) {
        v->entry = node;
        v->top = level;
        return 1;
    }
    if (!descend(v, vector, level < v->top ? level : v->top)) goto failed;
    for (layer = level < v->top ? level : v->top; layer >= 0; layer--) {
        if (!search_layer(v, vector, v->ef_construction, layer, 0)) goto failed;
        n = drain(v);
        if (n == DB_NONE) goto failed;
        nearest = v->chosen[0];
        /* Dead nodes guide a search but take no new links while live
         * ones are at hand. */
        for (i = kept = 0; i < n; i++)
            if (v->slots[v->chosen[i].node] != DB_NONE) v->chosen[kept++] = v->chosen[i];
        if (!kept) kept = n;
        kept = select_neighbours(v, v->chosen, kept, v->m);
        list = links_at(v, node, layer);
        for (i = 0; i < kept; i++) list[i + 1] = v->chosen[i].node;
        list[0] = (hnsw_id_t)kept;
        for (i = 0; i < kept; i++)
            if (!link_back(v, v->chosen[i].node, node, v->chosen[i].distance, layer)) goto failed;
        /* The next layer's search starts from the nearest found here. */
        new_epoch(v);
        v->marks[nearest.node] = v->epoch;
        v->far.size = 0;
        if (!heap_push(v->db, &v->far, nearest.distance, nearest.node)) goto failed;
    }
    if (level > v->top) {
        v->top = level;
        v->entry = node;
    }
    return 1;
failed:
    db_alloc_error(v->db);
    return 0;
}

/* ---- the graph ------------------------------------------------------- */

static void destroy(struct db_index_vector *v)
{
    db_t *db;
    size_t i;
    db = v->db;
    for (i = 0; i < v->count; i++) db_free(db, v->links[i]);
    db_free(db, v->vectors);
    db_free(db, v->slots);
    db_free(db, v->levels);
    db_free(db, v->links);
    db_free(db, v->marks);
    db_free(db, v->node_of);
    db_free(db, v->near.items);
    db_free(db, v->far.items);
    db_free(db, v->chosen);
    db_free(db, v->query);
    db_free(db, v->scratch);
    db_free(db, v->decoded);
    db_free(db, v->encoded);
    ds_vec_destroy(&v->pending);
    db_free(db, v);
}

void db_hnsw_drop(db_index_t *ix)
{
    if (!ix->vector) return;
    destroy(ix->vector);
    ix->vector = NULL;
}

void db_hnsw_note(db_index_t *ix, size_t slot)
{
    struct db_index_vector *v;
    v = ix->vector;
    if (!v) return;
    if (ds_vec_size(&v->pending) >= PENDING_FLOOR && ds_vec_size(&v->pending) >= v->live) {
        db_hnsw_drop(ix);
        return;
    }
    if (ds_vec_push(&v->pending, &slot) != DS_OK) db_hnsw_drop(ix);
}

/* VACUUM moved a row from `from` down to `to`. */
void db_hnsw_repoint(db_index_t *ix, size_t from, size_t to)
{
    struct db_index_vector *v;
    hnsw_id_t node;
    v = ix->vector;
    if (!v || from == to) return;
    node = node_at(v, from);
    if (node == NO_NODE) {
        /* The row at `to` is checked again by the next search. */
        db_hnsw_note(ix, to);
        return;
    }
    v->node_of[from] = NO_NODE;
    if (!map_slot(v, to, node)) {
        db_clear_error(v->db);
        db_hnsw_drop(ix);
        return;
    }
    if (IS_NODE(node)) v->slots[node] = to;
}

void db_hnsw_excluded(const db_index_t *ix, size_t *nulls, size_t *odd)
{
    *nulls = ix->vector ? ix->vector->nulls : 0;
    *odd = ix->vector ? ix->vector->odd : 0;
}

size_t db_hnsw_live(const db_index_t *ix)
{
    return ix->vector ? ix->vector->live : 0;
}

size_t db_hnsw_dimensions(const db_index_t *ix)
{
    return ix->vector ? ix->vector->dimensions : 0;
}

int db_hnsw_state(const db_index_t *ix, size_t *nodes, size_t *live, size_t *dead, size_t *pending, int *levels)
{
    const struct db_index_vector *v;
    v = ix->vector;
    *nodes = *live = *dead = *pending = 0;
    *levels = 0;
    if (!v) return 0;
    *nodes = v->count;
    *live = v->live;
    *dead = v->dead;
    *pending = ds_vec_size(&v->pending);
    *levels = v->entry == NO_NODE ? 0 : v->top + 1;
    return 1;
}

/* The row at slot as the graph should hold it: added, kept, or its old
 * node dead; counted when it has a NULL vector or one the graph cannot
 * hold. 0 on a memory error. */
static int fold_slot(struct db_index_vector *v, db_table_t *t, size_t column, size_t slot)
{
    const db_value_t *row;
    db_row_holder_t held;
    double *values;
    size_t count;
    hnsw_id_t node, state;
    db_status_t status;
    int indexable, kept;
    node = node_at(v, slot);
    if (node == NULL_ROW) v->nulls--;
    else if (node == ODD_ROW) v->odd--;
    if (!IS_NODE(node)) {
        if (node != NO_NODE) v->node_of[slot] = NO_NODE;
        node = NO_NODE;
    }
    row = NULL;
    memset(&held, 0, sizeof(held));
    if (slot < ds_vec_size(&t->rows) && db_slot(t, slot)->stored) row = db_row_peek(v->db, t, db_slot(t, slot), &held);
    values = NULL;
    count = 0;
    status = row ? db_vector_numbers(v->db, &row[column], &values, &count) : DB_OK;
    db_row_holder_release(v->db, &held);
    if (status == DB_NOMEM || status == DB_LIMIT) return 0;
    if (status != DB_OK) {
        /* A value that is no vector is not in the graph. */
        db_clear_error(v->db);
        values = NULL;
    }
    if (values && !v->dimensions && count) {
        v->dimensions = count;
        v->query = (float *)db_alloc(v->db, count * sizeof(float));
        v->scratch = (float *)db_alloc(v->db, count * sizeof(float));
        if (!v->query || !v->scratch || !set_precision(v, v->precision)) {
            db_free(v->db, values);
            db_alloc_error(v->db);
            return 0;
        }
    }
    indexable = values && count && count == v->dimensions && convert(v, values, v->scratch);
    db_free(v->db, values);
    if (indexable) encode(v, v->scratch, v->encoded);
    kept = indexable && node != NO_NODE && !memcmp(NODE_AT(v, node), v->encoded, v->node_bytes);
    if (kept) return 1;
    if (node != NO_NODE) kill_node(v, node);
    if (indexable) return insert_node(v, slot, v->scratch);
    if (!row) return 1;
    /* A NULL vector ranks as a NULL distance; another one the full read
     * ranks, or reports. */
    state = row[column].type == DB_NULL ? NULL_ROW : ODD_ROW;
    if (!map_slot(v, slot, state)) return 0;
    if (state == NULL_ROW) v->nulls++;
    else v->odd++;
    return 1;
}

/* The graph could not be had: dropped, and when memory ran out, not
 * tried again until the table's rows change by an eighth. */
static db_status_t give_up(db_t *db, db_table_t *t, db_index_t *ix)
{
    db_status_t status;
    status = db->error.code != DB_OK ? db->error.code : db_alloc_error(db);
    db_hnsw_drop(ix);
    if (status == DB_NOMEM || status == DB_LIMIT) ix->vector_refused = ds_vec_size(&t->rows) - t->holes + 1;
    return status;
}

/* Made from every row, or brought up to date with the rows noted. */
db_status_t db_hnsw_ready(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_vector *v;
    size_t i, n, *slots, rows;
    if (!ix->count) return db_fail(db, DB_STATE, 0, "an HNSW index needs a column");
    rows = ds_vec_size(&t->rows) - t->holes;
    if (!ix->vector && ix->vector_refused) {
        size_t before;
        before = ix->vector_refused - 1;
        if (rows + before / 8 >= before && rows <= before + before / 8)
            return db_fail(db, DB_LIMIT, 0, "the HNSW graph did not fit in memory_limit");
        ix->vector_refused = 0;
    }
    v = ix->vector;
    if (v && v->dead > PENDING_FLOOR / 4 && v->dead >= v->live) {
        db_hnsw_drop(ix);
        v = NULL;
    }
    if (!v) {
        v = (struct db_index_vector *)db_calloc(db, 1, sizeof(*v));
        if (!v) return give_up(db, t, ix);
        v->db = db;
        v->metric = ix->options.metric ? ix->options.metric : DB_VECTOR_L2;
        v->m = (size_t)db->settings[DB_SETTING_HNSW_M];
        v->m0 = 2 * v->m;
        v->ef_construction = (size_t)db->settings[DB_SETTING_HNSW_EF_CONSTRUCTION];
        v->precision = db->settings[DB_SETTING_HNSW_QUANTIZATION] ? PRECISION_INT8 : PRECISION_FLOAT;
        if (v->ef_construction < v->m) v->ef_construction = v->m;
        v->level_factor = 1.0 / log((double)v->m);
        v->entry = NO_NODE;
        v->far.farthest = 1;
        v->seed = 2463534242UL;
        ds_vec_init(&v->pending, sizeof(size_t), &db->context);
        ix->vector = v;
        for (i = 0; i < ds_vec_size(&t->rows); i++) {
            if (!db_slot(t, i)->stored) continue;
            if (DB_INTERRUPTED(db)) {
                db_hnsw_drop(ix);
                return DB_CANCELLED;
            }
            if (!fold_slot(v, t, ix->columns[0], i)) return give_up(db, t, ix);
        }
        return DB_OK;
    }
    n = ds_vec_size(&v->pending);
    if (!n) return DB_OK;
    slots = (size_t *)ds_vec_data(&v->pending);
    for (i = 0; i < n; i++) {
        if (DB_INTERRUPTED(db)) {
            /* The rest stay noted for the next search. */
            memmove(slots, slots + i, (n - i) * sizeof(size_t));
            ds_vec_resize(&v->pending, n - i, NULL);
            return DB_CANCELLED;
        }
        v->db = db;
        if (!fold_slot(v, t, ix->columns[0], slots[i])) return give_up(db, t, ix);
    }
    ds_vec_clear(&v->pending);
    return DB_OK;
}

db_status_t db_hnsw_search(db_t *db, db_index_t *ix, const double *query, size_t dimensions, size_t ef,
                           size_t **slots, size_t *capacity, size_t *count, int *usable)
{
    struct db_index_vector *v;
    size_t i, n, found;
    *count = 0;
    *usable = 0;
    v = ix->vector;
    if (!v || v->entry == NO_NODE || dimensions != v->dimensions || !dimensions) return DB_OK;
    v->db = db;
    if (!convert(v, query, v->query)) return DB_OK;
    *usable = 1;
    if (ef < 1) ef = 1;
    if (!descend(v, v->query, 0) || !search_layer(v, v->query, ef, 0, 1)) return db_alloc_error(db);
    n = drain(v);
    if (n == DB_NONE) return db_alloc_error(db);
    if (*capacity < n) {
        size_t *grown;
        grown = (size_t *)db_alloc(db, (n ? n : 1) * sizeof(size_t));
        if (!grown) return db_alloc_error(db);
        db_free(db, *slots);
        *slots = grown;
        *capacity = n ? n : 1;
    }
    for (i = found = 0; i < n; i++)
        if (v->slots[v->chosen[i].node] != DB_NONE) (*slots)[found++] = v->slots[v->chosen[i].node];
    *count = found;
    return DB_OK;
}

/* ---- snapshots ------------------------------------------------------ *
 *
 * A snapshot keeps the graph beside its table, so opening it makes no
 * graph again: per node its level and lists, and the row it belongs to
 * as a position among the rows the snapshot writes, which a load puts
 * back at those slots. A live node's vector is its row's, read again
 * when the graph is put back; a dead node keeps its own, since searches
 * still pass through it. A node whose row was noted since the graph last
 * caught up goes as dead, and the rows no live node holds are folded in
 * when the graph is put back. All words are 32 bits, little-endian:
 *
 *   version, metric, dimensions, m, m0, ef_construction, seed, nodes,
 *   entry, top, precision (version 2: 0 floats, 1 eight bits); then per
 *   node: level | 256 when dead, its row's position unless dead, per layer
 *   a count and its neighbours, a dead node's vector (single precision,
 *   as the node gives it back). */

#define IMAGE_VERSION 2UL
#define IMAGE_DEAD 256UL

typedef struct image_out {
    db_hnsw_emit_fn emit;
    void *context;
    size_t used;
    unsigned char buffer[4096];
} image_out_t;

static int host_little(void)
{
    unsigned int one;
    one = 1;
    return *(unsigned char *)&one == 1;
}

static void out_flush(image_out_t *o)
{
    if (o->used) o->emit(o->context, o->buffer, o->used);
    o->used = 0;
}

static void out_word(image_out_t *o, unsigned long w)
{
    if (o->used + 4 > sizeof(o->buffer)) out_flush(o);
    o->buffer[o->used++] = (unsigned char)(w & 255);
    o->buffer[o->used++] = (unsigned char)((w >> 8) & 255);
    o->buffer[o->used++] = (unsigned char)((w >> 16) & 255);
    o->buffer[o->used++] = (unsigned char)((w >> 24) & 255);
}

static unsigned long float_word(float f)
{
    unsigned char raw[4];
    int little;
    memcpy(raw, &f, 4);
    little = host_little();
    return (unsigned long)raw[little ? 0 : 3] | ((unsigned long)raw[little ? 1 : 2] << 8) |
           ((unsigned long)raw[little ? 2 : 1] << 16) | ((unsigned long)raw[little ? 3 : 0] << 24);
}

static float word_float(unsigned long w)
{
    unsigned char raw[4];
    float f;
    int little;
    little = host_little();
    raw[little ? 0 : 3] = (unsigned char)(w & 255);
    raw[little ? 1 : 2] = (unsigned char)((w >> 8) & 255);
    raw[little ? 2 : 1] = (unsigned char)((w >> 16) & 255);
    raw[little ? 3 : 0] = (unsigned char)((w >> 24) & 255);
    memcpy(&f, raw, 4);
    return f;
}

const char *db_hnsw_quantization(const db_index_t *ix)
{
    if (!ix->vector) return NULL;
    return ix->vector->precision == PRECISION_INT8 ? "int8" : "none";
}

int db_hnsw_keepable(const db_index_t *ix)
{
    const struct db_index_vector *v;
    v = ix->vector;
    return v && v->entry != NO_NODE && v->dimensions && sizeof(float) == 4 && v->m >= 2;
}

/* The image's words; rank holds each written slot's position, NO_NODE
 * for one that is not written or was noted. */
static void put_image(const struct db_index_vector *v, const hnsw_id_t *rank, size_t slots, image_out_t *o)
{
    size_t node, k, n;
    int layer;
    out_word(o, IMAGE_VERSION);
    out_word(o, (unsigned long)v->metric);
    out_word(o, (unsigned long)v->dimensions);
    out_word(o, (unsigned long)v->m);
    out_word(o, (unsigned long)v->m0);
    out_word(o, (unsigned long)v->ef_construction);
    out_word(o, v->seed & 0xFFFFFFFFUL);
    out_word(o, (unsigned long)v->count);
    out_word(o, (unsigned long)v->entry);
    out_word(o, (unsigned long)v->top);
    out_word(o, (unsigned long)v->precision);
    for (node = 0; node < v->count; node++) {
        size_t slot;
        int dead;
        slot = v->slots[node];
        dead = slot == DB_NONE || slot >= slots || rank[slot] == NO_NODE;
        out_word(o, (unsigned long)v->levels[node] | (dead ? IMAGE_DEAD : 0));
        if (!dead) out_word(o, (unsigned long)rank[slot]);
        for (layer = 0; layer <= v->levels[node]; layer++) {
            const hnsw_id_t *list;
            list = links_at(v, (hnsw_id_t)node, layer);
            n = list[0];
            out_word(o, (unsigned long)n);
            for (k = 0; k < n; k++) out_word(o, (unsigned long)list[k + 1]);
        }
        if (dead) {
            decode(v, NODE_AT(v, (hnsw_id_t)node), v->decoded);
            for (k = 0; k < v->dimensions; k++) out_word(o, float_word(v->decoded[k]));
        }
    }
}

static void count_bytes(void *context, const unsigned char *bytes, size_t size)
{
    (void)bytes;
    *(size_t *)context += size;
}

db_status_t db_hnsw_save(db_t *db, const db_table_t *t, const db_index_t *ix, size_t slots, db_hnsw_emit_fn emit,
                         void *context)
{
    const struct db_index_vector *v;
    image_out_t *o;
    hnsw_id_t *rank;
    size_t i, position, bytes;
    v = ix->vector;
    if (slots >= NODE_LIMIT) return db_fail(db, DB_LIMIT, 0, "too many rows for an HNSW graph's image");
    rank = (hnsw_id_t *)db_alloc(db, (slots ? slots : 1) * sizeof(*rank));
    o = (image_out_t *)db_alloc(db, sizeof(*o));
    if (!rank || !o) {
        db_free(db, rank);
        db_free(db, o);
        return db_alloc_error(db);
    }
    for (i = position = 0; i < slots; i++)
        rank[i] = db_slot((db_table_t *)t, i)->stored ? (hnsw_id_t)position++ : NO_NODE;
    for (i = 0; i < ds_vec_size(&v->pending); i++) {
        size_t slot;
        slot = *(const size_t *)ds_vec_at((ds_vec_t *)&v->pending, i);
        if (slot < slots) rank[slot] = NO_NODE;
    }
    bytes = 0;
    o->emit = count_bytes;
    o->context = &bytes;
    o->used = 0;
    put_image(v, rank, slots, o);
    out_flush(o);
    o->emit = emit;
    o->context = context;
    out_word(o, (unsigned long)((bytes >> 16) >> 16));
    out_word(o, (unsigned long)(bytes & 0xFFFFFFFFUL));
    put_image(v, rank, slots, o);
    out_flush(o);
    db_free(db, rank);
    db_free(db, o);
    return DB_OK;
}

typedef struct image_in {
    db_hnsw_take_fn take;
    void *context;
    size_t left;
    int bad, failed;
} image_in_t;

static unsigned long in_word(image_in_t *in)
{
    unsigned char b[4];
    if (in->bad || in->failed) return 0;
    if (in->left < 4) {
        in->bad = 1;
        return 0;
    }
    if (!in->take(in->context, b, 4)) {
        in->failed = 1;
        return 0;
    }
    in->left -= 4;
    return (unsigned long)b[0] | ((unsigned long)b[1] << 8) | ((unsigned long)b[2] << 16) |
           ((unsigned long)b[3] << 24);
}

/* Room for `want` nodes at once. */
static int reserve_nodes(struct db_index_vector *v, size_t want)
{
    db_t *db;
    db = v->db;
    if (want < 256) want = 256;
    if (!set_precision(v, v->precision)) return 0;
    v->vectors = (unsigned char *)db_alloc(db, want * v->node_bytes);
    v->slots = (size_t *)db_alloc(db, want * sizeof(size_t));
    v->levels = (unsigned char *)db_alloc(db, want);
    v->links = (hnsw_id_t **)db_alloc(db, want * sizeof(*v->links));
    v->marks = (hnsw_id_t *)db_calloc(db, want, sizeof(*v->marks));
    v->query = (float *)db_alloc(db, v->dimensions * sizeof(float));
    v->scratch = (float *)db_alloc(db, v->dimensions * sizeof(float));
    v->capacity = v->marks_size = want;
    return v->vectors && v->slots && v->levels && v->links && v->marks && v->query && v->scratch;
}

db_status_t db_hnsw_load(db_t *db, db_hnsw_take_fn take, void *context, size_t size,
                         struct db_index_vector **out)
{
    struct db_index_vector *v;
    image_in_t in;
    unsigned long word, nodes, entry, top, version;
    size_t node, k, n;
    int layer;
    *out = NULL;
    memset(&in, 0, sizeof(in));
    in.take = take;
    in.context = context;
    in.left = size;
    v = (struct db_index_vector *)db_calloc(db, 1, sizeof(*v));
    if (!v) return db_alloc_error(db);
    v->db = db;
    v->far.farthest = 1;
    v->entry = NO_NODE;
    ds_vec_init(&v->pending, sizeof(size_t), &db->context);
    version = in_word(&in);
    if (version != 1 && version != IMAGE_VERSION) in.bad = 1;
    v->metric = (int)in_word(&in);
    v->dimensions = (size_t)in_word(&in);
    v->m = (size_t)in_word(&in);
    v->m0 = (size_t)in_word(&in);
    v->ef_construction = (size_t)in_word(&in);
    v->seed = in_word(&in);
    nodes = in_word(&in);
    entry = in_word(&in);
    top = in_word(&in);
    /* Version 1 kept floats. */
    word = version >= 2 ? in_word(&in) : PRECISION_FLOAT;
    if (word > PRECISION_INT8) in.bad = 1;
    v->precision = (int)word;
    if (v->metric < DB_VECTOR_L2 || v->metric > DB_VECTOR_L1 || !v->dimensions || v->dimensions > 65535 ||
        v->m < 2 || v->m > 1024 || v->m0 < v->m || v->m0 > 2048 || v->ef_construction < v->m || !nodes ||
        (size_t)nodes >= NODE_LIMIT || entry >= nodes || top > TOP_LEVEL || !v->seed || sizeof(float) != 4)
        in.bad = 1;
    v->level_factor = 1.0 / log((double)(v->m >= 2 ? v->m : 2));
    /* No room for it: the graph is made when first wanted, within
     * memory_limit's checks then. */
    if (!in.bad && !in.failed && !reserve_nodes(v, (size_t)nodes)) in.bad = 1;
    for (node = 0; !in.bad && !in.failed && node < (size_t)nodes; node++) {
        size_t words;
        int level, dead;
        word = in_word(&in);
        level = (int)(word & 255);
        dead = (word & IMAGE_DEAD) != 0;
        if ((word & ~(255UL | IMAGE_DEAD)) || level > TOP_LEVEL) {
            in.bad = 1;
            break;
        }
        v->levels[node] = (unsigned char)level;
        v->slots[node] = dead ? DB_NONE : (size_t)in_word(&in);
        words = (1 + v->m0) + (size_t)level * (1 + v->m);
        v->links[node] = (hnsw_id_t *)db_alloc(db, words * sizeof(hnsw_id_t));
        if (!v->links[node]) {
            in.bad = 1;
            break;
        }
        v->count = node + 1;
        for (layer = 0; layer <= level && !in.bad; layer++) {
            hnsw_id_t *list;
            list = links_at(v, (hnsw_id_t)node, layer);
            n = (size_t)in_word(&in);
            if (n > layer_room(v, layer)) {
                in.bad = 1;
                break;
            }
            list[0] = (hnsw_id_t)n;
            for (k = 0; k < n; k++) {
                word = in_word(&in);
                if (word >= nodes) in.bad = 1;
                list[k + 1] = (hnsw_id_t)word;
            }
        }
        if (dead)
            {
                for (k = 0; k < v->dimensions; k++) v->decoded[k] = word_float(in_word(&in));
                encode(v, v->decoded, NODE_AT(v, (hnsw_id_t)node));
            }
    }
    if (!in.bad && !in.failed && (in.left || v->levels[entry] != top)) in.bad = 1;
    if (!in.failed && in.bad) {
        /* Not this build's image, or not a sound one: its bytes are
         * passed over and the graph is made when first wanted. */
        unsigned char rest[256];
        destroy(v);
        while (in.left) {
            n = in.left < sizeof(rest) ? in.left : sizeof(rest);
            if (!take(context, rest, n)) return db->error.code != DB_OK ? db->error.code : DB_CORRUPT;
            in.left -= n;
        }
        return DB_OK;
    }
    if (in.failed) {
        destroy(v);
        return db->error.code != DB_OK ? db->error.code : DB_CORRUPT;
    }
    v->entry = (hnsw_id_t)entry;
    v->top = (int)top;
    *out = v;
    return DB_OK;
}

void db_hnsw_discard(struct db_index_vector *image)
{
    if (image) destroy(image);
}

/* After the rows: each live node's vector read from its row, then the
 * rows no live node holds folded in. An image that does not fit the
 * rows is let go, and the graph made when first wanted. */
void db_hnsw_attach(db_t *db, db_table_t *t, db_index_t *ix, struct db_index_vector *v)
{
    size_t node, rows, slot, count, column;
    double *values;
    db_status_t status;
    if (!v) return;
    v->db = db;
    db_hnsw_drop(ix);
    if (ix->count != 1 || (ix->options.metric ? ix->options.metric : DB_VECTOR_L2) != v->metric) goto unused;
    column = ix->columns[0];
    rows = ds_vec_size(&t->rows);
    for (node = 0; node < v->count; node++) {
        const db_value_t *row;
        db_row_holder_t held;
        int fits;
        slot = v->slots[node];
        if (slot == DB_NONE) {
            v->dead++;
            continue;
        }
        if (slot >= rows || !db_slot(t, slot)->stored || node_at(v, slot) != NO_NODE) goto unused;
        memset(&held, 0, sizeof(held));
        row = db_row_peek(db, t, db_slot(t, slot), &held);
        values = NULL;
        count = 0;
        status = row ? db_vector_numbers(db, &row[column], &values, &count) : DB_CORRUPT;
        db_row_holder_release(db, &held);
        fits = status == DB_OK && values && count == v->dimensions && convert(v, values, v->scratch);
        if (fits) encode(v, v->scratch, NODE_AT(v, (hnsw_id_t)node));
        db_free(db, values);
        if (!fits || !map_slot(v, (size_t)slot, (hnsw_id_t)node)) goto unused;
        v->live++;
    }
    for (slot = 0; slot < rows; slot++) {
        if (!db_slot(t, slot)->stored || node_at(v, slot) != NO_NODE) continue;
        if (!fold_slot(v, t, column, slot)) goto unused;
    }
    ix->vector = v;
    ix->vector_refused = 0;
    return;
unused:
    db_clear_error(db);
    destroy(v);
}

#endif /* DSADB_OMIT_VECTOR */
