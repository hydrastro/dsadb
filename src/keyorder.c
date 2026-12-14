#include "internal.h"

/* The ordered key view of a resident table's INTEGER primary key.
 *
 * Rows are found by primary key through a hash map, which has no order.
 * The first statement that wants key order (a key range too long to probe
 * key by key, or ORDER BY the key under a row limit) builds a sorted array
 * of the stored keys. db_note_key adds every key a row gains afterwards:
 * a key above the last one extends the array, any other key waits in
 * `pending` until the next reader merges it.
 *
 * Deletions need no maintenance because the hash map remains the
 * authority: a reader maps each key to its slot through the map and skips
 * a key the map lacks (deleted, rolled back or changed by UPDATE). The
 * array therefore always holds every stored key, possibly with stale ones.
 * Too many pending keys discard the view, too many stale keys rebuild it;
 * so does a change of the table's layout. A view that cannot get memory
 * is discarded too: it is only an access path, rebuilt on the next use.
 *
 * Writers never run while a read cursor is open, so the array a cursor
 * walks by position cannot be merged or rebuilt under it. */

#define PENDING_FLOOR 1024

static int compare_keys(const void *a, const void *b)
{
    return db_key_compare((const db_key_t *)a, (const db_key_t *)b);
}

void db_key_order_drop(db_t *db, db_table_t *t)
{
    db_key_order_t *o;
    o = t->key_order;
    if (!o) return;
    ds_vec_destroy(&o->keys);
    ds_vec_destroy(&o->pending);
    db_free(db, o);
    t->key_order = NULL;
}

