#include "internal.h"

/* Secondary indexes (CREATE INDEX). An index maps the hash of a row's key
 * cells to the newest slot with that hash; the slots of one hash form a
 * doubly linked chain through `next` and `prev`, indexed by slot, so a
 * row joins or leaves its chain in constant time. Keys with a NULL are not
 * indexed: equality never matches them. A lookup walks one chain and keeps
 * the slots whose cells equal the key, so a hash collision costs a
 * comparison, never a wrong row. The map holds hashes and slots only, never
 * pointers into rows, and is rebuilt from the rows when a table loads.
 *
 * Maintenance follows the UNIQUE maps: db_unique_reserve, _publish,
 * _insert, _remove, _repoint, _swap_empty and _restore call into here, so
 * every path that keeps those maps current keeps the indexes current. */

/* ---- Ordered views ------------------------------------------------------
 * A range on an index's first column (c < x, c >= x, BETWEEN), or ORDER BY
 * it under a row limit, reads rows from the index's ordered view: a (value,
 * slot) pair per row, sorted by value (NULLs first), then slot. The first
 * statement wanting it builds the view from the rows; from then on the
 * slot of every row the index links (inserted, updated, restored by undo)
 * is noted in `pending`; the next reader pairs those slots with the values
 * they then hold, sorts the pairs and merges them in. VACUUM, which
 * renumbers rows, drops the view. Removals need no note: a reader keeps a
 * pair only while its slot holds a row with that value, so a stale pair
 * costs a comparison, never a wrong row, and equal pairs merge into one.
 * Too many stale pairs, or a change of the table's layout, rebuild the
 * view; one that cannot get memory is dropped, to be built again when a
 * statement wants it. */

#define ORDER_PENDING_FLOOR 1024

typedef struct order_pair {
    db_value_t value;              /* Strings own a copy of their bytes. */
    size_t slot;
} order_pair_t;

struct db_index_order {
    db_t *db;
    ds_vec_t pairs;                /* order_pair_t, ascending. */
    ds_vec_t pending;              /* size_t: slots linked since the last merge. */
    unsigned long version;
    unsigned long serial;          /* Changes whenever pairs is rebuilt or merged. */
};

static void pairs_release(db_t *db, ds_vec_t *pairs)
{
    order_pair_t *p;
    size_t i;
    for (i = 0; i < ds_vec_size(pairs); i++) {
        p = (order_pair_t *)ds_vec_at(pairs, i);
        if (db_is_string(p->value.type)) db_free(db, (void *)p->value.u.basic.text.data);
    }
    ds_vec_clear(pairs);
}

static void order_drop(db_index_t *ix)
{
    struct db_index_order *o;
    o = ix->order;
    if (!o) return;
    pairs_release(o->db, &o->pairs);
    ds_vec_destroy(&o->pairs);
    ds_vec_destroy(&o->pending);
    db_free(o->db, o);
    ix->order = NULL;
}

/* The pair for a row's value, its string copied; 0 when memory is short. */
static int make_pair(db_t *db, const db_value_t *v, size_t slot, order_pair_t *out)
{
    out->value = *v;
    out->slot = slot;
    if (db_is_string(v->type)) {
        char *copy;
        copy = (char *)db_alloc(db, v->u.basic.text.size + 1);
        if (!copy) return 0;
        if (v->u.basic.text.size) memcpy(copy, v->u.basic.text.data, v->u.basic.text.size);
        copy[v->u.basic.text.size] = '\0';
        out->value.u.basic.text.data = copy;
    }
    return 1;
}

static int compare_pairs(const void *a, const void *b)
{
    const order_pair_t *x, *y;
    int cmp;
    x = (const order_pair_t *)a;
    y = (const order_pair_t *)b;
    cmp = db_compare_values(&x->value, &y->value);
    if (cmp) return cmp;
    return x->slot < y->slot ? -1 : x->slot > y->slot;
}

/* A slot the index links a row to: noted for the next reader. Cannot
 * fail; a view that cannot take the note is dropped. */
