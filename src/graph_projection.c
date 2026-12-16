/* Shared read boundary for partitions and weighted routes. */
#include "graph_projection.h"
#include <dsa/structures/bitset.h>

static db_status_t collect(db_graph_projection_t *p, db_stmt_t *s, int weighted, size_t remaining)
{
    const db_batch_t *batch;
    const db_vector_t *c;
    db_status_t status;
    size_t i, width;
    db_graph_weighted_edge_t row;
    long kind;
    width = weighted ? 5 : 4;
    status = db_execute(s);
    if (status != DB_OK) return status;
    while ((status = db_next(s, &batch)) == DB_ROW) {
        c = batch->columns;
        if (batch->column_count != width)
            return db_fail(p->db, DB_TYPE, 0, "graph column count changed");
        for (i = 0; i < width; i++)
            if (c[i].type != DB_INTEGER)
                return db_fail(p->db, DB_TYPE, 0, "graph columns must be INTEGER");
        for (i = 0; i < batch->row_count; i++) {
            if (DB_INTERRUPTED(p->db)) return DB_CANCELLED;
            if (!remaining) return db_fail(p->db, DB_LIMIT, 0, "graph exceeds max_rows");
            --remaining;
            if (!c[0].valid[i] || !c[1].valid[i])
                return db_fail(p->db, DB_TYPE, 0, "missing graph kind or ID");
            kind = c[0].integers[i];
            row.edge.id = c[1].integers[i];
            if (kind == 0) {
                if (ds_vec_push(&p->ids, &row.edge.id) != DS_OK) return db_alloc_error(p->db);
            } else if (kind == 1) {
                if (!c[2].valid[i] || !c[3].valid[i])
                    return db_fail(p->db, DB_TYPE, 0, "missing graph endpoint");
                row.edge.src = c[2].integers[i];
                row.edge.dst = c[3].integers[i];
                if (weighted) {
                    if (!c[4].valid[i]) row.weight = -1;
                    else row.weight = c[4].integers[i] < 0 ? -2 : c[4].integers[i];
                }
                if (ds_vec_push(&p->edges, &row) != DS_OK) return db_alloc_error(p->db);
            } else return db_fail(p->db, DB_TYPE, 0, "invalid graph kind");
        }
    }
    return status == DB_DONE ? DB_OK : status;
}

/* IDs are the first field of db_graph_edge_t. No subtraction of signed extremes. */
static int compare_id(const void *a, const void *b, void *user)
{
    long x, y;
    (void)user;
    x = *(const long *)a;
    y = *(const long *)b;
    return (x > y) - (x < y);
}

static db_status_t unique_ids(db_t *db, ds_vec_t *v)
{
    size_t i;
    int sorted;
    sorted = 0;
    for (;;) {
        for (i = 1; i < ds_vec_size(v); i++) {
            if (DB_INTERRUPTED(db)) return DB_CANCELLED;
            if (compare_id(ds_vec_at(v, i-1), ds_vec_at(v, i), NULL) >= 0) break;
        }
        if (i >= ds_vec_size(v)) return DB_OK;
        if (sorted) return db_fail(db, DB_CONSTRAINT, 0, "duplicate graph ID within one kind");
        ds_vec_sort(v, compare_id, NULL);
        sorted = 1;
    }
}

/* Only vertex order is part of the output. For unordered edge IDs in
 * a compact range, a bitset avoids sorting the full endpoint records.
 * Fall back to an in-place sort when sparse or short on scratch space. */
static db_status_t unique_edges(db_graph_projection_t *p)
{
    size_t i, n, bit;
    unsigned long span;
    long lo, hi, prev;
    int ordered;
    ds_bitset_t *seen;
    db_graph_edge_t *e;
    db_status_t status;
    n = ds_vec_size(&p->edges);
    if (n < 2) return DB_OK;
    e = (db_graph_edge_t *)ds_vec_at(&p->edges, 0);
    prev = lo = hi = e->id;
    ordered = 1;
    for (i = 1; i < n; i++) {
        if (DB_INTERRUPTED(p->db)) return DB_CANCELLED;
        e = (db_graph_edge_t *)ds_vec_at(&p->edges, i);
        if (e->id <= prev) ordered = 0;
        prev = e->id;
        if (e->id > hi) hi = e->id;
        if (e->id < lo) lo = e->id;
    }
    if (ordered) return DB_OK;
    span = (unsigned long)hi - (unsigned long)lo;
    if (span >= DB_NONE || span / 8 >= n) return unique_ids(p->db, &p->edges);
    seen = ds_bitset_create((size_t)span + 1, &p->db->context);
    if (!seen) return unique_ids(p->db, &p->edges);
    status = DB_OK;
    for (i = 0; i < n; i++) {
        if (DB_INTERRUPTED(p->db)) {
            status = DB_CANCELLED;
            break;
        }
        e = (db_graph_edge_t *)ds_vec_at(&p->edges, i);
        bit = (size_t)((unsigned long)e->id - (unsigned long)lo);
        if (ds_bitset_test(seen, bit)) {
            status = db_fail(p->db, DB_CONSTRAINT, 0, "duplicate graph edge ID");
            break;
        }
        ds_bitset_set(seen, bit);
    }
    ds_bitset_destroy(seen);
    return status;
}