/* The first position whose key is at least key (strict: above key). */
static size_t search(const db_key_order_t *o, const db_key_t *key, int strict)
{
    const db_key_t *keys;
    size_t lo, hi, mid;
    int cmp;
    keys = (const db_key_t *)ds_vec_data((ds_vec_t *)&o->keys);
    lo = 0;
    hi = ds_vec_size(&o->keys);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        cmp = db_key_compare(&keys[mid], key);
        if (cmp < 0 || (strict && cmp == 0)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

void db_key_order_note(db_t *db, db_table_t *t, const db_key_t *key)
{
    db_key_order_t *o;
    size_t count, at;
    o = t->key_order;
    count = ds_vec_size(&o->keys);
    if (!count || db_key_compare((const db_key_t *)ds_vec_back(&o->keys), key) < 0) {
        if (ds_vec_push(&o->keys, key) != DS_OK) db_key_order_drop(db, t);
        return;
    }
    at = search(o, key, 0);
    if (at < count && db_key_compare((const db_key_t *)ds_vec_at(&o->keys, at), key) == 0) return;
    if (ds_vec_size(&o->pending) >= PENDING_FLOOR && ds_vec_size(&o->pending) >= count / 4) {
        db_key_order_drop(db, t);
        return;
    }
    if (ds_vec_push(&o->pending, key) != DS_OK) db_key_order_drop(db, t);
}

/* Collect the stored keys, in slot order, and sort them unless they
 * already ascend, as they do when keys were inserted in order. */
static db_status_t build(db_t *db, db_table_t *t)
{
    db_key_order_t *o;
    db_row_slot_t *slots;
    db_row_holder_t held;
    db_key_t key;
    size_t i, n;
    int sorted;
    memset(&held, 0, sizeof(held));
    o = (db_key_order_t *)db_alloc(db, sizeof(*o));
    if (!o) return db_alloc_error(db);
    ds_vec_init(&o->keys, sizeof(db_key_t), &db->context);
    ds_vec_init(&o->pending, sizeof(db_key_t), &db->context);
    o->version = t->version;
    t->key_order = o;
    if (ds_vec_reserve(&o->keys, db_keymap_size(&t->index)) != DS_OK) {
        db_key_order_drop(db, t);
        return db_alloc_error(db);
    }
    slots = (db_row_slot_t *)ds_vec_data(&t->rows);
    n = ds_vec_size(&t->rows);
    sorted = 1;
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        if (!slots[i].stored) continue;
        row = db_row_peek(db, t, &slots[i], &held);
        db_primary_key(&row[t->primary], &key);
        if (ds_vec_size(&o->keys) &&
            db_key_compare((const db_key_t *)ds_vec_back(&o->keys), &key) >= 0) sorted = 0;
        ds_vec_push(&o->keys, &key);
    }
    db_row_holder_release(db, &held);
    if (db->row_fault != DB_OK) {
        db_key_order_drop(db, t);
        return db_row_fault_check(db);
    }
    if (!sorted) qsort(ds_vec_data(&o->keys), ds_vec_size(&o->keys), sizeof(db_key_t), compare_keys);
    return DB_OK;
}

/* Merge the sorted pending keys into the array, dropping duplicates. */
static db_status_t merge(db_t *db, db_key_order_t *o)
{
    ds_vec_t merged;
    const db_key_t *a, *next, *last;
    db_key_t *b;
    size_t i, j, na, nb;
    int cmp;
    nb = ds_vec_size(&o->pending);
    b = (db_key_t *)ds_vec_data(&o->pending);
    qsort(b, nb, sizeof(db_key_t), compare_keys);
    na = ds_vec_size(&o->keys);
    a = (const db_key_t *)ds_vec_data(&o->keys);
    ds_vec_init(&merged, sizeof(db_key_t), &db->context);
    if (ds_vec_reserve(&merged, na + nb) != DS_OK) {
        ds_vec_destroy(&merged);
        return db_alloc_error(db);
    }
    i = j = 0;
    last = NULL;
    while (i < na || j < nb) {
        if (j >= nb) next = &a[i++];
        else if (i >= na) next = &b[j++];
        else {
            cmp = db_key_compare(&a[i], &b[j]);
            next = cmp <= 0 ? &a[i++] : &b[j++];
        }
        if (last && db_key_compare(last, next) == 0) continue;
        ds_vec_push(&merged, next);
        last = (const db_key_t *)ds_vec_back(&merged);
    }
    ds_vec_destroy(&o->keys);
    o->keys = merged;
    ds_vec_clear(&o->pending);
    return DB_OK;
}

/* Make the view current: build it, merge pending keys, or rebuild it when
 * the layout changed or stale keys outnumber half the stored ones. */
db_status_t db_key_order_ready(db_t *db, db_table_t *t)
{
    db_key_order_t *o;
    size_t live;
    db_status_t status;
    o = t->key_order;
    live = db_keymap_size(&t->index);
    if (o && (o->version != t->version ||
              ds_vec_size(&o->keys) + ds_vec_size(&o->pending) > live + live / 2 + PENDING_FLOOR)) {
        db_key_order_drop(db, t);
        o = NULL;
    }
    if (!o) return build(db, t);
    if (!ds_vec_size(&o->pending)) return DB_OK;
    status = merge(db, o);
    if (status != DB_OK) db_key_order_drop(db, t);
    return status;
}

/* The position where a bound cuts the ascending keys: for a lower bound,
 * the first key inside it; for an upper bound, the first key past it.
 * The bound is numeric; keys compare with it as the key column would. */
size_t db_key_order_find(const db_table_t *t, const db_value_t *bound, int open, int upper)
{
    const db_key_order_t *o;
    const db_key_t *keys;
    db_key_t key;
    db_value_t value;
    size_t lo, hi, mid;
    int strict, cmp;
    o = t->key_order;
    /* Above the bound for an open lower or a closed upper bound;
     * otherwise at or above it. */
    strict = open != upper;
    if (bound->type == DB_INTEGER || bound->type == DB_BIGINT) {
        if (db_primary_key(bound, &key)) return search(o, &key, strict);
    }
    keys = (const db_key_t *)ds_vec_data((ds_vec_t *)&o->keys);
    lo = 0;
    hi = ds_vec_size(&o->keys);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        db_decode_bigint(&keys[mid], &value);
        cmp = db_compare_values(&value, bound);
        if (cmp < 0 || (strict && cmp == 0)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Integrity: the keys ascend and include every stored key. */
db_status_t db_key_order_check(db_t *db, db_table_t *t)
{
    db_row_holder_t held;
    db_key_order_t *o;
    const db_key_t *keys;
    db_row_slot_t *slots;
    db_key_t key;
    size_t i, n, at;
    memset(&held, 0, sizeof(held));
    if (!t->key_order) return DB_OK;
    if (db_key_order_ready(db, t) != DB_OK) {
        db_clear_error(db);
        return DB_OK;
    }
    o = t->key_order;
    if (!o) return DB_OK;
    keys = (const db_key_t *)ds_vec_data(&o->keys);
    for (i = 1; i < ds_vec_size(&o->keys); i++)
        if (db_key_compare(&keys[i - 1], &keys[i]) >= 0)
            return db_fail(db, DB_CORRUPT, 0, "ordered primary keys out of order");
    slots = (db_row_slot_t *)ds_vec_data(&t->rows);
    n = ds_vec_size(&t->rows);
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        if (!slots[i].stored) continue;
        row = db_row_peek(db, t, &slots[i], &held);
        db_primary_key(&row[t->primary], &key);
        at = search(o, &key, 0);
        if (at >= ds_vec_size(&o->keys) || db_key_compare(&keys[at], &key) != 0) {
            db_row_holder_release(db, &held);
            return db_fail(db, DB_CORRUPT, 0, "ordered primary keys miss a stored key");
        }
    }
    db_row_holder_release(db, &held);
    return db_row_fault_check(db);
}