static void order_note(db_index_t *ix, size_t slot)
{
    struct db_index_order *o;
    o = ix->order;
    if (!o) return;
    if (ds_vec_size(&o->pending) >= ORDER_PENDING_FLOOR && ds_vec_size(&o->pending) >= ds_vec_size(&o->pairs) / 4) {
        order_drop(ix);
        return;
    }
    if (ds_vec_push(&o->pending, &slot) != DS_OK) order_drop(ix);
}

static int compare_sizes(const void *a, const void *b)
{
    size_t x, y;
    x = *(const size_t *)a;
    y = *(const size_t *)b;
    return (x > y) - (x < y);
}

static db_status_t order_build(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_order *o;
    order_pair_t pair;
    const db_value_t *row;
    size_t i;
    int sorted;
    o = (struct db_index_order *)db_calloc(db, 1, sizeof(*o));
    if (!o) return db_alloc_error(db);
    o->db = db;
    o->version = t->version;
    o->serial = ++db->order_serial;
    ds_vec_init(&o->pairs, sizeof(order_pair_t), &db->context);
    ds_vec_init(&o->pending, sizeof(size_t), &db->context);
    ix->order = o;
    if (ds_vec_reserve(&o->pairs, ds_vec_size(&t->rows) - t->holes) != DS_OK) {
        order_drop(ix);
        return db_alloc_error(db);
    }
    sorted = 1;
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        row = db_slot(t, i)->row;
        if (!row) continue;
        if (!make_pair(db, &row[ix->columns[0]], i, &pair)) { order_drop(ix); return db_alloc_error(db); }
        if (ds_vec_size(&o->pairs) && compare_pairs(ds_vec_back(&o->pairs), &pair) >= 0) sorted = 0;
        ds_vec_push(&o->pairs, &pair);
    }
    if (!sorted) qsort(ds_vec_data(&o->pairs), ds_vec_size(&o->pairs), sizeof(order_pair_t), compare_pairs);
    return DB_OK;
}

/* Make the view current: build it, merge the sorted pending pairs (equal
 * pairs kept once), or rebuild it after a layout change or when stale
 * pairs outnumber half the rows. */
db_status_t db_index_order_ready(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_order *o;
    ds_vec_t merged, fresh;
    order_pair_t *a, *b, *next, *last, pair;
    const db_value_t *row;
    size_t i, j, na, nb, live, *slots, slot;
    o = ix->order;
    live = ds_vec_size(&t->rows) - t->holes;
    if (o && (o->version != t->version ||
              ds_vec_size(&o->pairs) + ds_vec_size(&o->pending) > live + live / 2 + ORDER_PENDING_FLOOR)) {
        order_drop(ix);
        o = NULL;
    }
    if (!o) return order_build(db, t, ix);
    if (!ds_vec_size(&o->pending)) return DB_OK;
    /* The noted slots, each once, with the values they hold now. */
    slots = (size_t *)ds_vec_data(&o->pending);
    qsort(slots, ds_vec_size(&o->pending), sizeof(size_t), compare_sizes);
    ds_vec_init(&fresh, sizeof(order_pair_t), &db->context);
    if (ds_vec_reserve(&fresh, ds_vec_size(&o->pending)) != DS_OK) {
        ds_vec_destroy(&fresh);
        order_drop(ix);
        return db_alloc_error(db);
    }
    for (i = 0; i < ds_vec_size(&o->pending); i++) {
        slot = slots[i];
        if ((i && slot == slots[i - 1]) || slot >= ds_vec_size(&t->rows)) continue;
        row = db_slot(t, slot)->row;
        if (!row) continue;
        if (!make_pair(db, &row[ix->columns[0]], slot, &pair)) {
            pairs_release(db, &fresh);
            ds_vec_destroy(&fresh);
            order_drop(ix);
            return db_alloc_error(db);
        }
        ds_vec_push(&fresh, &pair);
    }
    ds_vec_clear(&o->pending);
    nb = ds_vec_size(&fresh);
    b = (order_pair_t *)ds_vec_data(&fresh);
    qsort(b, nb, sizeof(order_pair_t), compare_pairs);
    na = ds_vec_size(&o->pairs);
    a = (order_pair_t *)ds_vec_data(&o->pairs);
    ds_vec_init(&merged, sizeof(order_pair_t), &db->context);
    if (ds_vec_reserve(&merged, na + nb) != DS_OK) {
        ds_vec_destroy(&merged);
        pairs_release(db, &fresh);
        ds_vec_destroy(&fresh);
        order_drop(ix);
        return db_alloc_error(db);
    }
    i = j = 0;
    last = NULL;
    while (i < na || j < nb) {
        if (j >= nb) next = &a[i++];
        else if (i >= na) next = &b[j++];
        else next = compare_pairs(&a[i], &b[j]) <= 0 ? &a[i++] : &b[j++];
        if (last && !compare_pairs(last, next)) {
            if (db_is_string(next->value.type)) db_free(db, (void *)next->value.u.basic.text.data);
            continue;
        }
        ds_vec_push(&merged, next);
        last = (order_pair_t *)ds_vec_back(&merged);
    }
    ds_vec_destroy(&o->pairs);
    ds_vec_destroy(&fresh);
    o->pairs = merged;
    o->serial = ++db->order_serial;
    return DB_OK;
}