/* Avoid holding a map when the IDs form a contiguous signed interval. A
 * tight budget uses the sorted vector directly. Reserve the entire map
 * up front and drop it as soon as the last external ID is resolved. */
static db_status_t vertex_map(db_graph_projection_t *p)
{
    size_t n, i;
    long *ids;
    unsigned long key;
    ds_rh_map_config_t config;
    n = ds_vec_size(&p->ids);
    if (!n) return DB_OK;
    ids = (long *)ds_vec_data(&p->ids);
    p->first = ids[0];
    p->dense = (unsigned long)ids[n-1] - (unsigned long)p->first == n - 1;
    if (p->dense || n < 128 || n > db_memory_room(p->db) / 256 ||
        ds_vec_size(&p->edges) > db_memory_room(p->db) / 128) return DB_OK;
    ds_rh_map_config_init(&config);
    config.context = &p->db->context;
    config.hash = ds_rh_map_hash_ulong;
    config.equal = ds_rh_map_equal_ulong;
    config.key_size = sizeof(key);
    config.value_size = sizeof(size_t);
    if (ds_rh_map_init(&p->map, &config, n) != DS_OK) return db_alloc_error(p->db);
    p->mapped = 1;
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(p->db)) return DB_CANCELLED;
        key = (unsigned long)ids[i];
        if (ds_rh_map_insert(&p->map, &key, &i) != DS_OK) return db_alloc_error(p->db);
    }
    return DB_OK;
}

size_t db_graph_projection_vertex(db_graph_projection_t *p, long id)
{
    size_t pos, *stored;
    unsigned long key;
    key = (unsigned long)id;
    if (p->dense) {
        key -= (unsigned long)p->first;
        return key < ds_vec_size(&p->ids) ? (size_t)key : DB_NONE;
    }
    if (p->mapped) {
        stored = (size_t *)ds_rh_map_get(&p->map, &key);
        return stored ? *stored : DB_NONE;
    }
    if (ds_vec_binary_search(&p->ids, &id, compare_id, NULL, &pos) == DS_OK) return pos;
    return DB_NONE;
}

int db_graph_projection_endpoints(db_graph_projection_t *p, size_t i, size_t *a, size_t *b)
{
    db_graph_edge_t *e;
    e = (db_graph_edge_t *)ds_vec_at(&p->edges, i);
    *a = db_graph_projection_vertex(p, e->src);
    *b = db_graph_projection_vertex(p, e->dst);
    return *a != DB_NONE && *b != DB_NONE;
}

db_status_t db_graph_projection_check_ids(db_t *db, const long *ids, size_t n)
{
    size_t i;
    if ((n && !ids) || n > DB_NONE / sizeof(long))
        return db_fail(db, DB_RANGE, 0, "invalid graph closure array");
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        if (ids[i] < DB_INTEGER_MIN || ids[i] > DB_INTEGER_MAX || (i && ids[i-1] >= ids[i]))
            return db_fail(db, DB_RANGE, 0, "expected sorted distinct graph closure IDs");
    }
    return DB_OK;
}

/* Compact the two different vectors in place. Vertex IDs are sorted, so
 * merge them with their exclusions. Edge records may still be in SQL
 * order. Binary search avoids another map or an edge sort. IDs are the
 * first member of both record types. */
