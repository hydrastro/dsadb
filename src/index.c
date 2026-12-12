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
    }
    *old = chains;
    return DB_OK;
}

void db_index_restore(db_t *db, db_table_t *t, db_index_chains_t *old, size_t count, int keep_current)
{
    size_t i;
    if (!old) return;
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