size_t db_index_order_size(const db_index_t *ix)
{
    return ix->order ? ds_vec_size(&ix->order->pairs) : 0;
}

/* The position of the first non-NULL value. */
size_t db_index_order_values(const db_index_t *ix)
{
    const order_pair_t *pairs;
    size_t lo, hi, mid;
    if (!ix->order) return 0;
    pairs = (const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs);
    lo = 0;
    hi = ds_vec_size(&ix->order->pairs);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (pairs[mid].value.type == DB_NULL) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

void db_index_drop_orders(db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        order_drop(*(db_index_t **)ds_vec_at(&t->indexes, i));
        db_text_drop(*(db_index_t **)ds_vec_at(&t->indexes, i));
    }
}

/* Whether the pair at pos still describes its slot's row. */
static int pair_current(const db_table_t *t, const db_index_t *ix, const order_pair_t *p)
{
    const db_value_t *row;
    if (p->slot >= ds_vec_size((ds_vec_t *)&t->rows)) return 0;
    row = db_slot((db_table_t *)t, p->slot)->row;
    return row && !db_compare_values(&row[ix->columns[0]], &p->value) &&
           row[ix->columns[0]].type == p->value.type;
}

/* The slot of the least (last: the greatest) current value between view
 * positions first and end; among equal values the lowest slot, the row a
 * scan meets first. DB_NONE when no value there is current. */
size_t db_index_order_edge(const db_table_t *t, const db_index_t *ix, size_t first, size_t end, int last)
{
    const order_pair_t *pairs;
    size_t i, found;
    if (!ix->order || first >= end) return DB_NONE;
    pairs = (const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs);
    if (!last) {
        for (i = first; i < end; i++)
            if (pair_current(t, ix, &pairs[i])) return pairs[i].slot;
        return DB_NONE;
    }
    for (i = end; i > first && !pair_current(t, ix, &pairs[i - 1]); i--) {}
    if (i == first) return DB_NONE;
    found = i - 1;
    /* Equal values sit together, ascending by slot. */
    for (i = found; i > first && !db_compare_values(&pairs[i - 1].value, &pairs[found].value); i--)
        if (pair_current(t, ix, &pairs[i - 1])) found = i - 1;
    return pairs[found].slot;
}

/* A cursor over positions first..end in ORDER BY order: the NULLs before
 * or after the values, the values ascending or descending. Descending, each
 * run of equal values reads in slot order, as a stable sort of a scan
 * would deliver it. */
void db_index_cursor_open(const db_index_t *ix, db_index_cursor_t *c, size_t first, size_t end,
                          int descending, int nulls_first)
{
    size_t values;
    values = db_index_order_values(ix);
    if (values < first) values = first;
    if (values > end) values = end;
    c->segs = c->seg = 0;
    if (nulls_first && first < values) {
        c->lo[c->segs] = first; c->hi[c->segs] = values; c->down[c->segs++] = 0;
    }
    if (values < end) {
        c->lo[c->segs] = values; c->hi[c->segs] = end; c->down[c->segs++] = descending;
    }
    if (!nulls_first && first < values) {
        c->lo[c->segs] = first; c->hi[c->segs] = values; c->down[c->segs++] = 0;
    }
    c->run = c->run_end = 0;
    c->serial = ix->order ? ix->order->serial : 0;
}

