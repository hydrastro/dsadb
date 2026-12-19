#include "internal.h"

#include <dsa/structures/interval_tree.h>

#include <stdlib.h>
#include <string.h>

#ifdef DSADB_OMIT_PERIOD
/* This build leaves period indexes out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

void db_period_drop(db_index_t *ix) { (void)ix; }
void db_period_note(db_index_t *ix, size_t pos) { (void)ix; (void)pos; }
int db_period_valid(const db_index_t *ix) { (void)ix; return 1; }
int db_period_type(int type) { (void)type; return 0; }
int db_period_candidates(db_stmt_t *s, db_table_t *t, db_index_t *ix, const db_value_t *low,
                         const db_value_t *high, size_t cap, size_t **slots, size_t *capacity, size_t *count)
{
    (void)s; (void)t; (void)ix; (void)low; (void)high; (void)cap; (void)slots; (void)capacity; (void)count;
    return 0;
}

#else

/* A period index: dsa's interval tree over an ordinary index whose first
 * two columns are a period's start and end, answering "which rows'
 * periods may meet [low, high]" for CONTAINS, OVERLAPS, EQUALS and their
 * range forms. Like the point R-tree (spatial.c) it is built on the first
 * read that wants it and rebuilt when stale, and writes only note the
 * slots they touch, without allocating; a noted slot is always a
 * candidate. The tree stores closed intervals [min, max] of each row's
 * two values, a superset of what SQL's half-open periods match, and every
 * candidate is checked by the statement's WHERE. */

struct db_index_period {
    db_t *db;
    ds_interval_tree_t tree;
    unsigned long serial;
    size_t count, capacity;
    int pending;
    size_t *changed;               /* Sorted, distinct. */
};

void db_period_drop(db_index_t *ix)
{
    struct db_index_period *x;
    x = ix->period;
    if (!x) return;
    ix->period = NULL;
    ds_interval_tree_destroy(&x->tree);
    db_free(x->db, x->changed);
    db_free(x->db, x);
}

int db_period_valid(const db_index_t *ix)
{
    const struct db_index_period *x;
    size_t i;
    x = ix->period;
    if (!x) return 1;
    if (x->count > x->capacity || (x->capacity && !x->changed)) return 0;
    for (i = 1; i < x->count; i++)
        if (x->changed[i - 1] >= x->changed[i]) return 0;
    return 1;
}

static size_t change_position(const struct db_index_period *x, size_t pos)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = x->count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (x->changed[mid] < pos) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Index maintenance cannot fail, including during undo and switching
 * snapshots: a full list discards the tree, rebuilt on a later read. */
void db_period_note(db_index_t *ix, size_t pos)
{
    struct db_index_period *x;
    size_t i;
    x = ix->period;
    if (!x) return;
    x->pending = 1;
    i = change_position(x, pos);
    if (i < x->count && x->changed[i] == pos) return;
    if (x->count == x->capacity) {
        db_period_drop(ix);
        return;
    }
    if (i < x->count) memmove(x->changed + i + 1, x->changed + i, (x->count - i) * sizeof(*x->changed));
    x->changed[i] = pos;
    x->count++;
}

/* Endpoint types held by value, with no storage of their own. */
int db_period_type(int type)
{
    return type == DB_INTEGER || type == DB_BIGINT || type == DB_DATE || type == DB_TIMESTAMP ||
           type == DB_TIME;
}

static int endpoint_compare(const void *a, const void *b, void *user)
{
    (void)user;
    return db_compare_values((const db_value_t *)a, (const db_value_t *)b);
}

/* The row's two values as a closed interval; 0 when either is NULL. */
static int row_interval(db_t *db, db_table_t *t, const db_index_t *ix, size_t pos, db_value_t *low,
                        db_value_t *high, int *fault)
{
    const db_value_t *cell;
    db_row_holder_t held;
    int present;
    *fault = 0;
    if (pos >= ds_vec_size(&t->rows)) return 0;
    memset(&held, 0, sizeof(held));
    cell = db_row_peek(db, t, db_slot(t, pos), &held);
    if (!cell) return 0;
    present = cell[ix->columns[0]].type != DB_NULL && cell[ix->columns[1]].type != DB_NULL &&
              db_period_type(cell[ix->columns[0]].type) &&
              cell[ix->columns[0]].type == cell[ix->columns[1]].type;
    if (present) {
        *low = cell[ix->columns[0]];
        *high = cell[ix->columns[1]];
        if (db_compare_values(low, high) > 0) {
            db_value_t swap;
            swap = *low;
            *low = *high;
            *high = swap;
        }
    }
    db_row_holder_release(db, &held);
    if (db->row_fault != DB_OK) *fault = 1;
    return present && !*fault;
}