static db_status_t exclude_ids(db_t *db, ds_vec_t *rows, int ordered,
                               const long *ids, size_t count)
{
    size_t i, n, kept, lo, hi, mid;
    void *record;
    long id;
    if (!count) return DB_OK;
    n = ds_vec_size(rows);
    kept = lo = 0;
    for (i = 0; i < n; ++i) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        record = ds_vec_at(rows, i);
        id = *(const long *)record;
        if (ordered) {
            while (lo < count && ids[lo] < id) {
                if (DB_INTERRUPTED(db)) return DB_CANCELLED;
                ++lo;
            }
        } else {
            lo = 0;
            hi = count;
            while (lo < hi) {
                mid = lo + (hi-lo)/2;
                if (ids[mid] < id) lo = mid + 1;
                else hi = mid;
            }
        }
        if (lo < count && ids[lo] == id) continue;
        if (kept != i) memcpy(ds_vec_at(rows, kept), record, rows->elem_size);
        ++kept;
    }
    if (kept != n && ds_vec_resize(rows, kept, NULL) != DS_OK)
        return db_fail(db, DB_ERROR, 0, "graph closure compaction failed");
    return DB_OK;
}

db_status_t db_graph_projection_filter(db_graph_projection_t *p, const db_graph_closures_t *closures)
{
    db_status_t status;
    db_graph_projection_release_map(p);
    p->dense = 0;
    if (closures) {
        status = db_graph_projection_check_ids(p->db, closures->vertices, closures->vertex_count);
        if (status == DB_OK) status = db_graph_projection_check_ids(p->db, closures->edges, closures->edge_count);
        if (status == DB_OK)
            status = exclude_ids(p->db, &p->ids, 1, closures->vertices, closures->vertex_count);
        if (status == DB_OK)
            status = exclude_ids(p->db, &p->edges, 0, closures->edges, closures->edge_count);
        if (status != DB_OK) return status;
    }
    /* Endpoint resolution now drops all edges touching excluded vertices. */
    return vertex_map(p);
}

db_status_t db_graph_projection_read(db_graph_projection_t *p, db_stmt_t *s, int weighted, size_t max_rows)
{
    return db_graph_projection_select(p, s, weighted, max_rows, NULL);
}

db_status_t db_graph_projection_select(db_graph_projection_t *p, db_stmt_t *s, int weighted, size_t max_rows,
                                       const db_graph_closures_t *closures)
{
    size_t i, width;
    db_status_t status;
    memset(p, 0, sizeof(*p));
    p->db = s->db;
    ds_vec_init(&p->ids, sizeof(long), &p->db->context);
    ds_vec_init(&p->edges, weighted ? sizeof(db_graph_weighted_edge_t) : sizeof(db_graph_edge_t), &p->db->context);
    width = weighted ? 5 : 4;
    if (s->kind != ST_SELECT || s->has_delta || s->lock_mode || s->explain_only ||
        db_column_count(s) != width)
        return db_fail(p->db, DB_STATE, 0, weighted ? "expected a five-column graph SELECT" :
                                                      "expected a four-column graph SELECT");
    for (i = 0; i < width; ++i)
        if (db_column_type(s, i) != DB_INTEGER)
            return db_fail(p->db, DB_TYPE, 0, "graph columns must be INTEGER");
    status = collect(p, s, weighted, max_rows);
    db_reset(s);
    if (status == DB_OK) status = unique_ids(p->db, &p->ids);
    if (status == DB_OK) status = unique_edges(p);
    if (status == DB_OK) status = db_graph_projection_filter(p, closures);
    return status;
}

void db_graph_projection_release_map(db_graph_projection_t *p)
{
    if (p->mapped) ds_rh_map_destroy(&p->map);
    p->mapped = 0;
}

void *db_graph_projection_calloc(db_graph_projection_t *p, size_t count, size_t size)
{
    void *result;
    db_status_t saved;
    saved = p->db->allocation_error;
    result = db_calloc(p->db, count, size);
    if (!result && p->mapped && p->db->allocation_error == DB_LIMIT) {
        /* No graph handles point into this map. IDs remain sorted, so
         * subsequent lookups can switch to binary search without a reread.
         * A real allocator failure (DB_NOMEM) must still propagate. */
        db_graph_projection_release_map(p);
        p->db->allocation_error = saved;
        result = db_calloc(p->db, count, size);
    }
    return result;
}

void db_graph_projection_release_edges(db_graph_projection_t *p)
{
    db_graph_projection_release_map(p);
    ds_vec_destroy(&p->edges);
}

void db_graph_projection_destroy(db_graph_projection_t *p)
{
    db_graph_projection_release_edges(p);
    ds_vec_destroy(&p->ids);
}