/* The next pair's position, consumed; 0 when the cursor is done. */
static int cursor_take(const db_index_t *ix, db_index_cursor_t *c, size_t *pos)
{
    const order_pair_t *pairs;
    size_t start;
    pairs = (const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs);
    while (c->seg < c->segs) {
        if (!c->down[c->seg]) {
            if (c->lo[c->seg] < c->hi[c->seg]) { *pos = c->lo[c->seg]++; return 1; }
        } else {
            if (c->run < c->run_end) { *pos = c->run++; return 1; }
            if (c->lo[c->seg] < c->hi[c->seg]) {
                /* The next run down: the pairs equal to the last one left. */
                c->run_end = c->hi[c->seg];
                start = c->run_end - 1;
                while (start > c->lo[c->seg] && !db_compare_values(&pairs[start - 1].value, &pairs[c->run_end - 1].value))
                    start--;
                c->run = start;
                c->hi[c->seg] = start;
                continue;
            }
        }
        c->seg++;
        c->run = c->run_end = 0;
    }
    return 0;
}

int db_index_cursor_next(const db_table_t *t, const db_index_t *ix, db_index_cursor_t *c, size_t *slot)
{
    const order_pair_t *pairs;
    size_t pos;
    if (c->seg >= c->segs) return 0;
    if (!ix->order || ix->order->serial != c->serial) return -1;
    pairs = (const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs);
    while (cursor_take(ix, c, &pos)) {
        if (!pair_current(t, ix, &pairs[pos])) continue;
        *slot = pairs[pos].slot;
        return 1;
    }
    return 0;
}

/* Integrity: once current, the view ascends and holds every row. */
static db_status_t order_check(db_t *db, db_table_t *t, db_index_t *ix)
{
    const order_pair_t *pairs;
    order_pair_t probe;
    const db_value_t *row;
    size_t i, n, pos, lo, hi, mid;
    int cmp;
    if (db_index_order_ready(db, t, ix) != DB_OK) {
        db_clear_error(db);
        return DB_OK;
    }
    if (!ix->order) return DB_OK;
    pairs = (const order_pair_t *)ds_vec_data(&ix->order->pairs);
    n = ds_vec_size(&ix->order->pairs);
    for (i = 1; i < n; i++)
        if (compare_pairs(&pairs[i - 1], &pairs[i]) >= 0)
            return db_fail(db, DB_CORRUPT, 0, "an index's ordered values are out of order");
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        row = db_slot(t, pos)->row;
        if (!row) continue;
        probe.value = row[ix->columns[0]];
        probe.slot = pos;
        lo = 0;
        hi = n;
        while (lo < hi) {
            mid = lo + (hi - lo) / 2;
            cmp = compare_pairs(&pairs[mid], &probe);
            if (cmp < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= n || compare_pairs(&pairs[lo], &probe) != 0)
            return db_fail(db, DB_CORRUPT, 0, "an index's ordered values miss a row");
    }
    return DB_OK;
}

/* The value of the pair the cursor reads next, NULL at its end. */
const db_value_t *db_index_cursor_peek(const db_index_t *ix, const db_index_cursor_t *c)
{
    db_index_cursor_t copy;
    size_t pos;
    if (!ix->order || ix->order->serial != c->serial) return NULL;
    copy = *c;
    if (!cursor_take(ix, &copy, &pos)) return NULL;
    return &((const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs))[pos].value;
}

/* Where a bound cuts the ascending values: for a lower bound, the first
 * pair inside it; for an upper bound, the first past it. */