static int build(db_stmt_t *s, db_table_t *t, db_index_t *ix, size_t limit)
{
    struct db_index_period *x;
    db_value_t low, high;
    size_t pos;
    ds_interval_id_t id;
    int fault;
    x = (struct db_index_period *)db_calloc(s->db, 1, sizeof(*x));
    if (!x) return 0;
    x->db = s->db;
    x->serial = t->write_serial;
    if (ds_interval_tree_init(&x->tree, sizeof(db_value_t), sizeof(size_t), endpoint_compare, NULL,
                              &s->db->context) != DS_OK) {
        db_free(s->db, x);
        return 0;
    }
    if (limit) {
        x->changed = (size_t *)db_alloc(s->db, limit * sizeof(*x->changed));
        if (!x->changed) goto fallback;
        x->capacity = limit;
    }
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        if (!(pos & 1023) && DB_INTERRUPTED(s->db)) goto fallback;
        memset(&low, 0, sizeof(low));
        memset(&high, 0, sizeof(high));
        if (!row_interval(s->db, t, ix, pos, &low, &high, &fault)) {
            if (fault) goto fallback;
            continue;
        }
        if (ds_interval_tree_insert(&x->tree, &low, &high, &pos, &id) != DS_OK) goto fallback;
    }
    s->search_stats.period_builds++;
    ix->period = x;
    return 1;
fallback:
    db_clear_error(s->db);
    ds_interval_tree_destroy(&x->tree);
    db_free(s->db, x->changed);
    db_free(s->db, x);
    return 0;
}

typedef struct period_hits {
    db_t *db;
    const struct db_index_period *x;
    size_t **slots, *capacity, *count, cap, rows;
    int failed;
} period_hits_t;

static int record(period_hits_t *h, size_t pos)
{
    size_t *grown, room;
    /* A rollback shortens the table while the tree and the change list
     * still hold its old tail: keep them for the slots' reuse, offer none
     * past the rows there are, and spend no candidate on them. */
    if (pos >= h->rows) return 1;
    if (*h->count >= h->cap) return 0;
    if (*h->count == *h->capacity) {
        room = *h->capacity ? *h->capacity * 2 : 64;
        grown = (size_t *)db_alloc(h->db, room * sizeof(size_t));
        if (!grown) {
            db_clear_error(h->db);
            return 0;
        }
        if (*h->count) memcpy(grown, *h->slots, *h->count * sizeof(size_t));
        db_free(h->db, *h->slots);
        *h->slots = grown;
        *h->capacity = room;
    }
    (*h->slots)[(*h->count)++] = pos;
    return 1;
}

static bool visit(const void *low, const void *high, void *value, ds_interval_id_t id, void *user)
{
    period_hits_t *h;
    size_t pos, i;
    (void)low; (void)high; (void)id;
    h = (period_hits_t *)user;
    memcpy(&pos, value, sizeof(pos));
    if (DB_INTERRUPTED(h->db)) { h->failed = 1; return false; }
    /* A changed slot is a candidate already. */
    if (h->x->count) {
        i = change_position(h->x, pos);
        if (i < h->x->count && h->x->changed[i] == pos) return true;
    }
    if (!record(h, pos)) { h->failed = 1; return false; }
    return true;
}

/* Slots of rows whose period may meet [low, high], appended to *slots
 * (grown as needed), at most cap of them. 0: read the table instead. */
int db_period_candidates(db_stmt_t *s, db_table_t *t, db_index_t *ix, const db_value_t *low,
                         const db_value_t *high, size_t cap, size_t **slots, size_t *capacity, size_t *count)
{
    struct db_index_period *x;
    period_hits_t h;
    size_t limit, i;
    limit = (size_t)s->db->settings[DB_SETTING_PERIOD_DELTA_LIMIT];
    /* Stale, another limit, or changed slots that alone would fill half
     * the offer: build it again. */
    if (ix->period && (ix->period->capacity != limit || ix->period->count > cap / 2 ||
                       (!ix->period->pending && ix->period->serial != t->write_serial)))
        db_period_drop(ix);
    if (!ix->period && !build(s, t, ix, limit)) return 0;
    x = ix->period;
    h.db = s->db;
    h.x = x;
    h.slots = slots;
    h.capacity = capacity;
    h.count = count;
    h.cap = cap;
    h.rows = ds_vec_size(&t->rows);
    h.failed = 0;
    for (i = 0; i < x->count; i++)
        if (!record(&h, x->changed[i])) return 0;
    if (ds_interval_tree_overlaps(&x->tree, low, high, visit, &h) != DS_OK || h.failed) {
        db_clear_error(s->db);
        return 0;
    }
    x->pending = 0;
    x->serial = t->write_serial;
    s->search_stats.period_delta = x->count;
    return 1;
}
#endif /* DSADB_OMIT_PERIOD */