size_t db_index_order_find(const db_index_t *ix, const db_value_t *bound, int open, int upper)
{
    const order_pair_t *pairs;
    size_t lo, hi, mid;
    int strict, cmp;
    if (!ix->order) return 0;
    pairs = (const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs);
    strict = open != upper;
    lo = 0;
    hi = ds_vec_size(&ix->order->pairs);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        cmp = db_compare_values(&pairs[mid].value, bound);
        if (cmp < 0 || (strict && cmp == 0)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

db_status_t db_index_order_slots(db_t *db, const db_table_t *t, const db_index_t *ix, size_t first, size_t end,
                                 size_t **slots, size_t *capacity, size_t *count)
{
    const order_pair_t *pairs;
    size_t i, n;
    if (!ix->order || first >= end) return DB_OK;
    /* Appended after the *count already there. */
    if (*count + (end - first) > *capacity) {
        size_t *bigger, room;
        room = *count + (end - first);
        if (room < 2 * *capacity) room = 2 * *capacity;
        bigger = (size_t *)db_alloc(db, room * sizeof(size_t));
        if (!bigger) return db_alloc_error(db);
        if (*count) memcpy(bigger, *slots, *count * sizeof(size_t));
        db_free(db, *slots);
        *slots = bigger;
        *capacity = room;
    }
    pairs = (const order_pair_t *)ds_vec_data((ds_vec_t *)&ix->order->pairs);
    for (i = first, n = *count; i < end; i++) {
        /* A stale pair: its slot no longer holds a row of that value. */
        if (!pair_current(t, ix, &pairs[i])) continue;
        (*slots)[n++] = pairs[i].slot;
    }
    *count = n;
    return DB_OK;
}

static unsigned long mix(unsigned long h)
{
    h &= 0xFFFFFFFFUL;
    h ^= h >> 16;
    h = (h * 0x45d9f3bUL) & 0xFFFFFFFFUL;
    h ^= h >> 16;
    return h;
}

static unsigned long hash_key(const void *key, void *user)
{
    (void)user;
    return mix(*(const unsigned long *)key);
}

static bool hash_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const unsigned long *)a == *(const unsigned long *)b;
}

static db_status_t chains_init(db_t *db, db_index_chains_t *c)
{
    ds_swiss_map_config_t config;
    ds_swiss_map_config_init(&config);
    config.context = &db->context;
    config.hash = hash_key;
    config.equal = hash_equal;
    config.key_size = sizeof(unsigned long);
    config.value_size = sizeof(size_t);
    c->next = c->prev = NULL;
    c->capacity = 0;
    if (ds_swiss_map_init(&c->heads, &config, 0) != DS_OK) return db_alloc_error(db);
    return DB_OK;
}

static void chains_destroy(db_t *db, db_index_chains_t *c)
{
    ds_swiss_map_destroy(&c->heads);
    db_free(db, c->next);
    db_free(db, c->prev);
    c->next = c->prev = NULL;
    c->capacity = 0;
}

static db_index_t *index_at(const db_table_t *t, size_t i)
{
    return *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
}

/* 0 when the key has a NULL and the row is not indexed. */
static int row_hash(const db_index_t *ix, const db_value_t *row, unsigned long *out)
{
    db_value_t cells[DB_MAX_COLUMNS];
    size_t j;
    /* An index of expressions only (the columns it keeps are none): it
     * holds no rows. */
    if (!ix->count) return 0;
    for (j = 0; j < ix->count; j++) {
        cells[j] = row[ix->columns[j]];
        if (cells[j].type == DB_NULL) return 0;
    }
    *out = db_tuple_hash(cells, ix->count);
    return 1;
}

static db_status_t grow(db_t *db, db_index_chains_t *c, size_t slots)
{
    size_t capacity, *next, *prev;
    if (slots <= c->capacity) return DB_OK;
    capacity = c->capacity < DB_NONE / 3 ? c->capacity + c->capacity / 2 : slots;
    if (capacity < slots) capacity = slots;
    if (capacity < 16) capacity = 16;
    if (capacity > DB_NONE / sizeof(size_t)) return db_fail(db, DB_LIMIT, 0, "index too large");
    next = (size_t *)db_alloc(db, capacity * sizeof(size_t));
    prev = next ? (size_t *)db_alloc(db, capacity * sizeof(size_t)) : NULL;
    if (!next || !prev) {
        db_free(db, next);
        return db_alloc_error(db);
    }
    if (c->capacity) {
        memcpy(next, c->next, c->capacity * sizeof(size_t));
        memcpy(prev, c->prev, c->capacity * sizeof(size_t));
    }
    db_free(db, c->next);
    db_free(db, c->prev);
    c->next = next;
    c->prev = prev;
    c->capacity = capacity;
    return DB_OK;
}

/* Capacity reserved: neither the arrays nor the map allocate. */
static void link_slot(db_index_t *ix, unsigned long h, size_t pos)
{
    db_index_chains_t *c;
    size_t *head;
    bool inserted;
    c = &ix->chains;
    head = (size_t *)ds_swiss_map_emplace(&c->heads, &h, &inserted);
    c->prev[pos] = DB_NONE;
    if (inserted) c->next[pos] = DB_NONE;
    else {
        c->next[pos] = *head;
        c->prev[*head] = pos;
    }
    *head = pos;
}

static void unlink_slot(db_index_t *ix, unsigned long h, size_t pos)
{
    db_index_chains_t *c;
    size_t *head;
    c = &ix->chains;
    if (c->prev[pos] != DB_NONE) c->next[c->prev[pos]] = c->next[pos];
    else if (c->next[pos] == DB_NONE) ds_swiss_map_remove(&c->heads, &h, NULL);
    else {
        head = (size_t *)ds_swiss_map_get(&c->heads, &h);
        if (head) *head = c->next[pos];
    }
    if (c->next[pos] != DB_NONE) c->prev[c->next[pos]] = c->prev[pos];
}

db_status_t db_index_new(db_t *db, db_table_t *t, const char *name, const size_t *columns, size_t count,
                         db_index_t **out)
{
    db_index_t *ix;
    db_value_t *row;
    unsigned long h;
    size_t pos;
    db_status_t status;
    *out = NULL;
    ix = (db_index_t *)db_calloc(db, 1, sizeof(*ix));
    if (!ix) return db_alloc_error(db);
    ix->count = count;
    memcpy(ix->columns, columns, count * sizeof(*columns));
    ix->name = db_copy(db, name, strlen(name));
    status = ix->name ? chains_init(db, &ix->chains) : db_alloc_error(db);
    if (status != DB_OK) {
        db_free(db, ix->name);
        db_free(db, ix);
        return status;
    }
    status = grow(db, &ix->chains, ds_vec_size(&t->rows));
    if (status == DB_OK && ds_swiss_map_reserve(&ix->chains.heads, ds_vec_size(&t->rows) - t->holes) != DS_OK)
        status = db_alloc_error(db);
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        row = db_slot(t, pos)->row;
        if (row && row_hash(ix, row, &h)) link_slot(ix, h, pos);
    }
    if (status != DB_OK) {
        db_index_free(db, ix);
        return status;
    }
    *out = ix;
    return DB_OK;
}

void db_index_free(db_t *db, db_index_t *ix)
{
    if (!ix) return;
    order_drop(ix);
    db_text_drop(ix);
    chains_destroy(db, &ix->chains);
    db_free(db, ix->name);
    db_free(db, ix);
}

void db_indexes_destroy(db_t *db, db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) db_index_free(db, index_at(t, i));
    ds_vec_destroy(&t->indexes);
}

/* Room for `slots` row slots and `keys` more chains in every index. */
db_status_t db_index_reserve(db_t *db, db_table_t *t, size_t slots, size_t keys)
{
    db_index_t *ix;
    size_t i;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        status = grow(db, &ix->chains, slots);
        if (status != DB_OK) return status;
        if (ds_swiss_map_reserve(&ix->chains.heads, ds_swiss_map_size(&ix->chains.heads) + keys) != DS_OK)
            return db_alloc_error(db);
    }
    return DB_OK;
}

/* After db_index_reserve: cannot fail. */
void db_index_link(db_table_t *t, const db_value_t *row, size_t pos)
{
    db_index_t *ix;
    unsigned long h;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        if (row_hash(ix, row, &h)) link_slot(ix, h, pos);
        if (ix->order) order_note(ix, pos);
        if (ix->text) db_text_note(ix, pos);
    }
}

/* Without a reservation: on failure the row is in no index. */
db_status_t db_index_insert(db_t *db, db_table_t *t, const db_value_t *row, size_t pos)
{
    db_status_t status;
    status = db_index_reserve(db, t, pos + 1, 1);
    if (status != DB_OK) return status;
    db_index_link(t, row, pos);
    return DB_OK;
}

void db_index_unlink(db_table_t *t, const db_value_t *row, size_t pos)
{
    db_index_t *ix;
    unsigned long h;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        if (pos < ix->chains.capacity && row_hash(ix, row, &h)) unlink_slot(ix, h, pos);
        if (ix->text) db_text_note(ix, pos);
    }
}

/* VACUUM moves a row from slot `from` down to `to`, in increasing order. */
void db_index_repoint(db_table_t *t, const db_value_t *row, size_t from, size_t to)
{
    db_index_t *ix;
    db_index_chains_t *c;
    unsigned long h;
    size_t i, *head;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        c = &ix->chains;
        /* Rows renumbered: the view is built again when next wanted. */
        if (from != to) {
            order_drop(ix);
            db_text_drop(ix);
        }
        if (from == to || !row_hash(ix, row, &h)) continue;
        c->next[to] = c->next[from];
        c->prev[to] = c->prev[from];
        if (c->prev[from] != DB_NONE) c->next[c->prev[from]] = to;
        else {
            head = (size_t *)ds_swiss_map_get(&c->heads, &h);
            if (head) *head = to;
        }
        if (c->next[from] != DB_NONE) c->prev[c->next[from]] = to;
    }
}

/* TRUNCATE: empty chains go in; the old ones wait for commit or undo. */
db_status_t db_index_swap_empty(db_t *db, db_table_t *t, db_index_chains_t **old)
{
    db_index_chains_t *chains, swap;
    size_t i, n;
    db_status_t status;
    *old = NULL;
    n = ds_vec_size(&t->indexes);
    if (!n) return DB_OK;
    chains = (db_index_chains_t *)db_calloc(db, n, sizeof(*chains));
    if (!chains) return db_alloc_error(db);
    for (i = 0; i < n; i++) {
        status = chains_init(db, &chains[i]);
        if (status != DB_OK) {
            while (i--) chains_destroy(db, &chains[i]);
            db_free(db, chains);
            return status;
        }
    }
    for (i = 0; i < n; i++) {
        swap = index_at(t, i)->chains;
        index_at(t, i)->chains = chains[i];
        chains[i] = swap;
        order_drop(index_at(t, i));
        db_text_drop(index_at(t, i));
    }
    *old = chains;
    return DB_OK;
}

void db_index_restore(db_t *db, db_table_t *t, db_index_chains_t *old, size_t count, int keep_current)
{
    size_t i;
    if (!old) return;
    for (i = 0; i < count && i < ds_vec_size(&t->indexes); i++) {
        order_drop(index_at(t, i));
        db_text_drop(index_at(t, i));
    }
    for (i = 0; i < count; i++) {
        if (keep_current || i >= ds_vec_size(&t->indexes)) chains_destroy(db, &old[i]);
        else {
            chains_destroy(db, &index_at(t, i)->chains);
            index_at(t, i)->chains = old[i];
        }
    }
    db_free(db, old);
}

int db_index_uses(const db_table_t *t, size_t column)
{
    db_index_t *ix;
    size_t i, j;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        for (j = 0; j < ix->count; j++) if (ix->columns[j] == column) return 1;
    }
    return 0;
}

void db_index_shift(db_table_t *t, size_t column, int delta)
{
    db_index_t *ix;
    size_t i, j;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        for (j = 0; j < ix->count; j++) {
            if (delta < 0 && ix->columns[j] > column) ix->columns[j]--;
            else if (delta > 0 && ix->columns[j] >= column) ix->columns[j]++;
        }
    }
}

/* The integrity check: every indexed row sits in the chain of its hash,
 * the links agree both ways, and the chains hold nothing else. */
db_status_t db_index_check(db_t *db, db_table_t *t)
{
    db_index_t *ix;
    db_index_chains_t *c;
    const db_value_t *row;
    unsigned long h, other;
    const void *key;
    void *value;
    size_t i, pos, live, chained, cursor, *head, at;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        c = &ix->chains;
        live = 0;
        for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
            row = db_slot(t, pos)->row;
            if (!row || !row_hash(ix, row, &h)) continue;
            live++;
            if (pos >= c->capacity) return db_fail(db, DB_CORRUPT, 0, "index chains miss a row");
            if (c->prev[pos] == DB_NONE) {
                head = (size_t *)ds_swiss_map_get(&c->heads, &h);
                if (!head || *head != pos) return db_fail(db, DB_CORRUPT, 0, "index chain head is wrong");
            } else if (c->prev[pos] >= ds_vec_size(&t->rows) || c->next[c->prev[pos]] != pos ||
                       !db_slot(t, c->prev[pos])->row || !row_hash(ix, db_slot(t, c->prev[pos])->row, &other) ||
                       other != h) return db_fail(db, DB_CORRUPT, 0, "index chain link is wrong");
            if (c->next[pos] != DB_NONE && (c->next[pos] >= ds_vec_size(&t->rows) || c->prev[c->next[pos]] != pos))
                return db_fail(db, DB_CORRUPT, 0, "index chain link is wrong");
        }
        chained = 0;
        cursor = 0;
        while (ds_swiss_map_next(&c->heads, &cursor, &key, &value)) {
            for (at = *(size_t *)value; at != DB_NONE && chained <= live; at = c->next[at]) chained++;
        }
        if (chained != live) return db_fail(db, DB_CORRUPT, 0, "index chains hold the wrong rows");
        if (ix->order && order_check(db, t, ix) != DB_OK) return db->error.code;
        if (ix->text && db_text_check(db, t, ix) != DB_OK) return db->error.code;
    }
    return DB_OK;
}

/* An index name is unique in the database. */
db_index_t *db_index_named(db_t *db, const char *name, db_table_t **table, db_unique_t **unique)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *t;
    db_unique_t *u;
    cursor = 0;
    *table = NULL;
    *unique = NULL;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&t->indexes); i++)
            if (!strcmp(index_at(t, i)->name, name)) { *table = t; return index_at(t, i); }
        for (i = 0; i < ds_vec_size(&t->uniques); i++) {
            u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
            if (u->index && !strcmp(u->name, name)) { *table = t; *unique = u; return NULL; }
        }
    }
    return NULL;
}

/* Values whose hash and equality agree with the stored cells: the same
 * type, exact numbers with exact numbers, DATE with TIMESTAMP, and no
 * DOUBLE against an exact number. */
int db_index_key_usable(const db_table_t *t, const size_t *columns, size_t count, const db_value_t *key)
{
    db_column_t *col;
    size_t j;
    int a, b;
    for (j = 0; j < count; j++) {
        if (key[j].type == DB_NULL) continue;
        /* The index holds values as they are: no other collation finds them. */
        if (db_collation_tag(&key[j])) return 0;
        col = (db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[j]);
        if (col->type == DB_TEXT && col->collation) return 0;
        a = col->type;
        b = key[j].type;
        if (a == b) continue;
        if ((a == DB_INTEGER || db_is_wide(a)) && (b == DB_INTEGER || db_is_wide(b))) continue;
        if ((a == DB_DATE || a == DB_TIMESTAMP) && (b == DB_DATE || b == DB_TIMESTAMP)) continue;
        return 0;
    }
    return 1;
}

/* Slots whose cells equal `key` (in index column order), newest first;
 * returns how many there are, storing at most `capacity`. */
size_t db_index_find(const db_index_t *ix, const db_table_t *t, const db_value_t *key, size_t *slots,
                     size_t capacity)
{
    const db_index_chains_t *c;
    const size_t *head;
    const db_value_t *row;
    unsigned long h;
    size_t pos, j, n;
    for (j = 0; j < ix->count; j++) if (key[j].type == DB_NULL) return 0;
    c = &ix->chains;
    h = db_tuple_hash(key, ix->count);
    head = (const size_t *)ds_swiss_map_get(&c->heads, &h);
    n = 0;
    for (pos = head ? *head : DB_NONE; pos != DB_NONE; pos = c->next[pos]) {
        row = db_slot((db_table_t *)t, pos)->row;
        for (j = 0; j < ix->count && !db_compare_values(&row[ix->columns[j]], &key[j]); j++) {}
        if (j < ix->count) continue;
        if (n < capacity) slots[n] = pos;
        n++;
    }
    return n;
}
